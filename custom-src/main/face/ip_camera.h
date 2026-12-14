#pragma once
// ip_camera.h — «зрение» через внешнюю IP-камеру (на FNK0104B нет шлейфа под камеру).
// Поддерживает snapshot-URL и MJPEG-потоки: из потока берётся свежий кадр JPEG.
// Класс реализует штатный интерфейс Camera, поэтому встроенный vision-цикл xiaozhi
// (MCP-инструмент self.camera.take_photo) работает без изменений.

#include "boards/common/camera.h"
#include <string>
#include <vector>
#include <mutex>
#include <atomic>

class IpCamera : public Camera {
public:
    IpCamera();

    // Camera interface
    void SetExplainUrl(const std::string& url, const std::string& token) override;
    bool Capture() override;
    bool SetHMirror(bool enabled) override { mirror_ = enabled; return true; }
    bool SetVFlip(bool enabled) override { vflip_ = enabled; return true; }
    std::expected<std::string, std::string> Explain(const std::string& question) override;
    std::expected<std::string, std::string> Explain(const std::string& question,
                                                    const std::string& url,
                                                    const std::string& token) override;

    // Конфигурация
    void SetUrl(const std::string& url);
    std::string GetUrl() const { return url_; }
    void LoadFromNvs();

    // Последний снятый кадр (JPEG) — для веб-предпросмотра
    std::vector<uint8_t> LastFrame();

    static IpCamera& GetInstance() {
        static IpCamera inst;
        return inst;
    }

private:
    bool FetchFrame(std::vector<uint8_t>& out_jpeg);
    std::string url_;
    std::string explain_url_;
    std::string explain_token_;
    std::vector<uint8_t> frame_;
    std::mutex frame_mutex_;
    std::atomic<bool> mirror_{false};
    std::atomic<bool> vflip_{false};
};
