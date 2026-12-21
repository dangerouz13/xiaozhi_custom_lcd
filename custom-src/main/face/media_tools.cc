// media_tools.cc — MCP-инструменты: интернет-радио и музыка с microSD.
// Голосовые команды: «включи радио», «включи Вести FM», «какие песни на флешке»,
// «включи пятую песню», «следующий трек», «выключи радио» и т.п.

#include "media_tools.h"
#include "settings.h"

#include <mcp_server.h>

#include "radio_player.h"
#include "sd_music.h"
#include "local_music.h"

#include <cstdlib>
#include <string>
#include <vector>

namespace {

std::string ToLowerAscii(const std::string& s) {
    std::string out = s;
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return out;
}

// Поиск станции по номеру (1-based) или по подстроке названия (без учёта регистра).
int FindStation(const std::string& want) {
    auto& rp = RadioPlayer::GetInstance();
    auto st = rp.GetStations();
    if (st.empty()) return -1;
    if (want.empty()) {
        int cur = rp.CurrentIndex();
        return (cur >= 0 && cur < (int)st.size()) ? cur : 0;
    }
    std::string w = ToLowerAscii(want);
    bool all_digits = !w.empty();
    for (char c : w) {
        if (c < '0' || c > '9') all_digits = false;
    }
    if (all_digits) {
        int n = atoi(w.c_str());
        if (n >= 1 && n <= (int)st.size()) return n - 1;
    }
    for (size_t i = 0; i < st.size(); ++i) {
        if (ToLowerAscii(st[i].name) == w) return (int)i;
    }
    for (size_t i = 0; i < st.size(); ++i) {
        if (ToLowerAscii(st[i].name).find(w) != std::string::npos) return (int)i;
    }
    return -1;
}

std::string StationsList() {
    auto st = RadioPlayer::GetInstance().GetStations();
    if (st.empty()) return "Список радиостанций пуст";
    std::string out = "Станции:";
    for (size_t i = 0; i < st.size(); ++i) {
        out += " " + std::to_string((int)i + 1) + ". " + st[i].name + ";";
    }
    return out;
}

// Поиск трека по номеру (1-based) или подстроке названия.
int FindTrack(const std::string& want, int count) {
    if (count <= 0) return -1;
    if (want.empty()) return 0;
    std::string w = ToLowerAscii(want);
    bool all_digits = !w.empty();
    for (char c : w) {
        if (c < '0' || c > '9') all_digits = false;
    }
    if (all_digits) {
        int n = atoi(w.c_str());
        if (n >= 1 && n <= count) return n - 1;
    }
    for (int i = 0; i < count; ++i) {
        if (ToLowerAscii(SdMusic::GetInstance().FileTitle(i)) == w) return i;
    }
    for (int i = 0; i < count; ++i) {
        if (ToLowerAscii(SdMusic::GetInstance().FileTitle(i)).find(w) != std::string::npos) {
            return i;
        }
    }
    return -1;
}

std::string TracksList() {
    auto& m = SdMusic::GetInstance();
    int n = m.FileCount();
    if (n <= 0) return "SD-карта не найдена или пуста";
    std::string out = "Треки (" + std::to_string(n) + "):";
    int show = n > 20 ? 20 : n;
    for (int i = 0; i < show; ++i) {
        out += " " + std::to_string(i + 1) + ". " + m.FileTitle(i) + ";";
    }
    if (n > show) out += " ...и ещё " + std::to_string(n - show);
    return out;
}

}  // namespace


// ---------------- интернет-треки (mp3/aac по прямой ссылке) ----------------
// Список хранится в NVS-namespace "tracks", наполняется в веб-интерфейсе
// (вкладка «Радио» → «Треки по ссылке»).

struct TrackItem {
    std::string name;
    std::string url;
};

