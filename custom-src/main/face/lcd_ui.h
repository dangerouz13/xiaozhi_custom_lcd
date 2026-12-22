#pragma once
// lcd_ui.h — экранная оболочка: таскбар (погода/время/Wi-Fi/батарея) и три
// страницы с листанием свайпом: глаза (перетаскиваются пальцем), радио,
// музыка с SD в стиле Winamp. Строится из FaceLcdDisplay::SetupUI (под LVGL-lock).

#include <lvgl.h>
#include <cstdint>
#include <string>
#include <vector>
#include "music_menu.h"

// Совместимость /api/nowplaying: серверный заголовок «сейчас играет».
// На экране не отображается (строку с первой страницы убрали), данные
// хранятся для GET /api/nowplaying. Вызывать можно из любого таска.
void LcdUiPushNowPlaying(const std::string& text);
// Текущее серверное название (для GET /api/nowplaying) или "" если ничего.
std::string LcdUiGetNowPlaying();

// Помечает «касание попало на элемент нашего UI». TouchTask платы проверяет
// это перед штатной реакцией (чат/слушание), чтобы не дублировать клик.
void LcdUiTouchMark();
bool LcdUiTouchOnUi();

// Иконка будильника в таскбаре рядом с часами (активные напоминания).
// Безопасно из любого таска: только атомарный флаг, LVGL-объект
// переключается в TimerCb под LVGL-lock.
void LcdUiSetAlarmActive(bool active);

// Список активных задач для экранного листа «Напоминания» (кнопка-будильник
// открывает его по тапу). Данные заполняет фоновый опрос задач в face_web;
// LVGL-объекты строит StateTimerCb под LVGL-lock. Потокобезопасно.
struct LcdTaskItem {
    std::string id;
    std::string title;
    long long when;      // remind_at или due (epoch sec), 0 — нет времени
    bool has_when;
    bool announced;      // одноразовое уже прозвучало
    std::string repeat;  // daily/weekdays/weekly/monthly или ""
};
void LcdUiSetTasks(const std::vector<LcdTaskItem>& tasks);
// Запросить внеочередной опрос сервера (например, после локального add/done).
void LcdUiRequestTasksRefresh();
bool LcdUiTakeTasksRefresh();
// Забрать отложенное действие из экранного листа: action = "done"/"delete".
bool LcdUiTakeTaskAction(std::string& action, std::string& id);

// Сонный режим экрана (реализация в lcd_ui.cc; безопасно из любого таска):
// таймаут бездействия (NVS «ui»/«sleep», минуты; 0 — выключен) гасит подсветку,
// касание/голосовое взаимодействие будят. Ночное приглушение учитывается.
void LcdUiSleepNoteActivity();     // отметить активность (сброс таймера)
bool LcdUiIsSleeping();            // включена заставка «часы + погода»
bool LcdUiSleepTouchWake();        // тач: разбудить; true = жест только разбудил (проглотить)
bool LcdUiTouchWasWake();          // тап был пробуждением (не считать его чатом)
void LcdUiApplyBacklight();        // применить подсветку по сну/яркости/ночному режиму

// Кандидат в заголовок трека из SetChatMessage (хук в face_engine). Если
// оверлей «Волны» активен, роль «user», текст вида «Артист - Трек» и он не
// равен предыдущему — запоминаем: LVGL-таймер поставит заголовок и запросит
// обложку. Безопасно из любого таска (мьютекс, без LVGL-вызовов).
void LcdUiWaveTitleCandidate(const char* role, const char* content);

// Калибровка тача: смещение (dx,dy), флип осей и тест-маркер (под LVGL-lock из indev)
void LcdUiTouchInitCalib();
void LcdUiTouchApplyCalib(int& x, int& y);   // применить смещение/флип к точке
void LcdUiTouchSaveCalib(int dx, int dy, bool flipx, bool flipy);
void LcdUiTouchGetCalib(int& dx, int& dy, bool& flipx, bool& flipy);
void LcdUiTouchShowMarker(int x, int y);   // показать/передвинуть перекрестие (в тест-режиме)
void LcdUiTouchTest(bool on);              // тест на 15 с
// Автокалибровка: показывает перекрестие в центре экрана и ждёт тап по нему.
// Вычисляет dx/dy автоматически (флипы сбрасываются), результат сохраняется в NVS.
void LcdUiTouchAutoStart();
bool LcdUiTouchAutoPending();
void LcdUiTouchAutoDone(int mx, int my);   // mx,my — экранные координаты БЕЗ калибровки

class LcdUI {
public:
    static LcdUI& GetInstance();

