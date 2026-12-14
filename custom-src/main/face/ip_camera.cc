// ip_camera.cc — захват JPEG-кадра с внешней IP-камеры по HTTP и отправка
// на vision-сервер xiaozhi штатным Explain-протоколом (как у встроенной камеры).

#include "ip_camera.h"
#include "board.h"
#include "settings.h"
#include <http.h>
#include "system_info.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>

#define TAG "IpCamera"

namespace {
// Ищет границы JPEG-кадра в потоке байт (для MJPEG и просто JPEG-ответа)
bool FindJpegFrames(const uint8_t* data, size_t len, size_t& out_start, size_t& out_end) {
    size_t start = (size_t)-1;
    for (size_t i = 0; i + 1 < len; ++i) {
        if (data[i] == 0xFF && data[i + 1] == 0xD8) { start = i; break; }
    }
    if (start == (size_t)-1) return false;
    for (size_t i = start + 2; i + 1 < len; ++i) {
        if (data[i] == 0xFF && data[i + 1] == 0xD9) {
            out_start = start;
            out_end = i + 2;
            return true;
        }
    }
    return false;
}
} // namespace

IpCamera::IpCamera() {
    LoadFromNvs();
}

void IpCamera::LoadFromNvs() {
    Settings s("ipcam", true);
    url_ = s.GetString("url", "");
}

void IpCamera::SetUrl(const std::string& url) {
    url_ = url;
    Settings s("ipcam", true);
    s.SetString("url", url);
}

void IpCamera::SetExplainUrl(const std::string& url, const std::string& token) {
    explain_url_ = url;
    explain_token_ = token;
}

bool IpCamera::Capture() {
    std::vector<uint8_t> frame;
    if (!FetchFrame(frame) || frame.empty()) {
        ESP_LOGE(TAG, "capture failed (url=%s)", url_.c_str());
        return false;
    }
    std::lock_guard<std::mutex> lk(frame_mutex_);
    frame_ = std::move(frame);
    return true;
}

std::vector<uint8_t> IpCamera::LastFrame() {
    std::lock_guard<std::mutex> lk(frame_mutex_);
    return frame_;
}

bool IpCamera::FetchFrame(std::vector<uint8_t>& out) {
    if (url_.empty()) {
        ESP_LOGW(TAG, "camera URL is not configured");
        return false;
    }
    if (url_.rfind("http://", 0) != 0 && url_.rfind("https://", 0) != 0) {
        ESP_LOGW(TAG, "unsupported camera URL scheme");
        return false;
    }
    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    if (http == nullptr) return false;
    http->SetHeader("User-Agent", "XiaoZhi-IpCamera/1.0");
    if (!http->Open("GET", url_.c_str())) {
        http->Close();
        return false;
    }
    auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        ESP_LOGE(TAG, "camera HTTP status not 200");
        http->Close();
        return false;
    }

    // Читаем поток целиком (snapshot) либо первое попавшееся изображение (MJPEG)
    const size_t kMaxBuf = 512 * 1024;
    std::vector<uint8_t> buf;
    buf.reserve(64 * 1024);
    std::vector<uint8_t> chunk(4096);  // heap: буфер не должен лежать на стеке (лимит кадра 1536)
    int64_t deadline = esp_timer_get_time() + (int64_t)8000000;  // до 8 с
    while (esp_timer_get_time() < deadline) {
        auto ret = http->Read(reinterpret_cast<char*>(chunk.data()), chunk.size());
        if (!ret) break;
        int read_len = *ret;
        if (read_len <= 0) break;
        buf.insert(buf.end(), chunk.data(), chunk.data() + read_len);
        size_t s, e;
        if (FindJpegFrames(buf.data(), buf.size(), s, e)) {
            out.assign(buf.begin() + s, buf.begin() + e);
            http->Close();
            return true;
        }
        if (buf.size() > kMaxBuf) break;
    }
    http->Close();
    ESP_LOGE(TAG, "no JPEG frame in camera stream (%u bytes)", (unsigned)buf.size());
    return false;
}

std::expected<std::string, std::string> IpCamera::Explain(const std::string& question) {
    return Explain(question, explain_url_, explain_token_);
}

std::expected<std::string, std::string> IpCamera::Explain(const std::string& question,
                                                          const std::string& url,
                                                          const std::string& token) {
    if (url.empty()) {
        return std::unexpected("Image explain URL or token is not set");
    }
    std::vector<uint8_t> frame;
    if (!FetchFrame(frame) || frame.empty()) {
        return std::unexpected("Failed to fetch frame from IP camera");
    }

    const std::string boundary = "----ESP32_IPCAM_BOUNDARY";
    std::string head;
    head += "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"question\"\r\n\r\n";
    head += question + "\r\n";
    head += "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"file\"; filename=\"camera.jpg\"\r\n";
    head += "Content-Type: image/jpeg\r\n\r\n";
    const std::string tail = "\r\n--" + boundary + "--\r\n";

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(3);
    if (http == nullptr) {
        return std::unexpected("Failed to create HTTP client");
    }
    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    if (!token.empty()) {
        http->SetHeader("Authorization", "Bearer " + token);
    }
    http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    http->SetHeader("Content-Length",
                    std::to_string(head.size() + frame.size() + tail.size()));
    if (auto opened = http->Open("POST", url); !opened) {
        ESP_LOGE(TAG, "Failed to upload photo: %s", opened.error().ToString().c_str());
        http->Close();
        return std::unexpected("Failed to upload photo");
    }

    auto write_all = [&http](const void* data, size_t size) -> bool {
        const char* ptr = static_cast<const char*>(data);
        while (size > 0) {
            auto written = http->Write(ptr, size);
            if (!written || *written <= 0 || (size_t)*written > size) {
                return false;
            }
            ptr += *written;
            size -= (size_t)*written;
        }
        return true;
    };

    bool uploaded = write_all(head.data(), head.size()) &&
                    write_all(frame.data(), frame.size()) &&
                    write_all(tail.data(), tail.size());
    if (!uploaded) {
        http->Close();
        return std::unexpected("Failed to upload photo body");
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        http->Close();
        return std::unexpected("Failed to read HTTP status");
    }
    if (*status_code != 200) {
        http->Close();
        return std::unexpected("Explain HTTP status " + std::to_string(*status_code));
    }

    std::string response;
    std::vector<uint8_t> chunk(2048);  // heap: буфер не должен лежать на стеке
    while (true) {
        auto ret = http->Read(reinterpret_cast<char*>(chunk.data()), chunk.size());
        if (!ret) break;
        int read_len = *ret;
        if (read_len <= 0) break;
        response.append((const char*)chunk.data(), read_len);
    }
    http->Close();

    // Ответ — JSON с полем content
    cJSON* json = cJSON_Parse(response.c_str());
    std::string content;
    if (json != nullptr) {
        const cJSON* content_item = cJSON_GetObjectItem(json, "content");
        if (cJSON_IsString(content_item) && content_item->valuestring != nullptr) {
            content = content_item->valuestring;
        }
        cJSON_Delete(json);
    }
    if (content.empty()) {
        return std::unexpected("Empty explain response");
    }
    return std::expected<std::string, std::string>(content);
}
