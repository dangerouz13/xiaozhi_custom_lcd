// sd_music.cc — плеер музыки с microSD в стиле Winamp.
// Каналы: SDIO 4-бит (CLK 38, CMD 40, D0 39, D1 41, D2 48, D3 47 — по BSP платы).
// Поддержка MP3 (esp_audio_simple_dec) и WAV (16-бит PCM). Перемотка — байтовая
// (MP3-декодер сам находит ближайший кадр), позиция/длительность считаются
// по битрейту из заголовка первого кадра. Эквалайзер — 3 peaking-biquad фильтра.

#include "sd_music.h"
#include "face_engine.h"
#include "radio_player.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/sdmmc_host.h>
#include <sdmmc_cmd.h>
#include <esp_vfs_fat.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include "esp_ae_rate_cvt.h"
#include <esp_random.h>

#include "audio_codec.h"
#include "board.h"
#include "application.h"
#include "device_state.h"
#include "settings.h"

#define TAG "SdMusic"

namespace {

constexpr int kReadChunk = 4096;
constexpr size_t kInBufLimit = 49152;
constexpr uint32_t kTaskStack = 20480;
constexpr UBaseType_t kTaskPriority = 2;
constexpr int kMaxFiles = 200;
constexpr int kMinFileBytes = 32768;   // мусор и заготовки не включаем

bool HasExt(const std::string& s, const char* ext) {
    size_t n = s.size(), m = strlen(ext);
    if (n < m + 1) return false;
    if (s[n - m - 1] != '.') return false;
    for (size_t i = 0; i < m; ++i) {
        if (tolower((int)s[n - m + i]) != ext[i]) return false;
    }
    return true;
}

std::string BaseName(const std::string& path) {
    size_t p = path.find_last_of('/');
    std::string s = (p == std::string::npos) ? path : path.substr(p + 1);
    size_t d = s.find_last_of('.');
    if (d != std::string::npos) s = s.substr(0, d);
    return s;
}

// Битрейт MPEG из первого найденного кадра (approx)
bool Mp3Probe(FILE* f, int& kbps, int& rate) {
    static const int kV1L3[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    static const int kSr[3][4] = {{44100,48000,32000,0},{22050,24000,16000,0},{11025,12000,8000,0}};
    std::vector<uint8_t> buf(16384);   // большой буфер только в куче (frame-larger-than)
    size_t n = fread(buf.data(), 1, buf.size(), f);
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (buf[i] != 0xFF || (buf[i+1] & 0xE0) != 0xE0) continue;
        int version = (buf[i+1] >> 3) & 3;   // 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5
        int layer = (buf[i+1] >> 1) & 3;     // 1 = Layer III
        int br_idx = (buf[i+2] >> 4) & 15;
        int sr_idx = (buf[i+2] >> 2) & 3;
        if (version == 1 && br_idx != 0 && br_idx != 15 && sr_idx != 3 && layer != 0) {
            kbps = kV1L3[br_idx];
            if (kbps == 0) continue;
            rate = kSr[0][sr_idx];
            return true;
        }
        if (version == 2 && br_idx != 0 && br_idx != 15 && sr_idx != 3 && layer != 0) {
            kbps = kV1L3[br_idx] / 2;
            if (kbps == 0) continue;
            rate = kSr[1][sr_idx];
            return true;
        }
    }
    kbps = 128; rate = 44100;  // консервативное допущение
    return false;
}

struct Biquad {
    static void Coeffs(float fs, float f0, float q, float dbgain, float out[5]) {
        float A = powf(10.0f, dbgain / 40.0f);
        float w0 = 2.0f * 3.14159265f * f0 / fs;
        float cw = cosf(w0), sw = sinf(w0);
        float alpha = sw / (2.0f * q);
        float b0 = 1.0f + alpha / A, b1 = -2.0f * cw, b2 = 1.0f - alpha / A;
        float a0 = 1.0f + alpha * A, a1 = -2.0f * cw, a2 = 1.0f - alpha * A;
        out[0] = b0 / a0; out[1] = b1 / a0; out[2] = b2 / a0;
        out[3] = a1 / a0; out[4] = a2 / a0;
    }
};

}  // namespace

SdMusic& SdMusic::GetInstance() {
    static SdMusic inst;
    return inst;
}

// ---------------- SD ----------------