    // Строит таскбар + страницы поверх штатного UI (вызывается под LVGL-lock).
    void Start(lv_obj_t* screen, lv_obj_t* emoji_label, lv_obj_t* emoji_image);

    // Фон-«заставка» страниц: пресеты 0..7 (меняется и с веба)
    void SetBackground(int preset);
    int GetBackground() const { return bg_preset_; }

    // Показать/скрыть глаза (true = вместо глаз анимированная погода)
    void SetFaceSuppressed(bool on);
    static const char* BackgroundName(int preset);

    int Page() const { return page_; }
    void GoToPage(int idx);

    // Настройки экрана (NVS «ui»): заставка, карточка погоды, видимость
    // страниц (page0..3) и кнопок скиллов (skill0..N). Геттеры читают кэш
    // (лениво грузится из NVS). Сеттеры пишут NVS и меняют LVGL — вызывать
    // под lvgl_port_lock, как это делает FaceWeb (в Start() lock уже взят).
    static int SkillCount();
    bool IsWallOn();
    bool IsWeatherOn();
    bool IsPageOn(int idx);
    bool IsSkillOn(int idx);
    int VisiblePageCount();
    void SetWallOn(bool on);        // false — сплошной белый фон как в сток-прошивке
    void SetWeatherOn(bool on);     // карточка погоды на странице глаз
    bool SetPageOn(int idx, bool on);  // false, если просят скрыть единственную видимую
    bool SetSkillOn(int idx, bool on); // перестраивает страницу скиллов

    // Сонный режим: минуты бездействия до экрана-заставки «часы + погода»
    // (NVS «ui»/«sleep»; 0 — выключено)
    int GetSleepMinutes();
    void SetSleepMinutes(int minutes);

private:
    LcdUI() = default;

    static void TimerCb(lv_timer_t* t);
    static void StateTimerCb(lv_timer_t* t);
    static void CanvasEvtCb(lv_event_t* e);
    static void DotCb(lv_event_t* e);

    static void RadioPlayCb(lv_event_t* e);
    static void RadioPrevCb(lv_event_t* e);
    static void RadioNextCb(lv_event_t* e);
    static void RadioVolCb(lv_event_t* e);
    static void MusicVolCb(lv_event_t* e);

    static void MusicToggleCb(lv_event_t* e);
    static void MusicStopCb(lv_event_t* e);
    static void MusicNextCb(lv_event_t* e);
    static void MusicPrevCb(lv_event_t* e);
    static void MusicSeekCb(lv_event_t* e);
    static void MusicShufCb(lv_event_t* e);
    static void MusicRepCb(lv_event_t* e);
    static void MusicPosCb(lv_event_t* e);

    static void SkillBtnCb(lv_event_t* e);   // запуск скилла по кнопке
    static void WaveStopBtnCb(lv_event_t* e);   // СТОП: закрыть сессию + фраза серверу
    static void WaveCloseBtnCb(lv_event_t* e);  // X: свернуть оверлей, музыка играет
    static void WaveVolDownCb(lv_event_t* e);    // −10% системной громкости (codec out)
    static void WaveVolUpCb(lv_event_t* e);      // +10% системной громкости (codec out)
    static void WaveLikeBtnCb(lv_event_t* e);    // Лайк: добавить текущий трек в нравится
    static void WaveSkipBtnCb(lv_event_t* e);    // След.: пропустить текущий трек
    static void WaveDislikeBtnCb(lv_event_t* e); // Диз: убрать текущий трек из нравится

    void BuildTaskbar(lv_obj_t* parent);
    void BuildPages(lv_obj_t* parent);
    void BuildEyesPage(lv_obj_t* tile);
    void BuildWeatherScene(lv_obj_t* tile);   // анимированная погода вместо глаз
    void RebuildScene(int kind);              // перестроить сцену под новую погоду
    // единая точка истины для LV_OBJ_FLAG_HIDDEN на weather_card_: показываем
    // только когда карточка включена в настройках И анимированная сцена не
    // активна (иначе текст накладывается поверх сцены)
    void SyncWeatherCardVisibility();
    void BuildRadioPage(lv_obj_t* tile);
    void BuildMusicPage(lv_obj_t* tile);
    void BuildSkillPage(lv_obj_t* tile);   // кнопки запуска серверных скиллов
    void ApplyBackground();
    void ApplyFgPalette();  // foreground (глаза/карточки/точки) под белый фон при wall OFF
    uint32_t FgText() const;  // цвет текста на фоне страниц: белый на градиенте, тёмный на белом
    void UpdateDots();
    void LoadUiPrefs();   // ленивая загрузка NVS «ui» в кэш видимости
    void LayoutDots();    // расстановка и видимость точек-навигации
    bool page_hidden(int idx) const { return !page_on_[idx]; }
    void RefreshRadioWidgets();
    void RefreshMusicWidgets();

