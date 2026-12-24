// SPDX-License-Identifier: GPL-3.0-or-later
// Video from a phone in a small window over the running game: a target for DLNA and Google Cast, with a
// page to move and resize it that opens only on the console. No source of music, so it is not in the card. The player and everything
// phones reach is in src/ (C); this part is the settings page and the connection to the core.
//
// Listens on the home network: TCP 8766 (or up to 8769) and 8009, UDP 1900 and 5353. It answers only
// private addresses, and no web page from elsewhere; all but casting only the console itself.
#include <cmath>

#include "../common/addon.hpp"
extern "C" {
#include "src/pip.h"
#include "src/player.h"
}
using namespace addon;

static const char* const ID = "pip";

// The core takes only whole UTF-8, and a phone or a file may send anything. Names can also be cut in the middle of a character.
static std::string clean(const std::string& in, std::size_t most) {
    std::string out;
    for (std::size_t i = 0; i < in.size();) {
        const auto c = static_cast<unsigned char>(in[i]);
        const std::size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        bool good = n && i + n <= in.size() && c >= 0x20;
        for (std::size_t k = 1; good && k < n; ++k) good = (static_cast<unsigned char>(in[i + k]) & 0xC0) == 0x80;
        if (good && n > 2) {
            const auto d = static_cast<unsigned char>(in[i + 1]);
            good = !(c == 0xE0 && d < 0xA0) && !(c == 0xED && d > 0x9F) && !(c == 0xF0 && d < 0x90) && !(c == 0xF4 && d > 0x8F);
        }
        if (good) out.append(in, i, n);
        i += good ? n : 1;
    }
    return clip(out, most);
}

static int subsDelay() { const auto s = std::make_unique<pip_status>(); player_status(s.get()); return s->subs_delay; }

// A number of the player as a choice. The remote can set any value, so one that is not in the list joins it.
struct Scale {
    const char *key, *label, *help, *unit;
    std::vector<int> steps;
    double part;  // of a unit is one step
    int (*get)(const pip_status&);
    void (*set)(int);
    std::string name(int v) const {
        char b[32];
        std::snprintf(b, sizeof b, part < 1 ? "%.1f%s" : "%.0f%s", v * part, unit);
        return b;
    }
};
static const std::vector<Scale> scales = {
    {"size", "Size", "Of the width of the screen.", " %", {15, 20, 25, 33, 40, 50, 60, 75, 100}, 1, [](const pip_status& s) { return s.size; }, [](int v) { player_place(-1, v, -1); }},
    {"across", "Left to right", "Where the window is: 0 is all the way left.", " %", {0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100}, 1, [](const pip_status& s) { return s.x; }, [](int v) { player_move(v, -1); }},
    {"down", "Top to bottom", "0 is all the way up.", " %", {0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100}, 1, [](const pip_status& s) { return s.y; }, [](int v) { player_move(-1, v); }},
    {"opacity", "Opacity", "Less lets the game shine through.", " %", {20, 30, 40, 50, 60, 70, 80, 90, 100}, 1, [](const pip_status& s) { return s.opacity; }, [](int v) { player_place(-1, -1, v); }},
    {"volume", "Volume of the video", "", " %", {0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100}, 1, [](const pip_status& s) { return s.volume; }, [](int v) { player_volume(v); }},
    {"subsSize", "Size of the subtitles", "", " %", {50, 75, 100, 125, 150, 200, 250}, 1, [](const pip_status& s) { return s.subs_size; }, [](int v) { player_subs_look(-1, v, subsDelay()); }},
    {"subsDelay", "Delay of the subtitles", "If they come too early or too late.", " s", {-5000, -3000, -2000, -1500, -1000, -500, 0, 500, 1000, 1500, 2000, 3000, 5000}, 0.001, [](const pip_status& s) { return s.subs_delay; }, [](int v) { player_subs_look(-1, -1, v); }},
    {"sync", "Delay of the picture", "Only if your TV or headset is late: more shows the picture later.", " ms", {-300, -200, -150, -100, -50, 0, 50, 100, 150, 200, 300}, 1, [](const pip_status& s) { return s.sync_ms; }, [](int v) { player_sync(v); }},
};
static const char* const corners[] = {"Top left", "Top right", "Bottom left", "Bottom right", "Centre"};

