#include "skill_launcher.h"

#include "application.h"

#include <esp_log.h>
#include <string>

#define TAG "SkillLauncher"

// Единственное место, где фразу отправляем на сервер. Штатный канал
// xiaozhi-esp32 — wake-word detect: сервер принимает его как «сказанное»
// и гоняет по своему пайплайну. Подробности — в skill_launcher.h.
bool XiaozhiSendSkillText(const char* text) {
    if (text == nullptr || text[0] == '\0') return false;
    try {
        // v2.6.0: у Application есть публичный доступ к активному протоколу.
        // Если в вашей сборке GetProtocol() закрыт, замените строку ниже на
        //   Application::GetInstance().SendWakeWordDetected(std::string(text));
        auto& app = Application::GetInstance();
        app.GetProtocol().SendWakeWordDetected(std::string(text));
        ESP_LOGI(TAG, "skill text sent: %s", text);
        return true;
    } catch (const std::exception& e) {
        ESP_LOGW(TAG, "skill text send failed: %s", e.what());
        return false;
    }
}

// Отправка идёт в сокет-задачу приложения, а колбэк кнопки крутится в потоке
// LVGL. Маршалим на главный цикл приложения, чтобы не гонять WebSocket
// из двух потоков. Если в вашей ревизии нет Application::Schedule — уберите
// обёртку и вызывайте XiaozhiSendSkillText напрямую.
static void PostToApp(const char* text) {
    std::string t(text);
    Application::GetInstance().Schedule([t]() { XiaozhiSendSkillText(t.c_str()); });
}

void SkillLauncher::Launch(const SkillDef& skill) {
    ESP_LOGI(TAG, "launch skill '%s' -> '%s'", skill.label, skill.phrase);
    PostToApp(skill.phrase);
}

void SkillLauncher::StopAll() {
    // «стоп» — кросс-стоп: серверный мост гасит все играющие скиллы.
    PostToApp("стоп");
}
