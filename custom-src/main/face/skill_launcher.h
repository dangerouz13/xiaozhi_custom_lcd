#pragma once
// skill_launcher.h — запуск серверных голос-скиллов кнопкой на экране.
//
// Скиллы живут на сервере (xiaozhi-server, core/fast_skills_bridge.py) и
// обычно срабатывают по распознанной речи: текст фразы уходит в
// ConnectionHandler.chat(query), где хук try_handle_fast_skill_sync
// перехватывает её ДО обращения к LLM.
//
// Кнопка на экране делает то же самое, что и голос: отправляет на сервер
// ту же фразу как «распознанное» обращение, пользуясь штатным каналом
// xiaozhi-esp32 — сообщением wake-word detect:
//   {"type":"listen","state":"detect","text":"<фраза>"}
// которое шлёт Protocol::SendWakeWordDetected(text).
//
// На сервере ветка detect->скиллы уже в server/textHandler/listenMessageHandler.py
// (слита с апстримом; патч-обёртка patch_skill_button.py более не нужна):
// если в detect-сообщении есть текст, он гонится через
// try_handle_fast_skill_sync(conn, text) до пробуждения ассистента.
//
// Single point of truth для транспорта — XiaozhiSendSkillText() в .cc:
// транспорт — Application::SendSkillText() (добавляется install_custom.py
// поверх апстрима v2.6.0; detect-only без прерывания проигрывания).
// Если в будущей ревизии API переедет — править якоря в install_custom.py.

#include <string>

// Отправить фразу на сервер как «распознанное» обращение (wake-word detect).
// Возвращает true, если сообщение удалось поставить в исходящий поток.
bool XiaozhiSendSkillText(const char* text);

// Описание одной кнопки скилла (задан статическим списком в lcd_ui).
struct SkillDef {
    const char* label;    // короткая подпись на кнопке
    const char* phrase;   // фраза, которая реально уходит на сервер
};

class SkillLauncher {
public:
    // Кнопка нажата: запускаем скилл по его определению.
    static void Launch(const SkillDef& skill);

    // Остановить любой играющий скилл (кросс-стоп на сервере).
    static void StopAll();
};
