// wave_cover.cc — обложка трека «Волны» (см. wave_cover.h).
// Пайплайн: iTunes Search (JSON) -> artworkUrl100 -> 400x400 -> jpeg_to_image
// -> RGB565 в слот. Репликуем проверенный паттерн weather.cc: таск +
// Board::GetNetwork()->CreateHttp + cJSON + мьютекс, без LVGL-вызовов.

#include "wave_cover.h"

#include "jpeg_to_image.h"
#include <board.h>
#include <wifi_manager.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <cstring>
#include <mutex>
#include <string>

#define TAG "WaveCover"

namespace {

constexpr size_t kMaxJson = 256 * 1024;     // ответ iTunes (limit=10) заведомо меньше
constexpr size_t kMaxImage = 4 * 1024 * 1024;  // обложка 400x400 — десятки килобайт
constexpr uint32_t kPollMs = 300;

std::mutex g_lock;
std::string g_req;          // последний заголовок-запрос («Артист - Трек»)
uint32_t g_req_gen = 0;     // счётчик запросов: устаревшие результаты отбрасываем
bool g_started = false;
uint8_t* g_px = nullptr;    // готовый пиксельный буфер (heap_caps, ждёт Take)
size_t g_len = 0;
uint32_t g_w = 0, g_h = 0, g_stride = 0;
std::string g_album;        // collectionName найденного трека (для второй строки)

std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if (isalnum((int)c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else if (c == ' ') {
            out += '%'; out += '2'; out += '0';
        } else {
            out += '%'; out += hex[c >> 4]; out += hex[c & 15];
        }
    }
    return out;
}

// Сворачиваем регистр только ASCII: заголовки с кириллицей не совпадут, но для
// них всегда есть запасной вариант — первая обложка из выдачи.
std::string LowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = (char)tolower((unsigned char)c);
    return out;
}

// GET в heap-строку (текст или бинарь — побайтово одинаково), кап по размеру.
bool HttpGet(const std::string& url, std::string& out, size_t cap) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!http) return false;
    http->SetTimeout(15000);
    http->SetHeader("Accept-Encoding", "identity");
    auto opened = http->Open("GET", url);
    if (!opened) {
        http->Close();
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status < 200 || *status >= 300) {
        http->Close();
        return false;
    }
    char buf[1024];
    while (true) {
        auto n = http->Read(buf, sizeof(buf));
        if (!n || *n <= 0) break;
        out.append(buf, *n);
        if (out.size() > cap) {
            http->Close();
            return false;
        }
    }
    http->Close();
    return !out.empty();
}

// Запасной источник обложки, когда iTunes ничего не нашёл/не ответил:
// Deezer search API (без ключа): data[].album.cover_big|cover_medium.
bool FindCoverDeezer(const std::string& req, std::string& art, std::string& album) {
    std::string body;
    std::string url = "https://api.deezer.com/search?q=" + UrlEncode(req) + "&limit=10";
    if (!HttpGet(url, body, kMaxJson)) return false;
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return false;
    const cJSON* data = cJSON_GetObjectItem(root, "data");
    const std::string want = LowerAscii(req);
    std::string hit_url, first_url, hit_album, first_album;
    if (cJSON_IsArray(data)) {
        const int n = cJSON_GetArraySize(data);
        for (int i = 0; i < n; ++i) {
            const cJSON* it = cJSON_GetArrayItem(data, i);
            const cJSON* ar = cJSON_GetObjectItem(it, "artist");
            const cJSON* tn = cJSON_GetObjectItem(it, "title");
            const cJSON* al = cJSON_GetObjectItem(it, "album");
            const cJSON* ar_name = cJSON_IsObject(ar) ? cJSON_GetObjectItem(ar, "name") : nullptr;
            const cJSON* cover = cJSON_IsObject(al) ? cJSON_GetObjectItem(al, "cover_big") : nullptr;
            if (!cJSON_IsString(cover) || cover->valuestring == nullptr || !cover->valuestring[0]) {
                cover = cJSON_IsObject(al) ? cJSON_GetObjectItem(al, "cover_medium") : nullptr;
            }
            if (!cJSON_IsString(cover) || cover->valuestring == nullptr || !cover->valuestring[0]) continue;
            const cJSON* al_title = cJSON_IsObject(al) ? cJSON_GetObjectItem(al, "title") : nullptr;
            const bool has_album = cJSON_IsString(al_title) && al_title->valuestring != nullptr;
            if (first_url.empty()) {
                first_url = cover->valuestring;
                if (has_album) first_album = al_title->valuestring;
            }
            if (cJSON_IsString(ar_name) && ar_name->valuestring && cJSON_IsString(tn) && tn->valuestring) {
                const std::string key =
                    LowerAscii(std::string(ar_name->valuestring) + " - " + tn->valuestring);
                if (key == want) {
                    hit_url = cover->valuestring;
                    if (has_album) hit_album = al_title->valuestring;
                    break;
                }
            }
        }
    }
    cJSON_Delete(root);
    art = hit_url.empty() ? first_url : hit_url;
    album = hit_url.empty() ? first_album : hit_album;
    return !art.empty();
}

