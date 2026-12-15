#pragma once
// face_engine.h — движок анимированных глаз для Freenove ESP32-S3 2.8" LCD (FNK0104B).
// Рисует глаза в собственный ARGB8888-буфер (PSRAM, прозрачный фон) и выводит их на LVGL-canvas,
// перекрывающий штатную зону эмодзи. Управление — из кода, тача и веб-интерфейса.

#include <lvgl.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include "display/lcd_display.h"
#include "face_data.h"
#include <string>
#include <vector>
#include <cstdint>

class FaceEngine {
public:
    static FaceEngine& GetInstance();

    // Вызывается из LcdUI::Start() (родитель — страница «Глаза»), под LVGL-lock.
    // Скрывает штатные эмодзи и устанавливает canvas с глазами.
    void Attach(lv_obj_t* parent, lv_obj_t* emoji_label_to_hide, lv_obj_t* emoji_image_to_hide = nullptr);

    // Позиция блока глаз на странице: перетаскивание пальцем и веб, сохраняется в NVS
    lv_obj_t* GetCanvas() { return canvas_; }
    void MoveEyes(int dx, int dy, bool save);
    void SetCanvasPos(int x, int y);
    void ResetCanvasPos();  // сброс: «по умолчанию сверху по центру», сохраняет в NVS
    void GetCanvasPos(int& x, int& y);

    // Вкл/выкл движка. При выключении штатные эмодзи возвращаются.
    void SetEnabled(bool enabled);
    bool IsEnabled() const { return enabled_; }
    bool IsAttached() const { return attached_; }

    // 56 эмоций по имени (например "happy"), 47 сценок (например "snore")
    bool SetEmotion(const std::string& name);
    bool PlayScene(const std::string& name);
    std::string CurrentEmotion() const;
    std::string CurrentScene() const;
    std::vector<std::string> GetEmotionNames() const;
    std::vector<std::string> GetSceneNames() const;

    void SetIdleCycle(bool on);
    bool IsIdleCycle() const { return idle_cycle_; }
    void SetNightDimming(bool on);
    bool IsNightDimming() const { return night_dimming_; }

    // Цвет глаз: auto_color — брать цвет эмоции; иначе фиксированный r/g/b
    void SetEyeColor(uint8_t r, uint8_t g, uint8_t b, bool auto_color);
    std::string EyeColorName() const;   // "auto" или "#RRGGBB"

    // Речевой пузырь над глазами на N мс
    void ShowSpeechBubble(const std::string& text, uint32_t duration_ms);

    // Касания тачскрина: взгляд к пальцу, тап в глаз — щурится
    void OnTouch(uint16_t raw_x, uint16_t raw_y, bool pressed);
    void SetSuppressFollow(bool on);  // отключить «следящие» зрачки (при перетаскивании глаз)

    // «Погода вместо глаз»: движок спит (canvas скрыт, рендер не тратит CPU),
    // эмодзи остаются скрытыми. Возвращается вызовом SetSuppressed(false).
    void SetSuppressed(bool on);
    bool IsSuppressed() const { return suppressed_; }

    // Белый фон страницы (заставка выключена, как в сток-прошивке): цвет глаз
    // и частиц затемняется к тому же тону, иначе светлые цвета «растворяются».
    // Меняется из LcdUI::ApplyFgPalette (старт + веб-переключение).
    void SetOnWhiteBackground(bool on) { on_white_ = on; }

    // Пробуждение (после сна или из дремоты): wake_up + happy
    void Wake();

    // Музыка/радио играет — «наушники»; остановилась — обратно
    void SetMediaPlaying(bool playing);

private:
    FaceEngine() = default;

    // --- рендер ---
    static void TickCb(lv_timer_t* timer);
    void Tick();
    void RenderFrame(uint32_t dt_ms, float blink_amount);
    void RenderPose(const facedata::FacePose& pose);
    void DrawEye(int cx, int cy, const facedata::FacePose& pose, bool left);
    void UpdateParticles(uint32_t dt_ms, const facedata::FacePose& pose);
    void DrawParticles();
    void FlushDirty();
    uint32_t AutoColorForEmotion(const std::string& name);

    // --- примитивы рендера (ARGB8888, painter's over) ---
    void Clear(const uint32_t color);
    void EllipseFill(float cx, float cy, float rx, float ry, uint32_t color, float alpha = 1.0f);
    void EllipseRing(float cx, float cy, float rx, float ry, float th, uint32_t color);
    void Line(float x1, float y1, float x2, float y2, float w, uint32_t color);
    void Heart(float cx, float cy, float r, uint32_t color);
    void Star5(float cx, float cy, float r, uint32_t color, float rot);
    uint32_t ScaleColor(uint32_t c, float k);

