// local_music.cc — см. local_music.h.
// Очередь команд + один фоновый таск (как music_menu.cc): HTTP POST JSON на
// сервер (:8003, X-Key), разбор ответа cJSON, запуск RadioPlayer::PlayUrl.
// LVGL-вызовов здесь нет.

#include "local_music.h"

#include <board.h>
#include <wifi_manager.h>
#include "settings.h"
#include "radio_player.h"

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#define TAG "LocalMusic"

namespace {

enum CmdType {
    kCmdWaveStart = 0,
    kCmdPlay,
    kCmdPlayQuery,
    kCmdPlayLikes,
    kCmdNext,
    kCmdLike,
    kCmdDislike,
    kCmdStop,
};

struct Cmd {
    int type = kCmdStop;
    std::string section;
    std::string track_id;
    std::string query;
    std::string reason;
};

constexpr size_t kMaxBody = 32 * 1024;
constexpr uint32_t kPollMs = 100;
constexpr int kHttpTimeoutMs = 15000;

std::mutex g_lock;
bool g_started = false;
std::vector<Cmd> g_queue;

std::atomic<int> g_mode{0};      // 0 нет, 1 волна, 2 музыка
std::atomic<uint32_t> g_gen{0};  // поколение: новые start/play/stop отменяют старые ответы
std::atomic<bool> g_ended{false};

// Заголовок трека для LVGL-таймера (под g_lock).
std::string g_title;
std::string g_album;
uint32_t g_title_seq = 0;
uint32_t g_title_seen = 0;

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

// Возвращает true, если HTTP-запрос дошёл и получен ответ (любой JSON);
// body — тело ответа. Сетевые сбои → false.
bool HttpPostJson(const std::string& path, const std::string& json,
                  std::string& body) {
    if (!WifiManager::GetInstance().IsConnected()) return false;
    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) return false;
    auto http = network->CreateHttp(0);
    if (!http) return false;
    const std::string url = ApiBaseUrl() + path;
    http->SetTimeout(kHttpTimeoutMs);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("Content-Type", "application/json");
    http->SetHeader("X-Key", Board::GetInstance().GetUuid().c_str());
    http->SetContent(std::string(json));
    auto opened = http->Open("POST", url);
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
        body.append(buf, (size_t)*n);
        if (body.size() > kMaxBody) {
            ESP_LOGW(TAG, "response too large: %s", url.c_str());
            http->Close();
            return false;
        }
    }
    http->Close();
    return true;
}

std::string MakePlayBody(const Cmd& cmd) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) return "{}";
    cJSON_AddStringToObject(root, "section", cmd.section.c_str());
    cJSON_AddStringToObject(root, "track_id", cmd.track_id.c_str());
    char* s = cJSON_PrintUnformatted(root);
    std::string out = s != nullptr ? s : "{}";
    if (s != nullptr) cJSON_free(s);
    cJSON_Delete(root);
    return out;
}

std::string MakeQueryBody(const Cmd& cmd) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) return "{}";
    cJSON_AddStringToObject(root, "query", cmd.query.c_str());
    char* s = cJSON_PrintUnformatted(root);
    std::string out = s != nullptr ? s : "{}";
    if (s != nullptr) cJSON_free(s);
    cJSON_Delete(root);
    return out;
}

std::string MakeNextBody(const Cmd& cmd) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) return "{}";
    cJSON_AddStringToObject(root, "reason",
                            cmd.reason.empty() ? "eof" : cmd.reason.c_str());
    char* s = cJSON_PrintUnformatted(root);
    std::string out = s != nullptr ? s : "{}";
    if (s != nullptr) cJSON_free(s);
    cJSON_Delete(root);
    return out;
}

struct Resp {
    bool ok = false;
    bool stop = false;
    std::string mode;
    std::string title;
    std::string album;
    std::string url;
};

