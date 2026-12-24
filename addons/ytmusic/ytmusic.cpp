// SPDX-License-Identifier: GPL-3.0-or-later
// YouTube Music: liked music, playlists and mixes. What talks to YouTube is in src/ (Rust).
#include <sys/types.h>
#ifdef __PROSPERO__
#include <sys/sysctl.h>
#endif

#include "../common/addon.hpp"
using namespace addon;

static const char* const ID = "ytmusic";

extern "C" {
std::uint16_t quint_yt_start(const char* folder, const std::uint8_t* secret, std::size_t length);
char* quint_yt_fields();
char* quint_yt_set(const char* key);
std::uint32_t quint_yt_news();
char* quint_yt_lists();
void quint_yt_free(char* text);
void quint_log(const char* line) { std::printf("%s\n", line); }
}

static std::string taken(char* s) { std::string out = s ? s : ""; quint_yt_free(s); return out; }
static Json parsed(const std::string& s) { Json j; std::string error; return Json::parse(s, j, error) ? j : Json::array(); }

static std::vector<List> lists(std::uint16_t port) {
    std::vector<List> out;
    const Json all = parsed(taken(quint_yt_lists()));
    for (const auto& l : all.items()) {
        List list{text(l, "id"), text(l, "name"), {}, {}};
        for (const auto& s : l.find("songs")->items()) {
            list.items.push_back(s);
            list.urls.push_back("http://127.0.0.1:" + std::to_string(port) + "/" + text(s, "id") + ".wav");
        }
        out.push_back(std::move(list));
    }
    return out;
}

int main(int argc, char** argv) {
    begin(ID, argc, argv);
    const Installed installed(ID);
    // Something only this console has, to encrypt the login with. Chosen as in librespot-ps5.
    static std::uint8_t secret[64];
    std::size_t length = 0;
#ifdef __PROSPERO__
    for (const char* name : {"machdep.openpsid", "machdep.openpsid_for_sys", "kern.hostuuid"}) {
        length = sizeof secret;
        if (sysctlbyname(name, secret, &length, nullptr, 0) == 0 && length >= 16 && std::any_of(secret, secret + length, [](std::uint8_t b) { return b != 0; })) break;
        length = 0;
    }
#endif
    const auto port = quint_yt_start((dir + "/addons/" + ID).c_str(), length ? secret : nullptr, length);
    if (!port) { std::puts("no server for the sound"); return 1; }
    Service s;
    s.id = ID;
    s.name = "YT Music";
    s.stop = [&] { return installed.gone(); };
    s.fields = [] { return parsed(taken(quint_yt_fields())); };
    s.set = [](const std::string& key, const Json*) { return taken(quint_yt_set(key.c_str())); };
    s.tick = [&] {
        const auto news = quint_yt_news();
        if (news & Service::Lists) s.lists = lists(port);
        return news;
    };
    run(s);
    _exit(0);  // threads may still wait for YouTube
}
