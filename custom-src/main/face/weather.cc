// weather.cc — погода с Open-Meteo (бесплатный открытый API без ключа).
// Города (до шести) живут списком: геокодирование город -> координаты и запрос
// текущей погоды делаются ОТДЕЛЬНО для каждого города, поэтому данные разных
// городов не подменяют друг друга. Список и координаты кэшируются в NVS
// (namespace "weather"), экран показывает города по очереди (ротация).

#include "weather.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <netdb.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <board.h>
#include <wifi_manager.h>
#include "settings.h"

#define TAG "Weather"

namespace {

constexpr uint32_t kRotateMs = 15 * 1000;         // смена города на экране
constexpr uint32_t kRefreshMs = 30 * 60 * 1000;   // пересчёт погоды каждого города
constexpr size_t kMaxKeyIdx = 8;                  // ширина ключей name0..name7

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

void LogHostIp(const std::string& url) {
    size_t b = url.find("://");
    b = (b == std::string::npos) ? 0 : b + 3;
    size_t e = url.find('/', b);
    std::string host = url.substr(b, e == std::string::npos ? std::string::npos : e - b);
    struct addrinfo hints = {};
    struct addrinfo* res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
        char ip[32] = "?";
        const auto* sa = reinterpret_cast<const struct sockaddr_in*>(res->ai_addr);
        inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
        ESP_LOGW(TAG, "dns %s -> %s", host.c_str(), ip);
        freeaddrinfo(res);
    } else {
        ESP_LOGW(TAG, "dns %s -> FAIL", host.c_str());
    }
}

bool HttpGetOnce(const std::string& url, std::string& out) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!http) return false;
    http->SetTimeout(15000);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Accept-Encoding", "identity");
    auto opened = http->Open("GET", url);
    if (!opened) {
        ESP_LOGW(TAG, "open failed: %s", opened.error().ToString().c_str());
        LogHostIp(url);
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
        if (out.size() > 256 * 1024) break;
    }
    http->Close();
    return !out.empty();
}

bool HttpGetString(const std::string& url, std::string& out) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(attempt == 1 ? 2000 : 6000));
            out.clear();
            ESP_LOGW(TAG, "retry %d: %s", attempt, url.c_str());
        }
        if (HttpGetOnce(url, out)) return true;
    }
    out.clear();
    return false;
}

}  // namespace

Weather& Weather::GetInstance() {
    static Weather inst;
    return inst;
}

const char* Weather::CodeToRu(int code) {
    if (code == 0) return "ясно";
    if (code <= 3) return "облачно";
    if (code == 45 || code == 48) return "туман";
    if (code >= 51 && code <= 57) return "морось";
    if (code >= 61 && code <= 67) return "дождь";
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return "снег";
    if (code >= 80 && code <= 82) return "ливень";
    if (code == 95) return "гроза";
    if (code >= 96) return "гроза с градом";
    return "";
}

void Weather::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) return;
    started_ = true;
    {
        Settings s("weather", true);
        int count = s.GetInt("count", 0);
        if (count > kMaxCities) count = kMaxCities;
        for (int i = 0; i < count && (size_t)i < kMaxKeyIdx; ++i) {
            char key[12];
            snprintf(key, sizeof(key), "name%d", i);
            std::string name = s.GetString(key, "");
            if (name.empty()) continue;
            City c;
            c.name = name;
            snprintf(key, sizeof(key), "lat%d", i);
            std::string lat = s.GetString(key, "");
            snprintf(key, sizeof(key), "lon%d", i);
            std::string lon = s.GetString(key, "");
            if (!lat.empty() && !lon.empty()) {
                c.lat = strtod(lat.c_str(), nullptr);
                c.lon = strtod(lon.c_str(), nullptr);
                c.coords_ok = (c.lat != 0 || c.lon != 0);
            }
            cities_.push_back(c);
        }
        if (cities_.empty()) {
            // старый формат: один город в ключах city/lat/lon
            City c;
            c.name = s.GetString("city", "Краснодар");
            std::string lat = s.GetString("lat", "");
            std::string lon = s.GetString("lon", "");
            if (!lat.empty() && !lon.empty()) {
                c.lat = strtod(lat.c_str(), nullptr);
                c.lon = strtod(lon.c_str(), nullptr);
                c.coords_ok = (c.lat != 0 || c.lon != 0);
            }
            cities_.push_back(c);
        }
    }
    current_ = 0;
    rotate_at_ms_ = (uint32_t)(esp_timer_get_time() / 1000) + kRotateMs;
    if (xTaskCreate(TaskEntry, "weather", 8192, this, 1, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create weather task");
        started_ = false;
    }
}

void Weather::TaskEntry(void* arg) {
    auto* self = static_cast<Weather*>(arg);
    self->TaskLoop();
    vTaskDelete(nullptr);
}

bool Weather::Stale(const City& c, uint32_t now_ms) const {
    if (!c.coords_ok || !c.info.valid) return true;
    return (uint32_t)(now_ms - c.info.updated_ms) >= kRefreshMs;
}

