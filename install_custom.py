#!/usr/bin/env python3
# install_custom.py — копирует кастомные файлы поверх исходников xiaozhi-esp32.
# Использование: python3 install_custom.py --path /путь/к/xiaozhi-esp32
import argparse, os, shutil, sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "custom-src")

CHECK = "main/boards/freenove-esp32s3-display-2.8-lcd/freenove-esp32s3-display-2.8-lcd.cc"

# Патч апстрима v2.6.0: добавляет Application::SendSkillText() — транспорт
# кнопок экрана СКИЛЫ без микрофона и без «Слушаю» (v2, исправление коммита
# 6517132, где кнопки оставались мёртвыми). Три ветки:
#   Speaking/Listening — сессия жива (аудио реально течёт): шлём только
#                        listen/detect, без abort и смены состояния;
#   Idle               — всегда СВЕЖАЯ сессия: Connecting -> OpenAudioChannel
#                        -> listen/detect -> Idle. OpenAudioChannel всегда
#                        создаёт новый websocket (websocket_protocol.cc:91),
#                        поэтому мёртвый полусокет не переиспользуется.
#                        listening_mode_ = kListeningModeManualStop, чтобы
#                        после tts stop устройство ушло в Idle, а не в
#                        Listening («Слушаю») и не включало микрофон;
#   остальное          — штатный WakeWordInvoke().
# Плюс локальный фидбек SetChatMessage("system", ...): нажатие всегда видно;
# подряд идущие system-пузыри схлопываются (lcd_display.cc:601), в тайтл
# «Волны» не попадают (lcd_ui.cc фильтрует role=="user").
# Якоря — точные строки v2.6.0; при смене версии установка упадёт с ошибкой.
# Кириллические строки в C++-коде — причина, почему блоки объявлены как str
# и кодируются в utf-8: bytes-литералы Python допускают только ASCII.
APP_H_ANCHOR = b"    void WakeWordInvoke(const std::string& wake_word);"
APP_H_DECL = """
    /**
     * Send skill text to the server as wake-word detection (listen/detect)
     * WITHOUT changing device state or aborting current playback. Falls back
     * to the regular wake-word flow when no audio channel is open.
     */
    void SendSkillText(const std::string& text);
    bool IsAudioChannelOpen() const;
    void CloseAudioChannelIfOpen();""".encode("utf-8")
APP_CC_ANCHOR = b"void Application::WakeWordInvoke(const std::string& wake_word) {"
APP_CC_IMPL = """void Application::SendSkillText(const std::string& text) {
    // SendSkillText: playback session v3 (reuse open channel, no mic)
    if (text.empty()) {
        return;
    }
    Schedule([this, text]() {
        auto display = Board::GetInstance().GetDisplay();
        auto state = GetDeviceState();
        // Local feedback: the button press is never visibly dead. Role "system"
        // is rendered by the stock bubble code and collapses consecutive bubbles.
        display->SetChatMessage("system", ("кнопка: " + text).c_str());
        if (!protocol_) {
            ESP_LOGE(TAG, "SendSkillText: no protocol");
            return;
        }
        if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
            // Session is alive (audio is actually flowing): message only, no
            // AbortSpeaking, no state change. The server routes the phrase
            // through fast skills (listen/detect) while playback continues.
            protocol_->SendWakeWordDetected(text);
            ESP_LOGI(TAG, "skill text sent (in-session): %s", text.c_str());
        } else if (state == kDeviceStateIdle) {
            // Fresh playback session WITHOUT microphone/listening.
            // If the previous WS session is still open, REUSE it: replacing it
            // closes the old socket asynchronously and its OnAudioChannelClosed
            // callback (application.cc) schedules SetDeviceState(Idle), which
            // silently drops the fresh Speaking state and discards incoming
            // audio packets (only Speaking feeds the decode queue).
            if (protocol_->IsAudioChannelOpened()) {
                listening_mode_ = kListeningModeManualStop;
                if (!SetDeviceState(kDeviceStateSpeaking)) {
                    return;
                }
                protocol_->SendWakeWordDetected(text);
                ESP_LOGI(TAG, "skill text sent (fresh session, reused channel): %s", text.c_str());
                return;
            }
            if (!SetDeviceState(kDeviceStateConnecting)) {
                return;
            }
            if (!protocol_->OpenAudioChannel()) {
                SetDeviceState(kDeviceStateIdle);
                display->SetChatMessage("system", "нет связи с сервером");
                ESP_LOGE(TAG, "SendSkillText: open audio channel failed");
                return;
            }
            // Manual stop: when the skill finishes its tts stop lands in Idle,
            // not in Listening ("Слушаю"). Wave/music keep Speaking until stop.
            listening_mode_ = kListeningModeManualStop;
            protocol_->SendWakeWordDetected(text);
            // StateMachine разрешает Connecting -> Idle -> Speaking
            // (прямой Connecting -> Speaking = Invalid state transition).
            SetDeviceState(kDeviceStateIdle);
            SetDeviceState(kDeviceStateSpeaking);
            ESP_LOGI(TAG, "skill text sent (fresh session): %s", text.c_str());
        } else {
            // Connecting/Upgrading/etc.: regular wake-word flow.
            WakeWordInvoke(text);
        }
    });
}

bool Application::IsAudioChannelOpen() const {
    return protocol_ != nullptr && protocol_->IsAudioChannelOpened();
}

void Application::CloseAudioChannelIfOpen() {
    Schedule([this]() {
        if (protocol_ != nullptr) {
            bool was_open = protocol_->IsAudioChannelOpened();
            // Закрываем и «пассивно оборванный» канал: иначе EspTcp держит fd
            // до следующего OpenAudioChannel и сокеты на устройстве кончаются.
            protocol_->CloseAudioChannel(false);
            if (was_open) {
                ESP_LOGI(TAG, "audio channel closed after playback session");
            }
        }
    });
}

""".encode("utf-8")