// Один цикл: поиск -> выбор обложки -> скачивание -> декод -> слот.
// gen — поколение запроса; результат пишется в слот, только если за время
// сетевых запросов заголовок не сменился.
void Process(const std::string& req, uint32_t gen) {
    if (!WifiManager::GetInstance().IsConnected()) return;

    std::string body;
    std::string url = "https://itunes.apple.com/search?term=" + UrlEncode(req) +
                      "&entity=song&limit=10&country=RU";
    std::string art, album;
    if (HttpGet(url, body, kMaxJson)) {
        cJSON* root = cJSON_Parse(body.c_str());
        if (root) {
            const cJSON* res = cJSON_GetObjectItem(root, "results");
            const std::string want = LowerAscii(req);
            std::string hit_url;    // точное совпадение «artist - track»
            std::string first_url;  // запасной вариант: обложка первого результата
            std::string hit_album, first_album;  // collectionName тех же элементов
            if (cJSON_IsArray(res)) {
                const int n = cJSON_GetArraySize(res);
                for (int i = 0; i < n; ++i) {
                    const cJSON* it = cJSON_GetArrayItem(res, i);
                    const cJSON* an = cJSON_GetObjectItem(it, "artistName");
                    const cJSON* tn = cJSON_GetObjectItem(it, "trackName");
                    const cJSON* aw = cJSON_GetObjectItem(it, "artworkUrl100");
                    const cJSON* cn = cJSON_GetObjectItem(it, "collectionName");
                    if (!cJSON_IsString(aw) || aw->valuestring == nullptr) continue;
                    if (first_url.empty()) {
                        first_url = aw->valuestring;
                        if (cJSON_IsString(cn) && cn->valuestring != nullptr)
                            first_album = cn->valuestring;
                    }
                    if (cJSON_IsString(an) && cJSON_IsString(tn) &&
                        an->valuestring != nullptr && tn->valuestring != nullptr) {
                        const std::string key =
                            LowerAscii(std::string(an->valuestring) + " - " + tn->valuestring);
                        if (key == want) {
                            hit_url = aw->valuestring;
                            if (cJSON_IsString(cn) && cn->valuestring != nullptr)
                                hit_album = cn->valuestring;
                            break;
                        }
                    }
                }
            }
            cJSON_Delete(root);
            album = hit_url.empty() ? first_album : hit_album;
            art = hit_url.empty() ? first_url : hit_url;
        }
    } else {
        ESP_LOGW(TAG, "itunes search http failed, trying deezer");
    }
    if (art.empty()) {
        if (FindCoverDeezer(req, art, album)) {
            ESP_LOGI(TAG, "cover fallback: deezer ('%s')", req.c_str());
        }
    }
    if (art.empty()) {
        ESP_LOGW(TAG, "no artwork for '%s'", req.c_str());
        return;
    }
    // iTunes artworkUrl100 -> 400x400bb; ссылки Deezer уже нужного размера.
    static const char kSmall[] = "100x100bb";
    size_t p = art.find(kSmall);
    if (p != std::string::npos) {
        art.replace(p, sizeof(kSmall) - 1, "400x400bb");
    }

    std::string jpeg;
    if (!HttpGet(art, jpeg, kMaxImage)) {
        ESP_LOGW(TAG, "artwork http failed");
        return;
    }

    uint8_t* px = nullptr;
    size_t len = 0, w = 0, h = 0, stride = 0;
    // 96 px = размер окна обложки в оверлее; масштаб при декоде экономит память
    if (jpeg_to_image_fit((const uint8_t*)jpeg.data(), jpeg.size(), 96, 96, &px, &len,
                          &w, &h, &stride) != ESP_OK) {
        ESP_LOGW(TAG, "decode failed (%zu bytes)", jpeg.size());
        return;
    }

    bool keep = false;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        if (g_req_gen == gen) {
            if (g_px) heap_caps_free(g_px);
            g_px = px;
            g_len = len;
            g_w = (uint32_t)w;
            g_h = (uint32_t)h;
            g_stride = (uint32_t)stride;
            g_album = album;
            keep = true;
        }
    }
    if (!keep) heap_caps_free(px);
}

void TaskEntry(void* arg) {
    (void)arg;
    uint32_t seen = 0;
    while (true) {
        std::string req;
        uint32_t gen = 0;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            if (g_req_gen != seen) {
                req = g_req;
                gen = g_req_gen;
                seen = gen;
            }
        }
        if (!req.empty()) Process(req, gen);
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
    }
}

}  // namespace

void WaveCoverRequest(const char* title) {
    if (title == nullptr || *title == '\0') return;
    std::lock_guard<std::mutex> lk(g_lock);
    g_req = title;
    ++g_req_gen;
    if (!g_started) {
        // стек как у Weather: HTTP + cJSON, пиксельные буферы — в куче
        if (xTaskCreate(TaskEntry, "wave_cover", 8192, nullptr, 1, nullptr) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create wave_cover task");
            return;
        }
        g_started = true;
    }
}

bool WaveCoverTake(uint8_t** pixels, size_t* len, uint32_t* width, uint32_t* height,
                   uint32_t* stride, char* album, size_t album_cap) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_px == nullptr) return false;
    *pixels = g_px;
    *len = g_len;
    *width = g_w;
    *height = g_h;
    *stride = g_stride;
    if (album != nullptr && album_cap > 0) {
        size_t n = g_album.size();
        if (n > album_cap - 1) n = album_cap - 1;
        memcpy(album, g_album.data(), n);
        album[n] = '\0';
    }
    g_px = nullptr;
    g_len = 0;
    g_w = 0;
    g_h = 0;
    g_stride = 0;
    g_album.clear();
    return true;
}

void WaveCoverCancel() {
    uint8_t* stale = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_req.clear();
        ++g_req_gen;  // работавший Process выбросит результат по несовпадению gen
        stale = g_px;
        g_px = nullptr;
        g_len = 0;
        g_w = 0;
        g_h = 0;
        g_stride = 0;
        g_album.clear();
    }
    if (stale) heap_caps_free(stale);
}
