// radio_player.cc — интернет-радио для xiaozhi.
// Поток HTTP (MP3 или AAC) -> esp_audio_simple_dec -> микс в моно ->
// ресемпл в частоту выходного кодека (24 кГц) -> громкость ->
// AudioCodec::OutputData(). Пишем в кодек только когда устройство в
// kDeviceStateIdle: во время диалога (Listening/Speaking) кадры отбрасываются,
// чтобы не мешать голосовому каналу.

#include "radio_player.h"
#include <esp_wifi.h>
#include "sd_music.h"
#include "face_engine.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_audio_simple_dec.h>
#include <esp_audio_simple_dec_default.h>
#include "esp_ae_rate_cvt.h"
#include "esp_audio_types.h"

#include "audio_codec.h"
#include "board.h"
#include "http.h"
#include "application.h"
#include "device_state.h"
#include "settings.h"

#define TAG "RadioPlayer"

namespace {

constexpr int kHttpTimeoutMs = 10000;
constexpr size_t kChunkSize = 4096;        // чтение из HTTP (крупнее — меньше пауз)
constexpr size_t kInBufLimit = 32768;      // предохранитель входного буфера
constexpr size_t kPrebufBytes = 16384;     // стартовый запас (~0.5-1 с)
constexpr size_t kLowMarkBytes = 8192;
constexpr size_t kDecodeOutInit = 8192;
constexpr uint32_t kRadioTaskStack = 20480;
constexpr UBaseType_t kRadioTaskPriority = 2;
constexpr int kMaxStations = 64;

const char* const kDefaultStations[][2] = {
    {"Радио Шансон", "https://chanson.hostingradio.ru:8041/chanson128.mp3"},
    {"Европа Плюс", "http://ep128.hostingradio.ru:8030/ep128"},
    {"Ретро FM 90-е", "http://retro90.hostingradio.ru:8025/retro90-128.mp3"},
    {"Дорожное радио", "http://emgregion.hostingradio.ru:8064/moscow.dorognoe.mp3"},
    {"Вести FM", "http://icecast.vgtrk.cdnvideo.ru/vestifm_mp3_128kbps"},
    {"Радио Культура", "http://icecast.vgtrk.cdnvideo.ru/kulturafm_mp3_128kbps"},
    {"Книга FM", "http://bookradio.hostingradio.ru:8069/fm"},
    {"Радио Москвы", "http://icecast.vgtrk.cdnvideo.ru/moscowtalk128"},
};
constexpr int kDefaultStationCount = 8;

bool IsAacUrl(const std::string& url) {
    return url.find(".aac") != std::string::npos || url.find(".aacp") != std::string::npos;
}

// Формат по первым байтам: ADTS AAC (синхро FF Fx с нулевым «слоем») или MP3.
bool SniffIsAac(const uint8_t* d, size_t n, const std::string& url) {
    if (n >= 2 && d[0] == 0xFF && (d[1] & 0xE0) == 0xE0) {
        return (d[1] & 0x06) == 0;  // слой 0 — ADTS, у MP3 слой не нулевой
    }
    return IsAacUrl(url);
}

// Локальное радио пишет звук в кодек только в kDeviceStateIdle. Если в этот
// момент идёт голосовая сессия (Listening после авто-ответа или Speaking),
// EmitPcm раньше молча выбрасывал все кадры — радио «запускалось» без звука.
// При старте радио из экрана/веб-страницы аккуратно завершаем сессию: listen
// stop сообщаем серверу, речь ассистента прерываем, декодер сбрасываем.
void RequestIdleForLocalMedia() {
    auto& app = Application::GetInstance();
    DeviceState st = app.GetDeviceState();
    if (st == kDeviceStateIdle) return;
    ESP_LOGI(TAG, "request idle for local media (state=%d)", (int)st);
    app.Schedule([]() {
        auto& a = Application::GetInstance();
        DeviceState s = a.GetDeviceState();
        if (s == kDeviceStateListening) {
            a.StopListening();  // sends listen/stop, then state -> idle
        } else if (s == kDeviceStateSpeaking) {
            a.AbortSpeaking(kAbortReasonNone);
            a.GetAudioService().ResetDecoder();
            a.SetDeviceState(kDeviceStateIdle);
        } else if (s == kDeviceStateConnecting) {
            a.SetDeviceState(kDeviceStateIdle);
        }
    });
}

}  // namespace