class Page {
public:
    // What the page shows now; sent only when it is not what the core has.
    // Quint can show our own page since 0.5.2; before that, everything is a field of its own.
    Json fields(bool own) const {
        const auto sp = std::make_unique<pip_status>();
        pip_status& s = *sp;
        player_status(&s);
        Json list = Json::array();
        const auto add = [&](Json f, Json value) { f.set("value", std::move(value)); list.push(std::move(f)); };
        const auto choice = [&](const char* key, const std::string& label, const std::string& help, const std::vector<std::string>& from, const std::string& on) {
            Json f = field(key, "choice", label, help), o = Json::array();
            for (const auto& x : from) o.push(x);
            f.set("options", std::move(o));
            add(std::move(f), on);
        };
        const bool there = s.state != PIP_IDLE;
        char b[256], at[64];
        pip_name(b, sizeof b);
        pip_address(at, sizeof at);
        const std::string name = clean(b, 100), title = clean(*s.title ? s.title : "Video", 200);
        const char* const states[] = {"Ready", "Loading", "Playing", "Paused", "Loading", "At the end", "Cannot play this"};
        std::string what = states[s.state];
        if (there) what += ": " + title;
        if (*s.problem) what += "\n" + clean(s.problem, 250);
        const std::string how = "Start a game, then pick " + (pip_front(b, sizeof b) ? "\"" + clean(b, 100) + "\" in an app that casts to DLNA, or \"" + name + "\" for Google Cast. The addon Cast shares its place in the list and keeps the music." :
            "\"" + name + "\" in an app that casts to DLNA or Google Cast.") + " Not every app offers it: some, such as YouTube, want a device certified by Google.";
        if (own) {
            add(field("how", "info", "Cast to it"), how);
            add(field("page", "page", "Video and window"), std::string(at));
            return list;
        }
        add(field("status", "info", "Now"), what);
        if (s.state == PIP_PLAYING || s.state == PIP_BUFFERING) list.push(field("pause", "button", "Pause"));
        if (s.state == PIP_PAUSED) list.push(field("play", "button", "Play"));
        if (there) list.push(field("stop", "button", "Stop"));
        add(field("how", "info", "Cast to it"), how);
        add(field("remote", "info", "Page to drag the window", "Opens only in the browser of this PS5."), std::string(at));
        for (const char kind : {'a', 's'}) {
            std::vector<std::string> names;
            std::string on = "Off";
            if (kind == 's') names.push_back(on);
            for (int i = 0; i < s.tracks; ++i) if (s.track[i].kind == kind) {
                names.push_back(trackName(s.track[i]));
                if (s.track[i].on) on = names.back();
            }
            if (names.size() < 2) continue;
            if (kind == 'a' && on == "Off") on = names.front();
            choice(kind == 'a' ? "audio" : "subtitles", kind == 'a' ? "Sound" : "Subtitles", "", names, on);
        }
        std::vector<std::string> places(corners, corners + 5);
        if (s.corner > 4) places.push_back("Where I put it");
        choice("corner", "Place", "", places, places[std::size_t(std::min(s.corner, 5))]);
        for (const auto& x : scales) {
            auto steps = x.steps;
            const int now = x.get(s);
            const auto place = std::lower_bound(steps.begin(), steps.end(), now);
            if (place == steps.end() || *place != now) steps.insert(place, now);
            std::vector<std::string> names;
            for (const int v : steps) names.push_back(x.name(v));
            choice(x.key, x.label, x.help, names, x.name(now));
        }
        return list;
    }

    // "" or what went wrong.
    std::string set(const std::string& key, const Json* value) const {
        const std::string v = value && value->isString() ? value->string() : "";
        const auto sp = std::make_unique<pip_status>();
        pip_status& s = *sp;
        player_status(&s);
        if (key == "pause") player_pause(1);
        else if (key == "play") player_pause(0);
        else if (key == "stop") player_stop();
        else if (key == "audio" || key == "subtitles") {
            const char kind = key[0];
            if (kind == 's' && v == "Off") { player_track(kind, -1); return ""; }
            for (int i = 0; i < s.tracks; ++i) if (s.track[i].kind == kind && trackName(s.track[i]) == v) { player_track(kind, s.track[i].id); return ""; }
            return "This video has no such track";
        } else if (key == "corner") {
            const auto at = std::find(corners, corners + 5, v);
            if (at != corners + 5) player_place(int(at - corners), -1, -1);
            else if (s.corner <= 4) return "no such place";
        } else {
            const auto x = std::find_if(scales.begin(), scales.end(), [&](const Scale& c) { return key == c.key; });
            if (x == scales.end()) return "no such setting";
            char* end = nullptr;
            const double n = std::strtod(v.c_str(), &end);
            if (end == v.c_str() || !(std::abs(n) < 1e6)) return "no such choice";
            x->set(int(std::lround(n / x->part)));
        }
        return "";
    }

private:
    // Two tracks can have the same name, and an answer has only the name.
    static std::string trackName(const pip_track& t) { return std::to_string(t.id) + ". " + clean(t.name, 90); }
};

