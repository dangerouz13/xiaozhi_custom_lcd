#pragma once
// face_web.h — расширенный веб-интерфейс: вкладка «Глаза» (эмоции, сценки, цвет,
// речевой пузырь) и вкладка «Камера» (предпросмотр и настройка URL IP-камеры).

#include <string>
#include <atomic>

class FaceWeb {
public:
    static FaceWeb& GetInstance();

    // Запускает httpd на порту 80, когда подключён Wi-Fi. Повторяет попытки в фоне.
    void Start();

    // Остановить сервер: при потере Wi-Fi освобождаем порт 80 — иначе
    // конфигурационный AP не может поднять свой httpd и устройство падает
    // в ESP_ERROR_CHECK (errno 112, address already in use) и перезагружается.
    void Stop();

    bool IsRunning() const { return running_.load(); }

private:
    FaceWeb() = default;
    static void StartTask(void* arg);
    std::atomic<bool> running_{false};
    void* server_ = nullptr;
};

// Яркость подсветки экрана (веб-эндпоинт /api/brightness). Источник истины —
// NVS «ui» ключ «bright» (0..100). Экспортировано для платы: код платы
// вызывает FaceWebBrightnessRestore() сразу после инициализации LEDC-ШИМ.
int FaceWebBrightnessGet();
// Clamp 0..100, запись в NVS и применение к ШИМ; возвращает сохранённое значение.
int FaceWebBrightnessApply(int value);
// Только применить сохранённое значение к ШИМ (NVS не трогаем) — для старта платы.
void FaceWebBrightnessRestore();
