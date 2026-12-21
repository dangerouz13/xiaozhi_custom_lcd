#pragma once
// mic_tuning.h — runtime-настройки микрофона ESP32-S3 (ES8311 + AFE) и
// снимок метрик уровня сигнала до/после AFE.
//
// Хранятся в NVS (namespace "mic") и меняются из веб-интерфейса (/api/mic)
// без перепрошивки:
//   pga    — усиление PGA ES8311, 0..42 дБ шагом 6 дБ (регистр 0x16)
//   boost  — цифровой буст ADC ES8311, регистр 0x17: 0xBF/0xCB/0xD7 (0/+6/+12 дБ)
//   agc    — включён ли AGC в AFE
//   agc_mode — 0 = WebRTC, 1 = WakeNet
//   agc_gain — compression gain AGC, дБ
//   agc_target — target level AGC в -dBFS (3 = -3 dBFS)
//
// Изменения PGA/boost применяются к ES8311 сразу (если кодек открыт);
// изменения AGC требуют пересоздания AFE — AfeAudioEngine делает это в
// своём ProcessingTask по запросу MicTuning::RequestAfeReload().

#include <cstdint>
#include <functional>
#include <string>

struct MicTuningConfig {
    int pga_db = 30;
    int boost_db = 12;
    bool agc = true;
    int agc_mode = 0;        // 0 = AFE_AGC_MODE_WEBRTC, 1 = AFE_AGC_MODE_WAKENET
    int agc_gain_db = 12;
    int agc_target_dbfs = 3; // положительное число = -дБFS (3 -> -3 dBFS)
};

struct MicMetricsSnapshot {
    float raw_peak_db = -120.0f;
    float raw_rms_db = -120.0f;
    float raw_clip_pct = 0.0f;
    float afe_peak_db = -120.0f;
    float afe_rms_db = -120.0f;
    float afe_clip_pct = 0.0f;
    int vad = -1;             // 0 = silence, 1 = speech, -1 = неизвестно
    uint32_t updated_ms = 0;  // uptime, мс (0 = метрик ещё не было)
};

namespace MicTuning {

MicTuningConfig Clamp(MicTuningConfig cfg);
// Загружает настройки из NVS (лениво, кэширует в RAM).
MicTuningConfig Get();
// Нормализует и сохраняет в NVS + обновляет кэш.
void Save(const MicTuningConfig& cfg);
// Значение регистра 0x17 ES8311 для буста 0/6/12 дБ.
int BoostRegValue(int boost_db);

// Пересоздание AFE по запросу (колбэк регистрирует AfeAudioEngine).
void SetAfeReloader(std::function<void()> cb);
void RequestAfeReload();

void PublishMetrics(const MicMetricsSnapshot& snapshot);
MicMetricsSnapshot GetMetrics();

// Тест микрофона из веб-интерфейса (вкладка «Микрофон»): пока включён —
// AfeAudioEngine собирает метрики и пишет их в лог; после остановки теста
// шум в логе прекращается. По умолчанию выключен.
void SetMetricsEnabled(bool enabled);
bool MetricsEnabled();

}  // namespace MicTuning
