// lcd_ui.cc — таскбар (погода / время / Wi-Fi / батарея) и четыре страницы
// (глаза с перетаскиванием, радио, музыка с SD, скиллы) с листанием свайпом.
// Обновление виджетов — из LVGL-таймера (обращения только из LVGL-потока).

#include "lcd_ui.h"
#include "device_state.h"
#include "application.h"
#include "face_engine.h"
#include "face_web.h"  // FaceWebBrightnessGet (яркость из NVS «ui»/«bright»)
#include <esp_lvgl_port.h>
#include "radio_player.h"
#include "sd_music.h"
#include "weather.h"
#include "skill_launcher.h"
#include "wave_cover.h"
#include "local_music.h"

#include <wifi_manager.h>
#include <board.h>
#include "settings.h"
#include "audio_codec.h"   // SetOutputVolume — кнопки ±громкости в оверлее «Волны»
// Шрифт темы сток-ui (LvglTheme): базовый subset + common cbin из assets +
// динамические глифы из серверных payload'ов. Штатный дефолтный lv_font у
// наших label кириллицы/иероглифов не имеет — рисуем шрифтом темы.
#include "lvgl_theme.h"

#include <time.h>
#include <string>
#include <cstring>
#include <stdlib.h>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>
#include <esp_timer.h>
#include <esp_log.h>
#include <esp_heap_caps.h>

#define TAG "LcdUI"

// ---------------- серверный заголовок (совместимость /api/nowplaying) --------
// Пишется из httpd-таска (POST /api/nowplaying) и из SetChatMessage
// (display-hook), читается из GET /api/nowplaying. На экране строка «сейчас
// играет» с первой страницы убрана. Только данные, без LVGL-вызовов.
static std::mutex g_np_mutex;
static std::string g_np_text;              // последнее серверное название ("" = нет)

void LcdUiPushNowPlaying(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_np_mutex);
    g_np_text = text;
}

std::string LcdUiGetNowPlaying() {
    std::lock_guard<std::mutex> lk(g_np_mutex);
    return g_np_text;
}

// ---------------- оверлей «Волны»: состояние вне LVGL ----------------
// wanted переключают кнопка «Волна»/оверлей (LVGL-таск) и «Стоп», заголовок
// пишет SetChatMessage (таск протокола). LVGL-мутаций здесь нет, всё под
// примитивами; в LVGL-объекты состояние переносит RefreshWave (StateTimerCb).
static std::atomic<bool> g_wave_wanted{false};
// Сессия «Волны»: «Волна» открыла оверлей и играет до «Стоп». Кнопка X лишь
// сворачивает оверлей (wanted=false), музыка играет; новый трек переоткрывает.
static std::atomic<bool> g_wave_session{false};
// Меню «Музыка»: открывается кнопкой «Музыка» на экране скиллов.
static std::atomic<bool> g_music_menu_wanted{false};
// Сонный режим экрана: состояние читается из тача/face_engine/веба без LVGL-lock
static std::atomic<bool> g_sleeping{false};
static std::atomic<bool> g_wake_pending{false};
static std::atomic<uint32_t> g_last_activity_ms{0};
static std::atomic<uint32_t> g_last_wake_ms{0};
static std::mutex g_wave_mutex;
static std::string g_wave_title;        // последний заголовок «Артист - Трек»
static std::string g_wave_album;        // альбом из ответа локального сервера
static uint32_t g_wave_title_seq = 0;   // менялся — ставим заголовок и обложку

void LcdUiWaveTitleCandidate(const char* role, const char* content) {
    if (!g_wave_session.load(std::memory_order_relaxed)) return;
    if (role == nullptr || content == nullptr) return;
    if (strcmp(role, "user") != 0) return;            // эхо реплик пользователя
    const size_t len = strlen(content);
    if (len < 4 || len > 120) return;
    if (strstr(content, " - ") == nullptr) return;    // формат серверного тайтла
    std::lock_guard<std::mutex> lk(g_wave_mutex);
    if (g_wave_title_seq != 0 && g_wave_title == content) return;  // тот же трек
    g_wave_title = content;
    g_wave_album.clear();  // альбом подтянет /music/cover (метаданные)
    ++g_wave_title_seq;
    // свёрнутый кнопкой X оверлей показываем заново на новой волне (новом треке)
    g_wave_wanted.store(true);
}

// Заголовок локального трека (модуль local_music) в тот же канал, что и
// серверный SetChatMessage: оверлей обновит заголовок и запросит обложку.
static void LcdUiLocalTrackTitle(const std::string& title,
                                 const std::string& album) {
    if (!g_wave_session.load(std::memory_order_relaxed)) return;
    if (title.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_wave_mutex);
        if (g_wave_title_seq != 0 && g_wave_title == title) return;
        g_wave_title = title;
        g_wave_album = album;
        ++g_wave_title_seq;
    }
    g_wave_wanted.store(true);
}

namespace {

constexpr int kW = 320;
constexpr int kH = 240;
constexpr int kTaskbarH = 26;
constexpr int kStatusH = 24;
constexpr int kPageH = kH - kTaskbarH - kStatusH;  // 190
constexpr int kPageCount = 4;  // глаза, радио, музыка, скиллы

// Пресеты фона: верхний и нижний цвет вертикального градиента
const uint32_t kBgs[8][2] = {
    {0x0B1020, 0x1B2A44},  // Синий
    {0x05070D, 0x141E33},  // Космос
    {0x1A0B2E, 0x3B1E54},  // Фиолет
    {0x04120C, 0x0E3B2E},  // Изумруд
    {0x2B0F1E, 0x6B2737},  // Закат
    {0x141414, 0x2A2A2A},  // Графит
    {0x04202E, 0x0E5C6E},  // Океан
    {0x3A1C0E, 0x8A4A1E},  // Рассвет
};

lv_color_t Col(uint32_t v) { return lv_color_hex(v); }

// Заставка выключена: белый фон как в стоковой прошивке + тёмный foreground
constexpr uint32_t kNoWallBg = 0xFFFFFF;
constexpr uint32_t kNoWallFg = 0x10161F;

// Сцены погоды на белом фоне: светлые цвета сцен затемняем ×0.55 по
// luminance, тёмные (грозовое облако и т.п.) оставляем как есть.
// g_scene_dark выставляет RebuildScene/BuildWeatherScene (только LVGL-поток).
uint32_t AdaptOnWhite(uint32_t v) {
    int r = (int)((v >> 16) & 0xFF), g = (int)((v >> 8) & 0xFF), b = (int)(v & 0xFF);
    int lum = (r * 77 + g * 151 + b * 28) >> 8;
    if (lum <= 140) return v;
    return ((uint32_t)(r * 55 / 100) << 16) | ((uint32_t)(g * 55 / 100) << 8) |
           (uint32_t)(b * 55 / 100);
}
bool g_scene_dark = true;
uint32_t SC(uint32_t v) { return g_scene_dark ? v : AdaptOnWhite(v); }

// Читаем live-шрифт темы (только для проверки наличия кириллицы и детекта
// подмены assets-шрифтом). НИКОГДА не сохраняем указатель в LVGL-style:
// LvglBuiltInFont живёт в shared_ptr LvglTheme, при смене темы LvglThemeManager
// его удаляет — raw lv_font_t* в local-стиле становится dangling, LVGL layout
// вызывает font->get_glyph_dsc как по NULL и падает boot-loop (PC=0).
// Рендер объектов на screen_ идёт через inheritance: stock LcdDisplay::SetupUI
// и SetTheme ставят text_font на screen_ (lv_obj_set_style_text_font с
// inheritable prop рекурсивно инвалидирует детей через refresh_children_style).
// Волновой оверлей живёт в lv_layer_top() — его дети НЕ наследуют от screen_
// (родительская цепочка уходит в top_layer, не в screen_). Для wave_panel_
// ставим ШРИФТ-КОПИЮ локально (см. UiFontCopy): копия живёт в статике,
// LVGL-style всегда валиден; при смене исходного шрифта меняем слот — дети
// получают инвалидацию автоматически через set_style_text_font.
const lv_font_t* UiTextFont() {
    auto& tm = LvglThemeManager::GetInstance();
    LvglTheme* th = tm.GetTheme("light");
    if (th == nullptr) th = tm.GetTheme("dark");
    if (th == nullptr) return nullptr;
    auto f = th->text_font();
    return f == nullptr ? nullptr : f->font();
}

// Копия lv_font_t в статике. lv_font_t — POD: указатели на get_glyph_dsc /
// get_glyph_bitmap / dsc-таблицы / fallback — в flash прошивки, живы всегда.
// Два слота чередуем при смене источника: LVGL кэширует глифы по паре
// (font ptr, codepoint), новый указатель сбрасывает устаревшие записи кэша.
// Вызывать только под LVGL-lock (StateTimerCb / BuildWaveOverlay / RefreshWave).
const lv_font_t* UiFontCopy() {
    static lv_font_t s_slot[2];
    static uint32_t s_ix = 0;
    static const lv_font_t* s_src = nullptr;
    const lv_font_t* src = UiTextFont();
    if (src == nullptr) return nullptr;
    if (src != s_src) {
        s_ix ^= 1u;
        std::memcpy(&s_slot[s_ix], src, sizeof(lv_font_t));
        s_src = src;
    }
    return &s_slot[s_ix];
}

// Есть ли в текущем шрифте кириллица (буква «Л», fallback-цепочка учитывается).
// Нет — статичные подписи кнопок ставим ASCII (динамические глифы приходят
// только вместе с чат-сообщениями, для статики их неоткуда взять).
bool UiHasCyrillic() {
    const lv_font_t* f = UiTextFont();
    if (f == nullptr) return false;
    lv_font_glyph_dsc_t d = {};
    // LVGL 9: (font, dsc_out, letter, letter_next)
    return lv_font_get_glyph_dsc(f, &d, 0x041B, 0) && !d.is_placeholder;
}

lv_obj_t* NewLabel(lv_obj_t* parent, const char* text, uint32_t color) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_color(l, Col(color), 0);
    lv_label_set_text(l, text);
    return l;
}

lv_obj_t* NewBtn(lv_obj_t* parent, const char* text, int w, int h, lv_event_cb_t cb) {
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_t* l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(b, [](lv_event_t*) { LcdUiTouchMark(); }, LV_EVENT_CLICKED, nullptr);
    return b;
}