bool SdMusic::Mount() {
    if (mounted_.load()) return true;
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;  // надёжнее для проводов платы
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = GPIO_NUM_38;
    slot.cmd = GPIO_NUM_40;
    slot.d0 = GPIO_NUM_39;
    slot.d1 = GPIO_NUM_41;
    slot.d2 = GPIO_NUM_48;
    slot.d3 = GPIO_NUM_47;
    slot.width = 4;
    slot.flags = 0;
    esp_vfs_fat_sdmmc_mount_config_t mcfg = {};
    mcfg.format_if_mount_failed = false;
    mcfg.max_files = 4;
    sdmmc_card_t* card = nullptr;
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mcfg, &card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(err));
        return false;
    }
    mounted_ = true;
    ESP_LOGI(TAG, "SD mounted");
    return true;
}

bool SdMusic::MountAndScan() {
    if (!Mount()) return false;
    std::vector<std::string> list;
    std::vector<std::string> dirs = {"/sdcard"};
    int depth = 0;
    while (!dirs.empty() && (int)list.size() < kMaxFiles) {
        std::string dir = dirs.front();
        dirs.erase(dirs.begin());
        DIR* d = opendir(dir.c_str());
        if (!d) continue;
        struct dirent* e;
        while ((e = readdir(d)) != nullptr && (int)list.size() < kMaxFiles) {
            std::string full = dir + "/" + e->d_name;
            if (e->d_type == DT_DIR) {
                if (depth < 2 && e->d_name[0] != '.') dirs.push_back(full);
                continue;
            }
            if (HasExt(full, "mp3") || HasExt(full, "wav") ||
                HasExt(full, "m4a") || HasExt(full, "aac")) {
                struct stat st;
                if (stat(full.c_str(), &st) == 0 && st.st_size > kMinFileBytes) {
                    list.push_back(full);
                }
            }
        }
        closedir(d);
        depth++;
    }
    std::sort(list.begin(), list.end());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        files_ = list;
    }
    ESP_LOGI(TAG, "scan: %d files", (int)list.size());
    return true;
}

// Скан в фоновой задаче: не блокирует интерфейс и не запускается повторно,
// пока предыдущий не закончился (не чаще ~15 с).
void SdMusic::ScanEntry(void* arg) {
    auto* self = static_cast<SdMusic*>(arg);
    self->MountAndScan();
    self->scan_task_ = nullptr;
    vTaskDelete(nullptr);
}

void SdMusic::ScanAsync() {
    static std::atomic<uint32_t> last_scan_ms{0};
    if (scan_task_ != nullptr) return;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (last_scan_ms.load() != 0 && now - last_scan_ms.load() < 15000) return;
    last_scan_ms = now;
    if (xTaskCreate(ScanEntry, "sdscan", 8192, this, 1, &scan_task_) != pdPASS) {
        scan_task_ = nullptr;
    }
}

int SdMusic::FileCount() {
    std::lock_guard<std::mutex> lock(mutex_);
    return (int)files_.size();
}

std::vector<std::string> SdMusic::Files() {
    std::lock_guard<std::mutex> lock(mutex_);
    return files_;
}

std::string SdMusic::FileTitle(int idx) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (idx < 0 || idx >= (int)files_.size()) return "";
    return BaseName(files_[idx]);
}

std::string SdMusic::CurrentTitle() {
    return FileTitle(current_.load());
}

// ---------------- управление ----------------

bool SdMusic::Play(int index) {
    RadioPlayer::GetInstance().Stop();  // радио и музыка не играют одновременно
    if (!Mount()) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (index < 0 || index >= (int)files_.size()) return false;
    }
    if (playing_.load() && (int)current_.load() == index && task_ != nullptr) {
        paused_ = false;
        return true;
    }
    // дожидаемся остановки прежней задачи
    want_stop_ = true;
    for (int i = 0; i < 80 && playing_.load(); ++i) vTaskDelay(pdMS_TO_TICKS(50));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        jump_to_ = index;
        want_stop_ = false;
        playing_ = true;
        paused_ = false;
        current_ = index;
        TaskHandle_t t = nullptr;
        if (task_ == nullptr) {
            if (xTaskCreate(PlayerEntry, "sdmusic", kTaskStack, this, kTaskPriority, &t) != pdPASS) {
                playing_ = false;
                ESP_LOGE(TAG, "Failed to create music task");
                return false;
            }
            task_ = t;
        }
    }
    FaceEngine::GetInstance().SetMediaPlaying(true);
    Settings s("music", true);
    s.SetInt("last", index);
    ESP_LOGI(TAG, "play: %d", index);
    return true;
}

