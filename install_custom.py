#!/usr/bin/env python3
# install_custom.py — копирует кастомные файлы поверх исходников xiaozhi-esp32.
# Использование: python3 install_custom.py --path /путь/к/xiaozhi-esp32
import argparse, os, shutil, sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "custom-src")

CHECK = "main/boards/freenove-esp32s3-display-2.8-lcd/freenove-esp32s3-display-2.8-lcd.cc"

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
    print(f"Готово: скопировано {n} файлов. Резервные копии — *.orig.")
    print("Теперь: idf.py set-target esp32s3 && idf.py build")

if __name__ == "__main__":
    main()
