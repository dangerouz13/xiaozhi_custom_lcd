// wave_cover.cc — обложка трека «Волны» (см. wave_cover.h).
// Сервер (:8003, GET /music/cover) сам ищет artwork в iTunes/Deezer и отдаёт
// JPEG по plain HTTP — устройству не нужен TLS во время воспроизведения
// (mbedtls-рукопожатие при занятой декодером внутренней RAM давало заикание,
// а guard по heap раньше вообще пропускал загрузку обложек). Ответ сервера:
// строка JSON {"ok":true,"album":"..."} + '\n' + JPEG-байты. JPEG копим в
// PSRAM и декодируем штатным jpeg_to_image_fit -> RGB565 в слот.

#include "wave_cover.h"

#include "jpeg_to_image.h"
#include <board.h>
#include <wifi_manager.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "settings.h"

#include <cctype>
#include <cstring>
#include <mutex>
#include <string>

#define TAG "WaveCover"

namespace {

constexpr size_t kMaxBody = 512 * 1024;   // JSON-строка + обложка (десятки КБ)
constexpr uint32_t kPollMs = 300;

std::mutex g_lock;
std::string g_req;          // последний заголовок-запрос («Артист - Трек»)
uint32_t g_req_gen = 0;     // счётчик запросов: устаревшие результаты отбрасываем
bool g_started = false;
uint8_t* g_px = nullptr;    // готовый пиксельный буфер (heap_caps, ждёт Take)
size_t g_len = 0;
uint32_t g_w = 0, g_h = 0, g_stride = 0;
std::string g_album;        // collectionName найденного трека (для второй строки)

std::string ApiBaseUrl() {
    std::string url;
    {
        Settings s("websocket", false);
        url = s.GetString("url", "");
    }
    auto scheme = url.find("://");
    if (scheme != std::string::npos) url = url.substr(scheme + 3);
    auto slash = url.find('/');
    if (slash != std::string::npos) url = url.substr(0, slash);
    auto colon = url.rfind(':');
    if (colon != std::string::npos) url = url.substr(0, colon);
    if (url.empty()) return "http://ttgg.mooo.com:8003";
    return "http://" + url + ":8003";
}

std::string UrlEncode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if (isalnum((int)c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else if (c == ' ') {
            out += "%20";
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

struct BodyBuf {
    uint8_t* data = nullptr;
    size_t len = 0;
    size_t cap = 0;
};

bool AppendBody(BodyBuf& b, const uint8_t* src, size_t n) {
    if (b.len + n > kMaxBody) return false;
    if (b.len + n > b.cap) {
        size_t cap = b.cap ? b.cap : 32768;
        while (cap < b.len + n) cap *= 2;
        if (cap > kMaxBody) cap = kMaxBody;
        uint8_t* np = static_cast<uint8_t*>(heap_caps_realloc(
            b.data, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (np == nullptr) return false;
        b.data = np;
        b.cap = cap;
    }
    std::memcpy(b.data + b.len, src, n);
    b.len += n;
    return true;
}

// Один цикл: plain-HTTP GET к серверу -> метаданные (альбом) + JPEG ->
// декод в RGB565. gen — поколение запроса; результат пишется в слот, только
// если за время запроса заголовок не сменился.
void Process(const std::string& req, uint32_t gen) {
    if (!WifiManager::GetInstance().IsConnected()) return;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) return;
    auto http = network->CreateHttp(0);
    if (!http) return;
    const std::string url = ApiBaseUrl() + "/music/cover?title=" + UrlEncode(req);
    http->SetTimeout(15000);
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("X-Key", Board::GetInstance().GetUuid().c_str());
    auto opened = http->Open("GET", url);
    if (!opened) {
        http->Close();
        ESP_LOGW(TAG, "cover open failed ('%s')", req.c_str());
        return;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        const int code = status ? *status : 0;
        http->Close();
        ESP_LOGW(TAG, "cover HTTP %d ('%s')", code, req.c_str());
        return;
    }
    BodyBuf body;
    char chunk[1024];
    bool read_ok = true;
    while (true) {
        auto n = http->Read(chunk, sizeof(chunk));
        if (!n || *n <= 0) break;
        if (!AppendBody(body, (const uint8_t*)chunk, (size_t)*n)) {
            read_ok = false;
            break;
        }
    }
    http->Close();
    if (!read_ok || body.data == nullptr || body.len < 4) {
        if (body.data != nullptr) heap_caps_free(body.data);
        return;
    }

    // Первая строка — JSON-метаданные, дальше JPEG.
    size_t nl = 0;
    while (nl < body.len && body.data[nl] != '\n') ++nl;
    if (nl >= body.len) {
        heap_caps_free(body.data);
        ESP_LOGW(TAG, "cover bad response ('%s')", req.c_str());
        return;
    }
    std::string meta((const char*)body.data, nl);
    std::string album;
    bool meta_ok = false;
    cJSON* root = cJSON_Parse(meta.c_str());
    if (root != nullptr) {
        const cJSON* okj = cJSON_GetObjectItem(root, "ok");
        const cJSON* alj = cJSON_GetObjectItem(root, "album");
        meta_ok = cJSON_IsTrue(okj);
        if (cJSON_IsString(alj) && alj->valuestring != nullptr)
            album = alj->valuestring;
        cJSON_Delete(root);
    }
    const uint8_t* jpeg = body.data + nl + 1;
    const size_t jpeg_len = body.len - nl - 1;
    if (!meta_ok || jpeg_len < 2) {
        heap_caps_free(body.data);
        return;
    }

    uint8_t* px = nullptr;
    size_t len = 0, w = 0, h = 0, stride = 0;
    // 96 px = размер окна обложки в оверлее/часах; декодер масштабирует из JPEG.
    esp_err_t err = jpeg_to_image_fit(jpeg, jpeg_len, 96, 96, &px, &len,
                                      &w, &h, &stride);
    heap_caps_free(body.data);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "decode failed (%zu bytes)", jpeg_len);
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
    // старый невостребованный результат от прошлого трека не должен попасть
    // в новый (LcdUI забирает слот раз в тик, но запрос может прийти раньше)
    if (g_px != nullptr) {
        heap_caps_free(g_px);
        g_px = nullptr;
        g_len = 0;
        g_w = 0;
        g_h = 0;
        g_stride = 0;
        g_album.clear();
    }
    if (!g_started) {
        // стек как у Weather: HTTP + cJSON, пиксельные буферы — в куче/PSRAM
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