bool ParseResp(const std::string& body, Resp& out) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) return false;
    const cJSON* ok = cJSON_GetObjectItem(root, "ok");
    const cJSON* stop = cJSON_GetObjectItem(root, "stop");
    const cJSON* mode = cJSON_GetObjectItem(root, "mode");
    const cJSON* title = cJSON_GetObjectItem(root, "title");
    const cJSON* album = cJSON_GetObjectItem(root, "album");
    const cJSON* url = cJSON_GetObjectItem(root, "url");
    out.ok = cJSON_IsTrue(ok);
    out.stop = cJSON_IsTrue(stop);
    if (cJSON_IsString(mode) && mode->valuestring) out.mode = mode->valuestring;
    if (cJSON_IsString(title) && title->valuestring) out.title = title->valuestring;
    if (cJSON_IsString(album) && album->valuestring) out.album = album->valuestring;
    if (cJSON_IsString(url) && url->valuestring) out.url = url->valuestring;
    cJSON_Delete(root);
    return true;
}

void StoreTitle(const std::string& title, const std::string& album) {
    std::lock_guard<std::mutex> lk(g_lock);
    g_title = title;
    g_album = album;
    ++g_title_seq;
}

void EndSession(bool notify_lvgl) {
    g_mode.store(0);
    RadioPlayer::GetInstance().Stop();
    if (notify_lvgl) g_ended.store(true);
}

void HandleTrackResp(const Resp& r, bool notify_on_stop, uint32_t gen) {
    if (gen != g_gen.load()) return;
    if (r.ok && !r.url.empty()) {
        std::string full = r.url;
        if (full.compare(0, 7, "http://") != 0 &&
            full.compare(0, 8, "https://") != 0) {
            full = ApiBaseUrl() + (full[0] == '/' ? "" : "/") + full;
        }
        const std::string title = r.title.empty() ? "трек" : r.title;
        if (r.mode == "wave") g_mode.store(1);
        else if (r.mode == "music") g_mode.store(2);
        ESP_LOGI(TAG, "play: %s", title.c_str());
        StoreTitle(title, r.album);
        if (gen != g_gen.load()) return;
        RadioPlayer::GetInstance().PlayUrl(full, title, true);
        return;
    }
    // Сервер не дал трек (очередь кончилась / ошибка Яндекса) — завершаем.
    if (notify_on_stop) {
        ESP_LOGI(TAG, "session ended by server");
        EndSession(true);
    }
}

void Execute(const Cmd& cmd) {
    if (cmd.type == kCmdStop) {
        std::string body;
        HttpPostJson("/music/stop", "{}", body);
        return;
    }
    if (cmd.type == kCmdLike) {
        std::string body;
        HttpPostJson("/music/wave/like", "{}", body);
        return;
    }
    const uint32_t gen = g_gen.load();
    std::string path, req;
    switch (cmd.type) {
        case kCmdWaveStart: path = "/music/wave/start"; req = "{}"; break;
        case kCmdPlay: path = "/music/play"; req = MakePlayBody(cmd); break;
        case kCmdPlayQuery: path = "/music/play_query"; req = MakeQueryBody(cmd); break;
        case kCmdPlayLikes: path = "/music/play_likes"; req = "{}"; break;
        case kCmdNext: path = "/music/next"; req = MakeNextBody(cmd); break;
        case kCmdDislike: path = "/music/wave/dislike"; req = "{}"; break;
        default: return;
    }
    const bool is_like_like = (cmd.type == kCmdDislike);
    std::string body;
    bool http_ok = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        body.clear();
        http_ok = HttpPostJson(path, req, body);
        if (http_ok) break;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (gen != g_gen.load()) return;  // отменено новой командой/стопом
    if (!http_ok) {
        ESP_LOGW(TAG, "request failed: %s", path.c_str());
        if (!is_like_like) EndSession(true);
        return;
    }
    Resp r;
    if (!ParseResp(body, r)) {
        ESP_LOGW(TAG, "bad json from %s", path.c_str());
        if (!is_like_like) EndSession(true);
        return;
    }
    if (is_like_like) {
        // dislike на сервере возвращает следующий трек либо stop
        HandleTrackResp(r, true, gen);
        return;
    }
    HandleTrackResp(r, true, gen);
}