void SdMusic::Stop() {
    want_stop_ = true;
    jump_to_ = -1;
    FaceEngine::GetInstance().SetMediaPlaying(false);
}

void SdMusic::Next(bool manual) {
    if (FileCount() <= 0) return;
    int idx = PickNext(manual);
    if (idx >= 0) Play(idx);
    else Stop();
}

void SdMusic::Prev() {
    int n = FileCount();
    if (n <= 0) return;
    int idx = current_.load() - 1;
    if (idx < 0) idx = n - 1;
    Play(idx);
}

void SdMusic::SetPaused(bool p) {
    paused_ = p;
}

int SdMusic::PickNext(bool manual) {
    std::lock_guard<std::mutex> lock(mutex_);
    int n = (int)files_.size();
    if (n <= 0) return -1;
    int cur = current_.load();
    if (shuffle_.load()) {
        if (n == 1) return cur;
        int r = cur;
        while (r == cur) r = (int)(esp_random() % (uint32_t)n);
        return r;
    }
    int idx = cur + 1;
    if (idx >= n) {
        if (manual || repeat_.load()) idx = 0;
        else return -1;
    }
    return idx;
}

int SdMusic::PositionSec() {
    return pos_sec_.load();
}

int SdMusic::DurationSec() {
    return dur_sec_.load();
}

void SdMusic::SetShuffle(bool on) {
    shuffle_ = on;
    Settings s("music", true);
    s.SetInt("shuffle", on ? 1 : 0);
}

void SdMusic::SetRepeat(bool on) {
    repeat_ = on;
    Settings s("music", true);
    s.SetInt("repeat", on ? 1 : 0);
}

void SdMusic::SeekDelta(int delta_sec) {
    if (!playing_.load()) return;
    int bps = track_bytes_per_sec_;
    if (bps <= 0) bps = 16000;
    // считаем от фактической позиции воспроизведения (не от прочитанных байт)
    long target = track_data_start_ + (long)(pos_sec_.load() + delta_sec) * bps;
    if (target < track_data_start_) target = track_data_start_;
    if (total_bytes_.load() > 0 && target > total_bytes_.load() - kReadChunk) {
        target = total_bytes_.load() - kReadChunk;
    }
    seek_bytes_ = (int)target;
}

void SdMusic::SeekFraction(float f) {
    if (!playing_.load()) return;
    f = f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
    int bps = track_bytes_per_sec_;
    if (bps <= 0) bps = 16000;
    long target = track_data_start_ + (long)(dur_sec_.load() * f) * bps;
    if (target < track_data_start_) target = track_data_start_;
    if (total_bytes_.load() > 0 && target > total_bytes_.load() - kReadChunk) {
        target = total_bytes_.load() - kReadChunk;
    }
    seek_bytes_ = (int)target;
}

int SdMusic::Eq(int band) {
    Settings s("music", true);
    char key[8];
    snprintf(key, sizeof(key), "eq%d", band);
    return std::clamp((int)s.GetInt(key, 0), -12, 12);
}

void SdMusic::SetEq(int low, int mid, int high) {
    eq_g_[0] = std::clamp(low, -12, 12);
    eq_g_[1] = std::clamp(mid, -12, 12);
    eq_g_[2] = std::clamp(high, -12, 12);
    bq_rate_ = 0;  // пересчитать коэффициенты при следующем кадре
    Settings s("music", true);
    s.SetInt("eq0", std::clamp(low, -12, 12));
    s.SetInt("eq1", std::clamp(mid, -12, 12));
    s.SetInt("eq2", std::clamp(high, -12, 12));
}

// ---------------- вывод PCM ----------------

