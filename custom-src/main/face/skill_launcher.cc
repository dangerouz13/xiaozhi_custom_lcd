#include "skill_launcher.h"

#include "application.h"

#include <esp_log.h>
#include <string>

#define TAG "SkillLauncher"

// Единственное место, где фразу отправляем на сервер. Транспорт —
// Application::SendSkillText() (вставляется патчем install_custom.py, v2):
// Speaking/Listening — только listen/detect без abort, Idle — свежая сессия
// hello -> listen/detect без микрофона и без «Слушаю», прочие состояния —
// штатный WakeWordInvoke(). Локальный фидбек SetChatMessage("system", ...)
// внутри делает нажатие видимым даже без сети.
// Проверено по публичному main/application.h v2.6.0: GetProtocol() у
// Application НЕ существует — не использовать. Исключения в прошивке
// выключены (-fno-exceptions) — try/catch здесь запрещён.
bool XiaozhiSendSkillText(const char* text) {
    if (text == nullptr || text[0] == '\0') return false;
    Application::GetInstance().SendSkillText(std::string(text));
    ESP_LOGI(TAG, "skill text sent: %s", text);
    return true;
}

void SkillLauncher::Launch(const SkillDef& skill) {
    ESP_LOGI(TAG, "launch skill '%s' -> '%s'", skill.label, skill.phrase);
    // SendSkillText сам маршалит на главный цикл (Schedule, как ToggleChatState,
    // который штатно вызывается из LVGL-колбэков тапов), поэтому колбэк
    // кнопки может звать его напрямую из потока LVGL.
    XiaozhiSendSkillText(skill.phrase);
}

void SkillLauncher::StopAll() {
    // «стоп» — кросс-стоп: серверный мост гасит все играющие скиллы.
    XiaozhiSendSkillText("стоп");
}
