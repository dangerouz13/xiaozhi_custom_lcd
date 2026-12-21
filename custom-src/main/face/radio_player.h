#pragma once
// radio_player.h — интернет-радио (потоки MP3/AAC) для xiaozhi.
// Декодирование через esp_audio_simple_dec, вывод напрямую в AudioCodec,
// пока устройство в kDeviceStateIdle. Управление — из веб-интерфейса (FaceWeb).

#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <cstdint>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class RadioPlayer {
public:
    static RadioPlayer& GetInstance();

    struct Station { std::string name; std::string url; };

    // Список станций (при первом вызове подгружаются дефолтные)
    std::vector<Station> GetStations();
    // Возвращает пустую строку при успехе, иначе текст ошибки
    std::string AddStation(const std::string& name, const std::string& url);
    bool DeleteStation(int index);

    // Играем станцию по индексу из списка GetStations()
    bool Play(int index);
    // Играет произвольный mp3/aac-URL (трек по прямой ссылке).
    // oneshot=true — после конца файла останавливается (не переподключается).
    bool PlayUrl(const std::string& url, const std::string& name, bool oneshot);
    bool IsOneshot() const { return oneshot_.load(); }
    // true один раз, если oneshot-трек (PlayUrl(..., true)) естественно
    // доиграл до конца потока (не Stop/не замена другим PlayUrl).
    bool TakeOneshotFinished() { return oneshot_finished_.exchange(false); }
    void Stop();
    bool IsPlaying() const { return playing_.load(); }
    int CurrentIndex() const { return current_index_.load(); }
    std::string CurrentName();

    int Volume() const { return volume_.load(); }
    void SetVolume(int v);  // 0..100

private:
    RadioPlayer() = default;

    static void PlayerEntry(void* arg);
    void PlayerTask();
    // Запуск задачи плеера (стек в PSRAM, чтобы не зависеть от фрагментации
    // внутренней RAM). Вызывается под mutex_.
    bool StartTaskLocked();
    // Просит задачу остановиться и ждёт её завершения (до ~6 с)
    void StopAndWait();
    // Декодированный PCM -> моно -> ресемпл в частоту кодека -> громкость -> кодек.
    // Возвращает false, если звук писать не удалось/не нужно.
    bool EmitPcm(const uint8_t* pcm, int bytes, int channels, int sample_rate);
    void CreateResampler(int src_rate);
    void CloseResampler();
    void LoadStations();
    void SaveStations();

    std::mutex mutex_;
    std::vector<Station> stations_;
    bool loaded_ = false;

    int pending_index_ = -1;
    std::string pending_url_;   // если непуст — играем его (oneshot-трек), а не станцию
    std::string pending_name_;
    std::atomic<bool> playing_{false};
    std::atomic<bool> want_stop_{false};
    std::atomic<int> current_index_{-1};
    std::atomic<int> volume_{80};
    std::atomic<bool> oneshot_{false};
    std::atomic<bool> oneshot_finished_{false};
    std::atomic<uint32_t> play_gen_{0};
    TaskHandle_t task_ = nullptr;
    std::atomic<bool> task_exited_{true};
    StackType_t* radio_stack_ = nullptr;  // PSRAM
    StaticTask_t* radio_tcb_ = nullptr;   // internal

    void* resampler_ = nullptr;  // esp_ae_rate_cvt_handle_t
    int resampler_rate_ = 0;
    std::vector<int16_t> mono_buf_;
    std::vector<int16_t> res_buf_;
    std::vector<int16_t> pcm_buf_;
};
