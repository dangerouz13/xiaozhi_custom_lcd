#include "skill_launcher.h"

#include "application.h"

#include <esp_log.h>
#include <string>

#define TAG "SkillLauncher"

// Транспорт кнопок — Application::SendSkillText(): Idle -> свежая сессия
// hello -> listen/detect -> Speaking (режим воспроизведения, БЕЗ микрофона
// и БЕЗ listening); Speaking/Listening -> только listen/detect в текущую
// сессию, без abort. Так музыка/волна идут в том же WS, а нажатия
// «пропусти»/«стоп»/«пауза» не создают новый коннект и не рвут поток.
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
