#include "mic_tuning.h"

#include <esp_log.h>

#include <atomic>
#include <mutex>

#include "settings.h"

#define TAG "MicTuning"

namespace {

std::mutex g_mutex;
bool g_loaded = false;
MicTuningConfig g_cfg;
std::function<void()> g_afe_reloader;
bool g_afe_reload_pending = false;
MicMetricsSnapshot g_metrics;
std::atomic<bool> g_metrics_enabled{false};

int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

MicTuningConfig ReadFromNvsLocked() {
    Settings s("mic", true);
    MicTuningConfig c;
    c.pga_db = (int)s.GetInt("pga", c.pga_db);
    c.boost_db = (int)s.GetInt("boost", c.boost_db);
    c.agc = s.GetBool("agc", c.agc);
    c.agc_mode = (int)s.GetInt("agc_mode", c.agc_mode);
    c.agc_gain_db = (int)s.GetInt("agc_gain", c.agc_gain_db);
    c.agc_target_dbfs = (int)s.GetInt("agc_target", c.agc_target_dbfs);
    return c;
}

}  // namespace

namespace MicTuning {

MicTuningConfig Clamp(MicTuningConfig cfg) {
    // ES8311 PGA: шаг 6 дБ, 0..42 дБ (es8311_set_mic_gain округляет вниз).
    int pga = ClampInt(cfg.pga_db, 0, 42);
    cfg.pga_db = ((pga + 3) / 6) * 6;
    // ADC boost: только 0 / +6 / +12 дБ (0xBF / 0xCB / 0xD7).
    if (cfg.boost_db < 3) {
        cfg.boost_db = 0;
    } else if (cfg.boost_db < 9) {
        cfg.boost_db = 6;
    } else {
        cfg.boost_db = 12;
    }
    cfg.agc_mode = cfg.agc_mode == 1 ? 1 : 0;
    // WebRTC AGC: compression gain 0..30 дБ, target level 0..31 (-дБFS).
    cfg.agc_gain_db = ClampInt(cfg.agc_gain_db, 0, 30);
    cfg.agc_target_dbfs = ClampInt(cfg.agc_target_dbfs, 0, 31);
    return cfg;
}

MicTuningConfig Get() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_loaded) {
        g_cfg = Clamp(ReadFromNvsLocked());
        g_loaded = true;
    }
    return g_cfg;
}

void Save(const MicTuningConfig& cfg) {
    MicTuningConfig c = Clamp(cfg);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_cfg = c;
        g_loaded = true;
    }
    Settings s("mic", true);
    s.SetInt("pga", c.pga_db);
    s.SetInt("boost", c.boost_db);
    s.SetBool("agc", c.agc);
    s.SetInt("agc_mode", c.agc_mode);
    s.SetInt("agc_gain", c.agc_gain_db);
    s.SetInt("agc_target", c.agc_target_dbfs);
    ESP_LOGI(TAG, "saved mic tuning: PGA=%d dB, ADC boost=+%d dB, AGC=%d mode=%d target=-%d dBFS gain=%d dB",
             c.pga_db, c.boost_db, c.agc ? 1 : 0, c.agc_mode, c.agc_target_dbfs, c.agc_gain_db);
}

int BoostRegValue(int boost_db) {
    // Та же градация, что и в Clamp(): <3 -> 0 дБ, <9 -> +6 дБ, иначе +12 дБ.
    if (boost_db < 3) {
        return 0xBF;
    }
    if (boost_db < 9) {
        return 0xCB;
    }
    return 0xD7;
}

void SetAfeReloader(std::function<void()> cb) {
    std::function<void()> pending;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_afe_reloader = std::move(cb);
        if (g_afe_reload_pending) {
            g_afe_reload_pending = false;
            pending = g_afe_reloader;
        }
    }
    if (pending) {
        pending();
    }
}

void RequestAfeReload() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_afe_reloader) {
            g_afe_reload_pending = true;
            return;
        }
        cb = g_afe_reloader;
    }
    cb();
}

void PublishMetrics(const MicMetricsSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_metrics = snapshot;
}

MicMetricsSnapshot GetMetrics() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_metrics;
}

void SetMetricsEnabled(bool enabled) {
    bool was = g_metrics_enabled.exchange(enabled);
    if (was != enabled) {
        ESP_LOGI(TAG, "mic test %s", enabled ? "started" : "stopped");
    }
    if (!enabled && was) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_metrics = MicMetricsSnapshot{};
    }
}

bool MetricsEnabled() { return g_metrics_enabled.load(); }

}  // namespace MicTuning