void Weather::TaskLoop() {
    while (true) {
        // Снимок списка, чтобы не держать мьютекс на время HTTPS-запросов:
        // сам запрос из таска httpd переполнял стек и плата перезагружалась.
        std::vector<City> snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap = cities_;
        }
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        bool need = false;
        for (const City& c : snap) {
            if (Stale(c, now)) { need = true; break; }
        }
        bool updated = false;
        if (need && WifiManager::GetInstance().IsConnected()) {
            for (City& c : snap) {
                if (!Stale(c, now)) continue;
                double lat = c.lat, lon = c.lon;
                if (!c.coords_ok && !Geocode(c.name, lat, lon)) continue;
                WeatherInfo info;
                if (!Fetch(lat, lon, info)) continue;
                info.city = c.name;
                {
                    // применяем по имени: за время запроса список мог измениться
                    std::lock_guard<std::mutex> lock(mutex_);
                    for (City& cur : cities_) {
                        if (cur.name != c.name) continue;
                        cur.lat = lat; cur.lon = lon; cur.coords_ok = true;
                        cur.info = info;
                        break;
                    }
                }
                c.lat = lat; c.lon = lon; c.coords_ok = true; c.info = info;
                updated = true;
                vTaskDelay(pdMS_TO_TICKS(500));   // пауза между запросами
            }
            if (updated) {
                // координаты сохраняем только после успешного обновления
                std::lock_guard<std::mutex> lock(mutex_);
                SaveCitiesLocked();
            }
        }
        uint32_t sleep_ms = 20 * 1000;
        if (need && !updated) {
            // нет сети или город не геокодируется — редкие повторы
            sleep_ms = WifiManager::GetInstance().IsConnected() ? 5 * 60 * 1000 : 60 * 1000;
        }
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    }
}

void Weather::MaybeRotateLocked() {
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    int n = (int)cities_.size();
    if (n <= 1) {
        current_ = 0;
        rotate_at_ms_ = now + kRotateMs;
        return;
    }
    if (current_ < 0 || current_ >= n) current_ = 0;
    if ((int32_t)(now - rotate_at_ms_) >= 0) {
        current_ = (current_ + 1) % n;
        rotate_at_ms_ = now + kRotateMs;
    }
}

std::string Weather::GetCity() {
    std::lock_guard<std::mutex> lock(mutex_);
    MaybeRotateLocked();
    return cities_.empty() ? std::string() : cities_[current_].name;
}

std::vector<std::string> Weather::GetCities() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(cities_.size());
    for (const City& c : cities_) out.push_back(c.name);
    return out;
}

std::vector<bool> Weather::GetCitiesValid() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<bool> out;
    out.reserve(cities_.size());
    for (const City& c : cities_) out.push_back(c.info.valid);
    return out;
}

int Weather::GetCurrent() {
    std::lock_guard<std::mutex> lock(mutex_);
    MaybeRotateLocked();
    return current_;
}

void Weather::SetCurrent(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    int n = (int)cities_.size();
    if (n == 0) return;
    if (index < 0 || index >= n) return;
    current_ = index;
    // ротация продолжится от этого города через шаг
    rotate_at_ms_ = (uint32_t)(esp_timer_get_time() / 1000) + kRotateMs;
}

bool Weather::CheckName(const std::string& raw, std::string& res) {
    size_t b = raw.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) { res.clear(); return false; }
    size_t e = raw.find_last_not_of(" \t\r\n");
    res = raw.substr(b, e - b + 1);
    return !res.empty() && res.size() <= 64;
}

std::string Weather::SetCity(const std::string& name) {
    std::string n;
    if (!CheckName(name, n)) return "название пустое или слишком длинное";
    std::lock_guard<std::mutex> lock(mutex_);
    City keep;                       // если город уже в списке — бережём его координаты
    bool found = false;
    for (const City& c : cities_) {
        if (c.name != n) continue;
        keep = c;
        found = true;
        break;
    }
    if (!found) {
        keep = City();
        keep.name = n;
    }
    cities_.clear();
    cities_.push_back(keep);
    current_ = 0;
    rotate_at_ms_ = (uint32_t)(esp_timer_get_time() / 1000) + kRotateMs;
    SaveCitiesLocked();
    return "";
}

std::string Weather::AddCity(const std::string& name) {
    std::string n;
    if (!CheckName(name, n)) return "название пустое или слишком длинное";
    std::lock_guard<std::mutex> lock(mutex_);
    if ((int)cities_.size() >= kMaxCities) return "не больше шести городов";
    for (const City& c : cities_) {
        if (c.name == n) return "такой город уже есть";
    }
    City c;
    c.name = n;
    cities_.push_back(c);            // координаты и данные добьёт фоновая задача
    SaveCitiesLocked();
    return "";
}

