#pragma once
// sd_music.h — музыкальный плеер с microSD (стиль Winamp).
// Скан каталога /sdcard (глубина 2), декодирование MP3 (esp_audio_simple_dec)
// и WAV (прямой PCM), 3-полосный эквалайзер (biquad), режимы shuffle/repeat,
// перемотка ±10 с и по ползунку. Вывод — через AudioCodec::OutputData(),
// только когда устройство в kDeviceStateIdle. Пауза удерживает позицию файла.

#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class SdMusic {
public:
    static SdMusic& GetInstance();

    bool MountAndScan();      // монтирует SD (однократно) и пересканирует список
    void ScanAsync();         // тот же скан, но в фоновой задаче, не чаще ~15 с
    bool IsMounted() const { return mounted_.load(); }
    std::vector<std::string> Files();
    int FileCount();
    std::string FileTitle(int idx);   // имя без каталога и расширения

    bool Play(int index);
    void Stop();
    void Next(bool manual);
    void Prev();
    void SetPaused(bool p);
    bool IsPlaying() const { return playing_.load(); }
    bool IsPaused() const { return paused_.load(); }
    int CurrentIndex() const { return current_.load(); }
    std::string CurrentTitle();

    int PositionSec();
    int DurationSec();

    bool Shuffle() const { return shuffle_.load(); }
    bool Repeat() const { return repeat_.load(); }
    void SetShuffle(bool on);
    void SetRepeat(bool on);

    void SeekDelta(int delta_sec);
    void SeekFraction(float f);   // 0..1

    // Эквалайзер: полосы 0=низ,1=середина,2=верх, -12..+12 дБ
    int Eq(int band);
    void SetEq(int low, int mid, int high);

private:
    SdMusic() = default;
    static void PlayerEntry(void* arg);
    static void ScanEntry(void* arg);
    void PlayerTask();
    bool Mount();
    int PickNext(bool manual);

    std::mutex mutex_;
    std::vector<std::string> files_;

    std::atomic<bool> mounted_{false};
    std::atomic<bool> playing_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> want_stop_{false};
    std::atomic<int> current_{-1};
    std::atomic<int> jump_to_{-1};       // «переключить на трек N»
    std::atomic<int> seek_bytes_{-1};    // целевая позиция в байтах
    std::atomic<bool> shuffle_{false};
    std::atomic<bool> repeat_{false};
    TaskHandle_t task_ = nullptr;

    // только из задачи плеера
    void CreateResampler(int src_rate);
    void CloseResampler();
    void ApplyEq(int16_t* s, int n, int sample_rate);
    bool EmitPcm(const uint8_t* pcm, int bytes, int channels, int sample_rate);
    std::vector<uint8_t> in_buf_;
    std::vector<int16_t> mono_buf_;
    float eq_g_[3] = {0.0f, 0.0f, 0.0f};   // дБ
    float bq_[3][5] = {};                  // коэф. biquad (b0,b1,b2,a1,a2)
    void* resampler_ = nullptr;            // esp_ae_rate_cvt: частота трека -> частота кодека
    int resampler_rate_ = 0;
    std::vector<int16_t> res_buf_;
    std::vector<int16_t> out_v_;          // буфер вывода без аллокаций на каждом кадре
    float bq_x1_[3] = {0,0,0}, bq_x2_[3] = {0,0,0};
    float bq_y1_[3] = {0,0,0}, bq_y2_[3] = {0,0,0};
    int bq_rate_ = 0;
    int track_bytes_per_sec_ = 0;
    int track_data_start_ = 0;
    int track_data_size_ = 0;
    int track_rate_ = 0;
    int track_channels_ = 1;
    bool track_is_wav_ = false;
    std::atomic<int> dur_sec_{0};
    std::atomic<int> pos_sec_{0};
    std::atomic<int> pos_bytes_{0};
    std::atomic<long long> played_samples_{0};  // декодированные сэмплы (точная позиция)
    TaskHandle_t scan_task_ = nullptr;
    std::atomic<int> total_bytes_{0};
};