RadioPlayer& RadioPlayer::GetInstance() {
    static RadioPlayer inst;
    return inst;
}

// ---------------- список станций ----------------

std::vector<RadioPlayer::Station> RadioPlayer::GetStations() {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadStations();
    return stations_;
}

std::string RadioPlayer::CurrentName() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!playing_.load()) return "";
    if (!pending_url_.empty()) return pending_name_;
    int idx = current_index_.load();
    if (idx < 0 || idx >= (int)stations_.size()) return "";
    return stations_[idx].name;
}

std::string RadioPlayer::AddStation(const std::string& name, const std::string& url) {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadStations();
    std::string n = name;
    std::string u = url;
    while (!n.empty() && (n.front() == ' ' || n.front() == '\t')) n.erase(n.begin());
    while (!n.empty() && (n.back() == ' ' || n.back() == '\t')) n.pop_back();
    while (!u.empty() && (u.front() == ' ' || u.front() == '\t')) u.erase(u.begin());
    while (!u.empty() && (u.back() == ' ' || u.back() == '\t')) u.pop_back();
    if (n.empty()) return "пустое название";
    if (n.size() > 64) n.resize(64);
    if (u.compare(0, 7, "http://") != 0 && u.compare(0, 8, "https://") != 0) {
        return "URL должен начинаться с http:// или https://";
    }
    if (u.size() > 256) return "URL слишком длинный";
    if ((int)stations_.size() >= kMaxStations) return "слишком много станций (лимит 64)";
    for (auto& st : stations_) {
        if (st.url == u) return "такая станция уже есть";
    }
    stations_.push_back({n, u});
    SaveStations();
    return "";
}

bool RadioPlayer::DeleteStation(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadStations();
    if (index < 0 || index >= (int)stations_.size()) return false;
    // играемую станцию не удаляем — сначала остановить
    if (playing_.load() && (int)current_index_.load() == index) return false;
    stations_.erase(stations_.begin() + index);
    if ((int)current_index_.load() > index) current_index_--;
    SaveStations();
    return true;
}

// ---------------- воспроизведение ----------------

