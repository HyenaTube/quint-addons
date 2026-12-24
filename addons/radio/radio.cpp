// SPDX-License-Identifier: GPL-3.0-or-later
// Internet radio. The station directory and the sound are in src/ (Rust).
#include "../common/addon.hpp"
using namespace addon;

static const char* const ID = "radio";

extern "C" {
std::uint16_t quint_radio_start(const char* folder);
char* quint_radio_fields();
char* quint_radio_set(const char* key, const char* value);
std::uint32_t quint_radio_news();
char* quint_radio_lists();
char* quint_radio_title(const char* id);
void quint_radio_free(char* text);
void quint_log(const char* line) { std::printf("%s\n", line); }
}

static std::string taken(char* s) { std::string out = s ? s : ""; quint_radio_free(s); return out; }
static Json parsed(const std::string& s) { Json j; std::string error; return Json::parse(s, j, error) ? j : Json::array(); }

static std::vector<List> lists(std::uint16_t port) {
    std::vector<List> out;
    const Json all = parsed(taken(quint_radio_lists()));
    for (const auto& l : all.items()) {
        List list{text(l, "id"), text(l, "name"), {}, {}};
        for (const auto& s : l.find("songs")->items()) {
            const std::string art = text(s, "art");
            list.items.push_back(live(text(s, "id"), text(s, "name"), text(s, "about"), art.empty() ? "http://127.0.0.1:38600/icons/radio.png" : art));
            list.urls.push_back("http://127.0.0.1:" + std::to_string(port) + "/" + text(s, "id") + ".wav");
        }
        out.push_back(std::move(list));
    }
    return out;
}

// The song a station names, as the title; the station becomes the album.
static void dress(Json& now) {
    const std::string song = taken(quint_radio_title(text(now, "itemId").c_str()));
    if (song.empty()) return;
    const auto dash = song.find(" - ");
    const std::string station = text(now, "title");
    Json artists = Json::array();
    artists.push(dash == std::string::npos ? station : clip(song.substr(0, dash), 300));
    const std::string title = dash == std::string::npos ? song : song.substr(dash + 3);
    if (title.empty() || artists.items()[0].string().empty()) return;
    now.set("title", clip(title, 500));
    now.set("artists", std::move(artists));
    now.set("album", station);
}

int main(int argc, char** argv) {
    begin(ID, argc, argv);
    const Installed installed(ID);
    const auto port = quint_radio_start((dir + "/addons/" + ID).c_str());
    if (!port) { std::puts("no server for the sound"); return 1; }
    Service s;
    s.id = ID;
    s.name = "Radio";
    s.stop = [&] { return installed.gone(); };
    s.fields = [] { return parsed(taken(quint_radio_fields())); };
    s.set = [](const std::string& key, const Json* v) { return taken(quint_radio_set(key.c_str(), v && v->isString() ? v->string().c_str() : "")); };
    s.dress = dress;
    s.tick = [&] {
        const auto news = quint_radio_news();
        if (news & Service::Lists) s.lists = lists(port);
        return news;
    };
    run(s);
    _exit(0);  // threads may still wait for a station
}
