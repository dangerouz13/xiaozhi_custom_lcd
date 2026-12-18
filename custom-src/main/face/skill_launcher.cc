#include "skill_launcher.h"

#include "application.h"

#include <esp_log.h>
#include <string>

#define TAG "SkillLauncher"

// Единственное место, где фразу отправляем на сервер. Транспорт —
// Application::SendSkillText() (метод добавляет install_custom.py поверх
// апстрима v2.6.0): при открытом аудиоканале шлёт только
// Protocol::SendWakeWordDetected() -> {"type":"listen","state":"detect",
// "text":"<фраза>"} без смены состояния и без прерывания проигрывания.
// Штатный WakeWordInvoke() при Speaking лишь прерывает речь
// (AbortSpeaking -> серверный client_abort) и фразу НЕ отправляет — для
// кнопок во время игры скилла он непригоден. При закрытом канале
// SendSkillText откатывается к WakeWordInvoke() (обычный будиль сессии).
// Исключения в прошивке выключены (-fno-exceptions) — try/catch запрещён.
bool XiaozhiSendSkillText(const char* text) {
    if (text == nullptr || text[0] == '\0') return false;
    Application::GetInstance().SendSkillText(std::string(text));
    ESP_LOGI(TAG, "skill text sent: %s", text);
    return true;
}

void SkillLauncher::Launch(const SkillDef& skill) {
    ESP_LOGI(TAG, "launch skill '%s' -> '%s'", skill.label, skill.phrase);
    // SendSkillText сам маршалит на главный цикл через Schedule (как
    // ToggleChatState, который штатно вызывается из LVGL-колбэков тапов),
    // поэтому колбэк кнопки может звать его напрямую из потока LVGL.
    XiaozhiSendSkillText(skill.phrase);
}

void SkillLauncher::StopAll() {
    // «стоп» — кросс-стоп: серверный мост гасит все играющие скиллы.
    XiaozhiSendSkillText("стоп");
}