static std::vector<TrackItem> WebTracksGet() {
    std::vector<TrackItem> out;
    Settings s("tracks", true);
    int count = (int)s.GetInt("count", 0);
    char k[16];
    for (int i = 0; i < count && i < 64; ++i) {
        snprintf(k, sizeof(k), "name%d", i);
        std::string name = s.GetString(k, "");
        snprintf(k, sizeof(k), "url%d", i);
        std::string url = s.GetString(k, "");
        if (!url.empty()) out.push_back({name.empty() ? url : name, url});
    }
    return out;
}

static std::string TracksListItemText() {
    auto v = WebTracksGet();
    if (v.empty())
        return "Список треков из интернета пуст. Добавьте их в веб-интерфейсе (вкладка Радио, раздел Треки по ссылке).";
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (!out.empty()) out += "\n";
        out += std::to_string(i + 1) + ". " + v[i].name;
    }
    return out;
}

// Поиск трека по подстроке названия без учёта регистра
static int FindWebTrack(const std::string& q) {
    auto v = WebTracksGet();
    if (v.empty()) return -1;
    auto lower_s = [](std::string s) {
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        return s;
    };
    std::string needle = lower_s(q);
    for (size_t i = 0; i < v.size(); ++i)
        if (lower_s(v[i].name) == needle) return (int)i;
    for (size_t i = 0; i < v.size(); ++i)
        if (lower_s(v[i].name).find(needle) != std::string::npos) return (int)i;
    // если передали номер
    char* endp = nullptr;
    long n = strtol(q.c_str(), &endp, 10);
    if (endp && *endp == '\0' && n >= 1 && n <= (long)v.size()) return (int)(n - 1);
    return -1;
}

