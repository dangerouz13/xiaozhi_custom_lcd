#pragma once
// music_menu.h — фоновый HTTP-клиент меню «Музыка» на устройстве.
// Сервер отдаёт только id/названия (без токена и прямых ссылок); доступ по
// X-Key = Board::GetUuid() (Client-Id WS-подключения). LVGL-вызовов здесь нет:
// результат забирает LVGL-таймер через MusicMenuTake().

#include <string>
#include <vector>

struct MusicMenuEntry {
    std::string id;
    std::string title;
};

struct MusicMenuResult {
    bool ok = false;
    bool categories = false;  // ответ /music/categories (sections)
    bool genres = false;      // items — список жанров (kind=genre)
    std::string section;      // запрошенный раздел треков
    std::vector<MusicMenuEntry> items;
};

// Запросить списки разделов-категорий (/music/categories).
void MusicMenuRequestCategories();

// Запросить элементы раздела (/music/tracks?section=...):
// "genres" — жанры, "feed"/"recommended"/"likes"/"genre:<id>" — треки.
void MusicMenuRequestTracks(const std::string& section);

// Забрать готовый результат (неблокирующе). false — ещё не готово.
// Можно звать из LVGL-таймера (под мьютексом, без блокирующих операций).
bool MusicMenuTake(MusicMenuResult& out);