void SdMusic::ApplyEq(int16_t* s, int n, int sample_rate) {
    if (sample_rate > 0 && sample_rate != bq_rate_) {
        bq_rate_ = sample_rate;
        static const float kFreqs[3] = {120.0f, 1000.0f, 5000.0f};
        for (int b = 0; b < 3; ++b) {
            // частоты полос не выше 0.45*fs
            float f0 = std::min(kFreqs[b], 0.45f * sample_rate);
            Biquad::Coeffs((float)sample_rate, f0, 1.2f, eq_g_[b], bq_[b]);
        }
    }
    for (int b = 0; b < 3; ++b) {
        if (eq_g_[b] == 0.0f) continue;
        float* c = bq_[b];
        float x1 = bq_x1_[b], x2 = bq_x2_[b], y1 = bq_y1_[b], y2 = bq_y2_[b];
        for (int i = 0; i < n; ++i) {
            float x = (float)s[i];
            float y = c[0] * x + c[1] * x1 + c[2] * x2 - c[3] * y1 - c[4] * y2;
            x2 = x1; x1 = x; y2 = y1; y1 = y;
            float v = y > 32767.0f ? 32767.0f : (y < -32768.0f ? -32768.0f : y);
            s[i] = (int16_t)v;
        }
        bq_x1_[b] = x1; bq_x2_[b] = x2; bq_y1_[b] = y1; bq_y2_[b] = y2;
    }
}

bool SdMusic::EmitPcm(const uint8_t* pcm, int bytes, int channels, int sample_rate) {
    if (pcm == nullptr || bytes <= 0) return false;
    if (want_stop_.load() || paused_.load()) return false;
    // во время диалога ассистента не выбрасываем звук, а дожидаемся Idle:
    // тогда позиция трека соответствует реально прозвучавшему времени
    while (!want_stop_.load() && !paused_.load() &&
           Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (want_stop_.load() || paused_.load()) return false;
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) return false;

    const int16_t* src = (const int16_t*)pcm;
    int ch = channels >= 2 ? 2 : 1;
    int frames = bytes / 2 / ch;
    if (frames <= 0) return false;
    mono_buf_.resize(frames);
    if (ch == 2) {
        for (int i = 0; i < frames; ++i) {
            mono_buf_[i] = (int16_t)(((int)src[2 * i] + (int)src[2 * i + 1]) / 2);
        }
    } else {
        memcpy(mono_buf_.data(), src, frames * sizeof(int16_t));
    }
    ApplyEq(mono_buf_.data(), frames, sample_rate);

    // ресемпл в частоту кодека (как в радио)
    int16_t* out_p = mono_buf_.data();
    int out_frames = frames;
    if (resampler_ != nullptr) {
        uint32_t max_out = 0;
        esp_ae_rate_cvt_get_max_out_sample_num((esp_ae_rate_cvt_handle_t)resampler_,
                                               frames, &max_out);
        if (max_out > 0) {
            res_buf_.resize(max_out);
            uint32_t actual = max_out;
            esp_ae_rate_cvt_process((esp_ae_rate_cvt_handle_t)resampler_,
                                    (esp_ae_sample_t)mono_buf_.data(), frames,
                                    (esp_ae_sample_t)res_buf_.data(), &actual);
            if (actual > 0) {
                out_p = res_buf_.data();
                out_frames = (int)actual;
            }
        }
    }

    // громкость общая с радио (уровень задаётся на экране радио/музыки)
    float g = (float)RadioPlayer::GetInstance().Volume() / 100.0f;
    out_v_.resize(out_frames);
    for (int i = 0; i < out_frames; ++i) {
        int v = (int)(out_p[i] * g);
        out_v_[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    }
    if (!codec->output_enabled()) codec->EnableOutput(true);
    codec->OutputData(out_v_);
    return true;
}

void SdMusic::CreateResampler(int src_rate) {
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr || src_rate <= 0) return;
    if (src_rate == codec->output_sample_rate()) return;
    if (resampler_ != nullptr && resampler_rate_ == src_rate) return;
    CloseResampler();
    esp_ae_rate_cvt_cfg_t cfg = {
        .src_rate = (uint32_t)src_rate, .dest_rate = (uint32_t)codec->output_sample_rate(),
        .channel = ESP_AUDIO_MONO, .bits_per_sample = ESP_AUDIO_BIT16,
        .complexity = 2, .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
    };
    esp_ae_rate_cvt_handle_t h = nullptr;
    auto ret = esp_ae_rate_cvt_open(&cfg, &h);
    if (h == nullptr) {
        ESP_LOGE(TAG, "resampler create failed, err=%d", (int)ret);
        return;
    }
    resampler_ = (void*)h;
    resampler_rate_ = src_rate;
    ESP_LOGI(TAG, "resampler %d -> %d", src_rate, (int)codec->output_sample_rate());
}

