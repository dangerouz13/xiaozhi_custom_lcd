// face_engine.cc — движок анимированных глаз для xiaozhi на Freenove ESP32-S3 2.8" LCD.
// Рендер идёт в собственный ARGB8888-буфер в PSRAM с антиалиасингом (SDF-эллипсы);
// фон canvas прозрачный — глаза композитятся LVGL поверх фона экрана.
// затем в canvas копируются только изменившиеся строки и в LVGL инвалидируются только
// эти области — так обновление работает «тайлами» без перезаливки всего кадра.

#include "face_engine.h"
#include "face_data.h"
#include "lcd_ui.h"

#include <src/misc/lv_timer.h>
#include <src/core/lv_obj_pos.h>

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_random.h>
#include <esp_lvgl_port.h>
#include <settings.h>
#include <board.h>
#include <display/lcd_display.h>
#include <application.h>
#include <time.h>
#include <string.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TAG "FaceEngine"

using facedata::FacePose;
using facedata::PoseFlags;
using facedata::PupilShape;

namespace {

inline uint32_t MsNow() { return (uint32_t)(esp_timer_get_time() / 1000); }
inline float Clamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline float Lerp(float a, float b, float t) { return a + (b - a) * t; }
inline float Sqr(float x) { return x * x; }

constexpr int kCw = 160;           // ширина canvas (компактнее — меньше SPI-трафика)
constexpr int kCh = 104;           // высота canvas
constexpr float kEyeGap = 30.0f;   // расстояние между центрами глаз
constexpr float kEyeRxPx = 22.0f;  // базовый радиус глаза по X, px
constexpr float kEyeRyPx = 17.0f;  // базовый радиус глаза по Y, px

// Формат пикселя — ARGB8888 (0xAARRGGBB), как ожидает LVGL для LV_COLOR_FORMAT_ARGB8888.
// Если на железе вдруг перепутаются каналы R и B — поменять порядок байтов здесь.
uint32_t Rgb888ToArgb(uint32_t c) {
    return 0xFF000000u | (c & 0x00FFFFFFu);
}

// Painter's over для straight-alpha ARGB: поверх dst кладём src с прозрачностью t.
uint32_t MixColor(uint32_t dst, uint32_t src, float t) {
    int a_s = (int)(Clamp(t, 0.0f, 1.0f) * 255.0f + 0.5f);
    if (a_s <= 0) return dst;
    uint32_t rgb_s = src & 0x00FFFFFFu;
    int a_d = (int)((dst >> 24) & 0xFF);
    if (a_d == 0) return ((uint32_t)a_s << 24) | rgb_s;
    int a_out = a_s + a_d * (255 - a_s) / 255;
    auto chan = [&](int shift) -> uint32_t {
        int s_ch = (int)((rgb_s >> shift) & 0xFF);
        int d_ch = (int)((dst >> shift) & 0xFF);
        int num = s_ch * a_s + d_ch * a_d * (255 - a_s) / 255;
        return (uint32_t)(num / a_out);
    };
    return ((uint32_t)a_out << 24) | (chan(16) << 16) | (chan(8) << 8) | chan(0);
}

// coverage антиалиасинга: 0..1 на границе фигуры
inline float EdgeAA(float sd, float aa_px) {
    return Clamp(0.5f - sd / aa_px, 0.0f, 1.0f);
}

} // namespace

FaceEngine& FaceEngine::GetInstance() {
    static FaceEngine instance;
    return instance;
}

// ---------------- инициализация ----------------

