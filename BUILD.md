# Сборка прошивки

Репозиторий содержит только кастомную надстройку (`custom-src/`, скрипты установки).
Полная прошивка собирается из клона [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)
**v2.6.0**, поверх которого раскладываются файлы из `custom-src/`.

## Требования

- Windows или Linux.
- **ESP-IDF v6.1.1** — та же среда, на которой проверена сборка. Установка по официальной
  инструкции Espressif (в Windows удобнее оф. установщиком):
  <https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/get-started/>
- Python 3 (для `install_custom.py` и `check_install.py`).
- Драйвер USB-UART моста платы (CP210x или CH34x — чип виден в «Диспетчере устройств»
  при подключении платы по USB).

## Шаги

1. Клонируем базу строго по тегу v2.6.0 (не master — файлы поставки подогнаны под v2.6.0):

   ```bash
   git clone --branch v2.6.0 --depth 1 https://github.com/78/xiaozhi-esp32.git
   ```

2. Клонируем этот репозиторий:

   ```bash
   git clone https://github.com/dangerouz13/xiaozhi_custom_lcd.git
   ```

3. Накладываем кастом поверх базы:

   ```bash
   python install_custom.py --path <путь к клону xiaozhi-esp32>
   ```

   Аргумент `--path` — **корень клонированного xiaozhi-esp32** (не `custom-src`!). Скрипт
   проверяет это по наличию `main/boards/freenove-esp32s3-display-2.8-lcd/freenove-esp32s3-display-2.8-lcd.cc`,
   копирует всё из `custom-src/` поверх исходников и создаёт резервные копии `*.orig`
   (отключаются флагом `--no-backup`).

4. Проверяем наложение:

   ```bash
   python check_install.py --path <путь к клону xiaozhi-esp32>
   ```

   Должно быть «Все маркеры на месте». Внутри этого репозитория работает и самопроверка
   поставки: `python check_install.py --path custom-src`.

5. Выбор платы. Плата **freenove-esp32s3-display-2.8-lcd** выбирается Kconfig-символом
   `CONFIG_BOARD_TYPE_Freenove_ESP32S3_DISPLAY_2_8_LCD`: по нему `main/CMakeLists.txt`
   подставляет `BOARD_DIR = freenove-esp32s3-display-2.8-lcd` — тот самый кастомный `.cc`
   из `custom-src`. Включается в `idf.py menuconfig` → Xiaozhi Assistant → Board Type →
   Freenove ESP32S3 DISPLAY 2.8 LCD. Там же (или правкой `sdkconfig`, см. README, «r14», п. 8)
   включаются `CONFIG_FATFS_API_ENCODING_UTF_8=y` (русские имена треков на SD) и
   `CONFIG_LV_FONT_MONTSERRAT_28=y` (шрифт часов).

6. Сборка:

   ```bash
   idf.py set-target esp32s3
   idf.py build
   ```

   (В Windows команды выполняются из «ESP-IDF Command Prompt» / после `export_scripts`.)

7. Прошивка и монитор:

   ```bash
   idf.py -p <COM> flash monitor
   ```

   Флеш 16 МБ, dio/80M; `idf.py flash` сам раскладывает образы по разделам
   (merged-бинарь при желании льётся целиком по `0x0`).

## Возможные проблемы

| Симптом | Причина и решение |
|---|---|
| `frame-larger-than=1536` с `-Werror` при компиляции `face_web.cc` | Известная проблема; в текущем дереве исправлена (JSON ответов собирается в куче, см. README «r22», п. 6). При своих правках не возвращайте большие буферы в кадр функции. |
| Ошибки вида `lv_obj_clear_flag` удалён / `void*` из `lv_event_get_target` / try-catch не собирается | Сборка пинится под **v2.6.0 + ESP-IDF 6.1.1** (LVGL 9, `-fno-exceptions`). Не собирайте поверх master репозитория xiaozhi-esp32 — API расходится. |
| `COM port busy` / `permission denied` | Портом пользуется другая копия monitor/флэшер — закройте её; пероткните USB; проверьте номер порта в «Диспетчере устройств». |
| Первый старт: устройство «не отвечает» | Устройство входит в режим настройки Wi-Fi (штатный конфигурационный AP; вход — долгое удержание экрана >3 с). Дальнейшая регистрация/привязка на сервере (OTA/xiaozhi.me) — вне рамок этого репозитория. |

## О прошивке

Живые анимированные глаза (56 эмоций, 47 сценок), интернет-радио и музыка с SD,
погода по нескольким городам, IP-камера как зрение, экран скиллов, веб-интерфейс
на `http://<IP устройства>/` и фикс полуглухого микрофона ES8311. Полный список
изменений — в changelog-разделах [README.md](README.md).

## Где взять сервер

Прошивка работает с любым сервером, совместимым с xiaozhi-esp32 (например, self-hosted
upstream `xiaozhi-server`). Форк сервера автора этого репозитория существует, но для
сборки и прошивки **не требуется**; патч сервера для экранных кнопок скиллов —
`server/patch_skill_button.py` (см. README, раздел «Экранные кнопки скиллов»).