    // сонный режим и заставка «часы + погода» (LVGL-поток)
    void TickSleep();           // таймер бездействия / пробуждение
    void SyncClockOverlay();    // заставка видна только во сне
    void BuildClockOverlay();   // под LVGL-lock
    void DestroyClockOverlay(); // под LVGL-lock
    void UpdateClockOverlay();  // время/погода (вызывается из TimerCb)

    // меню «Музыка» (lv_layer_top): категории -> жанры/треки -> запуск трека.
    // Данные тянет фон-таск music_menu, LVGL-объекты строит RefreshMusicMenu
    // из StateTimerCb (как оверлей «Волны»).
    void BuildMusicMenu();      // под LVGL-lock
    void DestroyMusicMenu();    // под LVGL-lock
    void RefreshMusicMenu();    // из StateTimerCb: show/hide + приём ответа
    void RenderMusicRows();     // перерисовать строки music_list_
    void ShowMusicRoot();       // корневые категории (статикой)
    void RequestMusicSection(const std::string& section, const char* title);
    static void MusicCloseBtnCb(lv_event_t* e);
    static void MusicBackBtnCb(lv_event_t* e);
    static void MusicRowBtnCb(lv_event_t* e);

    // лист «Напоминания» (lv_layer_top): открывается кнопкой-будильником
    void BuildTasksPanel();     // под LVGL-lock
    void DestroyTasksPanel();   // под LVGL-lock
    void RefreshTasks();        // из StateTimerCb: show/hide + приём списка
    void RenderTasksRows();     // перерисовать строки tasks_list_
    static void TasksCloseBtnCb(lv_event_t* e);
    static void TasksDoneBtnCb(lv_event_t* e);
    static void TasksDeleteBtnCb(lv_event_t* e);
    static void AlarmIconBtnCb(lv_event_t* e);

    // оверлей «Волны» (lv_layer_top, поверх всего): обложка + заголовок +
    // альбом + Лайк/Диз/Дальше/Стоп + X. Строится/снимается из StateTimerCb по
    // флагу g_wave_wanted. X только сворачивает (g_wave_session остаётся),
    // новый трек в SetChatMessage раскрывает оверлей заново; «Стоп» — сброс.
    void BuildWaveOverlay();      // под LVGL-lock
    void DestroyWaveOverlay();    // под LVGL-lock
    void RefreshWave();           // из StateTimerCb: show/hide + заголовок + обложка
    void ClearWaveCover();        // отвязать/освободить пиксели обложки
    void UpdateClockTrack();      // обложка/название на заставке сна

    lv_obj_t* screen_ = nullptr;
    lv_obj_t* pager_ = nullptr;
    // глаза, радио, музыка, скиллы (кнопки запуска серверных голос-скиллов)
    lv_obj_t* tiles_[4] = {nullptr, nullptr, nullptr, nullptr};
    lv_obj_t* dots_[4] = {nullptr, nullptr, nullptr, nullptr};

    // таскбар
    lv_obj_t* lbl_time_ = nullptr;
    lv_obj_t* lbl_state_ = nullptr;  // индикатор состояния ассистента («Слушаю»/«Говорю»)
    lv_obj_t* alarm_icon_ = nullptr; // будильник: есть активные напоминания
    lv_obj_t* wifi_bars_[4] = {nullptr, nullptr, nullptr, nullptr};
    lv_obj_t* lbl_batt_ = nullptr;
    lv_obj_t* bar_batt_ = nullptr;

    // страница глаз
    lv_obj_t* lbl_weather_ = nullptr;   // текст погоды на подложке
    lv_obj_t* weather_card_ = nullptr;  // полупрозрачная подложка под текст

    // меню «Музыка» на lv_layer_top()
    lv_obj_t* music_panel_ = nullptr;
    lv_obj_t* music_title_ = nullptr;
    lv_obj_t* music_list_ = nullptr;
    lv_obj_t* music_back_ = nullptr;
    bool music_pending_ = false;       // ждём ответ по разделу
    bool music_error_ = false;         // последний запрос не удался
    bool music_rebuild_ = false;       // перерисовать список из StateTimerCb
    std::string music_pending_section_;
    std::string music_section_;        // текущий раздел треков (для команды)
    int music_view_ = 0;               // 0=категории, 1=жанры, 2=треки
    std::vector<MusicMenuEntry> music_items_;

