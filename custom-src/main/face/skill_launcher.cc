#include "skill_launcher.h"

#include "application.h"

#include <esp_log.h>
#include <string>

#define TAG "SkillLauncher"

// Транспорт кнопок — штатный WakeWordInvoke (r30, «через Разговор»):
// открывает нормальную сессию с auto-listen, сервер отвечает и стримит
// аудио/музыку в это же соединение, голосовые «стоп»/«пауза» и кнопка
// «Стоп» прерывают поток. v2 SendSkillText (fresh session -> Idle) не
// используется: серверный стрим волны/музыки привязан к WS-соединению,
// и на следующей кнопке устройство закрывало его (conn_closed), а в Idle
// аудио не воспроизводилось.
bool XiaozhiSendSkillText(const char* text) {
    if (text == nullptr || text[0] == '\0') return false;
    Application::GetInstance().WakeWordInvoke(std::string(text));
    ESP_LOGI(TAG, "skill text sent: %s", text);
    return true;
}

void SkillLauncher::Launch(const SkillDef& skill) {
    ESP_LOGI(TAG, "launch skill '%s' -> '%s'", skill.label, skill.phrase);
    // WakeWordInvoke сам маршалит на главный цикл (Schedule, как ToggleChatState,
    // который штатно вызывается из LVGL-колбэков тапов), поэтому колбэк
    // кнопки может звать его напрямую из потока LVGL.
    XiaozhiSendSkillText(skill.phrase);
}

void SkillLauncher::StopAll() {
    // «стоп» — кросс-стоп: серверный мост гасит все играющие скиллы.
    XiaozhiSendSkillText("стоп");
}
