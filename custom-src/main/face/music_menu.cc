// music_menu.cc — см. music_menu.h.
// Таск + Board::GetNetwork()->CreateHttp + cJSON + мьютекс (по образцу
// wave_cover.cc/weather.cc), без LVGL-вызовов.

#include "music_menu.h"

#include <board.h>
#include <wifi_manager.h>
#include "settings.h"
#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#define TAG "MusicMenu"

namespace {

constexpr size_t kMaxBody = 96 * 1024;
constexpr size_t kMaxItems = 32;
constexpr uint32_t kPollMs = 100;

std::mutex g_lock;
bool g_started = false;
uint32_t g_req_gen = 0;
std::string g_req_kind;     // "categories" | "tracks"
std::string g_req_section;
uint32_t g_seen_gen = 0;
uint32_t g_ready_gen = 0;
bool g_ready = false;
MusicMenuResult g_result;

bool ValidSection(const std::string& section) {
    if (section.empty() || section.size() > 64) return false;
    for (unsigned char c : section) {
        if (!(std::isalnum(c) || c == ':' || c == '_')) return false;
    }
    return true;
}

// Базовый URL HTTP API: хост из websocket.url (ws://host:8000/...) -> :8003.
// При пустом/битом URL — фоллбэк на известный сервер.
std::string ApiBaseUrl() {
    std::string url;
    {
        Settings s("websocket", false);
        url = s.GetString("url", "");
    }
    std::string host_port;
    auto scheme = url.find("://");
    if (scheme != std::string::npos) url = url.substr(scheme + 3);
    auto slash = url.find('/');
    if (slash != std::string::npos) url = url.substr(0, slash);
    host_port = url;
    // Отрезаем порт WS (8000), чтобы подставить HTTP-порт сервера (8003).
    auto colon = host_port.rfind(':');
    if (colon != std::string::npos) host_port = host_port.substr(0, colon);
    if (host_port.empty()) return "http://ttgg.mooo.com:8003";
    return "http://" + host_port + ":8003";
}

bool HttpGetJson(const std::string& url, std::string& out) {
    if (!WifiManager::GetInstance().IsConnected()) return false;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) return false;
    auto http = network->CreateHttp(0);
    if (!http) return false;
    http->SetTimeout(15000);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("X-Key", Board::GetInstance().GetUuid().c_str());
    auto opened = http->Open("GET", url);
    if (!opened) {
        ESP_LOGW(TAG, "open failed: %s", url.c_str());
        http->Close();
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGW(TAG, "HTTP %d: %s", status ? *status : 0, url.c_str());
        http->Close();
        return false;
    }
    char buf[512];
    while (true) {
        auto n = http->Read(buf, sizeof(buf));
        if (!n || *n <= 0) break;
        out.append(buf, (size_t)*n);
        if (out.size() > kMaxBody) {
            ESP_LOGW(TAG, "response too large: %s", url.c_str());
            http->Close();
            return false;
        }
    }
    http->Close();
    return !out.empty();
}

bool ParseItems(const std::string& body, bool categories, MusicMenuResult& out) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return false;
    const cJSON* ok = cJSON_GetObjectItem(root, "ok");
    const cJSON* arr = cJSON_GetObjectItem(root, categories ? "sections" : "items");
    const cJSON* kind = cJSON_GetObjectItem(root, "kind");
    if (!categories && cJSON_IsString(kind) && kind->valuestring != nullptr) {
        out.genres = (std::strcmp(kind->valuestring, "genre") == 0);
    }
    bool good = cJSON_IsTrue(ok) && cJSON_IsArray(arr);
    if (good) {
        const int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n && out.items.size() < kMaxItems; ++i) {
            const cJSON* it = cJSON_GetArrayItem(arr, i);
            const cJSON* id = cJSON_GetObjectItem(it, "id");
            const cJSON* title = cJSON_GetObjectItem(it, "title");
            if (!cJSON_IsString(id) || !cJSON_IsString(title)) continue;
            if (id->valuestring == nullptr || title->valuestring == nullptr) continue;
            if (id->valuestring[0] == '\0' || title->valuestring[0] == '\0') continue;
            MusicMenuEntry e;
            e.id = id->valuestring;
            e.title = title->valuestring;
            out.items.push_back(std::move(e));
        }
    }
    cJSON_Delete(root);
    return good;
}

void Fetch(uint32_t gen, const std::string& kind, const std::string& section) {
    MusicMenuResult res;
    res.categories = (kind == "categories");
    res.section = section;
    std::string url = ApiBaseUrl();
    if (res.categories) {
        url += "/music/categories";
    } else {
        url += "/music/tracks?section=" + section + "&offset=0&limit=16";
    }
    std::string body;
    if (HttpGetJson(url, body)) {
        res.ok = ParseItems(body, res.categories, res);
    }
    std::lock_guard<std::mutex> lk(g_lock);
    // Пока шёл запрос, пользователь мог выбрать другое/закрыть меню.
    if (g_req_gen != gen) return;
    g_result = std::move(res);
    g_ready_gen = gen;
    g_ready = true;
}

void TaskEntry(void* arg) {
    (void)arg;
    while (true) {
        uint32_t gen = 0;
        std::string kind, section;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            if (g_req_gen != g_seen_gen) {
                gen = g_req_gen;
                kind = g_req_kind;
                section = g_req_section;
                g_seen_gen = gen;
            }
        }
        if (gen != 0) Fetch(gen, kind, section);
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
    }
}

void StartTaskLocked() {
    if (g_started) return;
    if (xTaskCreate(TaskEntry, "music_menu", 8192, nullptr, 1, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create music_menu task");
        return;
    }
    g_started = true;
}

void RequestLocked(const char* kind, const std::string& section) {
    g_req_kind = kind;
    g_req_section = section;
    ++g_req_gen;
    g_ready = false;
    g_ready_gen = 0;
    StartTaskLocked();
}

}  // namespace

void MusicMenuRequestCategories() {
    std::lock_guard<std::mutex> lk(g_lock);
    RequestLocked("categories", "");
}

void MusicMenuRequestTracks(const std::string& section) {
    if (!ValidSection(section)) return;
    std::lock_guard<std::mutex> lk(g_lock);
    RequestLocked("tracks", section);
}

bool MusicMenuTake(MusicMenuResult& out) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (!g_ready || g_ready_gen == 0 || g_ready_gen != g_req_gen) return false;
    out = std::move(g_result);
    g_ready = false;
    g_ready_gen = 0;
    return true;
}
