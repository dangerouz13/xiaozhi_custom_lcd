#pragma once
// local_music.h — локальное воспроизведение «Волны» и «Музыки» на устройстве.
//
// Логика (очередь/rotor/фидбек Яндекс Музыки) остаётся на сервере
// (core/skills/local_music.py), а звук играет локальный RadioPlayer по прямой
// ссылке MP3 (как интернет-радио), без WebSocket-сессии и серверного Opus.
//
// Фон-таск модуля ходит на HTTP API сервера (:8003, заголовок X-Key = UUID
// устройства) и управляет RadioPlayer::PlayUrl(..., oneshot=true). Когда трек
// доиграл до конца, задача сама запрашивает следующий (/music/next).
//
// Все функции безопасны для вызова из LVGL-потока (только очередь команд и
// атомарные флаги, сеть уходит в фон-таск). Заголовок нового трека и конец
// сессии забирает LVGL-таймер через LocalMusicTakeTitle/TakeEnded.

#include <string>

// Запуск «Моей волны» (POST /music/wave/start).
void LocalMusicStartWave();

// Запуск трека из раздела меню «Музыка» (POST /music/play).
void LocalMusicPlay(const std::string& section, const std::string& track_id);

// Голосовой запуск: поиск трека по запросу (POST /music/play_query) или
// случайный трек из лайков (POST /music/play_likes).
void LocalMusicPlayQuery(const std::string& query);
void LocalMusicPlayLikes();

// Следующий трек: reason "skip" (кнопка «Дальше») или "eof" (авто).
void LocalMusicNext(const char* reason);

// Лайк / дизлайк текущего трека (POST /music/wave/like|dislike).
void LocalMusicLike();
void LocalMusicDislike();

// Остановить локальную сессию: RadioPlayer::Stop + POST /music/stop.
void LocalMusicStop();

// Активна ли локальная сессия (0 — нет, 1 — волна, 2 — музыка).
int LocalMusicMode();
bool LocalMusicActive();

// Новое название трека для оверлея/обложки. true — есть новое.
// out_album — альбом из ответа сервера ("" если сервер его не прислал).
bool LocalMusicTakeTitle(std::string& out_title, std::string& out_album);

// Сессия завершена сервером (очередь кончилась/ошибка) — закрыть оверлей.
bool LocalMusicTakeEnded();