def patch_application(root, make_backup):
    """Вставляет SendSkillText и хелперы WS-канала в upstream application.h/.cc."""
    h_path = os.path.join(root, "main", "application.h")
    cc_path = os.path.join(root, "main", "application.cc")
    for path in (h_path, cc_path):
        if not os.path.isfile(path):
            print(f"Не найден {path} — это точно корень xiaozhi-esp32?")
            return False

    # --- application.h ---
    with open(h_path, "rb") as fh:
        data = fh.read()
    if b"CloseAudioChannelIfOpen" in data:
        print("Уже пропатчен: application.h (v4)")
    else:
        if APP_H_ANCHOR not in data:
            print(f"Якорь не найден в {h_path} — версия прошивки не v2.6.0?")
            return False
        eol = b"\r\n" if b"\r\n" in data else b"\n"
        old_decl = b"void SendSkillText(const std::string& text);"
        if old_decl in data:
            # Миграция v2/v3: дописываем только новые объявления.
            extra = b"\n    bool IsAudioChannelOpen() const;\n    void CloseAudioChannelIfOpen();"
            ins = data.index(old_decl) + len(old_decl)
            data = data[:ins] + extra.replace(b"\n", eol) + data[ins:]
        else:
            block = APP_H_DECL.replace(b"\n", eol)
            ins = data.index(APP_H_ANCHOR) + len(APP_H_ANCHOR)
            data = data[:ins] + eol + block + data[ins:]
        if make_backup:
            bak = h_path + ".orig"
            if not os.path.isfile(bak):
                shutil.copy2(h_path, bak)
        with open(h_path, "wb") as fh:
            fh.write(data)
        print("Пропатчен: application.h (v4)")

    # --- application.cc ---
    with open(cc_path, "rb") as fh:
        data = fh.read()
    if b"CloseAudioChannelIfOpen" in data:
        print("Уже пропатчен: application.cc (v4)")
        return True
    if APP_CC_ANCHOR not in data:
        print(f"Якорь не найден в {cc_path} — версия прошивки не v2.6.0?")
        return False
    eol = b"\r\n" if b"\r\n" in data else b"\n"
    block = APP_CC_IMPL.replace(b"\n", eol)
    start = data.find(b"void Application::SendSkillText")
    if start >= 0:
        end = data.find(APP_CC_ANCHOR, start)
        if end <= start:
            print(f"Не удалось вырезать старый SendSkillText из {cc_path}")
            return False
        data = data[:start] + block + data[end:]
    else:
        data = data.replace(APP_CC_ANCHOR, block + APP_CC_ANCHOR)
    if make_backup:
        bak = cc_path + ".orig"
        if not os.path.isfile(bak):
            shutil.copy2(cc_path, bak)
    with open(cc_path, "wb") as fh:
        fh.write(data)
    print("Пропатчен: application.cc (v4)")
    return True

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--path", required=True, help="путь к клонированному xiaozhi-esp32")
    ap.add_argument("--no-backup", action="store_true")
    args = ap.parse_args()

    root = os.path.abspath(args.path)
    marker = os.path.join(root, CHECK)
    if not os.path.isfile(marker):
        print(f"Не найден {marker} — это точно корень xiaozhi-esp32?")
        sys.exit(1)

    n = 0
    for dirpath, _, files in os.walk(SRC):
        rel = os.path.relpath(dirpath, SRC)
        dst_dir = os.path.join(root, rel) if rel != "." else root
        os.makedirs(dst_dir, exist_ok=True)
        for f in files:
            src_f = os.path.join(dirpath, f)
            dst_f = os.path.join(dst_dir, f)
            if not args.no_backup and os.path.isfile(dst_f):
                bak = dst_f + ".orig"
                if not os.path.isfile(bak):
                    shutil.copy2(dst_f, bak)
            shutil.copy(src_f, dst_f)  # copy (не copy2): свежий mtime, чтобы ninja пересобрал
            os.utime(dst_f, None)      # принудительно выставляем текущее время
            n += 1
    if not patch_application(root, not args.no_backup):
        sys.exit(1)
    print(f"Готово: скопировано {n} файлов. Резервные копии — *.orig.")
    print("Теперь: idf.py set-target esp32s3 && idf.py build")

if __name__ == "__main__":
    main()
