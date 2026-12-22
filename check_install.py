#!/usr/bin/env python3
# Проверка согласованности кастомных файлов с репозиторием (не меняет файлы).
# python3 check_install.py --path /путь/к/xiaozhi-esp32
import argparse, os, sys
HERE = os.path.dirname(os.path.abspath(__file__))
KEY_LINES = {
    "main/audio/engines/afe_audio_engine.cc": ["AFE config:", "mic raw:", "MicTuning::Get", "RecreateAfe"],
    "main/audio/engines/afe_audio_engine.h": ["afe_reload_pending_", "CreateAfeInstance", "RecreateAfe"],
    "main/audio/mic_tuning.cc": ["namespace MicTuning", "MicTuningConfig Clamp(", "void Save(", "MicTuningConfig Get(", "void RequestAfeReload(", "void PublishMetrics("],
    "main/audio/mic_tuning.h": ["struct MicTuningConfig", "struct MicMetricsSnapshot", "namespace MicTuning"],
    "main/audio/codecs/es8311_audio_codec.cc": ["MicTuning::BoostRegValue", "ApplyMicTuning", "SetInputGain"],
    "main/audio/codecs/es8311_audio_codec.h": ["SetInputGain", "ApplyMicTuning"],
    "main/boards/freenove-esp32s3-display-2.8-lcd/freenove-esp32s3-display-2.8-lcd.cc": ["FaceLcdDisplay", "IpCamera", "InitializeFaceStack", "SetOutputVolume", "system brightness restored", "LcdUiSleepTouchWake", "LcdUiTouchWasWake"],
    "main/CMakeLists.txt": ["audio/mic_tuning.cc", "face/face_engine.cc", '"face" "boards/common"', "esp_http_server", "face/skill_launcher.cc", "face/wave_cover.cc", "face/music_menu.cc"],
    "main/face/radio_player.cc": ["RequestIdleForLocalMedia", "waiting for idle", "stream read failed"],
    "main/face/face_engine.h": ["class FaceEngine", "class FaceLcdDisplay"],
    "main/face/face_engine.cc": ["esp_lvgl_port.h", "SetChatMessage", "Включаю", "LcdUiWaveTitleCandidate", "LcdUiApplyBacklight"],
    "main/face/face_data.h": ["kEmotionCount", "kSceneCount"],
    "main/face/lcd_ui.cc": ["BuildSkillPage", "kSkills", "SetWallOn", "SetPageOn", "SetSkillOn", "BuildMusicMenu", "RefreshMusicMenu", "LcdUiPushNowPlaying", "LcdUiGetNowPlaying", "BuildWaveOverlay", "LcdUiWaveTitleCandidate", "WaveCoverTake", "UiHasCyrillic", "g_wave_session", "LcdUiApplyBacklight", "LcdUiSleepTouchWake", "BuildClockOverlay", "TickSleep", "CloseAudioChannelIfOpen", "BuildTasksPanel"],
    "main/face/wave_cover.cc": ["/music/cover", "jpeg_to_image_fit", "X-Key", "MALLOC_CAP_SPIRAM"],
    "main/face/wave_cover.h": ["WaveCoverRequest", "WaveCoverTake", "WaveCoverCancel"],
    "main/face/music_menu.cc": ["MusicMenuRequestTracks", "MusicMenuRequestCategories", "MusicMenuTake", "X-Key"],
    "main/face/music_menu.h": ["MusicMenuResult", "MusicMenuRequestTracks", "MusicMenuTake"],
    "main/face/face_web.cc": ["/api/volume", "/api/ui/wall", "/api/ui/weather", "/api/ui/page", "/api/ui/skill", "/api/nowplaying", "ApiNowPlayingPost", "/api/brightness", "ApiBrightnessSet", "FaceWebBrightnessApply", "/api/ui/city/add", "/api/ui/city/del", "/api/ui/city/current", "/api/ui/sleep", "ApiUiSleep", "data-t=\"weather\"", "data-t=\"touch\"", "data-t=\"eq\"", "data-t=\"mic\"", "id=\"t-mic\"", "/api/mic", "ApiMicGet", "ApiMicSet", "buildMic", "micMetrics", "IsAudioChannelOpen", "lru_purge_enable"],
    "main/face/weather.cc": ["AddCity", "DeleteCity", "kMaxCities", "SaveCitiesLocked", "HttpGetOnce", "dns %s -> %s"],
    "main/face/weather.h": ["std::vector<std::string> GetCities()", "kMaxCities"],
    "main/application.h": ["void SendSkillText(const std::string& text);", "bool IsAudioChannelOpen() const;", "void CloseAudioChannelIfOpen();"],
    "main/application.cc": ["void Application::SendSkillText(const std::string& text) {", "skill text sent (fresh session)", "kListeningModeManualStop", "bool Application::IsAudioChannelOpen() const", "void Application::CloseAudioChannelIfOpen()"],
    "main/face/skill_launcher.cc": ["SendSkillText"],
}
ap = argparse.ArgumentParser()
ap.add_argument("--path", required=True)
args = ap.parse_args()
ok = True
for f, keys in KEY_LINES.items():
    p = os.path.join(args.path, f)
    if not os.path.isfile(p):
        print(f"[ОТСУТСТВУЕТ] {f}"); ok = False; continue
    content = open(p, encoding="utf-8").read()
    for k in keys:
        if k not in content:
            print(f"[НЕ УСТАНОВЛЕНО] {f}: маркер «{k}» не найден"); ok = False
print("Все маркеры на месте." if ok else "Есть проблемы — см. выше.")
sys.exit(0 if ok else 1)
