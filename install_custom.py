#!/usr/bin/env python3
# install_custom.py — копирует кастомные файлы поверх исходников xiaozhi-esp32.
# Использование: python3 install_custom.py --path /путь/к/xiaozhi-esp32
import argparse, os, shutil, sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "custom-src")

CHECK = "main/boards/freenove-esp32s3-display-2.8-lcd/freenove-esp32s3-display-2.8-lcd.cc"

# Патч апстрима v2.6.0: добавляет Application::SendSkillText() — detect-only
# отправку фразы кнопки без прерывания проигрывания. Штатный WakeWordInvoke()
# при Speaking делает только AbortSpeaking (серверный client_abort) и текст
# на сервер не доводит. Якоря — точные строки v2.6.0; при смене версии
# якорь не найдётся и установка упадёт с понятной ошибкой.
APP_H_ANCHOR = b"    void WakeWordInvoke(const std::string& wake_word);"
APP_H_DECL = b"""
    /**
     * Send skill text to the server as wake-word detection (listen/detect)
     * WITHOUT changing device state or aborting current playback. Falls back
     * to the regular wake-word flow when no audio channel is open.
     */
    void SendSkillText(const std::string& text);"""
APP_CC_ANCHOR = b"void Application::WakeWordInvoke(const std::string& wake_word) {"
APP_CC_IMPL = b"""void Application::SendSkillText(const std::string& text) {
    if (text.empty()) {
        return;
    }
    Schedule([this, text]() {
        if (!protocol_) {
            return;
        }
        if (protocol_->IsAudioChannelOpened()) {
            // Message only: no AbortSpeaking, no state change. The server routes
            // the phrase through fast skills (listen/detect) while playback continues.
            protocol_->SendWakeWordDetected(text);
            ESP_LOGI(TAG, "skill text sent: %s", text.c_str());
        } else {
            // No audio channel: wake the session through the regular flow.
            WakeWordInvoke(text);
        }
    });
}

"""

def patch_application(root, make_backup):
    """Вставляет SendSkillText в апстрим main/application.h/.cc. Идемпотентно."""
    targets = [
        (os.path.join(root, "main", "application.h"), APP_H_ANCHOR, APP_H_DECL, True),
        (os.path.join(root, "main", "application.cc"), APP_CC_ANCHOR, APP_CC_IMPL, False),
    ]
    for path, anchor, block, after in targets:
        if not os.path.isfile(path):
            print(f"Не найден {path} — это точно корень xiaozhi-esp32?")
            return False
        with open(path, "rb") as fh:
            data = fh.read()
        if b"SendSkillText" in data:
            print(f"Уже пропатчен: {os.path.basename(path)}")
            continue
        if anchor not in data:
            print(f"Якорь не найден в {path} — версия прошивки не v2.6.0?")
            return False
        eol = b"\r\n" if b"\r\n" in data else b"\n"
        block = block.replace(b"\n", eol)
        if after:
            ins = data.index(anchor) + len(anchor)
            new = data[:ins] + eol + block + data[ins:]
        else:
            new = data.replace(anchor, block + anchor)
        if make_backup:
            bak = path + ".orig"
            if not os.path.isfile(bak):
                shutil.copy2(path, bak)
        with open(path, "wb") as fh:
            fh.write(new)
        print(f"Запатчен: {os.path.basename(path)} (добавлен SendSkillText)")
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