std::string Weather::DeleteCity(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    int n = (int)cities_.size();
    if (n <= 1) return "должен остаться хотя бы один город";
    if (index < 0 || index >= n) return "нет такого города";
    cities_.erase(cities_.begin() + index);
    if (current_ >= (int)cities_.size()) current_ = 0;
    rotate_at_ms_ = (uint32_t)(esp_timer_get_time() / 1000) + kRotateMs;
    SaveCitiesLocked();
    return "";
}

void Weather::SaveCitiesLocked() {
    Settings s("weather", true);
    char key[12];
    char num[24];
    s.SetInt("count", (int32_t)cities_.size());
    for (size_t i = 0; i < cities_.size() && i < kMaxKeyIdx; ++i) {
        snprintf(key, sizeof(key), "name%d", (int)i);
        s.SetString(key, cities_[i].name);
        snprintf(key, sizeof(key), "lat%d", (int)i);
        if (cities_[i].coords_ok) {
            snprintf(num, sizeof(num), "%.6f", cities_[i].lat);
            s.SetString(key, num);
        } else {
            s.SetString(key, "");
        }
        snprintf(key, sizeof(key), "lon%d", (int)i);
        if (cities_[i].coords_ok) {
            snprintf(num, sizeof(num), "%.6f", cities_[i].lon);
            s.SetString(key, num);
        } else {
            s.SetString(key, "");
        }
    }
    // старый одиночный формат больше не нужен
    s.EraseKey("city");
    s.EraseKey("lat");
    s.EraseKey("lon");
}

bool Weather::Geocode(const std::string& name, double& lat, double& lon) {
    std::string body;
    std::string url = "https://geocoding-api.open-meteo.com/v1/search?name=" +
                      UrlEncode(name) + "&count=1&language=ru&format=json";
    if (!HttpGetString(url, body)) {
        ESP_LOGW(TAG, "geocode http failed");
        return false;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return false;
    const cJSON* res = cJSON_GetObjectItem(root, "results");
    const cJSON* first = cJSON_IsArray(res) ? cJSON_GetArrayItem(res, 0) : nullptr;
    const cJSON* lat_j = cJSON_GetObjectItem(first, "latitude");
    const cJSON* lon_j = cJSON_GetObjectItem(first, "longitude");
    bool ok = cJSON_IsNumber(lat_j) && cJSON_IsNumber(lon_j);
    if (ok) {
        lat = lat_j->valuedouble;
        lon = lon_j->valuedouble;
    }
    cJSON_Delete(root);
    if (!ok) ESP_LOGW(TAG, "geocode: no results for '%s'", name.c_str());
    return ok;
}

bool Weather::Fetch(double lat, double lon, WeatherInfo& out) {
    char url[256];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.5f&longitude=%.5f"
             "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m"
             "&daily=temperature_2m_max,temperature_2m_min&forecast_days=1&timezone=auto",
             lat, lon);
    std::string body;
    if (!HttpGetString(url, body)) {
        ESP_LOGW(TAG, "forecast http failed");
        return false;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) return false;
    const cJSON* cur = cJSON_GetObjectItem(root, "current");
    const cJSON* daily = cJSON_GetObjectItem(root, "daily");
    const cJSON* t = cJSON_GetObjectItem(cur, "temperature_2m");
    const cJSON* code = cJSON_GetObjectItem(cur, "weather_code");
    const cJSON* hum = cJSON_GetObjectItem(cur, "relative_humidity_2m");
    const cJSON* wind = cJSON_GetObjectItem(cur, "wind_speed_10m");
    const cJSON* tmax = daily ? cJSON_GetObjectItem(daily, "temperature_2m_max") : nullptr;
    const cJSON* tmin = daily ? cJSON_GetObjectItem(daily, "temperature_2m_min") : nullptr;
    bool ok = cJSON_IsNumber(t) && cJSON_IsNumber(code);
    if (ok) {
        out.valid = true;
        out.temp = (float)t->valuedouble;
        out.code = (int)code->valuedouble;
        out.humidity = cJSON_IsNumber(hum) ? (int)hum->valuedouble : 0;
        out.wind = cJSON_IsNumber(wind) ? (float)wind->valuedouble : 0.0f;
        if (cJSON_IsArray(tmax)) {
            const cJSON* v = cJSON_GetArrayItem(tmax, 0);
            if (cJSON_IsNumber(v)) out.temp_max = (float)v->valuedouble;
        }
        if (cJSON_IsArray(tmin)) {
            const cJSON* v = cJSON_GetArrayItem(tmin, 0);
            if (cJSON_IsNumber(v)) out.temp_min = (float)v->valuedouble;
        }
        out.updated_ms = (uint32_t)(esp_timer_get_time() / 1000);
    }
    cJSON_Delete(root);
    return ok;
}

WeatherInfo Weather::Get() {
    std::lock_guard<std::mutex> lock(mutex_);
    MaybeRotateLocked();
    if (cities_.empty()) return WeatherInfo();
    return cities_[current_].info;   // снимок вместе с городом — данные не «переезжают»
}
