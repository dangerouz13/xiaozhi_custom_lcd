// weather.cc — погода с Open-Meteo (бесплатный открытый API без ключа).
// Геокодирование города -> координаты, затем запрос текущей погоды и
// температурного диапазона на день. Всё хранится в NVS (namespace "weather").

#include "weather.h"

#include <algorithm>
#include <cctype>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <board.h>
#include <wifi_manager.h>
#include "settings.h"

#define TAG "Weather"

namespace {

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

bool HttpGetString(const std::string& url, std::string& out) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!http) return false;
    http->SetTimeout(15000);
    http->SetHeader("Accept", "application/json");
    http->SetHeader("Accept-Encoding", "identity");
    auto opened = http->Open("GET", url);
    if (!opened) {
        ESP_LOGW(TAG, "open failed: %s", opened.error().ToString().c_str());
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
        city_ = s.GetString("city", "Краснодар");
        std::string lat = s.GetString("lat", "");
        std::string lon = s.GetString("lon", "");
        if (!lat.empty() && !lon.empty()) {
            lat_ = strtod(lat.c_str(), nullptr);
            lon_ = strtod(lon.c_str(), nullptr);
            coords_ok_ = (lat_ != 0 || lon_ != 0);
        }
    }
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

void Weather::TaskLoop() {
    while (true) {
        bool force = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            force = force_refresh_;
        }
        bool need = force || !coords_ok_;
        if (WifiManager::GetInstance().IsConnected() && (need || !info_.valid)) {
            if (!Geocode()) {
                force_refresh_ = false;
                vTaskDelay(pdMS_TO_TICKS(10 * 1000));
                continue;
            }
            if (Fetch()) {
                // сохраняем город и координаты только после успешного обновления
                std::lock_guard<std::mutex> lock(mutex_);
                Settings s("weather", true);
                s.SetString("city", city_);
                char buf[24];
                snprintf(buf, sizeof(buf), "%.6f", lat_); s.SetString("lat", buf);
                snprintf(buf, sizeof(buf), "%.6f", lon_); s.SetString("lon", buf);
                force_refresh_ = false;
            }
            vTaskDelay(pdMS_TO_TICKS(30 * 60 * 1000));  // раз в 30 минут
        } else {
            vTaskDelay(pdMS_TO_TICKS(force ? 500 : 10 * 1000));
        }
    }
}

std::string Weather::GetCity() {
    std::lock_guard<std::mutex> lock(mutex_);
    return city_;
}

std::string Weather::SetCity(const std::string& name) {
    std::string n = name;
    while (!n.empty() && (n.front() == ' ' || n.front() == '\t')) n.erase(n.begin());
    while (!n.empty() && (n.back() == ' ' || n.back() == '\t')) n.pop_back();
    if (n.empty() || n.size() > 64) return "пустое название";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        city_ = n;
        coords_ok_ = false;
        force_refresh_ = true;
    }
    // Сам запрос делает фоновая задача: из таска httpd HTTPS-клиент
    // переполнял стек и плата перезагружалась. Обновление придёт через
    // несколько секунд и сохранится в NVS.
    return "";
}

bool Weather::Geocode() {
    std::string name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        name = city_;
    }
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
    const cJSON* lat = cJSON_GetObjectItem(first, "latitude");
    const cJSON* lon = cJSON_GetObjectItem(first, "longitude");
    bool ok = false;
    if (cJSON_IsNumber(lat) && cJSON_IsNumber(lon)) {
        std::lock_guard<std::mutex> lock(mutex_);
        lat_ = lat->valuedouble;
        lon_ = lon->valuedouble;
        coords_ok_ = true;
        ok = true;
    }
    cJSON_Delete(root);
    if (!ok) ESP_LOGW(TAG, "geocode: no results for '%s'", name.c_str());
    return ok;
}

bool Weather::Fetch() {
    double lat, lon;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!coords_ok_) return false;
        lat = lat_; lon = lon_;
    }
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
        std::lock_guard<std::mutex> lock(mutex_);
        info_.valid = true;
        info_.temp = (float)t->valuedouble;
        info_.code = (int)code->valuedouble;
        info_.humidity = cJSON_IsNumber(hum) ? (int)hum->valuedouble : 0;
        info_.wind = cJSON_IsNumber(wind) ? (float)wind->valuedouble : 0.0f;
        if (cJSON_IsArray(tmax)) {
            const cJSON* v = cJSON_GetArrayItem(tmax, 0);
            if (cJSON_IsNumber(v)) info_.temp_max = (float)v->valuedouble;
        }
        if (cJSON_IsArray(tmin)) {
            const cJSON* v = cJSON_GetArrayItem(tmin, 0);
            if (cJSON_IsNumber(v)) info_.temp_min = (float)v->valuedouble;
        }
        info_.updated_ms = (uint32_t)(esp_timer_get_time() / 1000);
    }
    cJSON_Delete(root);
    return ok;
}

WeatherInfo Weather::Get() {
    std::lock_guard<std::mutex> lock(mutex_);
    return info_;
}