    // лист «Напоминания» на lv_layer_top()
    lv_obj_t* tasks_panel_ = nullptr;
    lv_obj_t* tasks_title_ = nullptr;
    lv_obj_t* tasks_list_ = nullptr;
    std::vector<LcdTaskItem> tasks_items_;
    uint32_t tasks_seen_version_ = 0;
    bool tasks_rebuild_ = false;

    // оверлей «Волны»: обложка/заголовок/кнопки на lv_layer_top()
    lv_obj_t* wave_panel_ = nullptr;
    lv_obj_t* wave_cover_img_ = nullptr;
    lv_obj_t* wave_cover_ph_ = nullptr;  // плейсхолдер «обложка...» до первого декода
    lv_obj_t* wave_title_ = nullptr;
    lv_obj_t* wave_album_ = nullptr;     // строка альбома (collectionName из iTunes)
    lv_obj_t* wave_close_ = nullptr;     // X: свернуть оверлей (музыка играет)
    lv_image_dsc_t wave_dsc_ = {};       // дескриптор текущей обложки (данные — wave_pixels_)
    uint8_t* wave_pixels_ = nullptr;     // пиксели обложки (heap_caps_free при смене трека/стопе)
    uint32_t wave_title_seq_ = 0;        // последний показанный номер заголовка
    std::string wave_title_text_;        // заголовок/альбом живые — переживи пересборку
    std::string wave_album_text_;
    uint32_t wave_cover_req_ms_ = 0;     // когда запрошен обложка (для ретрая)
    int wave_cover_retries_ = 0;         // повторы запроса на текущий трек

    // страница радио (компактная: что играет / кнопки / громкость)
    lv_obj_t* btn_radio_play_ = nullptr;
    lv_obj_t* lbl_radio_state_ = nullptr;
    lv_obj_t* slider_radio_vol_ = nullptr;

    // страница музыки (компактная: трек / время / перемотка / кнопки)
    // Погодная сцена (страница 0, когда глаза спрятаны)
    lv_obj_t* scene_area_ = nullptr;      // слой с анимацией
    lv_obj_t* lbl_big_clock_ = nullptr;
    lv_obj_t* lbl_scene_desc_ = nullptr;
    int scene_kind_ = -1;
    // Город, подписанный сейчас над сценой (строка ставится только при смене)
    std::string scene_city_;
    lv_obj_t* lbl_music_title_ = nullptr;
    lv_obj_t* lbl_music_time_ = nullptr;
    lv_obj_t* slider_music_pos_ = nullptr;
    lv_obj_t* slider_music_vol_ = nullptr;
    lv_obj_t* btn_music_play_ = nullptr;
    lv_obj_t* btn_shuf_ = nullptr;
    lv_obj_t* btn_rep_ = nullptr;

    // оверлей «только часы и погода на чёрном фоне» (lv_layer_top)
    lv_obj_t* clock_panel_ = nullptr;
    lv_obj_t* clock_lbl_time_ = nullptr;
    lv_obj_t* clock_lbl_temp_ = nullptr;
    lv_obj_t* clock_lbl_desc_ = nullptr;
    lv_obj_t* clock_lbl_city_ = nullptr;
    // В режиме сна при играющей локальной музыке — обложка/трек вместо погоды
    lv_obj_t* clock_cover_img_ = nullptr;
    lv_obj_t* clock_lbl_track_ = nullptr;
    lv_obj_t* clock_lbl_album_ = nullptr;
    bool clock_track_mode_ = false;
    bool clock_cover_shown_ = false;
    bool local_active_prev_ = false;
    int last_dev_state_ = -1;   // для детекта выхода из Idle (стоп локальной музыки)

    uint8_t bg_preset_ = 0;
    int page_ = 0;
    // кэш NVS «ui» (wall/wthr/page0..3/skill0..6/sleep)
    bool ui_prefs_loaded_ = false;
    bool wall_on_ = true;
    bool weather_on_ = true;
    int sleep_min_ = 0;     // таймаут сна в минутах (0 — выключен)
    bool page_on_[4] = {true, true, true, true};
    bool skill_on_[8] = {true, true, true, true, true, true, true, true};
    int16_t drag_last_x_ = -1, drag_last_y_ = -1;
    int press_base_x_ = 0, press_base_y_ = 0;
    bool press_active_ = false;
    lv_timer_t* timer_ = nullptr;
    lv_timer_t* state_timer_ = nullptr;
    // последний увиденный raw lv_font_t* из LvglTheme (для детекта подмены
    // assets-шрифтом). НЕ пишем в LVGL-style: LvglBuiltInFont живёт в
    // shared_ptr и умирает при SetTextFont, указатель в стайле был бы dangling.
    const lv_font_t* last_text_font_ = nullptr;
};
