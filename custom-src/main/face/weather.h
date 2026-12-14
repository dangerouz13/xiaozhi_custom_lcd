#pragma once
// weather.h — текущая погода с Open-Meteo (без API-ключа).
// Город выбирается в веб-интерфейсе (по умолчанию Краснодар); координаты
// резолвятся через геокодер Open-Meteo и кэшируются в NVS.

#include <string>
#include <mutex>

struct WeatherInfo {
    bool valid = false;
    float temp = 0.0f;         // °C сейчас
    float temp_min = 0.0f;     // сегодня мин
    float temp_max = 0.0f;     // сегодня макс
    int code = 0;              // WMO weather code
    int humidity = 0;
    float wind = 0.0f;         // км/ч
    uint32_t updated_ms = 0;   // когда обновлено (esp_timer)
};

class Weather {
public:
    static Weather& GetInstance();

    // Фоновая задача обновления (раз в 30 мин, только когда есть сеть)
    void Start();

    std::string GetCity();
    // Устанавливает город (геокодирование + немедленный запрос погоды).
    // Возвращает "" при успехе, иначе текст ошибки.
    std::string SetCity(const std::string& name);
    WeatherInfo Get();

    // Краткое русское описание по WMO-коду
    static const char* CodeToRu(int code);

private:
    Weather() = default;
    static void TaskEntry(void* arg);
    void TaskLoop();
    bool Fetch();
    bool Geocode();

    std::mutex mutex_;
    WeatherInfo info_;
    std::string city_;
    double lat_ = 0.0, lon_ = 0.0;
    bool coords_ok_ = false;
    bool force_refresh_ = false;  // смена города из веба — обновить при первом удобном случае
    bool started_ = false;
};
