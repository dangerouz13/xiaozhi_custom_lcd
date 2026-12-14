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
