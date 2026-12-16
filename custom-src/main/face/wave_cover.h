#pragma once
// wave_cover.h — обложка трека «Волны»: поиск в iTunes Search и декод в RGB565.
// Сервер отдаёт название трека в формате «Артист - Трек»; по нему ищем трек в
// iTunes Search API, скачиваем artworkUrl (400x400) и декодируем штатным
// декодером прошивки (jpeg_to_image: железо P4 либо esp_new_jpeg).
//
// HTTP и декод идут отдельным таском (как Weather), LVGL не трогаем никогда:
// готовый пиксельный буфер кладём в слот, LcdUI забирает его из LVGL-таймера
// WaveCoverTake() и владеет освобождением (heap_caps_free).

#include <cstddef>
#include <cstdint>

// Запросить обложку для заголовка «Артист - Трек». Не блокирует вызывающий
// таск; новый запрос отменяет неготовый результат предыдущего. Можно звать
// из любого таска (защито мьютексом).
void WaveCoverRequest(const char* title);

// Забрать декодированную обложку (RGB565, буфер из-под jpeg_to_image).
// true = данные есть; владение переходит вызывающему — освободить
// heap_caps_free() и больше не трогать после lv_image_set_src(.., NULL).
// album — название альбома из iTunes (collectionName, может быть ""), копируется
// в буфер вызывающего не длиннее cap-1 символов.
bool WaveCoverTake(uint8_t** pixels, size_t* len, uint32_t* width, uint32_t* height,
                   uint32_t* stride, char* album, size_t album_cap);

// Отменить запросы и освободить несъеденный результат (закрытие оверлея).
void WaveCoverCancel();
