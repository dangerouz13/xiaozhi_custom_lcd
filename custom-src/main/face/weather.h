#pragma once
// weather.h — текущая погода с Open-Meteo (без API-ключа).
// Города задаются в веб-интерфейсе (по умолчанию Краснодар); координаты
// резолвятся через геокодер Open-Meteo и кэшируются в NVS ОТДЕЛЬНО по каждому
// городу, поэтому у каждого города свои данные. Экран показывает города по
// очереди (ротация), эндпоинты веба отдают данные текущего города.

#include <math.h>
#include <stdio.h>
#include <string>
#include <vector>
#include <mutex>

// Представление °C для экрана/веба: одно округление к целому, знак по итоговому
// числу, поэтому при -0.5..0 печатается «0», а не «-0» (сигнатура %+.0f брала
// знак из исходного float — получалось «-0°»). Хранимые значения не меняются.
inline void WeatherTempDeg(char* buf, size_t cap, float t) {
    int v = (int)lroundf(t);
    snprintf(buf, cap, "%s%d", v > 0 ? "+" : (v < 0 ? "-" : ""), v < 0 ? -v : v);
}

struct WeatherInfo {
    bool valid = false;
    float temp = 0.0f;         // °C сейчас
    float temp_min = 0.0f;     // сегодня мин
    float temp_max = 0.0f;     // сегодня макс
    int code = 0;              // WMO weather code
    int humidity = 0;
    float wind = 0.0f;         // км/ч
    uint32_t updated_ms = 0;   // когда обновлено (esp_timer)
    std::string city;          // город, к которому относятся эти данные
};

class Weather {
public:
    static constexpr int kMaxCities = 6;   // больше шести городов не храним

    static Weather& GetInstance();

    // Фоновая задача обновления (каждый город раз в 30 мин, только когда есть сеть)
    void Start();

    // Город, чьи данные показываются сейчас (текущий шаг ротации)
    std::string GetCity();
    // Все настроенные города (для веб-панели)
    std::vector<std::string> GetCities();
    // По каждому городу: получены ли уже его данные (для пометки в вебе)
    std::vector<bool> GetCitiesValid();
    // Индекс текущего города (для подсветки в веб-панели)
    int GetCurrent();
    // Показать данные конкретного города прямо сейчас (проверка в вебе)
    void SetCurrent(int index);

    // Один-единственный город: заменяет список городов этим (совместимость
    // со старым поведением кнопки «Сохранить»). Возвращает "" при успехе.
    std::string SetCity(const std::string& name);
    // Добавить город в список (геокодирование и первый запрос делает задача)
    std::string AddCity(const std::string& name);
    // Удалить город по индексу (последний город удалить нельзя)
    std::string DeleteCity(int index);

    // Данные текущего города; поле city всегда соответствует им (снимок атомарный)
    WeatherInfo Get();

    // Краткое русское описание по WMO-коду
    static const char* CodeToRu(int code);

private:
    struct City {
        std::string name;
        double lat = 0.0, lon = 0.0;
        bool coords_ok = false;
        WeatherInfo info;
    };

    Weather() = default;
    static void TaskEntry(void* arg);
    void TaskLoop();
    bool Geocode(const std::string& name, double& lat, double& lon);
    bool Fetch(double lat, double lon, WeatherInfo& out);
    // trim + валидация названия; true — имя корректно, res содержит его
    static bool CheckName(const std::string& raw, std::string& res);
    bool Stale(const City& c, uint32_t now_ms) const;
    void MaybeRotateLocked();   // вызывается с удерживаемым mutex_
    void SaveCitiesLocked();    // вызывается с удерживаемым mutex_ (пишет NVS)

    std::mutex mutex_;
    std::vector<City> cities_;
    int current_ = 0;             // шаг ротации
    uint32_t rotate_at_ms_ = 0;   // когда перейти к следующему городу
    bool started_ = false;
};