    // --- логика состояний ---
    enum class FaceState { kAwake, kDrowsy, kAsleep, kSnoring };
    void UpdateStateMachine(uint32_t dt_ms);
    facedata::FacePose CurrentPose() const;

    // --- NVS ---
    void LoadSettings();
    void SaveSettings();
    void UpdateBubblePos();

    struct Particle {
        float x, y, vx, vy;
        float life;
        float size;
        uint32_t color;
        uint8_t type;   // 0 tears, 1 sparkle, 2 hearts, 3 sweat, 4 zzz, 5 notes, 6 rain, 7 bubbles
    };

    bool enabled_ = true;
    bool attached_ = false;
    bool suppressed_ = false;
    bool suppress_follow_ = false;
    bool idle_cycle_ = true;
    bool night_dimming_ = true;
    bool auto_color_ = true;
    uint32_t eye_color_ = 0x38BCFF;

    lv_obj_t* canvas_ = nullptr;
    lv_obj_t* bubble_ = nullptr;
    lv_obj_t* emoji_label_ = nullptr;
    lv_obj_t* emoji_image_ = nullptr;
    lv_draw_buf_t* draw_buf_ = nullptr;
    uint32_t* front_ = nullptr;
    void* draw_buf_data_ = nullptr;
    lv_draw_buf_t draw_buf_storage_ = {};
    int cx_ = 120, cy_ = 74;
    int eye_x_ = -1, eye_y_ = -1;   // позиция canvas на странице
    lv_timer_t* timer_ = nullptr;

    FaceState face_state_ = FaceState::kAwake;
    uint32_t last_activity_ = 0;
    uint32_t last_tick_ms_ = 0;
    uint32_t next_idle_event_ = 0;
    uint32_t next_blink_ms_ = 0;
    uint32_t next_wander_ms_ = 0;
    uint32_t sleep_flip_ms_ = 0;
    uint32_t bubble_deadline_ = 0;

    bool blinking_ = false;
    uint32_t blink_start_ = 0;
    float extra_lid_ = 0.0f;

    float look_x_ = 0.0f, look_y_ = 0.0f;
    float target_x_ = 0.0f, target_y_ = 0.0f;

    facedata::FacePose pose_cur_ = {};
    facedata::FacePose pose_from_ = {};
    facedata::FacePose pose_next_ = {};
    uint32_t anim_start_ = 0;
    uint32_t anim_dur_ = 0;
    int scene_idx_ = -1;
    int scene_frame_ = 0;
    std::string scene_name_, emotion_name_;

    Particle particles_[24] = {};
    uint8_t particle_count_ = 0;
    uint32_t particle_spawn_ms_ = 0;
    uint16_t cur_eff_ = 0;
    uint32_t eye_argb_ = 0;

    bool night_on_ = false;
    uint8_t prev_brightness_ = 100;
    bool media_playing_ = false;
    bool headphones_on_ = false;
    bool on_white_ = false;
};

// Дисплей-подкласс: штатный SPI-дисплей + движок глаз + маппинг тача
class FaceLcdDisplay : public SpiLcdDisplay {
public:
    FaceLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                   int width, int height, int offset_x, int offset_y,
                   bool mirror_x, bool mirror_y, bool swap_xy)
        : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y,
                        mirror_x, mirror_y, swap_xy),
          disp_w_(width), disp_h_(height),
          mirror_x_(mirror_x), mirror_y_(mirror_y), swap_xy_(swap_xy) {}

    virtual void SetupUI() override;
    virtual bool SetEmotion(const char* emotion) override;

    // Ловим название трека из реплики ассистента («Включаю <трек>.») и передаём
    // его в строку «сейчас играет». Штатный рендер субтитров сохраняем, передав
    // вызов в базовый дисплей (как SetupUI/SetEmotion выше).
    virtual void SetChatMessage(const char* role, const char* content) override;

    // Тач-интерактив: перекладывает сырые координаты FT6336 в FaceEngine
    void OnBoardTouch(uint16_t raw_x, uint16_t raw_y, bool pressed);
    void MapRawTouch(uint16_t raw_x, uint16_t raw_y, int& x, int& y) const;

private:
    int disp_w_, disp_h_;
    bool mirror_x_, mirror_y_, swap_xy_;
};