void SdMusic::CloseResampler() {
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close((esp_ae_rate_cvt_handle_t)resampler_);
        resampler_ = nullptr;
        resampler_rate_ = 0;
    }
}

void SdMusic::PlayerEntry(void* arg) {
    auto* self = static_cast<SdMusic*>(arg);
    self->PlayerTask();
    vTaskDelete(nullptr);
}

// ---------------- задача плеера ----------------

void SdMusic::PlayerTask() {
    // Регистрация аудиодекодеров — как в RadioPlayer. Без этого первый
    // запуск музыки (до того, как хоть раз играло радио) падает с
    // «Decoder MP3 not registered».
    static std::atomic<bool> dec_registered{false};
    if (!dec_registered.exchange(true)) {
        esp_audio_dec_register_default();
        esp_audio_simple_dec_register_default();
    }

    // Настройки
    {
        Settings s("music");
        shuffle_ = s.GetInt("shuffle", 0) != 0;
        repeat_ = s.GetInt("repeat", 0) != 0;
        SetEq(Eq(0), Eq(1), Eq(2));
    }

    std::vector<uint8_t> chunk(kReadChunk);
    std::vector<uint8_t> out_buf(kReadChunk * 8);

    while (!want_stop_) {
        int idx = jump_to_.load();
        if (idx < 0) {  // продолжаем текущий трек или выходим
            idx = current_.load();
            if (idx < 0) break;
            jump_to_ = idx;  // «перезапуск» того же трека после Stop/паузы-цикла
        }

        std::string path;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (idx >= (int)files_.size()) { jump_to_ = -1; break; }
            path = files_[idx];
        }
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) {
            ESP_LOGW(TAG, "open failed: %s", path.c_str());
            int nxt = PickNext(true);
            if (nxt < 0 || nxt == idx) break;
            jump_to_ = nxt;
            continue;
        }
        fseek(f, 0, SEEK_END);
        long fsize = ftell(f);

        bool is_wav = HasExt(path, "wav");
        track_is_wav_ = is_wav;
        track_bytes_per_sec_ = 16000;
        track_data_start_ = 0;
        track_data_size_ = (int)fsize;
        track_rate_ = 0;
        track_channels_ = 1;
        dur_sec_ = fsize * 8 / 128000;  // предварительная оценка
        pos_bytes_ = 0;
        pos_sec_ = 0;
        played_samples_ = 0;
        total_bytes_ = (int)fsize;

        esp_audio_simple_dec_handle_t dec = nullptr;
        esp_audio_simple_dec_cfg_t dec_cfg = {};
        esp_aac_dec_cfg_t aac_cfg = {};

        if (is_wav) {
            // Парсим RIFF: ищем fmt и data
            uint8_t hdr[44];
            fseek(f, 0, SEEK_SET);
            if (fread(hdr, 1, 44, f) == 44 && memcmp(hdr, "RIFF", 4) == 0 &&
                memcmp(hdr + 8, "WAVE", 4) == 0) {
                int ch = hdr[22] | (hdr[23] << 8);
                int byterate = hdr[28] | (hdr[29] << 8) | (hdr[30] << 16) | (hdr[31] << 24);
                int bits = hdr[34] | (hdr[35] << 8);
                int rate = hdr[24] | (hdr[25] << 8) | (hdr[26] << 16) | (hdr[27] << 24);
                if (byterate > 0 && rate > 0) {
                    track_channels_ = ch >= 2 ? 2 : 1;
                    track_bytes_per_sec_ = byterate;
                    track_data_start_ = 44;
                    track_data_size_ = (int)fsize - 44;
                    track_rate_ = rate;
                    if (bits != 16) is_wav = false;  // только 16-бит PCM
                    dur_sec_ = track_data_size_ / std::max(byterate, 1);
                }
            }
            if (is_wav) fseek(f, track_data_start_, SEEK_SET);
        }

        if (!is_wav) {
            // MP3/AAC: определяем тип по расширению и сниффу
            bool aac_ext = HasExt(path, "aac") || HasExt(path, "m4a");
            uint8_t head[2] = {0, 0};
            fseek(f, 0, SEEK_SET);
            if (fread(head, 1, 2, f) == 2 && head[0] == 0xFF && (head[1] & 0xE0) == 0xE0 &&
                (head[1] & 0x06) == 0) aac_ext = true;
            if (aac_ext) {
                dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
                aac_cfg.aac_plus_enable = true;
                dec_cfg.dec_cfg = &aac_cfg;
                dec_cfg.cfg_size = sizeof(aac_cfg);
            } else {
                dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
            }
            dec_cfg.use_frame_dec = false;
            int kbps = 128, srate = 44100;
            if (!aac_ext) {
                Mp3Probe(f, kbps, srate);
                track_bytes_per_sec_ = kbps * 1000 / 8;
            }
            dur_sec_ = fsize * 8 / std::max(kbps * 1000, 1);
            fseek(f, 0, SEEK_SET);
            if (esp_audio_simple_dec_open(&dec_cfg, &dec) != ESP_AUDIO_ERR_OK || dec == nullptr) {
                ESP_LOGW(TAG, "decoder open failed");
                fclose(f);
                int nxt = PickNext(true);
                if (nxt < 0 || nxt == idx) break;
                jump_to_ = nxt;
                continue;
            }
        }

        ESP_LOGI(TAG, "playing: %s (%s)", BaseName(path).c_str(), is_wav ? "wav" : "mp3/aac");
        in_buf_.clear();
        CreateResampler(is_wav ? track_rate_ : 0);

        // префилл ~24 КБ, как в радио: без него первые секунды декодер
        // голодает и звук рвётся; дальше читаем не чаще, чем буфер просел
        if (!is_wav) {
            while (in_buf_.size() < 24576 && !want_stop_) {
                size_t n = fread(chunk.data(), 1, chunk.size(), f);
                if (n == 0) break;
                in_buf_.insert(in_buf_.end(), chunk.begin(), chunk.begin() + n);
            }
        }

        int eof_streak = 0;
        esp_audio_simple_dec_info_t sinfo = {};
        bool info_known = false;
        long long consumed_total = 0;   // байты, реально ушедшие в декодер
        int dur_recheck_at = 10;        // следующая точка переоценки длительности
        while (!want_stop_ && jump_to_.load() == idx) {
            if (paused_.load()) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }

            int sb = seek_bytes_.exchange(-1);
            if (sb >= 0) {
                fseek(f, sb, SEEK_SET);
                in_buf_.clear();
                consumed_total = 0;
                // позиция на момент перемотки — из байтового смещения
                if (track_bytes_per_sec_ > 0) {
                    int off = sb - track_data_start_;
                    if (off < 0) off = 0;
                    pos_sec_ = off / track_bytes_per_sec_;
                    if (track_rate_ > 0) {
                        played_samples_ = (long long)off * track_rate_ / track_bytes_per_sec_;
                    }
                }
                if (dec != nullptr) {
                    esp_audio_simple_dec_close(dec);
                    dec = nullptr;
                    if (esp_audio_simple_dec_open(&dec_cfg, &dec) != ESP_AUDIO_ERR_OK) {
                        dec = nullptr;
                        break;
                    }
                    info_known = false;  // после перескока — заново узнать частоту
                }
            }

            bool need_read = is_wav || in_buf_.size() < 12288;
            size_t read_n = need_read ? fread(chunk.data(), 1, chunk.size(), f) : 0;

            if (is_wav) {
                CreateResampler(track_rate_);
                if (read_n > 0) {
                    // позиция по байтам считается после фактического вывода,
                    // иначе она убегает вперёд во время паузы-диалога
                    if (EmitPcm(chunk.data(), (int)read_n, track_channels_, track_rate_)) {
                        pos_bytes_ = pos_bytes_.load() + (int)read_n;
                        if (track_bytes_per_sec_ > 0) {
                            int played = pos_bytes_.load() - track_data_start_;
                            if (played < 0) played = 0;
                            pos_sec_ = played / track_bytes_per_sec_;
                        }
                    }
                } else {
                    eof_streak++;
                    if (eof_streak > 2) break;
                }
                continue;
            }
            if (read_n > 0) in_buf_.insert(in_buf_.end(), chunk.begin(), chunk.begin() + read_n);
            if (in_buf_.empty()) { eof_streak++; if (eof_streak > 2) break; continue; }

            while (!in_buf_.empty() && !want_stop_ && jump_to_.load() == idx) {
                if (paused_.load()) break;
                esp_audio_simple_dec_raw_t raw = {};
                raw.buffer = (uint8_t*)in_buf_.data();
                raw.len = (int)in_buf_.size();
                raw.eos = false;
                esp_audio_simple_dec_out_t out_frame = {};
                out_frame.buffer = out_buf.data();
                out_frame.len = (int)out_buf.size();
                out_frame.decoded_size = 0;
                out_frame.needed_size = 0;
                auto dr = esp_audio_simple_dec_process(dec, &raw, &out_frame);
                if (dr == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    out_buf.resize((size_t)out_frame.needed_size + 1024);
                    continue;
                }
                if (dr != ESP_AUDIO_ERR_OK) {
                    size_t step = std::min<size_t>(in_buf_.size(), 64);
                    in_buf_.erase(in_buf_.begin(), in_buf_.begin() + step);
                    break;
                }
                int consumed = raw.consumed;
                if (consumed > 0) {
                    size_t c = std::min((size_t)consumed, in_buf_.size());
                    in_buf_.erase(in_buf_.begin(), in_buf_.begin() + c);
                    consumed_total += consumed;
                }
                if (out_frame.decoded_size > 0) {
                    if (!info_known &&
                        esp_audio_simple_dec_get_info(dec, &sinfo) == ESP_AUDIO_ERR_OK) {
                        info_known = true;
                        track_rate_ = (int)sinfo.sample_rate;
                        track_channels_ = (int)sinfo.channel;
                        CreateResampler(track_rate_);
                        if (track_rate_ > 0 && track_channels_ > 0) {
                            // уточняем длительность по фактическим параметрам
                            int bps = track_bytes_per_sec_;
                            dur_sec_ = (int)((long long)fsize * 8 / std::max(bps * 8, 1));
                        }
                    }
                    bool emitted = EmitPcm(out_buf.data(), (int)out_frame.decoded_size,
                                           track_channels_, track_rate_);
                    // прогресс — только по реально прозвучавшим сэмплам, иначе
                    // ползунок убегает вперёд (читаем быстрее, чем играем)
                    if (emitted) {
                        int frames = (int)out_frame.decoded_size / 2 /
                                     (track_channels_ >= 2 ? 2 : 1);
                        if (track_rate_ > 0) {
                            long long ps = played_samples_.load() + frames;
                            played_samples_ = ps;
                            pos_sec_ = (int)(ps / track_rate_);
                            // переоценка длительности VBR по фактическому битрейту
                            int elapsed = (int)(ps / track_rate_);
                            if (elapsed >= 10 && consumed_total > 4096 &&
                                elapsed >= dur_recheck_at) {
                                dur_recheck_at = elapsed + 5;
                                long long avg_bps = consumed_total * 8 / std::max(1, elapsed);
                                if (avg_bps > 0) {
                                    int d_new = (int)((long long)fsize * 8 / avg_bps);
                                    int d_old = dur_sec_.load();
                                    if (d_old > 0 && d_new > 0 &&
                                        std::abs(d_new - d_old) * 100 / d_old > 10) {
                                        ESP_LOGI(TAG, "dur refine %d -> %d s", d_old, d_new);
                                        dur_sec_ = d_new;
                                    }
                                }
                            }
                        }
                    }
                }
                if (consumed <= 0) break;
            }
            if (in_buf_.size() > kInBufLimit) {
                in_buf_.erase(in_buf_.begin(), in_buf_.begin() + 16384);
            }
        }

        if (dec) esp_audio_simple_dec_close(dec);
        fclose(f);
        CloseResampler();

        // конец трека: что дальше?
        if (want_stop_) break;
        if (jump_to_.load() == idx) {
            int nxt = PickNext(false);
            jump_to_ = nxt;
        }
    }

    CloseResampler();
    bool was_me = (task_ == xTaskGetCurrentTaskHandle());
    if (was_me) {
        playing_ = false;
        task_ = nullptr;
        want_stop_ = false;
        current_ = -1;
        pos_sec_ = 0;
        FaceEngine::GetInstance().SetMediaPlaying(false);
    }
    ESP_LOGI(TAG, "music task finished");
}
