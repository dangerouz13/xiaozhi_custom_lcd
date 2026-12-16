# patch_skill_button.py — позволяет кнопкам на экране ESP32 запускать быстрые
# скиллы сервера.
#
# Прошивка (кастомный экран для Freenove ESP32-S3 2.8") шлёт нажатие кнопки как wake-word detect
# с текстом:  {"type":"listen","state":"detect","text":"включи радио"}
# Базовый обработчик listen на detect только будит ассистента и НЕ гоняет text
# в скиллы. Этот патч вставляет в начало обработки состояния проверку: если в
# detect-сообщении есть text — прогнать его через мост try_handle_fast_skills
# (тот же код, что срабатывает по распознаванию речи) и завершить обработку.
#
# Идемпотентен. Ставится ПОСЛЕ patch_listen_handler.py (якорь остаётся в файле).
# Развернуть вместе с остальными патчами в образ xiaozhi-esp32-server.

p = "/opt/xiaozhi-esp32-server/core/handle/textHandler/listenMessageHandler.py"
with open(p, "r", encoding="utf-8") as f:
    src = f.read()

if "_skill_button_detect" in src:
    raise SystemExit(0)  # уже применено

anchor = '        if msg_json["state"] == "start":\n'
assert anchor in src, "anchor not found in listenMessageHandler.py"

block = (
    "        # _skill_button_detect: кнопка на экране = голосовая команда\n"
    "        if msg_json.get(\"state\") == \"detect\" and msg_json.get(\"text\"):\n"
    "            try:\n"
    "                from core.fast_skills_bridge import try_handle_fast_skill_sync\n"
    "                import logging as _logging\n"
    "                if try_handle_fast_skill_sync(conn, msg_json[\"text\"]):\n"
    "                    return\n"
    "                _logging.getLogger(__name__).info(f\"skill button text not handled: {msg_json['text']!r}\")\n"
    "            except Exception as _e:\n"
    "                import logging\n"
    "                logging.getLogger(__name__).warning(f\"skill button route: {repr(_e)}\")\n"
    + anchor
)

src = src.replace(anchor, block, 1)
with open(p, "w", encoding="utf-8") as f:
    f.write(src)