// Registers and works until the core goes away or a stop is asked for. False: turned off.
static bool serve(const std::function<bool()>& stop) {
    const Json keys = readJson("keys.json");
    const Json *url = keys.find("url"), *key = keys.find("adminKey");
    if (!url || !key) return true;
    Api admin;
    admin.port = std::uint16_t(std::atoi(url->string().c_str() + url->string().rfind(':') + 1));
    admin.token = key->string();
    Api api = admin;
    Json manifest, out;
    std::string error, sent;
    Json::parse(R"({"id":"pip","name":"Picture-in-Picture","version":"1","capabilities":[]})", manifest, error);
    if (admin.call("POST", "/v1/addons", manifest, out) != 201) return true;
    api.token = text(out, "token");
    if (api.call("GET", "/v1/state", Json(), out) != 200) return true;
    std::uint64_t since = std::uint64_t(out.find("seq")->number());
    const Page page;
    bool own = !std::getenv("PIP_FIELDS");  // a test on the PC of what an older Quint gets
    // The name set in Quint. The addon Cast has the same one, so this one says what it is.
    const auto rename = [&] {
        Json s;
        const Json* n = api.call("GET", "/v1/status", Json(), s) == 200 ? s.find("deviceName") : nullptr;
        pip_rename(n && n->isString() ? (clean(n->string(), 40) + " Video").c_str() : "PS5 Picture-in-Picture");
    };
    rename();
    std::puts("pip ready");
    while (!stop()) {
        Json form = Json::object();
        form.set("fields", page.fields(own));
        if (const std::string now = form.dump(); now != sent) {
            const int answer = api.call("PUT", "/v1/settings", form, out);
            if (own && answer == 422) { own = false; continue; }
            if (!accepted(answer, out, "the settings")) return true;
            sent = now;
        }
        const int status = api.call("GET", "/v1/events/poll?since=" + std::to_string(since) + "&timeoutMs=700", Json(), out);
        if (status != 200) { std::printf("lost the core, status %d\n", status); return true; }
        since = std::uint64_t(out.find("lastSeq")->number());
        const Json* reset = out.find("reset");
        bool named = reset && reset->isBool() && reset->boolean(), look = named;
        const Json events = *out.find("events");
        for (const auto& e : events.items()) {
            const std::string type = text(e, "type");
            if (type == "stateChanged") for (const auto& c : e.find("changed")->items()) { named |= c.string() == "preferences"; look |= c.string() == "addons"; }
            if (type != "command") continue;
            const Json& c = *e.find("command");
            const std::string problem = text(c, "type") == "setting" ? page.set(text(c, "key"), c.find("value")) : "cannot do this";
            Json result = Json::object(), none;
            result.set("ok", problem.empty());
            if (!problem.empty()) result.set("message", problem);
            api.call("POST", "/v1/commands/" + text(e, "id") + "/result", result, none);
        }
        if (named) rename();
        if (look && turnedOff(admin, ID)) { api.call("DELETE", std::string("/v1/addons/") + ID, Json(), out); return false; }
    }
    api.call("DELETE", std::string("/v1/addons/") + ID, Json(), out);
    return true;
}

int main(int argc, char** argv) {
    begin(ID, argc, argv);
    const std::string home = dir + "/addons/" + ID;
#ifdef __PROSPERO__
    // Both add to the end, or they would write over each other.
    if (!std::freopen((home + "/addon.log").c_str(), "a", stdout) || !std::freopen((home + "/addon.log").c_str(), "a", stderr)) return 1;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
    const Installed installed(ID);
    if (pip_start(home.c_str())) return 1;
    const auto stop = [&] { return installed.gone() || pip_asked_to_end(); };
    while (!stop() && serve(stop)) if (!stop()) nap(1000);
    pip_end();
    std::puts("stopped");
    std::fflush(stdout);
    _exit(0);  // a thread may still wait for a server
}