void TaskEntry(void* arg) {
    (void)arg;
    while (true) {
        Cmd cmd;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            if (!g_queue.empty()) {
                cmd = std::move(g_queue.front());
                g_queue.erase(g_queue.begin());
                have = true;
            }
        }
        if (!have) {
            if (g_mode.load() != 0 &&
                RadioPlayer::GetInstance().TakeOneshotFinished()) {
                cmd = Cmd();
                cmd.type = kCmdNext;
                cmd.reason = "eof";
                have = true;
            }
        }
        if (have) {
            Execute(cmd);
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
    }
}

void Enqueue(const Cmd& cmd, bool new_generation, bool clear_queue) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (clear_queue) g_queue.clear();
    if (new_generation) ++g_gen;
    g_queue.push_back(cmd);
    if (!g_started) {
        if (xTaskCreate(TaskEntry, "local_music", 12288, nullptr, 1, nullptr) !=
            pdPASS) {
            ESP_LOGE(TAG, "Failed to create local_music task");
            return;
        }
        g_started = true;
    }
}

}  // namespace

void LocalMusicStartWave() {
    g_ended.store(false);
    g_mode.store(1);
    Cmd cmd;
    cmd.type = kCmdWaveStart;
    Enqueue(cmd, true, true);
}

void LocalMusicPlay(const std::string& section, const std::string& track_id) {
    if (section.empty() || track_id.empty()) return;
    g_ended.store(false);
    g_mode.store(2);
    Cmd cmd;
    cmd.type = kCmdPlay;
    cmd.section = section;
    cmd.track_id = track_id;
    Enqueue(cmd, true, true);
}

void LocalMusicPlayQuery(const std::string& query) {
    if (query.empty()) return;
    g_ended.store(false);
    g_mode.store(2);
    Cmd cmd;
    cmd.type = kCmdPlayQuery;
    cmd.query = query;
    Enqueue(cmd, true, true);
}

void LocalMusicPlayLikes() {
    g_ended.store(false);
    g_mode.store(2);
    Cmd cmd;
    cmd.type = kCmdPlayLikes;
    Enqueue(cmd, true, true);
}

void LocalMusicNext(const char* reason) {
    if (g_mode.load() == 0) return;
    Cmd cmd;
    cmd.type = kCmdNext;
    cmd.reason = (reason != nullptr && reason[0] != '\0') ? reason : "skip";
    Enqueue(cmd, false, false);
}

void LocalMusicLike() {
    if (g_mode.load() == 0) return;
    Cmd cmd;
    cmd.type = kCmdLike;
    Enqueue(cmd, false, false);
}

void LocalMusicDislike() {
    if (g_mode.load() == 0) return;
    Cmd cmd;
    cmd.type = kCmdDislike;
    Enqueue(cmd, false, false);
}

void LocalMusicStop() {
    const bool was_active = g_mode.exchange(0) != 0;
    g_ended.store(false);
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_queue.clear();
        ++g_gen;
    }
    if (!was_active) return;
    RadioPlayer::GetInstance().Stop();
    Cmd cmd;
    cmd.type = kCmdStop;
    Enqueue(cmd, false, true);
}

int LocalMusicMode() { return g_mode.load(); }

bool LocalMusicActive() { return g_mode.load() != 0; }

bool LocalMusicTakeTitle(std::string& out_title, std::string& out_album) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_title_seq == g_title_seen || g_title.empty()) return false;
    g_title_seen = g_title_seq;
    out_title = g_title;
    out_album = g_album;
    return true;
}

bool LocalMusicTakeEnded() { return g_ended.exchange(false); }