lv_obj_t* NewSlider(lv_obj_t* parent, int x, int y, int w, int lo, int hi, int val,
                    lv_event_cb_t cb) {
    lv_obj_t* s = lv_slider_create(parent);
    lv_obj_set_pos(s, x, y);
    lv_obj_set_size(s, w, 16);
    lv_slider_set_range(s, lo, hi);
    lv_slider_set_value(s, val, LV_ANIM_OFF);
    if (cb) lv_obj_add_event_cb(s, cb, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(s, [](lv_event_t*) { LcdUiTouchMark(); }, LV_EVENT_VALUE_CHANGED, nullptr);
    return s;
}

int ClampI(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

}  // namespace

// Активные напоминания (флаг из фонового опроса задач в face_web).
static std::atomic<bool> g_alarm_active{false};

void LcdUiSetAlarmActive(bool active) {
    g_alarm_active.store(active, std::memory_order_relaxed);
}

// Экранный лист «Напоминания»: потокобезопасный снимок задач + очередь действий.
static std::mutex g_tasks_mu;
static std::vector<LcdTaskItem> g_tasks_items;
static uint32_t g_tasks_version = 0;
static std::atomic<bool> g_tasks_panel_wanted{false};
static std::atomic<bool> g_tasks_refresh_wanted{false};
static std::mutex g_task_action_mu;
static std::string g_task_action_name;
static std::string g_task_action_id;

void LcdUiSetTasks(const std::vector<LcdTaskItem>& tasks) {
    std::lock_guard<std::mutex> lk(g_tasks_mu);
    g_tasks_items = tasks;
    g_tasks_version++;
}

void LcdUiRequestTasksRefresh() {
    g_tasks_refresh_wanted.store(true, std::memory_order_relaxed);
}

bool LcdUiTakeTasksRefresh() {
    return g_tasks_refresh_wanted.exchange(false, std::memory_order_relaxed);
}

bool LcdUiTakeTaskAction(std::string& action, std::string& id) {
    std::lock_guard<std::mutex> lk(g_task_action_mu);
    if (g_task_action_name.empty()) return false;
    action = g_task_action_name;
    id = g_task_action_id;
    g_task_action_name.clear();
    g_task_action_id.clear();
    return true;
}

static void TasksPushAction(const char* action, const std::string& id) {
    std::lock_guard<std::mutex> lk(g_task_action_mu);
    g_task_action_name = action ? action : "";
    g_task_action_id = id;
    g_tasks_refresh_wanted.store(true, std::memory_order_relaxed);
}

static uint32_t TasksSnapshotVersion() {
    std::lock_guard<std::mutex> lk(g_tasks_mu);
    return g_tasks_version;
}

static std::vector<LcdTaskItem> TasksSnapshotItems() {
    std::lock_guard<std::mutex> lk(g_tasks_mu);
    return g_tasks_items;
}

// ---------------- маркер «тач попал на наш UI» ----------------

static inline uint32_t UiNowMs() { return (uint32_t)(esp_timer_get_time() / 1000); }
static std::atomic<uint32_t> g_last_ui_touch_ms{0};

void LcdUiTouchMark() {
    uint32_t now = UiNowMs();
    g_last_ui_touch_ms.store(now);
    g_last_activity_ms.store(now, std::memory_order_relaxed);
}

bool LcdUiTouchOnUi() {
    uint32_t now = UiNowMs();
    return (now - g_last_ui_touch_ms.load()) < 350;
}

// ---------------- сонный режим экрана ----------------

void LcdUiSleepNoteActivity() {
    g_last_activity_ms.store(UiNowMs(), std::memory_order_relaxed);
}

bool LcdUiIsSleeping() { return g_sleeping.load(std::memory_order_relaxed); }

bool LcdUiSleepTouchWake() {
    if (g_sleeping.load(std::memory_order_relaxed)) {
        uint32_t now = UiNowMs();
        // Будим сразу из read_cb (без LVGL-вызовов) — подсветка начинает
        // разгораться без задержки до тика StateTimerCb.
        g_sleeping.store(false, std::memory_order_relaxed);
        g_wake_pending.store(false, std::memory_order_relaxed);
        g_last_activity_ms.store(now, std::memory_order_relaxed);
        g_last_ui_touch_ms.store(now);  // TouchTask не должен принять тап-пробуждение за чат
        g_last_wake_ms.store(now, std::memory_order_relaxed);
        LcdUiApplyBacklight();
        ESP_LOGI(TAG, "touch wake");
        return true;
    }
    LcdUiSleepNoteActivity();
    return false;
}

bool LcdUiTouchWasWake() {
    uint32_t w = g_last_wake_ms.load(std::memory_order_relaxed);
    if (w == 0) return false;
    return (UiNowMs() - w) < 1000;
}

void LcdUiApplyBacklight() {
    auto* bl = Board::GetInstance().GetBacklight();
    if (bl == nullptr) return;
    // В «сне» показывается чёрная заставка с часами и погодой — подсветку
    // не гасим (иначе заставку не видно), яркость обычная/ночная.
    int v = FaceWebBrightnessGet();
    int hw = v < 5 ? 5 : v;   // тот же аппаратный минимум, что у /api/brightness
    if (FaceEngine::GetInstance().IsNightDimming()) {
        time_t t = time(nullptr);
        struct tm lt;
        localtime_r(&t, &lt);
        if (lt.tm_hour >= 22 || lt.tm_hour < 7) hw = 25;
    }
    bl->SetBrightness((uint8_t)hw);
}

// ---------------- калибровка тача ----------------
// Смещение тапа относительно рисунка (панель тача может физически не совпадать
// с активной зоной дисплея). Настраивается из веб-интерфейса, хранится в NVS.
static std::atomic<int> g_touch_dx{0};
static std::atomic<int> g_touch_dy{0};
static std::atomic<bool> g_touch_flipx{false};
static std::atomic<bool> g_touch_flipy{false};
static std::atomic<uint32_t> g_touch_test_until{0};
static lv_obj_t* g_touch_marker = nullptr;   // перекрестие тест-режима
static std::atomic<bool> g_touch_auto_pending{false};  // ждём тап по перекрестию
static lv_obj_t* g_auto_ring = nullptr;      // кольцо автокалибровки
static lv_obj_t* g_auto_h = nullptr;         // горизонтальная черта
static lv_obj_t* g_auto_v = nullptr;         // вертикальная черта

static void TouchSetCalib(int dx, int dy, bool fx, bool fy) {
    g_touch_dx.store(ClampI(dx, -120, 120));
    g_touch_dy.store(ClampI(dy, -120, 120));
    g_touch_flipx.store(fx);
    g_touch_flipy.store(fy);
}

void LcdUiTouchInitCalib() {
    Settings s("touch", true);
    TouchSetCalib((int)s.GetInt("dx", 0), (int)s.GetInt("dy", 0),
                  s.GetBool("flipx", false), s.GetBool("flipy", false));
}

void LcdUiTouchSaveCalib(int dx, int dy, bool fx, bool fy) {
    Settings s("touch", true);
    s.SetInt("dx", ClampI(dx, -120, 120));
    s.SetInt("dy", ClampI(dy, -120, 120));
    s.SetBool("flipx", fx);
    s.SetBool("flipy", fy);
    TouchSetCalib(dx, dy, fx, fy);
}

void LcdUiTouchGetCalib(int& dx, int& dy, bool& flipx, bool& flipy) {
    dx = g_touch_dx.load();
    dy = g_touch_dy.load();
    flipx = g_touch_flipx.load();
    flipy = g_touch_flipy.load();
}

void LcdUiTouchApplyCalib(int& x, int& y) {
    if (g_touch_flipx.load()) x = kW - 1 - x;
    if (g_touch_flipy.load()) y = kH - 1 - y;
    x = ClampI(x + g_touch_dx.load(), 0, kW - 1);
    y = ClampI(y + g_touch_dy.load(), 0, kH - 1);
}

void LcdUiTouchShowMarker(int x, int y) {
    // вызывается из read_cb LVGL (lock уже взят)
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (now >= g_touch_test_until.load()) {
        if (g_touch_marker != nullptr) {
            lv_obj_del(g_touch_marker);
            g_touch_marker = nullptr;
        }
        return;
    }
    if (g_touch_marker == nullptr) {
        g_touch_marker = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(g_touch_marker);
        lv_obj_set_size(g_touch_marker, 26, 26);
        lv_obj_set_style_border_color(g_touch_marker, Col(0xFFD23F), 0);
        lv_obj_set_style_border_width(g_touch_marker, 2, 0);
        lv_obj_set_style_radius(g_touch_marker, 13, 0);
        lv_obj_set_style_bg_color(g_touch_marker, Col(0xFFD23F), 0);
        lv_obj_set_style_bg_opa(g_touch_marker, LV_OPA_40, 0);
        lv_obj_remove_flag(g_touch_marker, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g_touch_marker, LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_set_pos(g_touch_marker, ClampI(x - 13, 0, kW - 26), ClampI(y - 13, 0, kH - 26));
    lv_obj_move_foreground(g_touch_marker);
}

void LcdUiTouchTest(bool on) {
    g_touch_test_until.store(on ? (uint32_t)(esp_timer_get_time() / 1000) + 15000 : 0);
}

// ---------------- автокалибровка по центру ----------------

static void AutoMarkersDestroy() {
    if (g_auto_h) { lv_obj_del(g_auto_h); g_auto_h = nullptr; }
    if (g_auto_v) { lv_obj_del(g_auto_v); g_auto_v = nullptr; }
    if (g_auto_ring) { lv_obj_del(g_auto_ring); g_auto_ring = nullptr; }
}

void LcdUiTouchAutoStart() {
    g_touch_auto_pending.store(true);
    lvgl_port_lock(3000);
    AutoMarkersDestroy();
    g_auto_ring = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_auto_ring);
    lv_obj_set_size(g_auto_ring, 40, 40);
    lv_obj_set_pos(g_auto_ring, kW / 2 - 20, kH / 2 - 20);
    lv_obj_set_style_radius(g_auto_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_color(g_auto_ring, Col(0xFF3B30), 0);
    lv_obj_set_style_border_width(g_auto_ring, 3, 0);
    lv_obj_set_style_bg_color(g_auto_ring, Col(0x000000), 0);
    lv_obj_set_style_bg_opa(g_auto_ring, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(g_auto_ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g_auto_ring, LV_OBJ_FLAG_SCROLLABLE);

    g_auto_h = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_auto_h);
    lv_obj_set_size(g_auto_h, 70, 3);
    lv_obj_set_pos(g_auto_h, kW / 2 - 35, kH / 2 - 1);
    lv_obj_set_style_bg_color(g_auto_h, Col(0xFF3B30), 0);
    lv_obj_set_style_bg_opa(g_auto_h, LV_OPA_COVER, 0);
    lv_obj_remove_flag(g_auto_h, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g_auto_h, LV_OBJ_FLAG_SCROLLABLE);

    g_auto_v = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_auto_v);
    lv_obj_set_size(g_auto_v, 3, 70);
    lv_obj_set_pos(g_auto_v, kW / 2 - 1, kH / 2 - 35);
    lv_obj_set_style_bg_color(g_auto_v, Col(0xFF3B30), 0);
    lv_obj_set_style_bg_opa(g_auto_v, LV_OPA_COVER, 0);
    lv_obj_remove_flag(g_auto_v, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(g_auto_v, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_move_foreground(g_auto_ring);
    lv_obj_move_foreground(g_auto_h);
    lv_obj_move_foreground(g_auto_v);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "touch auto-calib: waiting for tap in center");
}

bool LcdUiTouchAutoPending() { return g_touch_auto_pending.load(); }

void LcdUiTouchAutoDone(int mx, int my) {
    int dx = ClampI(kW / 2 - mx, -120, 120);
    int dy = ClampI(kH / 2 - my, -120, 120);
    // флипы сбрасываем: тап в центре задают только смещение
    LcdUiTouchSaveCalib(dx, dy, false, false);
    g_touch_auto_pending.store(false);
    lvgl_port_lock(3000);
    AutoMarkersDestroy();
    lvgl_port_unlock();
    ESP_LOGI(TAG, "touch auto-calib done: dx=%d dy=%d", dx, dy);
}

LcdUI& LcdUI::GetInstance() {
    static LcdUI inst;
    return inst;
}

const char* LcdUI::BackgroundName(int preset) {
    static const char* kNames[8] = {"Синий", "Космос", "Фиолет", "Изумруд",
                                    "Закат", "Графит", "Океан", "Рассвет"};
    preset = ClampI(preset, 0, 7);
    return kNames[preset];
}

// ---------------- постройка ----------------

void LcdUI::Start(lv_obj_t* screen, lv_obj_t* emoji_label, lv_obj_t* emoji_image) {
    if (screen_ != nullptr) return;
    screen_ = screen;
    {
        Settings s("face", true);
        bg_preset_ = (uint8_t)ClampI((int)s.GetInt("bg", 0), 0, 7);
    }
    LoadUiPrefs();

    LcdUiTouchInitCalib();
    BuildTaskbar(screen);
    BuildPages(screen);
    FaceEngine::GetInstance().Attach(tiles_[0], emoji_label, emoji_image);
    // «Погода вместо глаз»: если движок подавлен — рисуем анимированную сцену.
    // Сцена создаётся ДО погодной карточки, чтобы карточка (текст погоды)
    // была поверх сцены, а не под её фоном.
    if (FaceEngine::GetInstance().IsSuppressed()) {
        BuildWeatherScene(tiles_[0]);
    }
    BuildEyesPage(tiles_[0]);
    BuildRadioPage(tiles_[1]);
    BuildMusicPage(tiles_[2]);
    BuildSkillPage(tiles_[3]);
    ApplyBackground();
    UpdateDots();

    // Перетаскивание глаз пальцем. SCROLL_CHAIN не глушим: тогда горизонтальный
    // свайп по глазам перехватывается пейджером (страницы листаются), а вертикальный
    // свайп по глазам двигает сами глаза (скролла по вертикали нет).
    lv_obj_t* canvas = FaceEngine::GetInstance().GetCanvas();
    if (canvas != nullptr) {
        lv_obj_add_event_cb(canvas, CanvasEvtCb, LV_EVENT_PRESSED, this);
        lv_obj_add_event_cb(canvas, CanvasEvtCb, LV_EVENT_PRESSING, this);
        lv_obj_add_event_cb(canvas, CanvasEvtCb, LV_EVENT_RELEASED, this);
        lv_obj_add_event_cb(canvas, CanvasEvtCb, LV_EVENT_PRESS_LOST, this);
        lv_obj_add_event_cb(canvas, [](lv_event_t*) { LcdUiTouchMark(); },
                            LV_EVENT_CLICKED, nullptr);
    }

    g_last_activity_ms.store(UiNowMs(), std::memory_order_relaxed);
    timer_ = lv_timer_create(TimerCb, 1000, this);
    state_timer_ = lv_timer_create(StateTimerCb, 300, this);
    TimerCb(timer_);  // мгновенное первое обновление
    SyncClockOverlay();  // заставка «часы + погода» (только когда экран в «сне»)
}

void LcdUI::BuildTaskbar(lv_obj_t* parent) {
    lv_obj_t* tb = lv_obj_create(parent);
    lv_obj_remove_style_all(tb);
    lv_obj_set_size(tb, kW, kTaskbarH);
    lv_obj_set_pos(tb, 0, 0);
    lv_obj_set_style_bg_color(tb, Col(0x0E1520), 0);
    lv_obj_set_style_bg_opa(tb, LV_OPA_COVER, 0);

    lbl_time_ = NewLabel(tb, "--:--", 0xFFFFFF);
    lv_obj_align(lbl_time_, LV_ALIGN_CENTER, 0, 0);

    // Кнопка-будильник справа от часов: круглый циферблат с ушками и
    // стрелками (вектор из LVGL-объектов, без шрифтовых символов). Тап
    // открывает лист «Напоминания» (см. RefreshTasks).
    alarm_icon_ = lv_obj_create(tb);
    lv_obj_remove_style_all(alarm_icon_);
    lv_obj_set_size(alarm_icon_, 20, 20);
    lv_obj_align(alarm_icon_, LV_ALIGN_CENTER, 36, 0);
    lv_obj_set_style_bg_color(alarm_icon_, Col(0x1B2433), 0);
    lv_obj_set_style_bg_opa(alarm_icon_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(alarm_icon_, 6, 0);
    lv_obj_add_flag(alarm_icon_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(alarm_icon_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(alarm_icon_, AlarmIconBtnCb, LV_EVENT_CLICKED, nullptr);
    {
        const uint32_t c = 0xFFD23F;
        auto* body = lv_obj_create(alarm_icon_);
        lv_obj_remove_style_all(body);
        lv_obj_set_size(body, 12, 11);
        lv_obj_set_pos(body, 4, 6);
        lv_obj_set_style_radius(body, 6, 0);
        lv_obj_set_style_border_width(body, 2, 0);
        lv_obj_set_style_border_color(body, Col(c), 0);
        lv_obj_set_style_border_opa(body, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
        auto* ear_l = lv_obj_create(alarm_icon_);
        lv_obj_remove_style_all(ear_l);
        lv_obj_set_size(ear_l, 5, 3);
        lv_obj_set_pos(ear_l, 2, 4);
        lv_obj_set_style_radius(ear_l, 2, 0);
        lv_obj_set_style_bg_color(ear_l, Col(c), 0);
        lv_obj_set_style_bg_opa(ear_l, LV_OPA_COVER, 0);
        auto* ear_r = lv_obj_create(alarm_icon_);
        lv_obj_remove_style_all(ear_r);
        lv_obj_set_size(ear_r, 5, 3);
        lv_obj_set_pos(ear_r, 13, 4);
        lv_obj_set_style_radius(ear_r, 2, 0);
        lv_obj_set_style_bg_color(ear_r, Col(c), 0);
        lv_obj_set_style_bg_opa(ear_r, LV_OPA_COVER, 0);
        auto* hand_v = lv_obj_create(alarm_icon_);
        lv_obj_remove_style_all(hand_v);
        lv_obj_set_size(hand_v, 2, 4);
        lv_obj_set_pos(hand_v, 9, 8);
        lv_obj_set_style_bg_color(hand_v, Col(c), 0);
        lv_obj_set_style_bg_opa(hand_v, LV_OPA_COVER, 0);
        auto* hand_h = lv_obj_create(alarm_icon_);
        lv_obj_remove_style_all(hand_h);
        lv_obj_set_size(hand_h, 3, 2);
        lv_obj_set_pos(hand_h, 10, 11);
        lv_obj_set_style_bg_color(hand_h, Col(c), 0);
        lv_obj_set_style_bg_opa(hand_h, LV_OPA_COVER, 0);
    }
    lv_obj_add_flag(alarm_icon_, LV_OBJ_FLAG_HIDDEN);

    // индикатор состояния ассистента: «Слушаю»/«Говорю» слева от часов
    lbl_state_ = NewLabel(tb, "", 0x2BE864);
    lv_obj_align(lbl_state_, LV_ALIGN_LEFT_MID, 34, 0);
    lv_obj_set_width(lbl_state_, 104);
    lv_label_set_long_mode(lbl_state_, LV_LABEL_LONG_DOT);

    // полоски уровня Wi-Fi
    lv_obj_t* wc = lv_obj_create(tb);
    lv_obj_remove_style_all(wc);
    lv_obj_set_size(wc, 22, 14);
    lv_obj_align(wc, LV_ALIGN_LEFT_MID, 6, 0);
    for (int i = 0; i < 4; ++i) {
        wifi_bars_[i] = lv_obj_create(wc);
        lv_obj_remove_style_all(wifi_bars_[i]);
        lv_obj_set_size(wifi_bars_[i], 4, 4 + i * 3);
        lv_obj_set_pos(wifi_bars_[i], i * 5, 14 - (4 + i * 3));
        lv_obj_set_style_bg_opa(wifi_bars_[i], LV_OPA_20, 0);
    }

    bar_batt_ = lv_bar_create(tb);
    lv_obj_set_size(bar_batt_, 26, 8);
    lv_obj_align(bar_batt_, LV_ALIGN_RIGHT_MID, -46, 0);
    lv_bar_set_range(bar_batt_, 0, 100);
    lv_bar_set_value(bar_batt_, 0, LV_ANIM_OFF);

    lbl_batt_ = NewLabel(tb, "--", 0xFFFFFF);
    lv_obj_align(lbl_batt_, LV_ALIGN_RIGHT_MID, -4, 0);
}

void LcdUI::BuildPages(lv_obj_t* parent) {
    pager_ = lv_obj_create(parent);
    lv_obj_remove_style_all(pager_);
    lv_obj_set_size(pager_, kW, kPageH);
    lv_obj_set_pos(pager_, 0, kTaskbarH);
    lv_obj_set_flex_flow(pager_, LV_FLEX_FLOW_ROW);
    lv_obj_set_scrollbar_mode(pager_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(pager_, LV_DIR_HOR);
    lv_obj_set_scroll_snap_x(pager_, LV_SCROLL_SNAP_CENTER);
#ifdef LV_OBJ_FLAG_SCROLL_ONE
    lv_obj_add_flag(pager_, LV_OBJ_FLAG_SCROLL_ONE);
#endif
    lv_obj_add_event_cb(
        pager_,
        [](lv_event_t* e) {
            auto* ui = static_cast<LcdUI*>(lv_event_get_user_data(e));
            if (!ui) return;
            // страницы могут быть скрыты — позиция считаем по видимым тайлам
            int sx = (int)lv_obj_get_scroll_x(ui->pager_);
            int best = ui->page_, best_d = 0x7FFFFFFF;
            for (int i = 0; i < kPageCount; ++i) {
                if (!ui->tiles_[i] || ui->page_hidden(i)) continue;
                int d = abs((int)lv_obj_get_x(ui->tiles_[i]) - sx);
                if (d < best_d) { best_d = d; best = i; }
            }
            ui->page_ = best;
            ui->UpdateDots();
            if (ui->page_ == 2) SdMusic::GetInstance().ScanAsync();
        },
        LV_EVENT_SCROLL_END, this);

    for (int i = 0; i < kPageCount; ++i) {
        tiles_[i] = lv_obj_create(pager_);
        lv_obj_remove_style_all(tiles_[i]);
        lv_obj_set_size(tiles_[i], kW, kPageH);
        lv_obj_set_scroll_dir(tiles_[i], LV_DIR_HOR);

        dots_[i] = lv_obj_create(parent);
        lv_obj_remove_style_all(dots_[i]);
        lv_obj_set_size(dots_[i], 8, 8);
        lv_obj_set_style_radius(dots_[i], 4, 0);
        lv_obj_set_style_bg_opa(dots_[i], LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(dots_[i], Col(0x556077), 0);
        // центрируем row точек относительно ширины экрана
        lv_obj_align(dots_[i], LV_ALIGN_BOTTOM_MID,
                     (i * 16) - ((kPageCount - 1) * 16) / 2, -kStatusH - 2);
        lv_obj_add_event_cb(dots_[i], DotCb, LV_EVENT_CLICKED, this);
    }

    // сохранённая видимость страниц: скрытые исключаемы из flex-раскладки
    // пейджера (LVGL не laid-ит детей с HIDDEN), точки — только видимые
    LoadUiPrefs();
    int first_vis = -1;
    for (int i = 0; i < kPageCount; ++i) {
        if (!page_on_[i]) {
            lv_obj_add_flag(tiles_[i], LV_OBJ_FLAG_HIDDEN);
        } else if (first_vis < 0) {
            first_vis = i;
        }
    }
    LayoutDots();
    if (first_vis > 0) {
        page_ = first_vis;
        lv_obj_scroll_to_view(tiles_[page_], LV_ANIM_OFF);
    }
}


// ---------------- анимированная погода (страница 0) ----------------

static constexpr int kSceneKindsCount = 7;

// Категория погоды для сцены: 0 ясный день, 1 ясная ночь, 2 облака,
// 3 дождь, 4 снег, 5 гроза, 6 туман
static int SceneKind(int code) {
    if (code == 0) {
        time_t now = time(nullptr);
        struct tm lt; localtime_r(&now, &lt);
        bool night = lt.tm_hour >= 21 || lt.tm_hour < 6;
        return night ? 1 : 0;
    }
    if (code == 45 || code == 48) return 6;
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return 3;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return 4;
    if (code >= 95 && code <= 99) return 5;
    return 2;
}

static const char* SceneDesc(int kind) {
    switch (kind) {
        case 0: return "Ясно";
        case 1: return "Ясная ночь";
        case 2: return "Облачно";
        case 3: return "Дождь";
        case 4: return "Снег";
        case 5: return "Гроза";
        case 6: return "Туман";
    }
    return "";
}

static lv_obj_t* SceneCircle(lv_obj_t* parent, int x, int y, int d, uint32_t color, int opa) {
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, d, d);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(c, Col(color), 0);
    lv_obj_set_style_bg_opa(c, opa, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

// exec-callbacks совместимых сигнатур для lv_anim
static void SceneSetOpaCb(void* var, int32_t v) { lv_obj_set_style_bg_opa((lv_obj_t*)var, v, 0); }
static void SceneSetXCb(void* var, int32_t v) { lv_obj_set_x((lv_obj_t*)var, v); }
static void SceneSetYCb(void* var, int32_t v) { lv_obj_set_y((lv_obj_t*)var, v); }

static void SceneBuildSun(lv_obj_t* area, int cx, int cy) {
    lv_obj_t* halo = SceneCircle(area, cx - 34, cy - 34, 68, SC(0xFFD66B), 90);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, halo);
    lv_anim_set_exec_cb(&a, SceneSetOpaCb);
    lv_anim_set_values(&a, 40, 150);
    lv_anim_set_time(&a, 2200);
    lv_anim_set_playback_time(&a, 2200);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
    SceneCircle(area, cx - 22, cy - 22, 44, SC(0xFFC84D), LV_OPA_COVER);
}

static void SceneBuildMoon(lv_obj_t* area, int cx, int cy) {
    SceneCircle(area, cx - 20, cy - 20, 40, SC(0xEAEFF7), LV_OPA_COVER);
    // «тень» — серп: на белом фоне вырезной круг должен совпадать с обоями
    SceneCircle(area, cx - 4, cy - 30, 34, g_scene_dark ? 0x1B2436 : kNoWallBg, LV_OPA_COVER);
}

static void SceneBuildCloud(lv_obj_t* area, int cx, int cy, uint32_t color, int opa) {
    lv_obj_t* cl = lv_obj_create(area);
    lv_obj_remove_style_all(cl);
    lv_obj_set_size(cl, 120, 70);
    lv_obj_set_pos(cl, cx - 60, cy - 40);
    lv_obj_remove_flag(cl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cl, LV_OBJ_FLAG_SCROLLABLE);
    SceneCircle(cl, 14, 18, 36, color, opa);
    SceneCircle(cl, 40, 6, 46, color, opa);
    SceneCircle(cl, 68, 20, 34, color, opa);
    lv_obj_t* base = lv_obj_create(cl);
    lv_obj_remove_style_all(base);
    lv_obj_set_size(base, 88, 30);
    lv_obj_set_pos(base, 12, 34);
    lv_obj_set_style_radius(base, 15, 0);
    lv_obj_set_style_bg_color(base, Col(color), 0);
    lv_obj_set_style_bg_opa(base, opa, 0);
    lv_obj_remove_flag(base, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(base, LV_OBJ_FLAG_SCROLLABLE);
    lv_anim_t m;
    lv_anim_init(&m);
    lv_anim_set_var(&m, cl);
    lv_anim_set_exec_cb(&m, SceneSetXCb);
    lv_anim_set_values(&m, cx - 60, cx - 48);
    lv_anim_set_time(&m, 4200);
    lv_anim_set_playback_time(&m, 4200);
    lv_anim_set_repeat_count(&m, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&m);
}

static void SceneBuildFalling(lv_obj_t* area, bool snow) {
    int cx = 160, top = 88, bottom = 142;
    for (int i = 0; i < (snow ? 8 : 6); ++i) {
        int x = cx - 80 + i * 26 + (i % 3) * 7;
        lv_obj_t* d;
        if (snow) {
            d = SceneCircle(area, x - 2, top, 5, SC(0xF2F7FF), LV_OPA_COVER);
        } else {
            d = lv_obj_create(area);
            lv_obj_remove_style_all(d);
            lv_obj_set_size(d, 2, 12);
            lv_obj_set_pos(d, x, top);
            lv_obj_set_style_radius(d, 2, 0);
            lv_obj_set_style_bg_color(d, Col(SC(0x7FD3FF)), 0);
            lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(d, LV_OBJ_FLAG_SCROLLABLE);
        }
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, d);
        lv_anim_set_exec_cb(&a, SceneSetYCb);
        lv_anim_set_values(&a, top, bottom);
        lv_anim_set_time(&a, snow ? 3200 + (i % 4) * 700 : 900 + (i % 4) * 250);
        lv_anim_set_delay(&a, i * (snow ? 900 : 220));
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
        if (!snow) {
            lv_anim_t f;
            lv_anim_init(&f);
            lv_anim_set_var(&f, d);
            lv_anim_set_exec_cb(&f, SceneSetOpaCb);
            lv_anim_set_values(&f, LV_OPA_COVER, LV_OPA_TRANSP);
            lv_anim_set_time(&f, 900 + (i % 4) * 250);
            lv_anim_set_delay(&f, i * 220);
            lv_anim_set_repeat_count(&f, LV_ANIM_REPEAT_INFINITE);
            lv_anim_start(&f);
        }
    }
}

static void SceneBuildStars(lv_obj_t* area) {
    static const int xs[7] = {34, 78, 128, 196, 236, 282, 308};
    static const int ys[7] = {12, 34, 8, 40, 16, 36, 10};
    for (int i = 0; i < 7; ++i) {
        lv_obj_t* s = SceneCircle(area, xs[i], ys[i], 4, SC(0xFFFFFF), 200);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s);
        lv_anim_set_exec_cb(&a, SceneSetOpaCb);
        lv_anim_set_values(&a, 40, 230);
        lv_anim_set_time(&a, 1200 + (i % 3) * 700);
        lv_anim_set_playback_time(&a, 1200 + (i % 3) * 700);
        lv_anim_set_delay(&a, i * 260);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    }
}

static void SceneBuildBolt(lv_obj_t* area) {
    lv_obj_t* b = lv_obj_create(area);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, 5, 34);
    lv_obj_set_pos(b, 176, 78);
    lv_obj_set_style_bg_color(b, Col(SC(0xFFD23F)), 0);
    lv_obj_set_style_radius(b, 2, 0);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, b);
    lv_anim_set_exec_cb(&a, SceneSetOpaCb);
    lv_anim_set_values(&a, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_time(&a, 140);
    lv_anim_set_delay(&a, 1800 + (uint32_t)(esp_timer_get_time() % 2000));
    lv_anim_set_playback_time(&a, 240);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

static const uint32_t kSceneBg[kSceneKindsCount][2] = {
    {0x14243E, 0x2C4F7C},  // ясный день
    {0x060B18, 0x14243E},  // ясная ночь
    {0x101A28, 0x25313F},  // облака
    {0x0B1420, 0x1E3448},  // дождь
    {0x141E2C, 0x2A3444},  // снег
    {0x080614, 0x241A34},  // гроза
    {0x1A1E24, 0x2E3238},  // туман
};

void LcdUI::BuildWeatherScene(lv_obj_t* tile) {
    if (scene_area_ != nullptr) return;
    scene_area_ = lv_obj_create(tile);
    lv_obj_remove_style_all(scene_area_);
    lv_obj_set_size(scene_area_, kW, kPageH);
    lv_obj_set_pos(scene_area_, 0, 0);
    lv_obj_remove_flag(scene_area_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(scene_area_, LV_OBJ_FLAG_SCROLLABLE);

    lbl_big_clock_ = NewLabel(scene_area_, "", 0xFFFFFF);
    lv_obj_align(lbl_big_clock_, LV_ALIGN_TOP_MID, 0, 8);
#if LV_FONT_MONTSERRAT_28
    lv_obj_set_style_text_font(lbl_big_clock_, &lv_font_montserrat_28, 0);
#endif

    // Подпись над сценой — НАЗВАНИЕ ГОРОДА (условие погоды и так видно в
    // карточке и по самой сцене). Длинные названия режем многоточием, чтобы
    // строка всегда оставалась однострочной и не сдвигала сцену.
    lbl_scene_desc_ = NewLabel(scene_area_, "", 0xBFC9D9);
    lv_obj_align(lbl_scene_desc_, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_set_width(lbl_scene_desc_, kW - 24);
    lv_label_set_long_mode(lbl_scene_desc_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(lbl_scene_desc_, LV_TEXT_ALIGN_CENTER, 0);

    scene_kind_ = -1;
    RebuildScene(SceneKind(Weather::GetInstance().Get().code));
    // Карточка погоды создана раньше сцены в tile — поднимаем её поверх.
    if (weather_card_ != nullptr) lv_obj_move_foreground(weather_card_);
}

void LcdUI::RebuildScene(int kind) {
    if (scene_area_ == nullptr) return;
    kind = ClampI(kind, 0, kSceneKindsCount - 1);
    if (kind == scene_kind_) return;
    scene_kind_ = kind;
    g_scene_dark = wall_on_;

    // очистить анимированный слой (часы и подпись — отдельные дети, их сохраняем)
    while (true) {
        bool found = false;
        uint32_t cnt = lv_obj_get_child_cnt(scene_area_);
        for (uint32_t i = 0; i < cnt; ++i) {
            lv_obj_t* ch = lv_obj_get_child(scene_area_, i);
            if (ch != lbl_big_clock_ && ch != lbl_scene_desc_) {
                lv_obj_del(ch);
                found = true;
                break;
            }
        }
        if (!found) break;
    }

    // На белых обоях фон сцены прозрачный, а светлые цвета сцен затемняются
    // (SC). В режиме градиента (wall_on_) все значения — исходные.
    lv_obj_set_style_bg_color(scene_area_, Col(kSceneBg[kind][0]), 0);
    lv_obj_set_style_bg_grad_color(scene_area_, Col(kSceneBg[kind][1]), 0);
    lv_obj_set_style_bg_opa(scene_area_, wall_on_ ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    if (lbl_big_clock_) lv_obj_set_style_text_color(lbl_big_clock_, Col(FgText()), 0);
    if (lbl_scene_desc_) {
        // тон подписи — общий с остальными адаптивными надписями (белый под
        // градиентом, тёмный на белых обоях)
        lv_obj_set_style_text_color(lbl_scene_desc_, Col(FgText()), 0);
        std::string city = Weather::GetInstance().GetCity();
        const char* text = city.empty() ? SceneDesc(kind) : city.c_str();
        lv_label_set_text(lbl_scene_desc_, text);
        scene_city_ = text;
    }

    switch (kind) {
        case 0: SceneBuildSun(scene_area_, 160, 104); break;
        case 1:
            // на белом фоне белые звёзды невидимы, а серые «звёзды» — мусор
            if (wall_on_) SceneBuildStars(scene_area_);
            SceneBuildMoon(scene_area_, 160, 100);
            break;
        case 2: SceneBuildCloud(scene_area_, 150, 86, SC(0xC7D2E2), 210); break;
        case 3: SceneBuildCloud(scene_area_, 150, 74, SC(0x9FB0C6), 220);
                SceneBuildFalling(scene_area_, false); break;
        case 4: SceneBuildCloud(scene_area_, 150, 74, SC(0xB9C4D4), 210);
                SceneBuildFalling(scene_area_, true); break;
        case 5: SceneBuildCloud(scene_area_, 150, 74, SC(0x6C7686), 230);
                SceneBuildFalling(scene_area_, false); SceneBuildBolt(scene_area_); break;
        case 6: SceneBuildCloud(scene_area_, 150, 74, SC(0x8A93A0), 140);
                SceneBuildFalling(scene_area_, false); break;
    }
    // Карточка погоды всегда поверх анимированной сцены (независимо от того,
    // кто из них создан позже / сколько детей добавлено в сцену).
    if (weather_card_ != nullptr) lv_obj_move_foreground(weather_card_);
}

void LcdUI::SetFaceSuppressed(bool on) {
    FaceEngine::GetInstance().SetSuppressed(on);
    lvgl_port_lock(3000);
    if (on) {
        if (scene_area_ == nullptr && tiles_[0] != nullptr) BuildWeatherScene(tiles_[0]);
        // карточка создаётся раньше scene_area_ в child-листе tile[0]; без
        // move_foreground облако/солнце рисуются поверх её текста
        if (weather_card_ != nullptr) lv_obj_move_foreground(weather_card_);
    } else if (scene_area_ != nullptr) {
        // удаляем сцену целиком, чтобы от «шва» с фоном не оставалось полосок
        lv_obj_del(scene_area_);
        scene_area_ = nullptr;
        lbl_big_clock_ = nullptr;
        lbl_scene_desc_ = nullptr;
        scene_kind_ = -1;
    }
    SyncWeatherCardVisibility();
    lvgl_port_unlock();
}

void LcdUI::SyncWeatherCardVisibility() {
    if (weather_card_ == nullptr) return;
    // Карточка живёт НАД сценой: scene_area_ перекрывает её по z-order, но
    // lv_obj_move_foreground (в SetFaceSuppressed) поднимает карточку поверх
    // детей сцены, поэтому погода читается и при анимированной сцене, и без неё.
    if (weather_on_) lv_obj_clear_flag(weather_card_, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(weather_card_, LV_OBJ_FLAG_HIDDEN);
}


void LcdUI::BuildEyesPage(lv_obj_t* tile) {
    // Погода на полупрозрачной тёмной подложке: читаемо на любом фоне
    // и всегда поверх глаз.
    weather_card_ = lv_obj_create(tile);
    lv_obj_remove_style_all(weather_card_);
    // 62 px = две строки (текущая + мин/макс/влажн.) шрифтом ~20 px без
    // обрезки по вертикали + поля. Третья строка (город) в карточку не
    // ставим — она упиралась в глаза сверху и резалась.
    lv_obj_set_size(weather_card_, kW - 16, 62);
    // на белых обоях карточка прозрачная и поднята над плашкой ассистента
    // (детали — в ApplyFgPalette); на градиенте — исходные -3 / OPA_60
    lv_obj_align(weather_card_, LV_ALIGN_BOTTOM_MID, 0, wall_on_ ? -3 : -19);
    lv_obj_set_style_bg_color(weather_card_, Col(0x0A0E14), 0);
    lv_obj_set_style_bg_opa(weather_card_, wall_on_ ? LV_OPA_60 : LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(weather_card_, 10, 0);
    lv_obj_add_event_cb(weather_card_, [](lv_event_t*) { LcdUiTouchMark(); },
                        LV_EVENT_CLICKED, nullptr);

    lbl_weather_ = lv_label_create(weather_card_);
    lv_obj_set_style_text_color(lbl_weather_, Col(FgText()), 0);
    lv_obj_set_style_text_align(lbl_weather_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lbl_weather_, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl_weather_, kW - 32);
    lv_obj_set_style_text_line_space(lbl_weather_, -2, 0);
    lv_label_set_text(lbl_weather_, "");
    lv_obj_center(lbl_weather_);

    SyncWeatherCardVisibility();  // учтёт настройку weather_on_
}

void LcdUI::BuildRadioPage(lv_obj_t* tile) {
    lv_obj_t* title = NewLabel(tile, "РАДИО", 0x8A93A6);
    lv_obj_set_pos(title, 8, 6);

    // станция — крупно и по центру, как в плейере
    lbl_radio_state_ = NewLabel(tile, "Остановлено", FgText());
    lv_obj_set_pos(lbl_radio_state_, 8, 34);
    lv_obj_set_width(lbl_radio_state_, kW - 16);
    lv_label_set_long_mode(lbl_radio_state_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(lbl_radio_state_, LV_TEXT_ALIGN_CENTER, 0);

    // крупные кнопки по центру (Winamp-стиль): предыдущая / старт-стоп / следующая
    lv_obj_t* btn_prev = NewBtn(tile, "<", 60, 40, RadioPrevCb);
    lv_obj_set_pos(btn_prev, 40, 70);
    btn_radio_play_ = NewBtn(tile, "PLAY", 104, 40, RadioPlayCb);
    lv_obj_set_pos(btn_radio_play_, 108, 70);
    lv_obj_t* btn_next = NewBtn(tile, ">", 60, 40, RadioNextCb);
    lv_obj_set_pos(btn_next, 220, 70);

    // громкость — общий уровень для радио и музыки
    slider_radio_vol_ = NewSlider(tile, 32, 132, kW - 64, 0, 100, 80, RadioVolCb);
}

// ---------------- страница скиллов ----------------
// Кнопки запускают серверные быстрые скиллы (xiaozhi-server) так же, как это
// делает голос: фраза уходит на сервер «распознанной». Фразы совпадают с
// роутингом моста fast_skills_bridge (волна/музыка/сказки/погода/новости,
// «стоп» — кросс-стоп всех играющих скиллов). «Радио» здесь намеренно нет:
// серверный скилл запускает первую попавшуюся станцию radio-browser.
static const SkillDef kSkills[] = {
    {"Волна",    "включи мою волну"},
    {"Музыка",   "включи музыку"},
    {"Сказки",   "расскажи сказку"},
    {"Погода",   "какая погода"},
    {"Новости",  "новости"},
    // фраза «стоп» живёт в SkillLauncher::StopAll() — здесь только подпись
    {"Стоп",     ""},
};

void LcdUI::SkillBtnCb(lv_event_t* e) {
    lv_obj_t* btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (!btn) return;
    LcdUiTouchMark();  // не дублируем штатную реакцию платы на тап
    if (auto* def = static_cast<const SkillDef*>(lv_obj_get_user_data(btn))) {
        // «Стоп» — отдельный путь: фраза кросс-стопа в SkillLauncher::StopAll()
        if (strcmp(def->label, "Стоп") == 0) {
            g_wave_session.store(false);  // снимаем и оверлей «Волны»
            g_wave_wanted.store(false);
            g_music_menu_wanted.store(false);
            // панель может быть свёрнута (X) и не дойти до сброса в RefreshWave
            WaveCoverCancel();
            if (LocalMusicActive()) {
                LocalMusicStop();
            } else {
                SkillLauncher::StopAll();
            }
            return;
        }
        // «Музыка» — меню на устройстве (категории/треки), без голосовой фразы.
        if (strcmp(def->label, "Музыка") == 0) {
            g_wave_wanted.store(false);  // оверлей «Волны» не перекрывает меню
            g_music_menu_wanted.store(true);
            return;
        }
        if (strcmp(def->label, "Волна") == 0) {
            g_music_menu_wanted.store(false);
            g_wave_session.store(true);
            g_wave_wanted.store(true);
            LocalMusicStartWave();
            return;
        }
        // Прочие скиллы (сказки/погода/новости): локальная музыка уступает.
        if (LocalMusicActive()) LocalMusicStop();
        SkillLauncher::Launch(*def);
    }
}

// число кнопок скиллов (статический список выше)
int LcdUI::SkillCount() { return (int)(sizeof(kSkills) / sizeof(kSkills[0])); }

void LcdUI::BuildSkillPage(lv_obj_t* tile) {
    // перестроение (live-обновление из веба): снимаем прежних детей
    while (lv_obj_get_child_cnt(tile) > 0) {
        lv_obj_del(lv_obj_get_child(tile, 0));
    }
    LoadUiPrefs();

    lv_obj_t* title = NewLabel(tile, "СКИЛЛЫ", 0xCBA24A);
    lv_obj_set_pos(title, 8, 6);

    const int cols = 3;
    const int bw = 94, bh = 42, gx = 11, gy = 6;
    const int x0 = (kW - (cols * bw + (cols - 1) * gx)) / 2;
    const int y0 = 30;
    // строим только видимые кнопки компактной сеткой
    int vis[8], n = 0;
    const int total = (int)(sizeof(kSkills) / sizeof(kSkills[0]));
    for (int i = 0; i < total; ++i) {
        if (skill_on_[i]) vis[n++] = i;
    }
    const int rows = (n + cols - 1) / cols;
    for (int j = 0; j < n; ++j) {
        int i = vis[j];
        int r = j / cols, c = j % cols;
        lv_obj_t* b = NewBtn(tile, kSkills[i].label, bw, bh, SkillBtnCb);
        lv_obj_set_user_data(b, (void*)&kSkills[i]);
        lv_obj_set_pos(b, x0 + c * (bw + gx), y0 + r * (bh + gy));
        // «Стоп» — красная, чтобы не перепутать с запуском
        if (strcmp(kSkills[i].label, "Стоп") == 0) {
            lv_obj_set_style_bg_color(b, Col(0x8A2A2A), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
        }
    }
    // Подложка-подсказка внизу: кнопки дублируют голосовые команды
    lv_obj_t* hint = NewLabel(tile, "кнопки = голосовые команды", 0x6B7488);
    int last_row_bottom = y0 + ((rows > 0 ? rows : 1) - 1) * (bh + gy) + bh;
    lv_obj_set_pos(hint, x0, last_row_bottom + 4);
}

// ---------------- меню «Музыка» (lv_layer_top) ----------------
// Корень — 4 категории (Жанры / Лента / Рекомендуемые / Из лайков). Жанры
// запрашивают список жанров (/music/tracks?section=genres), затем треки
// genre:<id>; остальные — сразу треки раздела. Список прокручиваемый, выбор
// трека уходит служебной командой __xz_music__:play:<section>|<track_id>.
void LcdUI::MusicCloseBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    g_music_menu_wanted.store(false);
}

void LcdUI::MusicBackBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    LcdUI::GetInstance().ShowMusicRoot();
}

void LcdUI::MusicRowBtnCb(lv_event_t* e) {
    lv_obj_t* btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (!btn) return;
    LcdUiTouchMark();
    auto& ui = LcdUI::GetInstance();
    uintptr_t v = (uintptr_t)lv_obj_get_user_data(btn);
    if (v == 0 || v > ui.music_items_.size()) return;
    const MusicMenuEntry item = ui.music_items_[v - 1];  // копия: список перестроится
    if (ui.music_view_ == 0) {
        if (item.id == "genres") {
            ui.RequestMusicSection("genres", "Жанры");
        } else if (item.id == "feed") {
            ui.RequestMusicSection("feed", "Лента");
        } else if (item.id == "recommended") {
            ui.RequestMusicSection("recommended", "Рекомендуемые");
        } else if (item.id == "likes") {
            ui.RequestMusicSection("likes", "Из лайков");
        }
    } else if (ui.music_view_ == 1) {
        ui.RequestMusicSection("genre:" + item.id, item.title.c_str());
    } else if (ui.music_view_ == 2) {
        // Локальное воспроизведение на устройстве (RadioPlayer), как радио.
        // Меню закрываем, оверлей «Волны» показывает заголовок/обложку.
        g_music_menu_wanted.store(false);
        WaveCoverCancel();  // старый запрос обложки больше не нужен
        g_wave_session.store(true);
        g_wave_wanted.store(true);
        LocalMusicPlay(ui.music_section_, item.id);
    }
}

void LcdUI::RenderMusicRows() {
    if (music_list_ == nullptr) return;
    while (lv_obj_get_child_cnt(music_list_) > 0) {
        lv_obj_del(lv_obj_get_child(music_list_, 0));
    }
    if (music_items_.empty()) {
        const char* txt = music_pending_ ? "Загрузка..."
                                         : (music_error_ ? "Не удалось загрузить" : "Пусто");
        lv_obj_t* l = NewLabel(music_list_, txt, 0x8A94A8);
        lv_obj_set_width(l, kW - 32);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        return;
    }
    const lv_font_t* f = UiFontCopy();
    // Высота строки меню по метрике шрифта (noto_sans 20 -> line_height ~26):
    // фиксированная высота 28 px меньше строки текста, из-за чего заголовки
    // переносились на вторую строку и наезжали на соседние кнопки.
    int line_h = (f != nullptr && f->line_height > 0) ? (int)f->line_height : 26;
    int row_h = line_h + 10;
    if (row_h < 32) row_h = 32;
    if (row_h > 44) row_h = 44;
    const int label_w = (kW - 32) - 16;  // кнопка минус pad_hor 8*2
    for (size_t i = 0; i < music_items_.size(); ++i) {
        lv_obj_t* b = lv_button_create(music_list_);
        lv_obj_set_size(b, kW - 32, row_h);
        lv_obj_set_style_pad_hor(b, 8, 0);
        lv_obj_set_style_pad_ver(b, 0, 0);
        lv_obj_set_style_bg_color(b, Col(0x1B2433), 0);
        lv_obj_set_style_radius(b, 6, 0);
        lv_obj_t* l = lv_label_create(b);
        if (f != nullptr) lv_obj_set_style_text_font(l, f, 0);
        lv_obj_set_style_text_color(l, Col(0xDCE6F5), 0);
        lv_obj_set_width(l, label_w);
        // Одна строка: высота ровно в одну строку шрифта + LONG_DOT режет
        // хвост многоточием (при авто-высоте DOT переносил текст на 2 строки).
        lv_obj_set_height(l, line_h);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        lv_label_set_text(l, music_items_[i].title.c_str());
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_user_data(b, (void*)(uintptr_t)(i + 1));
        lv_obj_add_event_cb(b, MusicRowBtnCb, LV_EVENT_CLICKED, nullptr);
    }
}

void LcdUI::ShowMusicRoot() {
    music_view_ = 0;
    music_pending_ = false;
    music_error_ = false;
    music_section_.clear();
    music_items_.clear();
    music_items_.push_back({"genres", "Жанры"});
    music_items_.push_back({"feed", "Лента"});
    music_items_.push_back({"recommended", "Рекомендуемые"});
    music_items_.push_back({"likes", "Из лайков"});
    if (music_title_ != nullptr) lv_label_set_text(music_title_, "МУЗЫКА");
    if (music_back_ != nullptr) lv_obj_add_flag(music_back_, LV_OBJ_FLAG_HIDDEN);
    // Перерисовку откладываем до StateTimerCb: колбэк кнопки ещё выполняется.
    music_rebuild_ = true;
}

void LcdUI::RequestMusicSection(const std::string& section, const char* title) {
    music_pending_ = true;
    music_error_ = false;
    music_pending_section_ = section;
    music_section_ = section;
    music_items_.clear();
    if (music_title_ != nullptr && title != nullptr) lv_label_set_text(music_title_, title);
    if (music_back_ != nullptr) lv_obj_remove_flag(music_back_, LV_OBJ_FLAG_HIDDEN);
    // Не удаляем кнопку-источник события внутри её колбэка: список
    // перерисует StateTimerCb (RefreshMusicMenu) по флагу.
    music_rebuild_ = true;
    MusicMenuRequestTracks(section);
}

void LcdUI::BuildMusicMenu() {
    music_panel_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(music_panel_);
    lv_obj_set_size(music_panel_, kW, kH);
    lv_obj_set_pos(music_panel_, 0, 0);
    lv_obj_set_style_bg_color(music_panel_, Col(0x070A10), 0);
    lv_obj_set_style_bg_opa(music_panel_, LV_OPA_COVER, 0);
    lv_obj_add_flag(music_panel_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(music_panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(music_panel_, [](lv_event_t*) { LcdUiTouchMark(); },
                        LV_EVENT_CLICKED, nullptr);
    const lv_font_t* f = UiFontCopy();
    if (f != nullptr) lv_obj_set_style_text_font(music_panel_, f, 0);

    music_title_ = NewLabel(music_panel_, "МУЗЫКА", 0xCBA24A);
    lv_obj_set_pos(music_title_, 8, 6);
    lv_obj_set_width(music_title_, kW - 52);
    if (f != nullptr && f->line_height > 0)
        lv_obj_set_height(music_title_, (int)f->line_height);
    lv_label_set_long_mode(music_title_, LV_LABEL_LONG_DOT);

    lv_obj_t* close = NewBtn(music_panel_, "X", 28, 24, MusicCloseBtnCb);
    lv_obj_set_pos(close, kW - 34, 2);

    music_back_ = NewBtn(music_panel_, "Назад", 56, 24, MusicBackBtnCb);
    lv_obj_set_pos(music_back_, 6, 32);
    lv_obj_add_flag(music_back_, LV_OBJ_FLAG_HIDDEN);

    music_list_ = lv_obj_create(music_panel_);
    lv_obj_remove_style_all(music_list_);
    lv_obj_set_pos(music_list_, 6, 60);
    lv_obj_set_size(music_list_, kW - 12, kH - 66);
    lv_obj_set_style_bg_opa(music_list_, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(music_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(music_list_, 4, 0);
    lv_obj_set_style_pad_all(music_list_, 2, 0);
    lv_obj_add_flag(music_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(music_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(music_list_, LV_SCROLLBAR_MODE_AUTO);

    ShowMusicRoot();
    // BuildMusicMenu вызван из таймера — рисуем список сразу.
    music_rebuild_ = false;
    RenderMusicRows();
}

void LcdUI::DestroyMusicMenu() {
    if (music_panel_ != nullptr) {
        lv_obj_del(music_panel_);
        music_panel_ = nullptr;
    }
    music_title_ = nullptr;
    music_list_ = nullptr;
    music_back_ = nullptr;
    music_items_.clear();
    music_pending_ = false;
    music_error_ = false;
    music_rebuild_ = false;
    music_pending_section_.clear();
    music_section_.clear();
}

// Единственный владелец LVGL-объектов меню — StateTimerCb (lock уже взят).
void LcdUI::RefreshMusicMenu() {
    // На заставке «часы и погода» меню не показываем (оверлей поверх всего).
    if (LcdUiIsSleeping()) {
        if (music_panel_ != nullptr) DestroyMusicMenu();
        return;
    }
    const bool want = g_music_menu_wanted.load(std::memory_order_relaxed);
    if (music_panel_ == nullptr) {
        if (want) BuildMusicMenu();
        return;
    }
    if (!want) {
        DestroyMusicMenu();
        return;
    }
    if (music_rebuild_) {
        music_rebuild_ = false;
        RenderMusicRows();
    }
    MusicMenuResult res;
    if (!MusicMenuTake(res)) return;
    if (res.categories) return;  // корень статический (эндпоинт для совместимости)
    if (!music_pending_ || res.section != music_pending_section_) return;
    music_pending_ = false;
    music_error_ = !res.ok;
    if (res.ok) {
        music_view_ = res.genres ? 1 : 2;
        music_section_ = res.section;
        music_items_ = std::move(res.items);
    } else {
        music_items_.clear();
    }
    RenderMusicRows();
}

// ---------------- лист «Напоминания» (lv_layer_top) ----------------
// Открывается тапом по кнопке-будильнику в таскбаре. Список активных задач:
// «OK» отмечает выполненной, «X» удаляет. Сетевые действия ставит в очередь
// для фонового таска face_web (LcdUiTakeTaskAction), он же обновляет список
// через LcdUiSetTasks. LVGL-объекты трогает только StateTimerCb.
static std::string TaskWhenText(long long ts) {
    if (ts <= 0) return "";
    time_t tt = (time_t)ts;
    struct tm lt;
    localtime_r(&tt, &lt);
    char b[32];
    strftime(b, sizeof(b), "%d.%m %H:%M", &lt);
    return std::string(b);
}

static const char* TaskRepeatLabel(const std::string& r) {
    if (r == "daily") return "каждый день";
    if (r == "weekdays") return "по будням";
    if (r == "weekly") return "каждую неделю";
    if (r == "monthly") return "каждый месяц";
    return "";
}

void LcdUI::AlarmIconBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    g_tasks_panel_wanted.store(true, std::memory_order_relaxed);
    LcdUiRequestTasksRefresh();
}

void LcdUI::TasksCloseBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    g_tasks_panel_wanted.store(false, std::memory_order_relaxed);
}

void LcdUI::TasksDoneBtnCb(lv_event_t* e) {
    lv_obj_t* btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (!btn) return;
    LcdUiTouchMark();
    auto& ui = LcdUI::GetInstance();
    uintptr_t v = (uintptr_t)lv_obj_get_user_data(btn);
    if (v == 0 || v > ui.tasks_items_.size()) return;
    TasksPushAction("done", ui.tasks_items_[v - 1].id);
}

void LcdUI::TasksDeleteBtnCb(lv_event_t* e) {
    lv_obj_t* btn = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (!btn) return;
    LcdUiTouchMark();
    auto& ui = LcdUI::GetInstance();
    uintptr_t v = (uintptr_t)lv_obj_get_user_data(btn);
    if (v == 0 || v > ui.tasks_items_.size()) return;
    TasksPushAction("delete", ui.tasks_items_[v - 1].id);
}

void LcdUI::RenderTasksRows() {
    if (tasks_list_ == nullptr) return;
    while (lv_obj_get_child_cnt(tasks_list_) > 0) {
        lv_obj_del(lv_obj_get_child(tasks_list_, 0));
    }
    tasks_items_ = TasksSnapshotItems();
    const lv_font_t* f = UiFontCopy();
    if (tasks_items_.empty()) {
        lv_obj_t* l = NewLabel(tasks_list_, "Нет активных напоминаний", 0x8A94A8);
        lv_obj_set_width(l, kW - 32);
        if (f != nullptr) lv_obj_set_style_text_font(l, f, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        return;
    }
    int line_h = (f != nullptr && f->line_height > 0) ? (int)f->line_height : 24;
    int row_h = line_h * 2 + 14;
    if (row_h < 46) row_h = 46;
    if (row_h > 76) row_h = 76;
    const int row_w = kW - 16;
    const int btn_w = 34;
    const int btn_h = 26;
    const int text_w = row_w - 12 - btn_w * 2 - 8;
    if (text_w < 60) return;
    for (size_t i = 0; i < tasks_items_.size(); ++i) {
        const LcdTaskItem& it = tasks_items_[i];
        lv_obj_t* row = lv_obj_create(tasks_list_);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, row_w, row_h);
        lv_obj_set_style_bg_color(row, Col(0x1B2433), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* t = NewLabel(row, it.title.c_str(), 0xDCE6F5);
        if (f != nullptr) lv_obj_set_style_text_font(t, f, 0);
        lv_obj_set_pos(t, 8, 4);
        lv_obj_set_size(t, text_w, line_h);
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);

        std::string sub = TaskWhenText(it.when);
        const char* rep = TaskRepeatLabel(it.repeat);
        if (rep != nullptr && rep[0] != '\0') {
            if (!sub.empty()) sub += " · ";
            sub += rep;
        } else if (it.announced) {
            if (!sub.empty()) sub += " · ";
            sub += "прозвучало";
        }
        if (!sub.empty()) {
            lv_obj_t* s = NewLabel(row, sub.c_str(), 0x8A94A8);
            if (f != nullptr) lv_obj_set_style_text_font(s, f, 0);
            lv_obj_set_pos(s, 8, 4 + line_h);
            lv_obj_set_size(s, text_w, line_h);
            lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
        }

        lv_obj_t* ok = NewBtn(row, "OK", btn_w, btn_h, TasksDoneBtnCb);
        lv_obj_set_pos(ok, row_w - 8 - btn_w * 2 - 4, (row_h - btn_h) / 2);
        lv_obj_set_style_bg_color(ok, Col(0x2E7D32), 0);
        lv_obj_set_user_data(ok, (void*)(uintptr_t)(i + 1));
        lv_obj_t* del = NewBtn(row, "X", btn_w, btn_h, TasksDeleteBtnCb);
        lv_obj_set_pos(del, row_w - 8 - btn_w, (row_h - btn_h) / 2);
        lv_obj_set_style_bg_color(del, Col(0x8A2A2A), 0);
        lv_obj_set_user_data(del, (void*)(uintptr_t)(i + 1));
    }
}

void LcdUI::BuildTasksPanel() {
    tasks_panel_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(tasks_panel_);
    lv_obj_set_size(tasks_panel_, kW, kH);
    lv_obj_set_pos(tasks_panel_, 0, 0);
    lv_obj_set_style_bg_color(tasks_panel_, Col(0x070A10), 0);
    lv_obj_set_style_bg_opa(tasks_panel_, LV_OPA_COVER, 0);
    lv_obj_add_flag(tasks_panel_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(tasks_panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(tasks_panel_, [](lv_event_t*) { LcdUiTouchMark(); },
                        LV_EVENT_CLICKED, nullptr);
    const lv_font_t* f = UiFontCopy();
    if (f != nullptr) lv_obj_set_style_text_font(tasks_panel_, f, 0);

    tasks_title_ = NewLabel(tasks_panel_, "Напоминания", 0xFFD23F);
    lv_obj_set_pos(tasks_title_, 8, 6);
    lv_obj_set_width(tasks_title_, kW - 52);
    if (f != nullptr && f->line_height > 0)
        lv_obj_set_height(tasks_title_, (int)f->line_height);
    lv_label_set_long_mode(tasks_title_, LV_LABEL_LONG_DOT);

    lv_obj_t* close = NewBtn(tasks_panel_, "X", 28, 24, TasksCloseBtnCb);
    lv_obj_set_pos(close, kW - 34, 2);

    tasks_list_ = lv_obj_create(tasks_panel_);
    lv_obj_remove_style_all(tasks_list_);
    lv_obj_set_pos(tasks_list_, 6, 34);
    lv_obj_set_size(tasks_list_, kW - 12, kH - 40);
    lv_obj_set_style_bg_opa(tasks_list_, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(tasks_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(tasks_list_, 4, 0);
    lv_obj_set_style_pad_all(tasks_list_, 2, 0);
    lv_obj_add_flag(tasks_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(tasks_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(tasks_list_, LV_SCROLLBAR_MODE_AUTO);

    tasks_seen_version_ = TasksSnapshotVersion();
    tasks_rebuild_ = false;
    RenderTasksRows();
}

void LcdUI::DestroyTasksPanel() {
    if (tasks_panel_ != nullptr) {
        lv_obj_del(tasks_panel_);
        tasks_panel_ = nullptr;
    }
    tasks_title_ = nullptr;
    tasks_list_ = nullptr;
    tasks_items_.clear();
    tasks_rebuild_ = false;
}

void LcdUI::RefreshTasks() {
    const bool sleeping = LcdUiIsSleeping();
    const bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    const bool want = g_tasks_panel_wanted.load(std::memory_order_relaxed) &&
                      !sleeping && idle;
    if (tasks_panel_ == nullptr) {
        if (want) BuildTasksPanel();
        return;
    }
    if (!want) {
        if (sleeping || !idle)
            g_tasks_panel_wanted.store(false, std::memory_order_relaxed);
        DestroyTasksPanel();
        return;
    }
    const uint32_t ver = TasksSnapshotVersion();
    if (tasks_rebuild_ || ver != tasks_seen_version_) {
        tasks_rebuild_ = false;
        tasks_seen_version_ = ver;
        RenderTasksRows();
    }
}

// ---------------- оверлей «Волны» ----------------
// Полноэкранная модалка на lv_layer_top(): обложка, заголовок трека, две
// кнопки громкости (±10% локально, codec out) и красная «СТОП». ВАЖНО: СТОП
// уходит на сервер как «распознанная» речь (wake-word detect) с фразой
// «стоп волна» — сервер прерывает текущую озвучку (client_abort) и закрывает
// скилл. Громкость НЕ ходит на сервер: это выход ES8311, локальный регулятор
// NVS ui.vol / слайдер /api/volume на веб-странице. Совпадает по semantics.
static void WaveVolumeStep(int delta) {
    Settings s("ui", true);
    int v = (int)s.GetInt("vol", 70) + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (auto* codec = Board::GetInstance().GetAudioCodec()) codec->SetOutputVolume(v);
    s.SetInt("vol", v);
}

void LcdUI::WaveVolDownCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    WaveVolumeStep(-10);
}

void LcdUI::WaveVolUpCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    WaveVolumeStep(+10);
}

void LcdUI::WaveStopBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    LocalMusicStop();
    // Панель закрываем не из её же колбэка, а через флаг (StateTimerCb увидит
    // wanted=false и удалит panel в следующем тике).
    g_wave_session.store(false);
    g_wave_wanted.store(false);
}

// X — только свернуть оверлей: волна продолжает играть, новый трек откроет заново
void LcdUI::WaveCloseBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    g_wave_wanted.store(false);
}

void LcdUI::WaveLikeBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    LocalMusicLike();
}

void LcdUI::WaveSkipBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    LocalMusicNext("skip");
}

void LcdUI::WaveDislikeBtnCb(lv_event_t* e) {
    (void)e;
    LcdUiTouchMark();
    LocalMusicDislike();
}

void LcdUI::BuildWaveOverlay() {
    wave_panel_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(wave_panel_);
    lv_obj_set_size(wave_panel_, kW, kH);
    lv_obj_set_pos(wave_panel_, 0, 0);
    lv_obj_set_style_bg_color(wave_panel_, Col(0x070A10), 0);
    lv_obj_set_style_bg_opa(wave_panel_, LV_OPA_COVER, 0);
    lv_obj_add_flag(wave_panel_, LV_OBJ_FLAG_CLICKABLE);  // гасим тапы до страниц
    lv_obj_add_event_cb(wave_panel_, [](lv_event_t*) { LcdUiTouchMark(); },
                        LV_EVENT_CLICKED, nullptr);
    // Шрифт темы ставим ЛОКАЛЬНО на панель: дети (в т.ч. NewBtn->label)
    // наследуют от wave_panel_, LVGL при set_style_text_font сам инвалидирует
    // subtree (inheritable prop). Указатель — копия в статике (UiFontCopy),
    // не theme-owned raw ptr, dangling после смены темы невозможен.
    const lv_font_t* wf = UiFontCopy();
    if (wf != nullptr) lv_obj_set_style_text_font(wave_panel_, wf, 0);

    // Статика без кириллицы в шрифте — ASCII: динамические глифы сервер шлёт
    // только с чат-текстом, для надписей кнопок их неоткуда взять.
    const bool ru = UiHasCyrillic();

    // X — свернуть оверлей (музыка играет). Текст ASCII: читается любым шрифтом
    wave_close_ = NewBtn(wave_panel_, "X", 28, 24, WaveCloseBtnCb);
    lv_obj_set_pos(wave_close_, kW - 34, 2);

    // Обложка 96x96 по центру сверху; до декода — плейсхолдер.
    // ВАЖНО: экран 320x240, а шрифт платы (noto_sans 20) ~26 px на строку,
    // поэтому вся раскладка оверлея обязана умещаться в 240 px: ранее строка
    // кнопок с y=234 (высота 32) уходила за экран и обрезалась wave_panel_.
    wave_cover_ph_ = NewLabel(wave_panel_, ru ? "обложка..." : "cover...", 0x6B7488);
    lv_obj_set_size(wave_cover_ph_, 96, 96);
    lv_obj_set_pos(wave_cover_ph_, (kW - 96) / 2, 2);
    lv_obj_set_style_text_align(wave_cover_ph_, LV_TEXT_ALIGN_CENTER, 0);
    wave_cover_img_ = lv_image_create(wave_panel_);
    lv_obj_set_size(wave_cover_img_, 96, 96);
    lv_obj_set_pos(wave_cover_img_, (kW - 96) / 2, 2);
    lv_obj_add_flag(wave_cover_img_, LV_OBJ_FLAG_HIDDEN);

    wave_title_ = NewLabel(wave_panel_, ru ? "Ожидаем трек..." : "Waiting track...", 0xDCE6F5);
    lv_obj_set_width(wave_title_, kW - 16);
    lv_obj_set_pos(wave_title_, 8, 100);
    lv_label_set_long_mode(wave_title_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(wave_title_, LV_TEXT_ALIGN_CENTER, 0);

    wave_album_ = NewLabel(wave_panel_, "", 0x8A94A8);
    lv_obj_set_width(wave_album_, kW - 16);
    lv_obj_set_pos(wave_album_, 8, 126);
    lv_label_set_long_mode(wave_album_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(wave_album_, LV_TEXT_ALIGN_CENTER, 0);

    // Регулировка громкости — ASCII-символы (читается любым шрифтом, включая
    // LVGL-дефолтный в top_layer до прихода темы). Кнопки симметричные: [−][+].
    lv_obj_t* v_down = NewBtn(wave_panel_, "-", (kW - 20) / 2, 26, WaveVolDownCb);
    lv_obj_set_pos(v_down, 6, 152);
    lv_obj_t* v_up = NewBtn(wave_panel_, "+", (kW - 20) / 2, 26, WaveVolUpCb);
    lv_obj_set_pos(v_up, 6 + (kW - 20) / 2 + 8, 152);

    // Нижний ряд: Стоп / Лайк / Диз / Дальше. Все четыре кнопки в одну строку
    // (y=190..226), чтобы не выйти за 240 px по высоте.
    lv_obj_t* stop = NewBtn(wave_panel_, ru ? "Стоп" : "STOP", 68, 36, WaveStopBtnCb);
    lv_obj_set_pos(stop, 8, 190);
    lv_obj_set_style_bg_color(stop, Col(0x8A2A2A), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(stop, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(stop, 4, 0);
    lv_obj_t* like = NewBtn(wave_panel_, ru ? "Лайк" : "LIKE", 68, 36, WaveLikeBtnCb);
    lv_obj_set_pos(like, 82, 190);
    lv_obj_set_style_pad_hor(like, 4, 0);
    lv_obj_t* dislike = NewBtn(wave_panel_, ru ? "Диз" : "DIS", 68, 36, WaveDislikeBtnCb);
    lv_obj_set_pos(dislike, 156, 190);
    lv_obj_set_style_pad_hor(dislike, 4, 0);
    lv_obj_t* skip = NewBtn(wave_panel_, ru ? "Дальше" : "NEXT", 82, 36, WaveSkipBtnCb);
    lv_obj_set_pos(skip, 230, 190);
    lv_obj_set_style_pad_hor(skip, 4, 0);

    // восстановление после сворачивания (X): заголовок/альбом/обложка живы
    if (!wave_title_text_.empty()) lv_label_set_text(wave_title_, wave_title_text_.c_str());
    if (!wave_album_text_.empty()) lv_label_set_text(wave_album_, wave_album_text_.c_str());
    if (wave_pixels_ != nullptr) {
        lv_image_set_src(wave_cover_img_, &wave_dsc_);
        lv_image_set_inner_align(wave_cover_img_, LV_IMAGE_ALIGN_STRETCH);
        lv_obj_remove_flag(wave_cover_img_, LV_OBJ_FLAG_HIDDEN);
        if (wave_cover_ph_ != nullptr)
            lv_obj_add_flag(wave_cover_ph_, LV_OBJ_FLAG_HIDDEN);
    }
}

// Снимает панель, но состояние трека (заголовок/альбом/пиксели) НЕ трогает:
// после сворачивания по X BuildWaveOverlay восстанавливает всё из членов.
void LcdUI::DestroyWaveOverlay() {
    if (wave_panel_ != nullptr) {
        lv_obj_del(wave_panel_);
        wave_panel_ = nullptr;
    }
    wave_cover_img_ = nullptr;
    wave_cover_ph_ = nullptr;
    wave_title_ = nullptr;
    wave_album_ = nullptr;
    wave_close_ = nullptr;
}

void LcdUI::ClearWaveCover() {
    if (wave_cover_img_ != nullptr) lv_image_set_src(wave_cover_img_, NULL);
    if (clock_cover_img_ != nullptr) lv_image_set_src(clock_cover_img_, NULL);
    clock_cover_shown_ = false;
    if (wave_pixels_ != nullptr) {
        heap_caps_free(wave_pixels_);
        wave_pixels_ = nullptr;
    }
    std::memset(&wave_dsc_, 0, sizeof(wave_dsc_));
}

// Единственный владелец LVGL-объектов оверлея — StateTimerCb (lock уже взят).
void LcdUI::RefreshWave() {
    const bool sleeping = LcdUiIsSleeping();
    const bool want = g_wave_wanted.load(std::memory_order_relaxed) && !sleeping;
    const bool session = g_wave_session.load(std::memory_order_relaxed) ||
                         LocalMusicActive();

    // Видимость оверлея. На заставке сна оверлей не перекрывает экран, но
    // состояние трека (заголовок/альбом/обложка) продолжаем вести для часов.
    if (sleeping) {
        if (wave_panel_ != nullptr) DestroyWaveOverlay();
    } else if (wave_panel_ == nullptr) {
        if (want) {
            BuildWaveOverlay();
        }
    } else if (!want) {
        DestroyWaveOverlay();
    }

    if (!session) {
        // Сессия закрыта (стоп/конец очереди/ошибка) — забываем трек и обложку.
        if (wave_title_seq_ != 0 || !wave_title_text_.empty() ||
            !wave_album_text_.empty() || wave_pixels_ != nullptr ||
            wave_cover_req_ms_ != 0) {
            wave_title_seq_ = 0;
            wave_title_text_.clear();
            wave_album_text_.clear();
            ClearWaveCover();
            wave_cover_req_ms_ = 0;
            wave_cover_retries_ = 0;
            WaveCoverCancel();
        }
        UpdateClockTrack();
        return;
    }

    // заголовок трека из SetChatMessage / local_music (g_wave_*)
    bool title_changed = false;
    std::string title;
    std::string album_hint;
    uint32_t seq = 0;
    {
        std::lock_guard<std::mutex> lk(g_wave_mutex);
        seq = g_wave_title_seq;
        if (seq != wave_title_seq_ && !g_wave_title.empty()) {
            title = g_wave_title;
            album_hint = g_wave_album;
        }
    }
    if (!title.empty()) {
        title_changed = true;
        wave_title_seq_ = seq;
        wave_title_text_ = title;
        wave_album_text_ = album_hint;
        ClearWaveCover();
        wave_cover_req_ms_ = (uint32_t)(esp_timer_get_time() / 1000);
        wave_cover_retries_ = 0;
        WaveCoverRequest(title.c_str());
    }

    // iTunes молчит (нет трека/сбой сети) — один-два повтора запроса
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (wave_pixels_ == nullptr && wave_cover_req_ms_ != 0 && wave_cover_retries_ < 2 &&
        now_ms - wave_cover_req_ms_ > 8000 && !wave_title_text_.empty()) {
        ++wave_cover_retries_;
        wave_cover_req_ms_ = now_ms;
        WaveCoverRequest(wave_title_text_.c_str());
    }

    // обложка: wave_cover владеет буфером до Take, дальше — мы
    uint8_t* px = nullptr;
    size_t len = 0;
    uint32_t w = 0, h = 0, stride = 0;
    char album[96] = {0};
    bool got_cover = false;
    if (WaveCoverTake(&px, &len, &w, &h, &stride, album, sizeof(album))) {
        ClearWaveCover();
        wave_pixels_ = px;
        // LVGL 9.5: lv_image_dsc_t != lv_draw_buf_t, поля заполняем напрямую
        std::memset(&wave_dsc_, 0, sizeof(wave_dsc_));
        wave_dsc_.header.w = (uint16_t)w;
        wave_dsc_.header.h = (uint16_t)h;
        wave_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        wave_dsc_.header.stride = (uint16_t)stride;
        wave_dsc_.data = px;
        wave_dsc_.data_size = (uint32_t)len;
        if (album[0] != '\0' && wave_album_text_.empty()) wave_album_text_ = album;
        got_cover = true;
    }

    // Обновляем видимые объекты оверлея (если он построен).
    if (wave_panel_ != nullptr) {
        if (title_changed) {
            lv_label_set_text(wave_title_, wave_title_text_.c_str());
            lv_label_set_text(wave_album_, wave_album_text_.c_str());
            lv_image_set_src(wave_cover_img_, NULL);
            lv_obj_add_flag(wave_cover_img_, LV_OBJ_FLAG_HIDDEN);
            if (wave_cover_ph_ != nullptr)
                lv_obj_remove_flag(wave_cover_ph_, LV_OBJ_FLAG_HIDDEN);
        }
        if (got_cover) {
            lv_image_set_src(wave_cover_img_, &wave_dsc_);
            lv_image_set_inner_align(wave_cover_img_, LV_IMAGE_ALIGN_STRETCH);
            lv_obj_remove_flag(wave_cover_img_, LV_OBJ_FLAG_HIDDEN);
            if (wave_cover_ph_ != nullptr)
                lv_obj_add_flag(wave_cover_ph_, LV_OBJ_FLAG_HIDDEN);
            if (!wave_album_text_.empty())
                lv_label_set_text(wave_album_, wave_album_text_.c_str());
        }
    }
    // Заставка сна показывает обложку/трек играющей музыки.
    UpdateClockTrack();
}

void LcdUI::BuildMusicPage(lv_obj_t* tile) {
    // «винамповский» стиль: тёмный фон задаёт ApplyBackground, текст — зелёный LCD
    lv_obj_t* title = NewLabel(tile, "МУЗЫКА", 0x1E7A43);
    lv_obj_set_pos(title, 8, 6);

    lbl_music_title_ = NewLabel(tile, "Нет трека", 0x2BE864);
    lv_obj_set_pos(lbl_music_title_, 8, 28);
    lv_obj_set_width(lbl_music_title_, kW - 16);
    lv_label_set_long_mode(lbl_music_title_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(lbl_music_title_, LV_TEXT_ALIGN_CENTER, 0);

    lbl_music_time_ = NewLabel(tile, "00:00 / 00:00", 0x2BE864);
    lv_obj_set_pos(lbl_music_time_, 8, 50);
    lv_obj_set_style_text_align(lbl_music_time_, LV_TEXT_ALIGN_CENTER, 0);

    slider_music_pos_ = NewSlider(tile, 12, 74, kW - 24, 0, 1000, 0, MusicPosCb);
    lv_obj_set_style_bg_color(slider_music_pos_, Col(0x0B2E17), 0);
    lv_obj_set_style_bg_color(slider_music_pos_, Col(0x2BE864), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider_music_pos_, Col(0x57F593), LV_PART_KNOB);

    // громкость — общий уровень для радио и музыки
    slider_music_vol_ = NewSlider(tile, 12, 98, kW - 24, 0, 100, 80, MusicVolCb);

    // крупные кнопки по центру: предыдущий / старт-пауза / следующий
    lv_obj_t* btn_prev = NewBtn(tile, "<", 60, 40, MusicPrevCb);
    lv_obj_set_pos(btn_prev, 40, 122);
    btn_music_play_ = NewBtn(tile, "PLAY", 104, 40, MusicToggleCb);
    lv_obj_set_pos(btn_music_play_, 108, 122);
    lv_obj_t* btn_next = NewBtn(tile, ">", 60, 40, MusicNextCb);
    lv_obj_set_pos(btn_next, 220, 122);

    // второй ряд: стоп, перемотка на ±10 с и режимы плейлиста
    lv_obj_t* r1 = lv_obj_create(tile);
    lv_obj_remove_style_all(r1);
    lv_obj_set_size(r1, kW - 16, 26);
    lv_obj_set_pos(r1, 8, 163);
    lv_obj_set_flex_flow(r1, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r1, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    NewBtn(r1, "X", 44, 26, MusicStopCb);
    lv_obj_t* b_back10 = NewBtn(r1, "-10s", 52, 26, nullptr);
    lv_obj_add_event_cb(b_back10, MusicSeekCb, LV_EVENT_CLICKED, (void*)(intptr_t)-10);
    lv_obj_t* b_fwd10 = NewBtn(r1, "+10s", 52, 26, nullptr);
    lv_obj_add_event_cb(b_fwd10, MusicSeekCb, LV_EVENT_CLICKED, (void*)(intptr_t)10);
    btn_shuf_ = NewBtn(r1, "S", 44, 26, MusicShufCb);
    btn_rep_ = NewBtn(r1, "R", 44, 26, MusicRepCb);
}

// ---------------- индикатор состояния ассистента ----------------

void LcdUI::StateTimerCb(lv_timer_t* t) {
    auto* ui = static_cast<LcdUI*>(lv_timer_get_user_data(t));
    if (!ui || ui->lbl_state_ == nullptr) return;
    // Смена указателя шрифта темы. LVGL сам инвалидирует дерево screen_
    // (inheritable prop + refresh_children_style), но top_layer не трогает.
    // Для wave_panel_ (живёт в lv_layer_top) ставим ШРИФТ-КОПИЮ локально:
    // копия в статике (UiFontCopy) переживает подмену theme text_font, дети
    // волнового оверлея получают инвалидацию через set_style_text_font.
    const lv_font_t* now_font = UiTextFont();
    if (now_font != ui->last_text_font_) {
        ui->last_text_font_ = now_font;
        if (ui->wave_panel_ != nullptr) {
            const lv_font_t* copy = UiFontCopy();
            if (copy != nullptr) lv_obj_set_style_text_font(ui->wave_panel_, copy, 0);
        }
        if (ui->music_panel_ != nullptr) {
            const lv_font_t* copy = UiFontCopy();
            if (copy != nullptr) lv_obj_set_style_text_font(ui->music_panel_, copy, 0);
        }
        if (ui->tasks_panel_ != nullptr) {
            const lv_font_t* copy = UiFontCopy();
            if (copy != nullptr) lv_obj_set_style_text_font(ui->tasks_panel_, copy, 0);
        }
        if (ui->clock_panel_ != nullptr) {
            const lv_font_t* copy = UiFontCopy();
            if (copy != nullptr) lv_obj_set_style_text_font(ui->clock_panel_, copy, 0);
        }
    }
    ui->TickSleep();
    ui->SyncClockOverlay();
    DeviceState st = Application::GetInstance().GetDeviceState();
    // Пробуждение/диалог поверх локальной музыки: останавливаем сессию
    // «Волна/Музыка» (стоп плеера + /music/stop). Иначе поток остаётся
    // открытым, а после прощания/диалога трек продолжает играть.
    if (st != kDeviceStateIdle && ui->last_dev_state_ == kDeviceStateIdle &&
        LocalMusicActive()) {
        LocalMusicStop();
    }
    // Skill-сессия (manual stop) завершилась: TTS stop перевёл в Idle, но WS
    // оставался открытым. Закрываем канал, чтобы устройство вернулось в
    // настоящий Idle: сервер снимет коннект, а опрос задач снова сможет
    // открыть HTTP-сокет и доставить следующее напоминание без тапа по экрану.
    if (st == kDeviceStateIdle && ui->last_dev_state_ != kDeviceStateIdle) {
        Application::GetInstance().CloseAudioChannelIfOpen();
    }
    ui->last_dev_state_ = (int)st;
    const char* txt = "";
    uint32_t col = 0x2BE864;
    switch (st) {
        case kDeviceStateListening:
            txt = "Слушаю"; col = 0x2BE864; break;
        case kDeviceStateSpeaking:
            txt = "Говорю"; col = 0x4DA8FF; break;
        case kDeviceStateConnecting:
            txt = "Связь"; col = 0xFFD23F; break;
        case kDeviceStateActivating:
            txt = "Активация"; col = 0xFFD23F; break;
        case kDeviceStateUpgrading:
            txt = "Обновление"; col = 0xFFD23F; break;
        default:
            txt = ""; break;
    }
    const char* cur = lv_label_get_text(ui->lbl_state_);
    bool changed = (cur == nullptr) || (std::strcmp(cur, txt) != 0);
    if (changed) {
        lv_label_set_text(ui->lbl_state_, txt);
        lv_obj_set_style_text_color(ui->lbl_state_, Col(col), 0);
    }
    // Локальный плеер (волна/музыка, в т.ч. запущенный голосом через MCP):
    // при старте автоматически открываем плеер с обложкой/кнопками, при
    // остановке — закрываем. Свёрнутый кнопкой X остаётся свёрнутым до нового
    // трека (LcdUiLocalTrackTitle снова ставит wanted=true).
    const bool local_active = LocalMusicActive();
    const bool local_ended = LocalMusicTakeEnded();
    if (local_active) {
        if (!ui->local_active_prev_) {
            g_wave_session.store(true);
            g_wave_wanted.store(true);
            g_music_menu_wanted.store(false);  // плеер поверх меню «Музыка»
        }
    } else if (ui->local_active_prev_ || local_ended) {
        g_wave_session.store(false);
        g_wave_wanted.store(false);
    }
    ui->local_active_prev_ = local_active;
    std::string local_title;
    std::string local_album;
    if (LocalMusicTakeTitle(local_title, local_album)) {
        LcdUiPushNowPlaying(local_title);
        LcdUiLocalTrackTitle(local_title, local_album);
    }
    ui->RefreshWave();  // оверлей «Волны» (show/hide, заголовок, обложка)
    ui->RefreshMusicMenu();  // меню «Музыка» (show/hide, приём данных)
    ui->RefreshTasks();  // лист «Напоминания» (show/hide, список задач)
}

// ---------------- фон и страницы ----------------

void LcdUI::SetBackground(int preset) {
    bg_preset_ = (uint8_t)ClampI(preset, 0, 7);
    Settings s("face", true);
    s.SetInt("bg", bg_preset_);
    ApplyBackground();
}

void LcdUI::ApplyBackground() {
    if (screen_ == nullptr) return;
    LoadUiPrefs();
    // заставка выключена — сплошной белый фон как в стоковой прошивке
    uint32_t c1 = kBgs[bg_preset_][0], c2 = kBgs[bg_preset_][1];
    if (!wall_on_) { c1 = c2 = kNoWallBg; }
    // высота страниц (26+190) меньше высоты дисплея (240): снизу оставалась
    // полоса ~24 px с дефолтным серым фоном LVGL. Красим весь экран верхним
    // цветом пресета — полоса уходит.
    lv_obj_set_style_bg_color(screen_, Col(c1), 0);
    lv_obj_set_style_bg_opa(screen_, LV_OPA_COVER, 0);
    for (int i = 0; i < kPageCount; ++i) {
        if (!tiles_[i]) continue;
        lv_obj_set_style_bg_color(tiles_[i], Col(c1), 0);
        lv_obj_set_style_bg_grad_color(tiles_[i], Col(c2), 0);
        lv_obj_set_style_bg_grad_dir(tiles_[i], LV_GRAD_DIR_VER, 0);
        // Тайлы — дети пейджера, а пейджер создан НИЖЕ по z-порядку, чем
        // нижняя плашка ассистента (bottom_bar_ из базового SetupUI): тайлы
        // рисуются поверх неё. Плашка ниже зарезервированных 24 px (высота =
        // строка шрифта + отступы), поэтому залезает в страницу на ~16 px.
        // Под градиентом это не видно (тёмное по тёмному), а сплошной белый
        // ровно отрезал верх плашки. При выключенной заставке белым красим
        // только экран (он под плашкой), а сам тайл оставляем прозрачным.
        lv_obj_set_style_bg_opa(tiles_[i], wall_on_ ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
    ApplyFgPalette();
}

// Палитра foreground под белый фон (заставка выключена). В ветке wall_on_
// возвращаем исходные значения — градиентный режим остаётся пиксель-в-пиксель
// прежним. Вызывается из ApplyBackground: и при старте, и при веб-переключении.
void LcdUI::ApplyFgPalette() {
    FaceEngine::GetInstance().SetOnWhiteBackground(!wall_on_);
    // На белом фоне тёмная подложка карточки не нужна (белый фон сам контрастен
    // тёмному тексту), поэтому карточка погоды становится прозрачной и
    // поднимается над плашкой ассистента: плашка (bottom_bar_, ~41 px =
    // строка 25 px + поля 16 px) нарисована по низу экрана и залезает в тайл
    // (стартует с y=26) на ~17 px; стартовая позиция -3 ставила низ карточки
    // на ~187 против верха плашки ~173 — перекрывала её. В градиентном режиме
    // — прежние значения, пиксель-в-пиксель.
    if (weather_card_ != nullptr) {
        lv_obj_set_style_bg_opa(weather_card_, wall_on_ ? LV_OPA_60 : LV_OPA_TRANSP, 0);
        lv_obj_align(weather_card_, LV_ALIGN_BOTTOM_MID, 0, wall_on_ ? -3 : -19);
        if (lbl_weather_) {
            // после смены палитры карточка снова по центру (размер 62 px) —
            // пересчитаем её позицию, чтобы текст не уезжал за плашку
            lv_obj_set_style_text_line_space(lbl_weather_, -2, 0);
            lv_obj_center(lbl_weather_);
        }
        lv_obj_move_foreground(weather_card_);
        if (lbl_weather_) lv_obj_set_style_text_color(lbl_weather_, Col(FgText()), 0);
    }
    // сцена погоды перерисовывается под новую палитру обоев
    if (scene_area_ != nullptr) {
        scene_kind_ = -1;
        RebuildScene(SceneKind(Weather::GetInstance().Get().code));
    }
    UpdateDots();
}

uint32_t LcdUI::FgText() const { return wall_on_ ? 0xFFFFFF : kNoWallFg; }

void LcdUI::GoToPage(int idx) {
    LoadUiPrefs();
    page_ = ClampI(idx, 0, kPageCount - 1);
    if (page_hidden(page_)) {
        // страницу скрыли, пока на ней стояли — встанем на ближайшую видимую
        for (int i = 0; i < kPageCount; ++i) {
            if (!page_hidden(i)) { page_ = i; break; }
        }
    }
    if (pager_) lv_obj_scroll_to_view(tiles_[page_], LV_ANIM_ON);
    UpdateDots();
}

void LcdUI::UpdateDots() {
    LoadUiPrefs();
    // активная точка белая только на тёмном градиенте; на белом фоне белизна
    // невидима — берём тот же тёмный foreground, что и для текста
    const uint32_t active = wall_on_ ? 0xFFFFFF : kNoWallFg;
    for (int i = 0; i < kPageCount; ++i) {
        if (!dots_[i] || page_hidden(i)) continue;
        lv_obj_set_style_bg_color(dots_[i], Col(i == page_ ? active : 0x556077), 0);
    }
}

// точки навигации: только для видимых страниц, центрированы по ширине экрана
void LcdUI::LayoutDots() {
    int vis = VisiblePageCount();
    if (vis <= 0) return;
    int vis_idx = 0;
    for (int i = 0; i < kPageCount; ++i) {
        if (!dots_[i]) continue;
        if (page_hidden(i)) {
            lv_obj_add_flag(dots_[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_clear_flag(dots_[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(dots_[i], LV_ALIGN_BOTTOM_MID,
                     (vis_idx * 16) - ((vis - 1) * 16) / 2, -kStatusH - 2);
        ++vis_idx;
    }
}

// ---------------- настройки экрана (NVS «ui») ----------------

void LcdUI::LoadUiPrefs() {
    if (ui_prefs_loaded_) return;
    ui_prefs_loaded_ = true;
    Settings s("ui", true);
    wall_on_ = s.GetBool("wall", true);
    weather_on_ = s.GetBool("wthr", true);
    char k[12];
    int vis = 0;
    for (int i = 0; i < kPageCount; ++i) {
        snprintf(k, sizeof(k), "page%d", i);
        page_on_[i] = s.GetBool(k, true);
        if (page_on_[i]) ++vis;
    }
    if (vis == 0) page_on_[0] = true;  // хотя бы одна страница обязана быть видна
    for (int i = 0; i < SkillCount() && i < 8; ++i) {
        snprintf(k, sizeof(k), "skill%d", i);
        skill_on_[i] = s.GetBool(k, true);
    }
    int sm = (int)s.GetInt("sleep", 0);
    sleep_min_ = sm < 0 ? 0 : (sm > 180 ? 180 : sm);
}

bool LcdUI::IsWallOn() { LoadUiPrefs(); return wall_on_; }
bool LcdUI::IsWeatherOn() { LoadUiPrefs(); return weather_on_; }

bool LcdUI::IsPageOn(int idx) {
    LoadUiPrefs();
    return idx >= 0 && idx < kPageCount && page_on_[idx];
}

bool LcdUI::IsSkillOn(int idx) {
    LoadUiPrefs();
    return idx >= 0 && idx < SkillCount() && skill_on_[idx];
}

int LcdUI::VisiblePageCount() {
    LoadUiPrefs();
    int n = 0;
    for (int i = 0; i < kPageCount; ++i) {
        if (page_on_[i]) ++n;
    }
    return n;
}

void LcdUI::SetWallOn(bool on) {
    LoadUiPrefs();
    wall_on_ = on;
    Settings s("ui", true);
    s.SetBool("wall", on);
    ApplyBackground();
}

void LcdUI::SetWeatherOn(bool on) {
    LoadUiPrefs();
    weather_on_ = on;
    Settings s("ui", true);
    s.SetBool("wthr", on);
    // не показываем карточку, если активна анимированная сцена — она поверх
    SyncWeatherCardVisibility();
}

bool LcdUI::SetPageOn(int idx, bool on) {
    LoadUiPrefs();
    if (idx < 0 || idx >= kPageCount) return false;
    if (!on && VisiblePageCount() <= 1) return false;  // последнюю видимую не глушим
    page_on_[idx] = on;
    char k[12];
    snprintf(k, sizeof(k), "page%d", idx);
    Settings s("ui", true);
    s.SetBool(k, on);
    if (screen_ != nullptr && tiles_[idx] != nullptr) {
        if (on) lv_obj_clear_flag(tiles_[idx], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(tiles_[idx], LV_OBJ_FLAG_HIDDEN);
        LayoutDots();
        if (!on && page_ == idx) {
            for (int i = 0; i < kPageCount; ++i) {
                if (!page_hidden(i)) { page_ = i; break; }
            }
            lv_obj_scroll_to_view(tiles_[page_], LV_ANIM_OFF);
        }
        UpdateDots();
    }
    return true;
}

bool LcdUI::SetSkillOn(int idx, bool on) {
    LoadUiPrefs();
    if (idx < 0 || idx >= SkillCount()) return false;
    skill_on_[idx] = on;
    char k[12];
    snprintf(k, sizeof(k), "skill%d", idx);
    Settings s("ui", true);
    s.SetBool(k, on);
    if (screen_ != nullptr && tiles_[3] != nullptr) {
        BuildSkillPage(tiles_[3]);
    }
    return true;
}

// ---------------- сонный режим (таймаут подсветки) ----------------

int LcdUI::GetSleepMinutes() {
    LoadUiPrefs();
    return sleep_min_;
}

void LcdUI::SetSleepMinutes(int minutes) {
    LoadUiPrefs();
    minutes = ClampI(minutes, 0, 180);
    sleep_min_ = minutes;
    Settings s("ui", true);
    s.SetInt("sleep", minutes);
    g_last_activity_ms.store(UiNowMs(), std::memory_order_relaxed);
    if (minutes == 0 && g_sleeping.load(std::memory_order_relaxed)) {
        g_wake_pending.store(true, std::memory_order_relaxed);
    }
    ESP_LOGI(TAG, "sleep timeout set: %d min", minutes);
}

// Вызывается из StateTimerCb (LVGL-поток, каждые 300 мс).
void LcdUI::TickSleep() {
    LoadUiPrefs();
    const uint32_t now = UiNowMs();
    uint32_t last = g_last_activity_ms.load(std::memory_order_relaxed);
    if (last == 0) {
        last = now;
        g_last_activity_ms.store(now, std::memory_order_relaxed);
    }
    // Голосовое взаимодействие (ассистент слушает/говорит) — тоже активность.
    DeviceState ds = Application::GetInstance().GetDeviceState();
    if (ds == kDeviceStateListening || ds == kDeviceStateSpeaking ||
        ds == kDeviceStateConnecting || ds == kDeviceStateActivating ||
        ds == kDeviceStateUpgrading) {
        g_last_activity_ms.store(now, std::memory_order_relaxed);
        last = now;
        if (g_sleeping.load(std::memory_order_relaxed)) {
            g_wake_pending.store(true, std::memory_order_relaxed);
        }
    }
    if (g_sleeping.load(std::memory_order_relaxed)) {
        if (g_wake_pending.exchange(false, std::memory_order_relaxed)) {
            g_sleeping.store(false, std::memory_order_relaxed);
            LcdUiApplyBacklight();
            ESP_LOGI(TAG, "display wake");
        }
        return;
    }
    g_wake_pending.store(false, std::memory_order_relaxed);
    if (sleep_min_ > 0 &&
        (now - last) >= (uint32_t)sleep_min_ * 60000u) {
        g_sleeping.store(true, std::memory_order_relaxed);
        LcdUiApplyBacklight();
        ESP_LOGI(TAG, "display sleep: clock screensaver (%d min idle)", sleep_min_);
    }
}

// ---------------- заставка «только часы и погода на чёрном фоне» ----------------

namespace {
// Крупный шрифт для часов: берём самый крупный из включённых в сборке
// Montserrat, иначе — шрифт темы (кириллица и цифры).
const lv_font_t* ClockBigFont() {
#if LV_FONT_MONTSERRAT_48
    return &lv_font_montserrat_48;
#elif LV_FONT_MONTSERRAT_40
    return &lv_font_montserrat_40;
#elif LV_FONT_MONTSERRAT_36
    return &lv_font_montserrat_36;
#elif LV_FONT_MONTSERRAT_32
    return &lv_font_montserrat_32;
#elif LV_FONT_MONTSERRAT_28
    return &lv_font_montserrat_28;
#else
    return nullptr;
#endif
}

const lv_font_t* ClockMidFont() {
#if LV_FONT_MONTSERRAT_28
    return &lv_font_montserrat_28;
#else
    return nullptr;
#endif
}
}  // namespace

void LcdUI::BuildClockOverlay() {
    if (clock_panel_ != nullptr) return;
    clock_panel_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(clock_panel_);
    lv_obj_set_size(clock_panel_, kW, kH);
    lv_obj_set_pos(clock_panel_, 0, 0);
    lv_obj_set_style_bg_color(clock_panel_, Col(0x000000), 0);
    lv_obj_set_style_bg_opa(clock_panel_, LV_OPA_COVER, 0);
    lv_obj_add_flag(clock_panel_, LV_OBJ_FLAG_CLICKABLE);  // гасим тапы до страниц
    lv_obj_remove_flag(clock_panel_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(clock_panel_, [](lv_event_t*) { LcdUiTouchMark(); },
                        LV_EVENT_CLICKED, nullptr);
    // Шрифт темы (кириллица) локально на панель: дети наследуют его.
    const lv_font_t* f = UiFontCopy();
    if (f != nullptr) lv_obj_set_style_text_font(clock_panel_, f, 0);

    clock_lbl_time_ = NewLabel(clock_panel_, "--:--", 0xFFFFFF);
    lv_obj_align(clock_lbl_time_, LV_ALIGN_TOP_MID, 0, 44);
    if (const lv_font_t* bf = ClockBigFont()) {
        lv_obj_set_style_text_font(clock_lbl_time_, bf, 0);
    }

    clock_lbl_temp_ = NewLabel(clock_panel_, "--°", 0xFFFFFF);
    lv_obj_align(clock_lbl_temp_, LV_ALIGN_TOP_MID, 0, 116);
    if (const lv_font_t* mf = ClockMidFont()) {
        lv_obj_set_style_text_font(clock_lbl_temp_, mf, 0);
    }

    clock_lbl_desc_ = NewLabel(clock_panel_, "", 0xBFC9D9);
    lv_obj_align(clock_lbl_desc_, LV_ALIGN_TOP_MID, 0, 158);
    lv_obj_set_width(clock_lbl_desc_, kW - 24);
    lv_label_set_long_mode(clock_lbl_desc_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(clock_lbl_desc_, LV_TEXT_ALIGN_CENTER, 0);

    clock_lbl_city_ = NewLabel(clock_panel_, "", 0x8A94A8);
    lv_obj_align(clock_lbl_city_, LV_ALIGN_TOP_MID, 0, 190);
    lv_obj_set_width(clock_lbl_city_, kW - 24);
    lv_label_set_long_mode(clock_lbl_city_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(clock_lbl_city_, LV_TEXT_ALIGN_CENTER, 0);

    // Режим «играет локальная музыка»: обложка + трек + альбом под часами.
    // Плейсхолдер-текст не показываем: обложка появляется только с реальными
    // пикселями, а сам режим — только при активном воспроизведении.
    clock_cover_img_ = lv_image_create(clock_panel_);
    lv_obj_set_size(clock_cover_img_, 96, 96);
    lv_obj_align(clock_cover_img_, LV_ALIGN_TOP_MID, 0, 66);
    lv_obj_add_flag(clock_cover_img_, LV_OBJ_FLAG_HIDDEN);

    clock_lbl_track_ = NewLabel(clock_panel_, "", 0xDCE6F5);
    lv_obj_set_width(clock_lbl_track_, kW - 16);
    lv_obj_align(clock_lbl_track_, LV_ALIGN_TOP_MID, 0, 164);
    lv_label_set_long_mode(clock_lbl_track_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(clock_lbl_track_, LV_TEXT_ALIGN_CENTER, 0);

    clock_lbl_album_ = NewLabel(clock_panel_, "", 0x8A94A8);
    lv_obj_set_width(clock_lbl_album_, kW - 16);
    lv_obj_align(clock_lbl_album_, LV_ALIGN_TOP_MID, 0, 190);
    lv_label_set_long_mode(clock_lbl_album_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(clock_lbl_album_, LV_TEXT_ALIGN_CENTER, 0);

    clock_track_mode_ = false;
    clock_cover_shown_ = false;
    UpdateClockTrack();
    UpdateClockOverlay();
    ESP_LOGI(TAG, "clock overlay built");
}

void LcdUI::DestroyClockOverlay() {
    if (clock_panel_ != nullptr) {
        lv_obj_del(clock_panel_);
        clock_panel_ = nullptr;
    }
    clock_lbl_time_ = nullptr;
    clock_lbl_temp_ = nullptr;
    clock_lbl_desc_ = nullptr;
    clock_lbl_city_ = nullptr;
    clock_cover_img_ = nullptr;
    clock_lbl_track_ = nullptr;
    clock_lbl_album_ = nullptr;
    clock_track_mode_ = false;
    clock_cover_shown_ = false;
}

void LcdUI::UpdateClockTrack() {
    if (clock_panel_ == nullptr) return;
    // Заставка сна показывает трек/обложку только при реально играющей
    // локальной музыке (не при ожидании ответа сервера и не после стопа).
    const bool track_mode =
        LocalMusicActive() && RadioPlayer::GetInstance().IsPlaying();
    if (track_mode != clock_track_mode_) {
        clock_track_mode_ = track_mode;
        if (track_mode) {
            if (clock_lbl_time_ != nullptr)
                lv_obj_align(clock_lbl_time_, LV_ALIGN_TOP_MID, 0, 4);
            if (clock_lbl_temp_ != nullptr)
                lv_obj_add_flag(clock_lbl_temp_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_desc_ != nullptr)
                lv_obj_add_flag(clock_lbl_desc_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_city_ != nullptr)
                lv_obj_add_flag(clock_lbl_city_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_track_ != nullptr)
                lv_obj_remove_flag(clock_lbl_track_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_album_ != nullptr)
                lv_obj_remove_flag(clock_lbl_album_, LV_OBJ_FLAG_HIDDEN);
        } else {
            if (clock_lbl_time_ != nullptr)
                lv_obj_align(clock_lbl_time_, LV_ALIGN_TOP_MID, 0, 44);
            if (clock_lbl_temp_ != nullptr)
                lv_obj_remove_flag(clock_lbl_temp_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_desc_ != nullptr)
                lv_obj_remove_flag(clock_lbl_desc_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_city_ != nullptr)
                lv_obj_remove_flag(clock_lbl_city_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_track_ != nullptr)
                lv_obj_add_flag(clock_lbl_track_, LV_OBJ_FLAG_HIDDEN);
            if (clock_lbl_album_ != nullptr)
                lv_obj_add_flag(clock_lbl_album_, LV_OBJ_FLAG_HIDDEN);
            if (clock_cover_img_ != nullptr)
                lv_obj_add_flag(clock_cover_img_, LV_OBJ_FLAG_HIDDEN);
            if (clock_cover_shown_ && clock_cover_img_ != nullptr) {
                lv_image_set_src(clock_cover_img_, NULL);
                clock_cover_shown_ = false;
            }
        }
    }
    if (!track_mode) return;
    if (clock_lbl_track_ != nullptr) {
        lv_label_set_text(clock_lbl_track_, wave_title_text_.c_str());
    }
    if (clock_lbl_album_ != nullptr) {
        lv_label_set_text(clock_lbl_album_, wave_album_text_.c_str());
    }
    if (clock_cover_img_ == nullptr) return;
    if (wave_pixels_ != nullptr) {
        if (!clock_cover_shown_) {
            lv_image_set_src(clock_cover_img_, &wave_dsc_);
            lv_image_set_inner_align(clock_cover_img_, LV_IMAGE_ALIGN_STRETCH);
            clock_cover_shown_ = true;
        }
        lv_obj_remove_flag(clock_cover_img_, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (clock_cover_shown_) {
            lv_image_set_src(clock_cover_img_, NULL);
            clock_cover_shown_ = false;
        }
        lv_obj_add_flag(clock_cover_img_, LV_OBJ_FLAG_HIDDEN);
    }
}

void LcdUI::SyncClockOverlay() {
    // Заставка «только часы и погода» показывается, пока экран в «сне»;
    // пробуждение (касание/голос) снимает оверлей и возвращает обычный экран.
    if (LcdUiIsSleeping()) {
        if (clock_panel_ == nullptr) BuildClockOverlay();
    } else if (clock_panel_ != nullptr) {
        DestroyClockOverlay();
    }
}

void LcdUI::UpdateClockOverlay() {
    if (clock_panel_ == nullptr) return;
    time_t now_t = time(nullptr);
    struct tm lt;
    localtime_r(&now_t, &lt);
    if (clock_lbl_time_ != nullptr) {
        char s[12];
        strftime(s, sizeof(s), "%H:%M", &lt);
        lv_label_set_text(clock_lbl_time_, s);
    }
    auto w = Weather::GetInstance().Get();
    if (!w.valid) {
        if (clock_lbl_temp_ != nullptr) lv_label_set_text(clock_lbl_temp_, "--°");
        if (clock_lbl_desc_ != nullptr)
            lv_label_set_text(clock_lbl_desc_, "погода загружается...");
    } else {
        char t[16], tmp[24];
        WeatherTempDeg(t, sizeof(t), w.temp);
        snprintf(tmp, sizeof(tmp), "%s°", t);
        if (clock_lbl_temp_ != nullptr) lv_label_set_text(clock_lbl_temp_, tmp);
        if (clock_lbl_desc_ != nullptr)
            lv_label_set_text(clock_lbl_desc_, Weather::CodeToRu(w.code));
    }
    if (clock_lbl_city_ != nullptr) {
        std::string city = w.city.empty() ? Weather::GetInstance().GetCity() : w.city;
        lv_label_set_text(clock_lbl_city_, city.c_str());
    }
}

// ---------------- перетаскивание глаз ----------------

void LcdUI::CanvasEvtCb(lv_event_t* e) {
    auto* ui = static_cast<LcdUI*>(lv_event_get_user_data(e));
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t* indev = lv_indev_get_act();
    if (!ui || !indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (code == LV_EVENT_PRESSED) {
        ui->drag_last_x_ = p.x;
        ui->drag_last_y_ = p.y;
        FaceEngine::GetInstance().GetCanvasPos(ui->press_base_x_, ui->press_base_y_);
        ui->press_active_ = true;
        FaceEngine::GetInstance().SetSuppressFollow(true);
    } else if (code == LV_EVENT_PRESSING) {
        if (ui->drag_last_x_ >= 0 && ui->press_active_) {
            int dx = p.x - ui->drag_last_x_;
            int dy = p.y - ui->drag_last_y_;
            // Вертикальная составляющая преобладает — двигаем глаза.
            // Горизонтальный свайп не трогаем: его заберёт пейджер страниц.
            if (abs(dy) > abs(dx)) {
                FaceEngine::GetInstance().MoveEyes(dx, dy, false);
            }
        }
        ui->drag_last_x_ = p.x;
        ui->drag_last_y_ = p.y;
    } else if (code == LV_EVENT_RELEASED) {
        ui->drag_last_x_ = -1;
        ui->press_active_ = false;
        FaceEngine::GetInstance().SetSuppressFollow(false);
        FaceEngine::GetInstance().MoveEyes(0, 0, true);  // сохранить позицию в NVS
    } else if (code == LV_EVENT_PRESS_LOST) {
        // Ушло в скролл страниц — возвращаем глаза, куда было, и ничего не сохраняем
        ui->drag_last_x_ = -1;
        if (ui->press_active_) {
            FaceEngine::GetInstance().SetSuppressFollow(false);
            FaceEngine::GetInstance().SetCanvasPos(ui->press_base_x_, ui->press_base_y_);
            ui->press_active_ = false;
        }
    }
}

void LcdUI::DotCb(lv_event_t* e) {
    auto* ui = static_cast<LcdUI*>(lv_event_get_user_data(e));
    if (!ui) return;
    LcdUiTouchMark();
    for (int i = 0; i < kPageCount; ++i) {
        if (ui->dots_[i] == lv_event_get_target(e)) ui->GoToPage(i);
    }
}

// ---------------- радио ----------------

void LcdUI::RadioPlayCb(lv_event_t* e) {
    auto& r = RadioPlayer::GetInstance();
    if (r.IsPlaying()) {
        if (LocalMusicActive()) LocalMusicStop();
        else r.Stop();
    } else {
        if (LocalMusicActive()) LocalMusicStop();
        int idx = r.CurrentIndex();
        if (idx < 0) idx = 0;
        r.Play(idx);
    }
}

void LcdUI::RadioPrevCb(lv_event_t* e) {
    auto& r = RadioPlayer::GetInstance();
    int n = (int)r.GetStations().size();
    if (n <= 0) return;
    int idx = r.CurrentIndex() - 1;
    if (idx < 0) idx = n - 1;
    if (LocalMusicActive()) LocalMusicStop();
    r.Play(idx);
}

void LcdUI::RadioNextCb(lv_event_t* e) {
    auto& r = RadioPlayer::GetInstance();
    int n = (int)r.GetStations().size();
    if (n <= 0) return;
    if (LocalMusicActive()) LocalMusicStop();
    r.Play((r.CurrentIndex() + 1) % n);
}

void LcdUI::RadioVolCb(lv_event_t* e) {
    auto& ui = LcdUI::GetInstance();
    if (ui.slider_radio_vol_) {
        RadioPlayer::GetInstance().SetVolume((int)lv_slider_get_value(ui.slider_radio_vol_));
    }
}

// ---------------- музыка ----------------

void LcdUI::MusicToggleCb(lv_event_t* e) {
    auto& m = SdMusic::GetInstance();
    if (m.IsPlaying()) {
        m.SetPaused(!m.IsPaused());
        return;
    }
    // при заходе на страницу скан уже идёт в фоне; если файлов ещё нет — сканируем
    if (m.FileCount() == 0) m.MountAndScan();
    int idx = m.CurrentIndex();
    if (idx < 0) idx = 0;
    if (m.FileCount() > 0) m.Play(idx);
}

void LcdUI::MusicStopCb(lv_event_t* e) {
    SdMusic::GetInstance().Stop();
}

void LcdUI::MusicNextCb(lv_event_t* e) {
    SdMusic::GetInstance().Next(true);
}

void LcdUI::MusicPrevCb(lv_event_t* e) {
    SdMusic::GetInstance().Prev();
}

void LcdUI::MusicSeekCb(lv_event_t* e) {
    int d = (int)(intptr_t)lv_event_get_user_data(e);
    SdMusic::GetInstance().SeekDelta(d);
}

void LcdUI::MusicShufCb(lv_event_t* e) {
    auto& m = SdMusic::GetInstance();
    m.SetShuffle(!m.Shuffle());
}

void LcdUI::MusicRepCb(lv_event_t* e) {
    auto& m = SdMusic::GetInstance();
    m.SetRepeat(!m.Repeat());
}

void LcdUI::MusicPosCb(lv_event_t* e) {
    auto& ui = LcdUI::GetInstance();
    if (!ui.slider_music_pos_) return;
    if (lv_obj_has_state(ui.slider_music_pos_, LV_STATE_PRESSED)) {
        SdMusic::GetInstance().SeekFraction(
            (float)lv_slider_get_value(ui.slider_music_pos_) / 1000.0f);
    }
}

// ---------------- обновление виджетов ----------------

void LcdUI::RefreshRadioWidgets() {
    auto& r = RadioPlayer::GetInstance();
    if (btn_radio_play_) {
        lv_label_set_text(lv_obj_get_child(btn_radio_play_, 0),
                          r.IsPlaying() ? "STOP" : "PLAY");
    }
    if (lbl_radio_state_) {
        if (r.IsPlaying()) {
            lv_obj_set_style_text_color(lbl_radio_state_, Col(0x2BE864), 0);
            lv_label_set_text(lbl_radio_state_, r.CurrentName().c_str());
        } else {
            lv_obj_set_style_text_color(lbl_radio_state_, Col(FgText()), 0);
            lv_label_set_text(lbl_radio_state_, "Остановлено");
        }
    }
    if (slider_radio_vol_ && !lv_obj_has_state(slider_radio_vol_, LV_STATE_PRESSED)) {
        lv_slider_set_value(slider_radio_vol_, r.Volume(), LV_ANIM_OFF);
    }
}

void LcdUI::MusicVolCb(lv_event_t* e) {
    auto& ui = LcdUI::GetInstance();
    if (ui.slider_music_vol_) {
        // громкость общая для радио и музыки
        RadioPlayer::GetInstance().SetVolume((int)lv_slider_get_value(ui.slider_music_vol_));
    }
}

void LcdUI::RefreshMusicWidgets() {
    auto& m = SdMusic::GetInstance();
    if (lbl_music_title_) {
        std::string t = m.IsPlaying() ? m.CurrentTitle() : std::string("Нет трека");
        lv_label_set_text(lbl_music_title_, t.c_str());
    }
    if (lbl_music_time_) {
        char a[16], b[16], s[48];
        int pos = m.PositionSec(), dur = m.DurationSec();
        snprintf(a, sizeof(a), "%02d:%02d", pos / 60, pos % 60);
        snprintf(b, sizeof(b), "%02d:%02d", dur / 60, dur % 60);
        snprintf(s, sizeof(s), "%s / %s%s", a, b, m.IsPaused() ? " (пауза)" : "");
        lv_label_set_text(lbl_music_time_, s);
    }
    if (btn_music_play_) {
        lv_label_set_text(lv_obj_get_child(btn_music_play_, 0),
                          (m.IsPlaying() && !m.IsPaused()) ? "PAUSE" : "PLAY");
    }
    if (slider_music_pos_ && !lv_obj_has_state(slider_music_pos_, LV_STATE_PRESSED)) {
        int dur = m.DurationSec();
        int v = dur > 0 ? (int)(((float)m.PositionSec() / dur) * 1000.0f) : 0;
        lv_slider_set_value(slider_music_pos_, ClampI(v, 0, 1000), LV_ANIM_OFF);
    }
    if (slider_music_vol_ && !lv_obj_has_state(slider_music_vol_, LV_STATE_PRESSED)) {
        lv_slider_set_value(slider_music_vol_, RadioPlayer::GetInstance().Volume(),
                            LV_ANIM_OFF);
    }
    if (btn_shuf_) {
        lv_obj_set_style_bg_color(btn_shuf_, Col(m.Shuffle() ? 0x2BE864 : 0x333B45), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(btn_shuf_, 0),
                                    Col(m.Shuffle() ? 0x062012 : 0x2BE864), 0);
    }
    if (btn_rep_) {
        lv_obj_set_style_bg_color(btn_rep_, Col(m.Repeat() ? 0x2BE864 : 0x333B45), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(btn_rep_, 0),
                                    Col(m.Repeat() ? 0x062012 : 0x2BE864), 0);
    }
}

void LcdUI::TimerCb(lv_timer_t* t) {
    auto* ui = static_cast<LcdUI*>(lv_timer_get_user_data(t));
    if (!ui || ui->screen_ == nullptr) return;

    // время (сервер xiaozhi уже выставляет системное время с учётом часового пояса)
    time_t now_t = time(nullptr);
    struct tm lt;
    localtime_r(&now_t, &lt);
    if (ui->lbl_time_) {
        char s[8];
        strftime(s, sizeof(s), "%H:%M", &lt);
        lv_label_set_text(ui->lbl_time_, s);
    }
    if (ui->alarm_icon_) {
        if (g_alarm_active.load(std::memory_order_relaxed)) {
            lv_obj_remove_flag(ui->alarm_icon_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ui->alarm_icon_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    // Один снимок на весь тик: данные и подпись города всегда из одного города,
    // иначе при смене города карточка и подпись могли разойтись на один тик
    auto w = Weather::GetInstance().Get();
    if (ui->clock_panel_ != nullptr) {
        ui->UpdateClockOverlay();
    }
    if (ui->scene_area_ != nullptr) {
        if (ui->lbl_big_clock_ != nullptr) {
            char s[8];
            strftime(s, sizeof(s), "%H:%M", &lt);
            lv_label_set_text(ui->lbl_big_clock_, s);
        }
        ui->RebuildScene(SceneKind(w.code));
        // ротация городов: подпись меняем только когда сменился текущий город
        if (ui->lbl_scene_desc_ != nullptr && !w.city.empty() && w.city != ui->scene_city_) {
            ui->scene_city_ = w.city;
            lv_label_set_text(ui->lbl_scene_desc_, w.city.c_str());
        }
    }

    // Wi-Fi: полоски по уровню сигнала
    int lvl = 0;
    if (WifiManager::GetInstance().IsConnected()) {
        int rssi = WifiManager::GetInstance().GetRssi();
        lvl = rssi >= -60 ? 4 : (rssi >= -67 ? 3 : (rssi >= -75 ? 2 : 1));
    }
    for (int i = 0; i < 4; ++i) {
        if (ui->wifi_bars_[i]) {
            lv_obj_set_style_bg_color(ui->wifi_bars_[i], Col(i < lvl ? 0xFFFFFF : 0x556077), 0);
        }
    }

    // батарея
    int level = -1;
    bool charging = false, discharging = false;
    if (Board::GetInstance().GetBatteryLevel(level, charging, discharging) && level >= 0) {
        if (ui->bar_batt_) lv_bar_set_value(ui->bar_batt_, ClampI(level, 0, 100), LV_ANIM_OFF);
        if (ui->lbl_batt_) {
            char s[12];
            snprintf(s, sizeof(s), "%d%%%s", ClampI(level, 0, 100), charging ? "+" : "");
            lv_label_set_text(ui->lbl_batt_, s);
        }
    }

    // погода: подробности на странице глаз (карточку можно скрыть из веба)
    if (ui->lbl_weather_ && ui->weather_on_) {
        if (w.valid) {
            char s[192];
            char t_now[8], t_min[8], t_max[8];
            WeatherTempDeg(t_now, sizeof(t_now), w.temp);
            WeatherTempDeg(t_min, sizeof(t_min), w.temp_min);
            WeatherTempDeg(t_max, sizeof(t_max), w.temp_max);
            // Компактно в две строки (без третьей и без ручного сдвига):
            // строка 1 — текущая температура и состояние, строка 2 — диапазон
            // мин..макс и влажность. Город остаётся в подписи сцены и таскбаре.
            snprintf(s, sizeof(s), "%s°, %s\n%s°..%s°, влажн. %d%%",
                     t_now, Weather::CodeToRu(w.code), t_min, t_max, w.humidity);
            lv_label_set_text(ui->lbl_weather_, s);
        } else {
            lv_label_set_text(ui->lbl_weather_, "погода загружается...");
        }
    }

    ui->RefreshRadioWidgets();
    ui->RefreshMusicWidgets();
}