void RadioPlayer::StopAndWait() {
    want_stop_ = true;
    // Чтение из HTTP может блокироваться до таймаута (10 с) — ждём, пока
    // задача реально завершится, иначе нельзя переиспользовать её стек.
    const bool active = playing_.load() || !task_exited_.load();
    for (int i = 0; i < 280 && (playing_.load() || !task_exited_.load()); ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    // Задача могла выставить флаг и ещё не дойти до vTaskDelete.
    if (active) vTaskDelay(pdMS_TO_TICKS(50));
}

bool RadioPlayer::StartTaskLocked() {
    if (!task_exited_.load()) return false;  // прошлый таск ещё не вышел
    task_exited_.store(false);
    TaskHandle_t t = nullptr;
    // Стек плеера — в PSRAM (как у AFE): внутренней RAM на новый таск
    // (20 КБ подряд) не хватает при активном декодере/обложке.
    if (radio_stack_ == nullptr) {
        radio_stack_ = static_cast<StackType_t*>(
            heap_caps_malloc(kRadioTaskStack * sizeof(StackType_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (radio_stack_ != nullptr) {
        if (radio_tcb_ == nullptr) {
            radio_tcb_ = static_cast<StaticTask_t*>(
                heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
        }
        if (radio_tcb_ != nullptr) {
            t = xTaskCreateStatic(PlayerEntry, "radio", kRadioTaskStack, this,
                                  kRadioTaskPriority, radio_stack_, radio_tcb_);
        }
    }
    if (t == nullptr) {
        // Фоллбэк на обычный таск (если PSRAM недоступна).
        if (xTaskCreate(PlayerEntry, "radio", kRadioTaskStack, this,
                        kRadioTaskPriority, &t) != pdPASS) {
            t = nullptr;
        }
    }
    if (t == nullptr) {
        task_exited_.store(true);
        return false;
    }
    task_ = t;
    return true;
}

bool RadioPlayer::Play(int index) {
    SdMusic::GetInstance().Stop();  // радио и музыка с SD не играют одновременно
    {
        std::lock_guard<std::mutex> lock(mutex_);
        LoadStations();
        if (index < 0 || index >= (int)stations_.size()) return false;
    }
    if (playing_.load() && (int)current_index_.load() == index && task_ != nullptr) return true;

    StopAndWait();
    RequestIdleForLocalMedia();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Станция — не oneshot-трек: не тащим хвосты прошлого PlayUrl
        // (иначе после веб-трека следующий Play играл бы его же и глох по EOF).
        pending_url_.clear();
        pending_name_.clear();
        oneshot_ = false;
        oneshot_finished_ = false;
        ++play_gen_;
        pending_index_ = index;
        want_stop_ = false;
        playing_ = true;
        current_index_ = index;
        if (!StartTaskLocked()) {
            playing_ = false;
            ESP_LOGE(TAG, "Failed to create radio task");
            return false;
        }
    }
    FaceEngine::GetInstance().SetMediaPlaying(true);
    Settings s("radio", true);
    s.SetInt("last", index);
    ESP_LOGI(TAG, "play: %d", index);
    return true;
}

bool RadioPlayer::PlayUrl(const std::string& url, const std::string& name, bool oneshot) {
    SdMusic::GetInstance().Stop();  // радио/трек и музыка с SD не играют одновременно
    StopAndWait();
    RequestIdleForLocalMedia();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_url_ = url;
        pending_name_ = name.empty() ? url : name;
        pending_index_ = -1;
        want_stop_ = false;
        playing_ = true;
        current_index_ = -1;
        oneshot_ = oneshot;
        oneshot_finished_ = false;
        ++play_gen_;
        if (!StartTaskLocked()) {
            playing_ = false;
            ESP_LOGE(TAG, "Failed to create radio task");
            return false;
        }
    }
    FaceEngine::GetInstance().SetMediaPlaying(true);
    ESP_LOGI(TAG, "play url: %s", pending_name_.c_str());
    return true;
}

void RadioPlayer::Stop() {
    want_stop_ = true;
    oneshot_finished_ = false;
    ++play_gen_;
    FaceEngine::GetInstance().SetMediaPlaying(false);
}

void RadioPlayer::PlayerEntry(void* arg) {
    auto* self = static_cast<RadioPlayer*>(arg);
    self->PlayerTask();
    self->task_exited_.store(true);
    vTaskDelete(nullptr);
}

void RadioPlayer::LoadStations() {
    if (loaded_) return;
    loaded_ = true;
    Settings s("radio", true);
    volume_ = std::clamp((int)s.GetInt("vol", 80), 0, 100);
    int count = (int)s.GetInt("count", 0);
    if (count <= 0) {
        for (int i = 0; i < kDefaultStationCount; ++i) {
            stations_.push_back({kDefaultStations[i][0], kDefaultStations[i][1]});
        }
        SaveStations();
        return;
    }
    char key[16];
    for (int i = 0; i < count; ++i) {
        snprintf(key, sizeof(key), "name%d", i);
        std::string name = s.GetString(key, "");
        snprintf(key, sizeof(key), "url%d", i);
        std::string url = s.GetString(key, "");
        if (!url.empty()) stations_.push_back({name.empty() ? url : name, url});
    }
    if (stations_.empty()) {
        for (int i = 0; i < kDefaultStationCount; ++i) {
            stations_.push_back({kDefaultStations[i][0], kDefaultStations[i][1]});
        }
    }
}

void RadioPlayer::SaveStations() {
    Settings s("radio", true);
    s.SetInt("count", (int32_t)stations_.size());
    s.SetInt("vol", volume_.load());
    char key[16];
    for (int i = 0; i < (int)stations_.size(); ++i) {
        snprintf(key, sizeof(key), "name%d", i);
        s.SetString(key, stations_[i].name);
        snprintf(key, sizeof(key), "url%d", i);
        s.SetString(key, stations_[i].url);
    }
}

void RadioPlayer::SetVolume(int v) {
    v = std::clamp(v, 0, 100);
    volume_ = v;
    Settings s("radio", true);
    s.SetInt("vol", v);
}

void RadioPlayer::CreateResampler(int src_rate) {
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr || src_rate <= 0) return;
    int dst = codec->output_sample_rate();
    if (src_rate == dst) return;
    if (resampler_ != nullptr && resampler_rate_ == src_rate) return;
    CloseResampler();
    esp_ae_rate_cvt_cfg_t cfg = {
        .src_rate = (uint32_t)src_rate, .dest_rate = (uint32_t)dst,
        .channel = ESP_AUDIO_MONO, .bits_per_sample = ESP_AUDIO_BIT16,
        .complexity = 2, .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
    };
    esp_ae_rate_cvt_handle_t h = nullptr;
    auto ret = esp_ae_rate_cvt_open(&cfg, &h);
    if (h == nullptr) {
        ESP_LOGE(TAG, "Failed to create resampler, err=%d", (int)ret);
        return;
    }
    resampler_ = (void*)h;
    resampler_rate_ = src_rate;
    ESP_LOGI(TAG, "resampler %d -> %d", src_rate, dst);
}

void RadioPlayer::CloseResampler() {
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close((esp_ae_rate_cvt_handle_t)resampler_);
        resampler_ = nullptr;
        resampler_rate_ = 0;
    }
}

bool RadioPlayer::EmitPcm(const uint8_t* pcm, int bytes, int channels, int sample_rate) {
    if (pcm == nullptr || bytes <= 0) return false;
    if (want_stop_.load()) return false;
    // Во время диалога (wake word, TTS, слушание) локальный звук не пишем в
    // кодек, но и не выбрасываем кадры молча: как SD-музыка, ждём Idle.
    // Иначе радио «играет» без звука и соединение живёт до обрыва потока.
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGI(TAG, "waiting for idle (state=%d)", (int)app.GetDeviceState());
        while (!want_stop_.load() &&
               app.GetDeviceState() != kDeviceStateIdle) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (want_stop_.load()) return false;
    }
    auto codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) return false;

    const int16_t* src = (const int16_t*)pcm;
    int ch = channels >= 2 ? 2 : 1;
    int frames = bytes / 2 / ch;
    if (frames <= 0) return false;

    // микс в моно
    mono_buf_.resize(frames);
    if (ch == 2) {
        for (int i = 0; i < frames; ++i) {
            mono_buf_[i] = (int16_t)(((int)src[2 * i] + (int)src[2 * i + 1]) / 2);
        }
    } else {
        memcpy(mono_buf_.data(), src, frames * sizeof(int16_t));
    }

    // ресемпл в частоту кодека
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

    // громкость (свои «радио»-проценты, штатная громкость кодека не трогается)
    float g = (float)volume_.load() / 100.0f;
    pcm_buf_.resize(out_frames);
    for (int i = 0; i < out_frames; ++i) {
        int v = (int)(out_p[i] * g);
        pcm_buf_[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    }

    if (!codec->output_enabled()) codec->EnableOutput(true);
    codec->OutputData(pcm_buf_);
    return true;
}

// ---------------- задача плеера ----------------

// Wi-Fi power save даёт паузы в приёме потока — звук «икает». Пока радио играет,
// держим PERFORMANCE и периодически подтверждаем (штатный код включает
// MAX_MODEM при переходе в idle).
static void KeepWifiPerf() {
    static uint32_t last_ms = 0;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (last_ms != 0 && now - last_ms < 2000) return;
    last_ms = now;
    esp_wifi_set_ps(WIFI_PS_NONE);
}

void RadioPlayer::PlayerTask() {
    const uint32_t my_gen = play_gen_.load();
    Station st;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pending_url_.empty()) {
            st = {pending_name_, pending_url_};
        } else {
            int idx = pending_index_;
            if (idx < 0 || idx >= (int)stations_.size()) {
                playing_ = false;
                task_ = nullptr;
                want_stop_ = false;
                return;
            }
            st = stations_[idx];
        }
    }

    static bool registered = false;
    if (!registered) {
        esp_audio_dec_register_default();
        esp_audio_simple_dec_register_default();
        registered = true;
    }

    std::vector<uint8_t> chunk(kChunkSize);
    std::vector<uint8_t> out_buf(kDecodeOutInit);
    std::vector<uint8_t> in_buf;
    in_buf.reserve(kPrebufBytes);
    // oneshot-трек (локальная «Волна/Музыка» через прокси сервера) умеет
    // докачиваться после обрыва сети через Range с места, докуда дочитали.
    const bool resumable = oneshot_.load();
    size_t stream_offset = 0;  // байт потока уже передано декодеру

    while (!want_stop_) {
        in_buf.clear();
        auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
        if (!http) {
            ESP_LOGE(TAG, "CreateHttp failed");
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        http->SetTimeout(kHttpTimeoutMs);
        http->SetHeader("Accept", "audio/mpeg, audio/aac, audio/*");
        http->SetHeader("Accept-Encoding", "identity");
        http->SetHeader("Icy-MetaData", "0");
        if (resumable && stream_offset > 0) {
            std::string range = "bytes=" + std::to_string(stream_offset) + "-";
            http->SetHeader("Range", range);
        }
        auto opened = http->Open("GET", st.url);
        if (!opened) {
            ESP_LOGW(TAG, "open failed: %s", opened.error().ToString().c_str());
            http->Close();
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        auto status = http->GetStatusCode();
        if (resumable && stream_offset > 0 && status && *status == 416) {
            // Запрошенный Range за пределами файла: трек уже дочитан.
            ESP_LOGW(TAG, "range not satisfiable (offset=%u) — end of track",
                     (unsigned)stream_offset);
            http->Close();
            if (play_gen_.load() == my_gen) oneshot_finished_ = true;
            want_stop_ = true;
            break;
        }
        if (!status || *status < 200 || *status >= 300) {
            ESP_LOGW(TAG, "HTTP status %d", status ? *status : -1);
            http->Close();
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }

        // первый кусок — на сниффинг формата
        bool sniff_failed = false;
        while (in_buf.empty() && !want_stop_) {
            auto r = http->Read((char*)chunk.data(), chunk.size());
            if (!r) {
                sniff_failed = true;
                break;
            }
            if (*r <= 0) break;  // EOF
            in_buf.insert(in_buf.end(), chunk.begin(), chunk.begin() + *r);
        }
        if (in_buf.empty()) {  // соединение закрылось или ошибка чтения
            http->Close();
            // Ошибка сети (не EOF) для oneshot — не конец трека: переподключимся
            // (с Range, если уже что-то проиграли).
            if (!sniff_failed && oneshot_.load()) {
                if (play_gen_.load() == my_gen) oneshot_finished_ = true;
                want_stop_ = true;
            }
            if (!want_stop_) vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        bool use_aac = SniffIsAac(in_buf.data(), in_buf.size(), st.url);

        esp_audio_simple_dec_cfg_t dec_cfg = {};
        esp_aac_dec_cfg_t aac_cfg = {};
        dec_cfg.use_frame_dec = false;
        if (use_aac) {
            dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
            aac_cfg.aac_plus_enable = true;
            dec_cfg.dec_cfg = &aac_cfg;
            dec_cfg.cfg_size = sizeof(aac_cfg);
        } else {
            dec_cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        }
        esp_audio_simple_dec_handle_t dec = nullptr;
        auto open_ret = esp_audio_simple_dec_open(&dec_cfg, &dec);
        if (open_ret != ESP_AUDIO_ERR_OK || dec == nullptr) {
            ESP_LOGW(TAG, "decoder open failed (%d)", (int)open_ret);
            http->Close();
            vTaskDelay(pdMS_TO_TICKS(3000));
            continue;
        }
        ESP_LOGI(TAG, "streaming: %s (%s), in_buf=%d", st.name.c_str(),
                 use_aac ? "aac" : "mp3", (int)in_buf.size());

        esp_audio_simple_dec_info_t info = {};
        bool info_ok = false;
        int err_streak = 0;
        esp_audio_simple_dec_raw_t raw = {};
        esp_audio_simple_dec_out_t out_frame = {};

        // Префилл: набираем запас данных до старта вывода, чтобы сетевые
        // паузы не рвали звук.
        while (in_buf.size() < kPrebufBytes && !want_stop_) {
            auto r = http->Read((char*)chunk.data(), chunk.size());
            if (!r || *r <= 0) break;
            in_buf.insert(in_buf.end(), chunk.begin(), chunk.begin() + *r);
        }

        while (!want_stop_) {
            KeepWifiPerf();
            // читаем из сети только когда буфер просел — так он держит запас
            if (in_buf.size() < kLowMarkBytes) {
                auto r = http->Read((char*)chunk.data(), chunk.size());
                if (!r) {
                    ESP_LOGW(TAG, "stream read failed (want_stop=%d, in_buf=%d)",
                             (int)want_stop_.load(), (int)in_buf.size());
                    break;
                }
                int n = *r;
                if (n <= 0) {
                    ESP_LOGW(TAG, "stream ended by peer (oneshot=%d, in_buf=%d)",
                             (int)oneshot_.load(), (int)in_buf.size());
                    // конец потока: для трека (oneshot) — стоп, для радио — переподключение
                    if (oneshot_.load()) {
                        if (play_gen_.load() == my_gen) oneshot_finished_ = true;
                        want_stop_ = true;
                    }
                    break;
                }
                in_buf.insert(in_buf.end(), chunk.begin(), chunk.begin() + n);
            }

            while (!in_buf.empty() && !want_stop_) {
                raw.buffer = (uint8_t*)in_buf.data();
                raw.len = (int)in_buf.size();
                raw.eos = false;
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
                    // сбойный фрагмент: отступаем понемногу, чтобы не зациклиться
                    if (++err_streak > 16) {
                        if (resumable) stream_offset += in_buf.size();
                        in_buf.clear();
                        err_streak = 0;
                    } else {
                        size_t step = std::min<size_t>(in_buf.size(), 64);
                        in_buf.erase(in_buf.begin(), in_buf.begin() + step);
                        if (resumable) stream_offset += step;
                    }
                    break;
                }
                err_streak = 0;

                int consumed = raw.consumed;
                if (consumed > 0) {
                    size_t c = std::min((size_t)consumed, in_buf.size());
                    in_buf.erase(in_buf.begin(), in_buf.begin() + c);
                    if (resumable) stream_offset += c;
                }
                if (out_frame.decoded_size > 0) {
                    if (!info_ok) {
                        if (esp_audio_simple_dec_get_info(dec, &info) == ESP_AUDIO_ERR_OK) {
                            info_ok = true;
                            CreateResampler(info.sample_rate);
                            ESP_LOGI(TAG, "decoded: sr=%d ch=%d vol=%d state=%d",
                                     (int)info.sample_rate, (int)info.channel,
                                     (int)volume_.load(),
                                     (int)Application::GetInstance().GetDeviceState());
                        }
                    }
                    EmitPcm(out_buf.data(), (int)out_frame.decoded_size,
                            info.channel, info.sample_rate);
                }
                if (consumed <= 0) break;  // декодеру мало данных — читаем ещё
            }

            if (in_buf.size() > kInBufLimit) {
                in_buf.erase(in_buf.begin(), in_buf.begin() + 16384);
                if (resumable) stream_offset += 16384;
            }
        }

        esp_audio_simple_dec_close(dec);
        http->Close();
        if (!want_stop_) vTaskDelay(pdMS_TO_TICKS(1000));  // переподключение
    }

    CloseResampler();
    bool was_me = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        was_me = (task_ == xTaskGetCurrentTaskHandle());
        if (was_me) {
            playing_ = false;
            task_ = nullptr;
            want_stop_ = false;
        }
    }
    if (was_me) FaceEngine::GetInstance().SetMediaPlaying(false);
    ESP_LOGI(TAG, "radio task finished");
}