void FaceEngine::Attach(lv_obj_t* parent, lv_obj_t* emoji_label_to_hide, lv_obj_t* emoji_image_to_hide) {
    if (attached_) return;
    emoji_label_ = emoji_label_to_hide;
    emoji_image_ = emoji_image_to_hide;
    LoadSettings();
    if (emoji_label_ != nullptr) lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    if (emoji_image_ != nullptr) lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
    if (!enabled_) return;  // движок выключен — штатные эмодзи остаются видимыми

    front_ = (uint32_t*)heap_caps_malloc(kCw * kCh * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    draw_buf_data_ = heap_caps_malloc(kCw * kCh * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (front_ == nullptr || draw_buf_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate face buffers");
        heap_caps_free(front_); front_ = nullptr;
        heap_caps_free(draw_buf_data_); draw_buf_data_ = nullptr;
        return;
    }
    lv_draw_buf_init(&draw_buf_storage_, kCw, kCh, LV_COLOR_FORMAT_ARGB8888,
                     kCw * (int)sizeof(uint32_t), draw_buf_data_,
                     (uint32_t)(kCw * kCh * sizeof(uint32_t)));
    draw_buf_ = &draw_buf_storage_;

    canvas_ = lv_canvas_create(parent);
    lv_canvas_set_draw_buf(canvas_, draw_buf_);
    lv_obj_set_size(canvas_, kCw, kCh);
    if (eye_x_ >= 0) {
        // сохранённая позиция может быть от большего canvas — клампим в экран
        int ex = Clamp(eye_x_, 0, 320 - kCw);
        int ey = Clamp(eye_y_, 0, 190 - kCh);
        lv_obj_set_pos(canvas_, ex, ey);
    } else {
        lv_obj_align(canvas_, LV_ALIGN_TOP_MID, 0, 4);
    }
    lv_obj_remove_style_all(canvas_);
    lv_obj_clear_flag(canvas_, LV_OBJ_FLAG_SCROLLABLE);

    bubble_ = lv_label_create(parent);
    lv_obj_set_style_text_color(bubble_, lv_color_white(), 0);
    lv_obj_set_style_bg_color(bubble_, lv_color_hex(0x1E2430), 0);
    lv_obj_set_style_bg_opa(bubble_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bubble_, 8, 0);
    lv_obj_set_style_pad_all(bubble_, 6, 0);
    lv_obj_set_style_text_align(bubble_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_border_width(bubble_, 0, 0);
    lv_obj_set_width(bubble_, 200);
    lv_label_set_long_mode(bubble_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(bubble_, "");
    UpdateBubblePos();
    lv_obj_add_flag(bubble_, LV_OBJ_FLAG_HIDDEN);

    cx_ = kCw / 2;
    cy_ = kCh / 2;

    memset(front_, 0, kCw * kCh * sizeof(uint32_t));
    memcpy(draw_buf_data_, front_, kCw * kCh * sizeof(uint32_t));

    lv_obj_move_foreground(canvas_);
    lv_obj_move_foreground(bubble_);
    lv_obj_invalidate(canvas_);

    timer_ = lv_timer_create(TickCb, 33, this);

    face_state_ = FaceState::kAwake;
    last_activity_ = MsNow();
    next_blink_ms_ = last_activity_ + 18000 + (esp_random() % 17000);
    next_idle_event_ = last_activity_ + 20000 + (esp_random() % 40000);
    next_wander_ms_ = last_activity_ + 1500;
    particle_spawn_ms_ = last_activity_;

    attached_ = true;
    if (suppressed_) {
        lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(bubble_, LV_OBJ_FLAG_HIDDEN);
    }
    SetEmotion("happy");
    ESP_LOGI(TAG, "attached: canvas %dx%d, emotions=%zu, scenes=%zu",
             kCw, kCh, facedata::kEmotionCount, facedata::kSceneCount);
}

void FaceEngine::SetEnabled(bool enabled) {
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    SaveSettings();
    if (enabled) {
        // повторное включение без перезагрузки прошивки
        if (!attached_) {
            lvgl_port_lock(3000);
            Attach(lv_screen_active(), emoji_label_, emoji_image_);
            lvgl_port_unlock();
        }
        return;
    }
    if (!attached_) return;
    if (!enabled) {
        lvgl_port_lock(3000);
        if (timer_) { lv_timer_del(timer_); timer_ = nullptr; }
        if (canvas_) { lv_obj_del(canvas_); canvas_ = nullptr; }
        if (bubble_) { lv_obj_del(bubble_); bubble_ = nullptr; }
        if (front_) { heap_caps_free(front_); front_ = nullptr; }
        if (draw_buf_data_) { heap_caps_free(draw_buf_data_); draw_buf_data_ = nullptr; }
        draw_buf_ = nullptr;
        attached_ = false;
        if (emoji_label_) lv_obj_remove_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        if (emoji_image_) lv_obj_remove_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        lvgl_port_unlock();
        ESP_LOGI(TAG, "engine disabled — штатные эмодзи вернулись");
    }
}

// ---------------- публичное управление ----------------

bool FaceEngine::SetEmotion(const std::string& name) {
    for (size_t i = 0; i < facedata::kEmotionCount; ++i) {
        if (name == facedata::kEmotions[i].name) {
            scene_idx_ = -1;
            scene_name_.clear();
            emotion_name_ = name;
            pose_from_ = pose_cur_;
            pose_next_ = facedata::kEmotionPoses[i];
            anim_start_ = MsNow();
            anim_dur_ = 300;
            face_state_ = FaceState::kAwake;
            last_activity_ = MsNow();
            return true;
        }
    }
    return false;
}

bool FaceEngine::PlayScene(const std::string& name) {
    for (size_t i = 0; i < facedata::kSceneCount; ++i) {
        if (name == facedata::kScenes[i].name) {
            scene_idx_ = (int)i;
            scene_name_ = name;
            scene_frame_ = 0;
            emotion_name_.clear();
            pose_from_ = pose_cur_;
            pose_next_ = facedata::kScenes[i].frames[0];
            anim_start_ = MsNow();
            anim_dur_ = 300;
            face_state_ = FaceState::kAwake;
            last_activity_ = MsNow();
            return true;
        }
    }
    return false;
}

std::string FaceEngine::CurrentEmotion() const { return emotion_name_; }
std::string FaceEngine::CurrentScene() const { return scene_name_; }

std::vector<std::string> FaceEngine::GetEmotionNames() const {
    std::vector<std::string> v;
    for (size_t i = 0; i < facedata::kEmotionCount; ++i) v.push_back(facedata::kEmotions[i].name);
    return v;
}

std::vector<std::string> FaceEngine::GetSceneNames() const {
    std::vector<std::string> v;
    for (size_t i = 0; i < facedata::kSceneCount; ++i) v.push_back(facedata::kScenes[i].name);
    return v;
}

void FaceEngine::SetIdleCycle(bool on) { idle_cycle_ = on; SaveSettings(); }
void FaceEngine::SetNightDimming(bool on) { night_dimming_ = on; SaveSettings(); }

void FaceEngine::SetEyeColor(uint8_t r, uint8_t g, uint8_t b, bool auto_color) {
    eye_color_ = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    auto_color_ = auto_color;
    SaveSettings();
}

std::string FaceEngine::EyeColorName() const {
    if (auto_color_) return "auto";
    char buf[16];
    snprintf(buf, sizeof(buf), "#%06lx", (unsigned long)eye_color_);
    return buf;
}

void FaceEngine::ShowSpeechBubble(const std::string& text, uint32_t duration_ms) {
    if (!attached_ || bubble_ == nullptr) return;
    lvgl_port_lock(3000);
    lv_label_set_text(bubble_, text.c_str());
    lv_obj_remove_flag(bubble_, LV_OBJ_FLAG_HIDDEN);
    UpdateBubblePos();
    lv_obj_invalidate(bubble_);
    lvgl_port_unlock();
    bubble_deadline_ = MsNow() + duration_ms;
    next_idle_event_ = MsNow() + duration_ms + 1000;
}

void FaceEngine::SetSuppressFollow(bool on) { suppress_follow_ = on; }

void FaceEngine::OnTouch(uint16_t raw_x, uint16_t raw_y, bool pressed) {
    if (!attached_ || !enabled_) return;
    if (pressed && suppress_follow_) return;  // идёт перетаскивание глаз — зрачки не дёргаем
    if (!pressed) return;  // отпускание пальца ничего не будит
    Wake();
    // чтение позиции canvas — под lock (пришёл из тач-задачи)
    lvgl_port_lock(3000);
    int ox = 0, oy = 0;
    if (canvas_ != nullptr) {
        ox = static_cast<int16_t>(lv_obj_get_x(canvas_));
        oy = static_cast<int16_t>(lv_obj_get_y(canvas_));
    }
    lvgl_port_unlock();
    float dx = (float)raw_x - (ox + cx_);
    float dy = (float)raw_y - (oy + cy_);
    target_x_ = Clamp(dx / 90.0f, -0.9f, 0.9f);
    target_y_ = Clamp(dy / 55.0f, -0.7f, 0.7f);
    next_wander_ms_ = MsNow() + 4000;
    if (!blinking_) {
        // Тап прямо в глаз — щурится и «отшатывается»
        float ey = oy + cy_;
        if (hypotf(raw_x - (ox + cx_ - kEyeGap), raw_y - ey) < 22.0f ||
            hypotf(raw_x - (ox + cx_ + kEyeGap), raw_y - ey) < 22.0f) {
            extra_lid_ = 0.85f;
            target_y_ = 0.5f;
        }
    }
}

void FaceEngine::Wake() {
    last_activity_ = MsNow();
    if (face_state_ != FaceState::kAwake) {
        face_state_ = FaceState::kAwake;
        extra_lid_ = 0;
        // мгновенное пробуждение с улыбкой
        PlayScene("wake_up");
        SetEmotion("happy");
        next_idle_event_ = MsNow() + 30000;
        next_blink_ms_ = MsNow() + 2000;
    }
}

void FaceEngine::SetMediaPlaying(bool playing) {
    media_playing_ = playing;
    if (playing && !headphones_on_) {
        headphones_on_ = true;
        PlayScene("headphones");
    } else if (!playing && headphones_on_) {
        headphones_on_ = false;
        SetEmotion("happy");
    }
}

// ---------------- машина состояний сна ----------------

void FaceEngine::UpdateStateMachine(uint32_t /*dt_ms*/) {
    uint32_t now = MsNow();
    uint32_t idle = now - last_activity_;

    DeviceState ds = Application::GetInstance().GetDeviceState();
    if (ds == kDeviceStateListening || ds == kDeviceStateSpeaking ||
        ds == kDeviceStateNotifying || ds == kDeviceStateConnecting) {
        if (face_state_ != FaceState::kAwake) Wake();
        return;
    }
    if (ds != kDeviceStateIdle) return;  // при настройке Wi-Fi / активации не усипляем

    switch (face_state_) {
        case FaceState::kAwake:
            if (idle > 5 * 60000UL) {
                face_state_ = FaceState::kDrowsy;
                next_idle_event_ = now + 1000;
            }
            break;
        case FaceState::kDrowsy:
            if (idle > 10 * 60000UL) {
                face_state_ = FaceState::kAsleep;
                sleep_flip_ms_ = now + 10 * 60000UL;
                SetEmotion("asleep");
            } else if (now >= next_idle_event_) {
                if (esp_random() & 1) PlayScene("yawn");
                else SetEmotion("sleepy");
                next_idle_event_ = now + 15000UL + (esp_random() % 15000UL);
            }
            break;
        case FaceState::kAsleep:
            if (now >= sleep_flip_ms_) {
                face_state_ = FaceState::kSnoring;
                PlayScene("snore");
                sleep_flip_ms_ = now + 8000;
            }
            break;
        case FaceState::kSnoring:
            if (now >= sleep_flip_ms_) {
                face_state_ = FaceState::kAsleep;
                SetEmotion("asleep");
                sleep_flip_ms_ = now + 10 * 60000UL;
            }
            break;
    }

    // «жизнь» в бодрствовании: случайные эмоции и лёгкие сценки
    if (face_state_ == FaceState::kAwake && idle_cycle_ && scene_idx_ == -1 &&
        now >= next_idle_event_) {
        if (esp_random() % 3 == 0) {
            const char* light_scenes[] = {"blink_twice", "look_around", "butterfly",
                                          "bubble_blow", "counting", "snow_globe", "kite"};
            PlayScene(light_scenes[esp_random() % 7]);
        } else {
            const char* light_emotions[] = {"happy", "curious", "relaxed", "proud",
                                            "calm", "wink", "grin", "cheeky"};
            SetEmotion(light_emotions[esp_random() % 8]);
        }
        next_idle_event_ = now + 20000UL + (esp_random() % 40000UL);
    }
}

// ---------------- тик ----------------

void FaceEngine::TickCb(lv_timer_t* timer) {
    static_cast<FaceEngine*>(lv_timer_get_user_data(timer))->Tick();
}

void FaceEngine::Tick() {
    if (suppressed_) return;
    uint32_t now = MsNow();
    uint32_t dt = now - last_tick_ms_;
    if (dt == 0 || dt > 1000) dt = 33;
    last_tick_ms_ = now;

    UpdateStateMachine(dt);

    // моргание
    if (!blinking_ && now >= next_blink_ms_ && face_state_ != FaceState::kAsleep) {
        blinking_ = true;
        blink_start_ = now;
    }
    float blink_amount = 0.0f;
    if (blinking_) {
        float ph = Clamp((float)(now - blink_start_) / 220.0f, 0.0f, 1.0f);
        blink_amount = sinf(M_PI * ph);
        if (ph >= 1.0f) {
            blinking_ = false;
            next_blink_ms_ = now + 18000UL + (esp_random() % 17000UL);
        }
    }

    // спадание сжатия после «тыка»
    if (extra_lid_ > 0.0f) {
        extra_lid_ *= 0.88f;
        if (extra_lid_ < 0.02f) extra_lid_ = 0.0f;
    }

    // взгляд с инерцией
    look_x_ = Lerp(look_x_, target_x_, 0.15f);
    look_y_ = Lerp(look_y_, target_y_, 0.15f);
    if (now >= next_wander_ms_ && face_state_ == FaceState::kAwake && scene_idx_ == -1) {
        target_x_ = ((float)(esp_random() % 200) - 100.0f) / 400.0f;
        target_y_ = ((float)(esp_random() % 100) - 50.0f) / 400.0f;
        next_wander_ms_ = now + 2000UL + (esp_random() % 4000UL);
    }

    // ночной диммер подсветки
    if (night_dimming_) {
        time_t t = time(nullptr);
        struct tm lt;
        localtime_r(&t, &lt);
        bool night = lt.tm_hour >= 22 || lt.tm_hour < 7;
        if (night != night_on_) {
            auto backlight = Board::GetInstance().GetBacklight();
            if (backlight != nullptr) {
                if (night) {
                    prev_brightness_ = backlight->brightness();
                    backlight->SetBrightness(25);
                    night_on_ = true;
                } else {
                    backlight->SetBrightness(prev_brightness_ > 0 ? prev_brightness_ : 100);
                    night_on_ = false;
                }
            }
        }
    }

    // скрытие речевого пузыря
    if (bubble_ != nullptr && bubble_deadline_ != 0 && now >= bubble_deadline_) {
        lv_obj_add_flag(bubble_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(bubble_);
        bubble_deadline_ = 0;
    }

    RenderFrame(dt, blink_amount);

    // адаптивный FPS: при активном аудио не душим SPI и декодер
    DeviceState ds = Application::GetInstance().GetDeviceState();
    uint32_t want_ms = 33;
    if (ds == kDeviceStateSpeaking || ds == kDeviceStateListening ||
        ds == kDeviceStateNotifying || media_playing_) {
        want_ms = 66;
    }
    if (face_state_ == FaceState::kAsleep && scene_idx_ == -1) want_ms = 120;
    if (timer_ != nullptr) lv_timer_set_period(timer_, want_ms);
}

// ---------------- выбор и смешивание поз ----------------

FacePose FaceEngine::CurrentPose() const { return pose_cur_; }

void FaceEngine::RenderFrame(uint32_t /*dt_ms*/, float blink_amount) {
    if (!attached_ || canvas_ == nullptr) return;

    FacePose pose;
    if (scene_idx_ >= 0) {
        auto& scn = facedata::kScenes[scene_idx_];
        auto& f = scn.frames[scene_frame_];
        if (MsNow() - anim_start_ >= f.dur) {
            anim_start_ = MsNow();
            pose_from_ = pose_cur_;
            anim_dur_ = 200;
            scene_frame_++;
            if (scene_frame_ >= scn.count) {
                if (scn.loop) scene_frame_ = 0;
                else {
                    scene_idx_ = -1;
                    scene_name_.clear();
                    pose_next_ = facedata::kEmotionPoses[0];
                    anim_dur_ = 400;
                }
            }
        }
        pose = (scene_idx_ >= 0) ? facedata::kScenes[scene_idx_].frames[scene_frame_] : pose_next_;
    } else {
        pose = pose_next_;
    }

    // плавный микс при переходе между кадрами
    float mix = 1.0f;
    if (anim_dur_ > 0) {
        uint32_t e = MsNow() - anim_start_;
        mix = Clamp((float)e / (float)anim_dur_, 0.0f, 1.0f);
        if (mix >= 1.0f) anim_dur_ = 0;
    }
    FacePose b;
    b.eye_rx = Lerp(pose_from_.eye_rx, pose.eye_rx, mix);
    b.eye_ry = Lerp(pose_from_.eye_ry, pose.eye_ry, mix);
    b.pupil_r = Lerp(pose_from_.pupil_r, pose.pupil_r, mix);
    b.pupil_x = Lerp(pose_from_.pupil_x, pose.pupil_x, mix);
    b.pupil_y = Lerp(pose_from_.pupil_y, pose.pupil_y, mix);
    b.lid_top = Lerp(pose_from_.lid_top, pose.lid_top, mix);
    b.lid_bot = Lerp(pose_from_.lid_bot, pose.lid_bot, mix);
    b.brow_ang = Lerp(pose_from_.brow_ang, pose.brow_ang, mix);
    b.brow_h = Lerp(pose_from_.brow_h, pose.brow_h, mix);
    b.tilt = Lerp(pose_from_.tilt, pose.tilt, mix);
    b.shape = mix > 0.5f ? pose.shape : pose_from_.shape;
    b.flags = mix > 0.5f ? pose.flags : pose_from_.flags;
    b.dur = pose.dur;

    // свободный взгляд в бодрствовании, вне сценок
    if (scene_idx_ == -1) {
        b.pupil_x += look_x_ * 0.55f;
        b.pupil_y += look_y_ * 0.55f;
    }
    // моргание поверх век
    if (blink_amount > 0.0f) {
        b.lid_top = Clamp(b.lid_top + blink_amount, 0.0f, 1.0f);
        b.lid_bot = Clamp(b.lid_bot + blink_amount, 0.0f, 1.0f);
    }
    // «тык в глаз» / дремота
    if (extra_lid_ > 0.0f) {
        b.lid_top = Clamp(b.lid_top + extra_lid_, 0.0f, 1.0f);
        b.lid_bot = Clamp(b.lid_bot + extra_lid_ * 0.4f, 0.0f, 1.0f);
    }
    // лёгкое «дыхание» глаз в бодрствовании (вне сценок и сна)
    if (scene_idx_ == -1 && face_state_ == FaceState::kAwake) {
        float phase = sinf((MsNow() % 4200) * (2.0f * (float)M_PI / 4200.0f));
        b.eye_ry *= 1.0f + 0.02f * phase;
    }

    RenderPose(b);
    pose_cur_ = b;
}

// ---------------- рендер ----------------

void FaceEngine::RenderPose(const FacePose& p) {
    Clear(0);  // прозрачный фон: глаза композитятся поверх фона экрана

    uint32_t eye_rgb;
    if (auto_color_) {
        eye_rgb = emotion_name_.empty() ? 0x38BCFFu : AutoColorForEmotion(emotion_name_);
    } else {
        eye_rgb = eye_color_;
    }
    eye_argb_ = Rgb888ToArgb(eye_rgb);
    // на белом фоне светлые тона (0x38BCFF, жёлтый 0xFFD23F и т.п.) нечитаемы —
    // берём тот же тон вдвое темнее; контур/брови наследуются от eye_argb_
    if (on_white_) eye_argb_ = ScaleColor(eye_argb_, 0.55f);

    float tilt_off = sinf(p.tilt) * kEyeGap;

    DrawEye(cx_ - (int)kEyeGap, cy_ - (int)tilt_off, p, true);
    DrawEye(cx_ + (int)kEyeGap, cy_ + (int)tilt_off, p, false);

    // брови
    if (p.brow_h != 0.0f || p.brow_ang != 0.0f) {
        float bh = p.brow_h * 7.0f;
        float ba = p.brow_ang;
        for (int side = -1; side <= 1; side += 2) {
            float ex = cx_ + side * kEyeGap;
            float by = cy_ - kEyeRyPx - 10.0f + bh;
            float len = 21.0f;
            float dx = cosf(ba) * len, dy = -sinf(ba) * len;
            Line(ex - dx, by - dy, ex + dx, by + dy, 2.6f, ScaleColor(eye_argb_, 0.75f));
        }
    }

    UpdateParticles(33, p);
    DrawParticles();

    FlushDirty();
}

uint32_t FaceEngine::AutoColorForEmotion(const std::string& name) {
    for (size_t i = 0; i < facedata::kEmotionCount; ++i) {
        if (facedata::kEmotions[i].name == name) return facedata::kEmotionColors[i];
    }
    return eye_color_;
}

void FaceEngine::DrawEye(int ecx, int ecy, const FacePose& p, bool /*left*/) {
    // нормированные радиусы FacePose переводим в пиксели
    float rx = p.eye_rx * kEyeRxPx;
    float ry = p.eye_ry * kEyeRyPx;
    // веки: видимая высота глаза и смещение центра
    float ry_top = ry * (1.0f - p.lid_top);
    float ry_bot = ry * (1.0f - p.lid_bot);
    float cy2 = ecy + (ry * p.lid_top - ry * p.lid_bot) / 2.0f;
    float rvis = (ry_top + ry_bot) / 2.0f;
    if (rvis < 2.0f) return;

    // мягкая аура вокруг глаза — даёт «свечение»
    EllipseFill((float)ecx, cy2, rx * 1.5f, rvis * 1.55f, eye_argb_, 0.05f);

    // глазное яблоко (цвет глаз)
    EllipseFill((float)ecx, cy2, rx, rvis, eye_argb_);

    // тонкий тёмный контур — чёткость на светлом фоне
    if (rx > 4.0f && rvis > 4.0f) {
        EllipseRing((float)ecx, cy2, rx - 1.0f, rvis - 1.0f, 1.0f, ScaleColor(eye_argb_, 0.35f));
    }

    // зрачок (тёмный), не выходит за пределы глаза
    float px = ecx + p.pupil_x * rx * 0.5f;
    float py = cy2 + p.pupil_y * rvis * 0.5f;
    uint32_t dark = Rgb888ToArgb(0x05080F);
    float pr = Clamp(p.pupil_r * kEyeRxPx, 2.0f, rx * 0.8f);
    float pry = Clamp(pr, 2.0f, rvis * 0.9f);
    switch ((PupilShape)p.shape) {
        case PupilShape::SH_SLIT:   EllipseFill(px, py, pr * 0.35f, rvis * 0.8f, dark); break;
        case PupilShape::SH_STAR:   Star5(px, py, pr * 1.1f, dark, esp_timer_get_time() / 900000.0f); break;
        case PupilShape::SH_HEART:  Heart(px, py, pr * 0.9f, dark); break;
        case PupilShape::SH_CROSS:  Line(px - pr, py, px + pr, py, 1.8f, dark);
                                    Line(px, py - pry, px, py + pry, 1.8f, dark); break;
        case PupilShape::SH_SPIRAL: EllipseRing(px, py, pr * 0.8f, rvis * 0.7f, 1.5f, dark); break;
        case PupilShape::SH_HOLLOW: EllipseRing(px, py, pr, pry, 1.5f, dark); break;
        case PupilShape::SH_DIZZY:  EllipseRing(px, py, pr, pry, 1.5f, dark);
                                    EllipseRing(px, py, pr * 0.6f, pry * 0.6f, 1.2f, dark); break;
        default:                    EllipseFill(px, py, pr, pry, dark); break;
    }

    // блики: большой верхне-левый и маленький нижне-правый
    float hs = fminf(pr, pry);
    EllipseFill(px - pr * 0.40f, py - pry * 0.45f, hs * 0.28f, hs * 0.28f, 0xFFFFFFFFu);
    EllipseFill(px + pr * 0.45f, py + pry * 0.40f, hs * 0.12f, hs * 0.12f, 0xFFFFFFFFu, 0.7f);
}

// --- примитивы ---

void FaceEngine::Clear(uint32_t color) {
    uint32_t* px = front_;
    for (int i = 0; i < kCw * kCh; ++i) px[i] = color;
}

void FaceEngine::EllipseFill(float cx, float cy, float rx, float ry, uint32_t color, float alpha) {
    if (rx < 0.5f || ry < 0.5f) return;
    int x0 = (int)(cx - rx - 2), x1 = (int)(cx + rx + 2);
    int y0 = (int)(cy - ry - 2), y1 = (int)(cy + ry + 2);
    if (x0 < 0) { x0 = 0; }
    if (y0 < 0) { y0 = 0; }
    if (x1 >= kCw) { x1 = kCw - 1; }
    if (y1 >= kCh) { y1 = kCh - 1; }
    float aa = 1.6f;
    for (int y = y0; y <= y1; ++y) {
        uint32_t* row = front_ + y * kCw;
        float dy = (y + 0.5f - cy) / ry;
        if (fabsf(dy) > 1.0f) continue;
        float rx2 = rx * sqrtf(1.0f - Sqr(dy) * 0.98f);
        for (int x = x0; x <= x1; ++x) {
            float ddx = (x + 0.5f - cx);
            float d = fabsf(ddx) - rx2;
            float cov = EdgeAA(d, aa) * alpha;
            if (cov <= 0.0039f) continue;
            row[x] = MixColor(row[x], color, cov);
        }
    }
}

void FaceEngine::EllipseRing(float cx, float cy, float rx, float ry, float th, uint32_t color) {
    int x0 = (int)(cx - rx - 2), x1 = (int)(cx + rx + 2);
    int y0 = (int)(cy - ry - 2), y1 = (int)(cy + ry + 2);
    if (x0 < 0) { x0 = 0; }
    if (y0 < 0) { y0 = 0; }
    if (x1 >= kCw) { x1 = kCw - 1; }
    if (y1 >= kCh) { y1 = kCh - 1; }
    for (int y = y0; y <= y1; ++y) {
        uint32_t* row = front_ + y * kCw;
        for (int x = x0; x <= x1; ++x) {
            float dx = (x + 0.5f - cx) / rx;
            float dy = (y + 0.5f - cy) / ry;
            float r = sqrtf(Sqr(dx) + Sqr(dy));
            float rin = 1.0f - th / ((rx + ry) / 2.0f);
            if (r > rin - 0.06f && r < 1.06f) {
                row[x] = MixColor(row[x], color, 0.85f);
            }
        }
    }
}

void FaceEngine::Line(float x1, float y1, float x2, float y2, float w, uint32_t color) {
    float dx = x2 - x1, dy = y2 - y1;
    float len = sqrtf(Sqr(dx) + Sqr(dy));
    if (len < 0.5f) { EllipseFill(x1, y1, w / 2, w / 2, color); return; }
    dx /= len; dy /= len;
    int yy0 = (int)floorf(fminf(y1, y2) - w), yy1 = (int)ceilf(fmaxf(y1, y2) + w);
    int xx0 = (int)floorf(fminf(x1, x2) - w), xx1 = (int)ceilf(fmaxf(x1, x2) + w);
    if (xx0 < 0) { xx0 = 0; }
    if (xx1 >= kCw) { xx1 = kCw - 1; }
    for (int y = yy0; y <= yy1; ++y) {
        if (y < 0 || y >= kCh) continue;
        uint32_t* row = front_ + y * kCw;
        for (int x = xx0; x <= xx1; ++x) {
            float px = x + 0.5f, py = y + 0.5f;
            float t = Clamp((px - x1) * dx + (py - y1) * dy, 0.0f, len);
            float qx = x1 + dx * t, qy = y1 + dy * t;
            float d = hypotf(px - qx, py - qy) - w / 2.0f;
            float cov = EdgeAA(d, 1.6f);
            if (cov > 0.0f) row[x] = MixColor(row[x], color, cov);
        }
    }
}

void FaceEngine::Heart(float cx, float cy, float r, uint32_t color) {
    for (int y = (int)(cy - r); y <= (int)(cy + r); ++y) {
        if (y < 0 || y >= kCh) continue;
        uint32_t* row = front_ + y * kCw;
        for (int x = (int)(cx - r); x <= (int)(cx + r); ++x) {
            if (x < 0 || x >= kCw) continue;
            float px = (x + 0.5f - cx) / r, py = (y + 0.5f - cy) / r;
            // сердечная кривая (неявная форма)
            float h = Sqr(px * px + py * py - 0.8f) - px * px * 0.7f;
            float cov = EdgeAA(h * r * 0.7f, 1.6f);
            if (cov > 0.0f) row[x] = MixColor(row[x], color, cov);
        }
    }
}

void FaceEngine::Star5(float cx, float cy, float r, uint32_t color, float rot) {
    for (int i = 0; i < 4; ++i) {
        float a = rot + (float)i * M_PI / 4.0f;
        Line(cx - cosf(a) * r, cy - sinf(a) * r, cx + cosf(a) * r, cy + sinf(a) * r, 1.8f, color);
    }
}

uint32_t FaceEngine::ScaleColor(uint32_t c, float k) {
    int r = Clamp((int)(((c >> 16) & 0xFF) * k), 0, 255);
    int g = Clamp((int)(((c >> 8) & 0xFF) * k), 0, 255);
    int b = Clamp((int)((c & 0xFF) * k), 0, 255);
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

// ---------------- частицы ----------------

void FaceEngine::UpdateParticles(uint32_t dt_ms, const FacePose& p) {
    (void)p;
    float dt = dt_ms / 1000.0f;
    uint32_t now = MsNow();

    uint16_t eff = p.flags;
    if (scene_idx_ >= 0) {
        auto& scn = facedata::kScenes[scene_idx_];
        if (scene_frame_ < scn.count) eff = scn.frames[scene_frame_].flags;
    }
    eff &= (PoseFlags::F_TEARS | PoseFlags::F_SPARKLE | PoseFlags::F_HEARTS |
            PoseFlags::F_SWEAT | PoseFlags::F_ZZZ | PoseFlags::F_NOTES |
            PoseFlags::F_RAIN | PoseFlags::F_BUBBLES);
    if (eff != cur_eff_) {
        particle_count_ = 0;  // смена эффекта — перезапуск частиц
        cur_eff_ = eff;
    }
    if (eff == 0) return;

    // спавн
    if (now - particle_spawn_ms_ > 220 && particle_count_ < 20) {
        particle_spawn_ms_ = now;
        Particle& q = particles_[particle_count_];
        q.life = 1.0f;
        q.size = 2.0f + (esp_random() % 20) / 10.0f;
        q.color = Rgb888ToArgb(AutoColorForEmotion(emotion_name_.empty() ? "neutral" : emotion_name_));
        q.type = 0;
        // выбираем активный бит эффекта
        uint16_t bits = eff;
        int pick = esp_random() % 3;  // смешиваем эффекты, если их несколько
        int idx = 0;
        for (int b = 0; b < 8; ++b) {
            if (bits & (1 << b)) {
                if (idx == pick) { q.type = b; break; }
                idx++;
            }
        }
        switch (q.type) {
            case 0: // tears
                q.x = cx_ - kEyeGap + (int)(esp_random() % 30) - 15; q.y = cy_ + 16;
                q.vx = 0; q.vy = 30 + (esp_random() % 30);
                q.color = Rgb888ToArgb(0x4FBFFF); break;
            case 1: // sparkle
                q.x = esp_random() % kCw; q.y = esp_random() % kCh;
                q.vx = 0; q.vy = -4; q.life = 0.6f; break;
            case 2: // hearts
                q.x = cx_ - kEyeGap + (esp_random() % 2) * 2 * kEyeGap;
                q.y = cy_ + 10; q.vy = -22; q.vx = 0; q.color = Rgb888ToArgb(0xFF5C8A); break;
            case 3: // sweat
                q.x = cx_ + kEyeGap + 18; q.y = cy_ - 14; q.vx = 0; q.vy = 40;
                q.color = Rgb888ToArgb(0x7FD8FF); q.life = 0.8f; break;
            case 4: // zzz
                q.x = cx_ + kEyeGap + 10; q.y = cy_ - 10; q.vx = 6; q.vy = -14;
                q.color = Rgb888ToArgb(0xCFCFFF); break;
            case 5: // notes
                q.x = cx_ - kEyeGap - 14; q.y = cy_ + 6; q.vx = 8; q.vy = -26;
                q.color = Rgb888ToArgb(0xFFD23F); break;
            case 6: // rain
                q.x = esp_random() % kCw; q.y = -4; q.vx = 6; q.vy = 90;
                q.color = Rgb888ToArgb(0x3E7BFF); break;
            case 7: // bubbles
                q.x = cx_ + (esp_random() % 160) - 80; q.y = kCh + 4; q.vx = 0; q.vy = -30;
                q.color = Rgb888ToArgb(0x9FE8FF); q.life = 0.9f; break;
        }
        particle_count_++;
    }

    // обновление
    for (int i = 0; i < particle_count_;) {
        Particle& q = particles_[i];
        q.x += q.vx * dt; q.y += q.vy * dt;
        if (q.type == 0) q.vy += 60 * dt;                       // слёзы ускоряются
        if (q.type == 4 || q.type == 5) q.x += sinf(now / 300.0f + i) * 6 * dt; // дрейф
        q.life -= dt * 0.25f;
        bool out = q.y > kCh + 8 || q.y < -8 || q.life <= 0;
        if (out) {
            particles_[i] = particles_[particle_count_ - 1];
            particle_count_--;
            continue;
        }
        i++;
    }
}

void FaceEngine::DrawParticles() {
    for (int i = 0; i < particle_count_; ++i) {
        const Particle& q = particles_[i];
        uint32_t c = q.color;
        if (on_white_) c = ScaleColor(c, 0.55f);  // частицы видны на белом фоне
        float s = q.size * q.life;
        switch (q.type) {
            case 0: case 3: // капли
                EllipseFill(q.x, q.y, s, s * 1.6f, c);
                break;
            case 1: // искры
                if ((MsNow() / 90) % 2 == 0) Star5(q.x, q.y, s + 2.0f, c, 0);
                break;
            case 2: Heart(q.x, q.y, s + 1.0f, c); break;
            case 4: // Zzz
                Line(q.x - 2.5f, q.y - 2.5f, q.x + 2.5f, q.y - 2.5f, 1.2f, c);
                Line(q.x + 2.5f, q.y - 2.5f, q.x - 2.5f, q.y + 2.5f, 1.2f, c);
                Line(q.x - 2.5f, q.y + 2.5f, q.x + 2.5f, q.y + 2.5f, 1.2f, c);
                break;
            case 5: // нота
                EllipseFill(q.x, q.y, s, s * 0.8f, c);
                Line(q.x + s, q.y, q.x + s, q.y - 4 * s, 1.0f, c);
                break;
            case 6: Line(q.x, q.y, q.x, q.y + 5, 1.2f, c); break;
            case 7: EllipseRing(q.x, q.y, s + 2.0f, s + 2.0f, 1.2f, c); break;
        }
    }
}

// ---------------- вывод в LVGL только изменённых строк ----------------

void FaceEngine::FlushDirty() {
    if (canvas_ == nullptr) return;
    uint32_t* dst = (uint32_t*)draw_buf_->data;
    int stride_px = draw_buf_->header.stride / (int)sizeof(uint32_t);
    int y = 0;
    while (y < kCh) {
        while (y < kCh && memcmp(dst + y * stride_px, front_ + y * kCw, kCw * 4) == 0) y++;
        if (y >= kCh) break;
        int y0 = y;
        while (y < kCh && memcmp(dst + y * stride_px, front_ + y * kCw, kCw * 4) != 0) y++;
        int y1 = y - 1;
        for (int yy = y0; yy <= y1; ++yy)
            memcpy(dst + yy * stride_px, front_ + yy * kCw, kCw * 4);
        lv_area_t area;
        lv_obj_get_coords(canvas_, &area);
        int oy = area.y1;
        area.y1 = oy + y0;
        area.y2 = oy + y1;
        lv_obj_invalidate_area(canvas_, &area);
    }
}

// ---------------- NVS ----------------

void FaceEngine::SetSuppressed(bool on) {
    if (suppressed_ == on) return;
    suppressed_ = on;
    SaveSettings();
    if (attached_) {
        lvgl_port_lock(3000);
        if (canvas_) on ? lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN)
                        : lv_obj_remove_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        if (bubble_) {
            if (on) {
                lv_obj_add_flag(bubble_, LV_OBJ_FLAG_HIDDEN);
            } else if (bubble_deadline_ != 0 && MsNow() < bubble_deadline_ &&
                       lv_label_get_text(bubble_)[0] != '\0') {
                // Показываем только живую подпись: снятие suppress с пустой
                // репликой показывало тёмную капсулу 200px поверх глаз
                lv_obj_remove_flag(bubble_, LV_OBJ_FLAG_HIDDEN);
                UpdateBubblePos();
            }
        }
        lvgl_port_unlock();
    }
    ESP_LOGI(TAG, "face suppressed: %d", (int)on);
}

void FaceEngine::LoadSettings() {
    Settings s("face", true);
    auto color = s.GetString("color", "auto");
    if (color != "auto" && color.size() == 6) {
        uint32_t v = strtoul(color.c_str(), nullptr, 16);
        eye_color_ = v ? v : 0x38BCFF;
        auto_color_ = false;
    } else {
        auto_color_ = true;
    }
    enabled_ = s.GetBool("enabled", true);
    suppressed_ = s.GetBool("suppressed", false);
    idle_cycle_ = s.GetBool("idle_cycle", true);
    night_dimming_ = s.GetBool("night_dim", true);
    eye_x_ = (int)s.GetInt("eye_x", -1);
    eye_y_ = (int)s.GetInt("eye_y", -1);
    // (0,0) — «угол» экрана: глазам там делать нечего. Считаем это сбойной
    // записью и используем позицию по умолчанию (сверху по центру).
    if (eye_x_ <= 0 && eye_y_ <= 0) {
        eye_x_ = -1;
        eye_y_ = -1;
    }
}

void FaceEngine::SaveSettings() {
    Settings s("face", true);
    char buf[12];
    if (auto_color_) s.SetString("color", "auto");
    else { snprintf(buf, sizeof(buf), "%06lx", (unsigned long)eye_color_); s.SetString("color", buf); }
    s.SetBool("enabled", enabled_);
    s.SetBool("suppressed", suppressed_);
    s.SetBool("idle_cycle", idle_cycle_);
    s.SetBool("night_dim", night_dimming_);
    // позиция глаз: сохраняем фактическое место canvas (если он создан) —
    // так положение не теряется даже если событие RELEASED не дошло
    int ex = -1, ey = -1;
    if (canvas_ != nullptr) {
        ex = (int)lv_obj_get_x(canvas_);
        ey = (int)lv_obj_get_y(canvas_);
        eye_x_ = ex;
        eye_y_ = ey;
    } else if (eye_x_ >= 0) {
        ex = eye_x_;
        ey = eye_y_;
    }
    if (ex >= 0 && ey >= 0) {
        s.SetInt("eye_x", ex);
        s.SetInt("eye_y", ey);
    }
}

// ---------------- позиция глаз ----------------

void FaceEngine::UpdateBubblePos() {
    if (bubble_ == nullptr) return;
    int bx = (eye_x_ >= 0) ? eye_x_ - 20 : 0;
    int by = (eye_y_ >= 0) ? (eye_y_ >= 12 ? eye_y_ - 12 : 0) : 0;
    lv_obj_align(bubble_, LV_ALIGN_TOP_MID, bx, by);
}

void FaceEngine::MoveEyes(int dx, int dy, bool save) {
    if (canvas_ == nullptr) return;
    int x, y;
    GetCanvasPos(x, y);
    lv_obj_t* parent = lv_obj_get_parent(canvas_);
    int pw = (int)lv_obj_get_width(parent);
    int ph = (int)lv_obj_get_height(parent);
    x = (int)Clamp((float)x + dx, 0.0f, (float)(pw > kCw ? pw - kCw : 0));
    y = (int)Clamp((float)y + dy, 0.0f, (float)(ph > kCh ? ph - kCh : 0));
    eye_x_ = x;
    eye_y_ = y;
    lv_obj_set_pos(canvas_, x, y);
    UpdateBubblePos();
    if (save) {
        Settings s("face", true);
        s.SetInt("eye_x", x);
        s.SetInt("eye_y", y);
    }
}

void FaceEngine::SetCanvasPos(int x, int y) {
    if (canvas_ == nullptr) return;
    lv_obj_t* parent = lv_obj_get_parent(canvas_);
    int pw = (int)lv_obj_get_width(parent);
    int ph = (int)lv_obj_get_height(parent);
    eye_x_ = (int)Clamp((float)x, 0.0f, (float)(pw > kCw ? pw - kCw : 0));
    eye_y_ = (int)Clamp((float)y, 0.0f, (float)(ph > kCh ? ph - kCh : 0));
    lv_obj_set_pos(canvas_, eye_x_, eye_y_);
    UpdateBubblePos();
    Settings s("face", true);
    s.SetInt("eye_x", eye_x_);
    s.SetInt("eye_y", eye_y_);
}

void FaceEngine::ResetCanvasPos() {
    // «Глаза в центр»: если canvas ещё не создан — запоминаем признак, что
    // позиция по умолчанию (центр страницы), иначе считаем координаты центра
    if (canvas_ == nullptr) {
        eye_x_ = -1;
        eye_y_ = -1;
        Settings s("face", true);
        s.SetInt("eye_x", -1);
        s.SetInt("eye_y", -1);
        return;
    }
    lv_obj_t* parent = lv_obj_get_parent(canvas_);
    int pw = (int)lv_obj_get_width(parent);
    int ph = (int)lv_obj_get_height(parent);
    int x = pw > kCw ? (pw - kCw) / 2 : 0;
    int y = ph > kCh ? (ph - kCh) / 2 : 0;
    eye_x_ = x;
    eye_y_ = y;
    lv_obj_set_pos(canvas_, x, y);
    UpdateBubblePos();
    Settings s("face", true);
    s.SetInt("eye_x", x);
    s.SetInt("eye_y", y);
}

void FaceEngine::GetCanvasPos(int& x, int& y) {
    if (canvas_ != nullptr) {
        x = (int)lv_obj_get_x(canvas_);
        y = (int)lv_obj_get_y(canvas_);
    } else {
        x = eye_x_ < 0 ? 80 : eye_x_;
        y = eye_y_ < 0 ? 4 : eye_y_;
    }
}

// ---------------- FaceLcdDisplay ----------------

void FaceLcdDisplay::SetupUI() {
    SpiLcdDisplay::SetupUI();
    // ВАЖНО: родительский SetupUI() захватывает DisplayLockGuard внутри себя
    // и освобождает его при выходе. Attach обязан брать LVGL-lock сам, иначе
    // invalidate попадает в момент рендера LVGL и виснет в assert-handlerе.
    lvgl_port_lock(3000);
    // Чат-сообщения ассистента внизу экрана: тёмная подложка и белый текст,
    // иначе они сливаются с фоном-обоями.
    if (bottom_bar_ != nullptr) {
        lv_obj_set_style_bg_color(bottom_bar_, lv_color_hex(0x0A0E14), 0);
        lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_60, 0);
        lv_obj_set_style_radius(bottom_bar_, 10, 0);
        lv_obj_set_style_border_width(bottom_bar_, 0, 0);
    }
    if (chat_message_label_ != nullptr) {
        lv_obj_set_style_text_color(chat_message_label_, lv_color_hex(0xFFFFFF), 0);
    }
    LcdUI::GetInstance().Start(lv_screen_active(), emoji_label_, emoji_image_);
    lvgl_port_unlock();
}

bool FaceLcdDisplay::SetEmotion(const char* emotion) {
    auto& face = FaceEngine::GetInstance();
    if (face.IsAttached() && face.IsEnabled() && face.SetEmotion(emotion)) {
        return true;  // штатная emoji-метка уже скрыта движком
    }
    return SpiLcdDisplay::SetEmotion(emotion);
}

void FaceLcdDisplay::SetChatMessage(const char* role, const char* content) {
    SpiLcdDisplay::SetChatMessage(role, content);  // штатный рендер субтитров
    if (content == nullptr) return;
    LcdUiWaveTitleCandidate(role, content);        // оверлей «Волны»: тайтл трека
    static const char kPrefix[] = "Включаю ";      // реплика навыка-проигрывателя
    const size_t plen = sizeof(kPrefix) - 1;       // длина без завершающего '\0'
    if (strncmp(content, kPrefix, plen) != 0) return;
    std::string title(content + plen);             // текст после «Включаю » (heap)
    // срезаем хвостовую точку и пробельные символы (ASCII, многобайтные не трогает)
    while (!title.empty()) {
        const char c = title.back();
        if (c == '.' || c == ' ' || c == '\r' || c == '\n' || c == '\t') title.pop_back();
        else break;
    }
    if (!title.empty()) LcdUiPushNowPlaying(title);
}

void FaceLcdDisplay::OnBoardTouch(uint16_t raw_x, uint16_t raw_y, bool pressed) {
    if (!pressed) {
        FaceEngine::GetInstance().OnTouch(0, 0, false);
        return;
    }
    int x, y;
    MapRawTouch(raw_x, raw_y, x, y);
    FaceEngine::GetInstance().OnTouch((uint16_t)x, (uint16_t)y, true);
}

void FaceLcdDisplay::MapRawTouch(uint16_t raw_x, uint16_t raw_y, int& x, int& y) const {
    // Повторяет трансформацию esp_lcd_panel (swap/mirror) из конфига платы
    if (swap_xy_) { x = raw_y; y = raw_x; }
    else { x = raw_x; y = raw_y; }
    if (mirror_x_) x = disp_w_ - 1 - x;
    if (mirror_y_) y = disp_h_ - 1 - y;
}