namespace media_tools {

void Register() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.radio.list", "Список радиостанций с номерами и названиями.", PropertyList(),
        [](const PropertyList&) -> ReturnValue { return StationsList(); });

    mcp.AddTool(
        "self.radio.play",
        "Включить радиостанцию по номеру (station='2') или по названию (station='Вести'). "
        "Без параметра — играет текущая или первая станция.",
        PropertyList({Property("station", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& props) -> ReturnValue {
            int idx = FindStation(props["station"].value<std::string>());
            if (idx < 0) return "Не нашёл станцию. " + StationsList();
            if (LocalMusicActive()) LocalMusicStop();
            if (!RadioPlayer::GetInstance().Play(idx)) return "Не удалось подключиться к станции";
            return "Играет: " + RadioPlayer::GetInstance().CurrentName();
        });

    mcp.AddTool(
        "self.radio.stop", "Выключить радио.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            if (LocalMusicActive()) LocalMusicStop();
            else RadioPlayer::GetInstance().Stop();
            return true;
        });

    mcp.AddTool(
        "self.radio.next", "Следующая радиостанция по списку.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto& rp = RadioPlayer::GetInstance();
            auto st = rp.GetStations();
            if (st.empty()) return "Список радиостанций пуст";
            if (LocalMusicActive()) LocalMusicStop();
            int n = rp.CurrentIndex() + 1;
            if (n >= (int)st.size() || n < 0) n = 0;
            rp.Play(n);
            return "Играет: " + rp.CurrentName();
        });

    mcp.AddTool(
        "self.radio.prev", "Предыдущая радиостанция по списку.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto& rp = RadioPlayer::GetInstance();
            auto st = rp.GetStations();
            if (st.empty()) return "Список радиостанций пуст";
            if (LocalMusicActive()) LocalMusicStop();
            int n = rp.CurrentIndex() - 1;
            if (n < 0) n = (int)st.size() - 1;
            rp.Play(n);
            return "Играет: " + rp.CurrentName();
        });

    mcp.AddTool(
        "self.sd_music.list",
        "Список треков на SD-карте с номерами и названиями.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue { return TracksList(); });

    mcp.AddTool(
        "self.sd_music.play",
        "Включить трек с SD-карты по номеру (track='3') или по названию (track='Кино'). "
        "Без параметра — первый трек.",
        PropertyList({Property("track", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& props) -> ReturnValue {
            auto& m = SdMusic::GetInstance();
            m.MountAndScan();
            int n = m.FileCount();
            if (n <= 0) return "SD-карта не найдена или пуста";
            int idx = FindTrack(props["track"].value<std::string>(), n);
            if (idx < 0) return "Не нашёл такой трек. " + TracksList();
            if (!m.Play(idx)) return "Не удалось запустить трек";
            return "Играет: " + m.CurrentTitle();
        });

    mcp.AddTool(
        "self.sd_music.stop", "Остановить музыку.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            SdMusic::GetInstance().Stop();
            return true;
        });

    mcp.AddTool(
        "self.sd_music.next", "Следующий трек.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto& m = SdMusic::GetInstance();
            m.Next(true);
            if (!m.IsPlaying()) return "Музыка не играет";
            return "Играет: " + m.CurrentTitle();
        });

    mcp.AddTool(
        "self.web_music.list",
        "Список интернет-треков (mp3/aac по прямой ссылке), которые можно включить голосом.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue { return TracksListItemText(); });

    mcp.AddTool(
        "self.web_music.play",
        "Включить трек из списка интернет-треков по названию (track='Ночь') или номеру (track='2'). "
        "Если пользователь просит включить песню, которой нет на SD-карте — ищи в этом списке.",
        PropertyList({Property("track", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& props) -> ReturnValue {
            auto& rp = RadioPlayer::GetInstance();
            int idx = FindWebTrack(props["track"].value<std::string>());
            if (idx < 0) return "Не нашёл такой трек в списке. " + TracksListItemText();
            auto v = WebTracksGet();
            if (!rp.PlayUrl(v[idx].url, v[idx].name, true)) return "Не удалось запустить трек";
            return "Играет: " + rp.CurrentName();
        });

    mcp.AddTool(
        "self.sd_music.prev", "Предыдущий трек.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto& m = SdMusic::GetInstance();
            m.Prev();
            if (!m.IsPlaying()) return "Музыка не играет";
            return "Играет: " + m.CurrentTitle();
        });

    // Локальное воспроизведение «Волны»/«Музыки» (RadioPlayer) по голосовой
    // команде с сервера: сервер вызывает эти инструменты, а устройство само
    // забирает трек через HTTP API /music/* (см. local_music.cc).
    mcp.AddTool(
        "self.local_music.wave",
        "Запустить «Мою волну» в локальном плеере устройства.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            LocalMusicStartWave();
            return "ok";
        });

    mcp.AddTool(
        "self.local_music.play_query",
        "Включить трек в локальном плеере по поисковому запросу.",
        PropertyList({Property("query", kPropertyTypeString, std::string(""))}),
        [](const PropertyList& props) -> ReturnValue {
            LocalMusicPlayQuery(props["query"].value<std::string>());
            return "ok";
        });

    mcp.AddTool(
        "self.local_music.play_likes",
        "Включить трек из любимых в локальном плеере.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            LocalMusicPlayLikes();
            return "ok";
        });

    mcp.AddTool(
        "self.local_music.next",
        "Следующий/пропустить трек в локальном плеере.",
        PropertyList({Property("reason", kPropertyTypeString, std::string("skip"))}),
        [](const PropertyList& props) -> ReturnValue {
            LocalMusicNext(props["reason"].value<std::string>().c_str());
            return "ok";
        });

    mcp.AddTool(
        "self.local_music.like",
        "Добавить текущий трек в любимые.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            LocalMusicLike();
            return "ok";
        });

    mcp.AddTool(
        "self.local_music.dislike",
        "Убрать текущий трек из любимых и переключить.",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            LocalMusicDislike();
            return "ok";
        });

    mcp.AddTool(
        "self.local_music.stop",
        "Остановить локальный плеер (волну/музыку).",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            LocalMusicStop();
            return "ok";
        });
}

}  // namespace media_tools
