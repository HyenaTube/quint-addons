// SPDX-License-Identifier: GPL-3.0-or-later
// Makes the PS5 a speaker for phones and computers: a DLNA (UPnP) media renderer.
// The phone sends an address and the song's name and cover; the core plays the address.
// And an AirPlay speaker for iPhones, iPads and Macs, which send the sound itself: src/, in Rust.
//
// This program listens on the home network (TCP 38612, UDP 1900; AirPlay: TCP 38614, UDP 38615 to 38617 and 5353), the core does not. It therefore
//   answers only private addresses, plays only addresses inside the home network, never the console itself,
//   and sends events only back to the device that asked for them.
// Videos go to the addon Picture-in-Picture if that is there, see video.hpp.
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <poll.h>

#include <map>
#include <mutex>
#include <thread>

#include "../common/addon.hpp"
#include "../common/http.hpp"
#include "../common/wav.hpp"
#include "video.hpp"
using namespace addon;

static const char* const ID = "cast";
static std::uint16_t port = 38612;

// AirPlay (src/lib.rs). Texts have to be given back with quint_air_free.
extern "C" {
bool quint_air_start(const char* name, const std::uint8_t* id, std::uint16_t port, int mdns);
char* quint_air_look();
char* quint_wav_address(const char* url);
char* quint_air_press(const char* button);
void quint_air_end();
void quint_air_rename(const char* name);
void quint_air_bye();
void quint_air_free(char* text);
void quint_log(const char* line) { std::puts(line); }
}
static std::string taken(char* text) { std::string s = text ? text : ""; quint_air_free(text); return s; }

static bool privateAddress(in_addr a, bool loopbackToo) {
    const std::uint32_t v = ntohl(a.s_addr);
    return v >> 24 == 10 || v >> 20 == 0xAC1 || v >> 16 == 0xC0A8 || v >> 16 == 0xA9FE || (loopbackToo && v >> 24 == 127);
}

// ---- XML, as much of it as control messages need ----

static std::string escape(const std::string& s) {
    std::string out;
    for (const char c : s) {
        if (c == '&') out += "&amp;"; else if (c == '<') out += "&lt;"; else if (c == '>') out += "&gt;"; else if (c == '"') out += "&quot;";
        else if (static_cast<unsigned char>(c) >= 32 || c == '\n' || c == '\t') out += c;
    }
    return out;
}

static void utf8(std::string& out, unsigned long c) {
    if (c == 0 || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return;
    if (c < 0x80) out += char(c);
    else if (c < 0x800) { out += char(0xC0 | c >> 6); out += char(0x80 | (c & 63)); }
    else if (c < 0x10000) { out += char(0xE0 | c >> 12); out += char(0x80 | (c >> 6 & 63)); out += char(0x80 | (c & 63)); }
    else { out += char(0xF0 | c >> 18); out += char(0x80 | (c >> 12 & 63)); out += char(0x80 | (c >> 6 & 63)); out += char(0x80 | (c & 63)); }
}

static std::string unescape(const std::string& s) {
    static const std::map<std::string, char> names = {{"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}};
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const auto end = s[i] == '&' ? s.find(';', i) : std::string::npos;
        if (end == std::string::npos || end - i > 10) { out += s[i]; continue; }
        const std::string n = s.substr(i + 1, end - i - 1);
        if (const auto it = names.find(n); it != names.end()) out += it->second;
        else if (n.size() > 1 && n[0] == '#') utf8(out, n[1] == 'x' || n[1] == 'X' ? std::strtoul(n.c_str() + 2, nullptr, 16) : std::strtoul(n.c_str() + 1, nullptr, 10));
        else { out += s[i]; continue; }
        i = end;
    }
    return out;
}

struct Tag { bool found = false; std::string attributes, text; };
// The first element with this local name, whatever its prefix. The text is still escaped.
static Tag tag(const std::string& xml, const std::string& name) {
    Tag t;
    for (std::size_t at = 0; (at = xml.find('<', at)) != std::string::npos; ++at) {
        const auto stop = xml.find_first_of(" \t\r\n/>", at + 1);
        if (stop == std::string::npos) return t;
        const std::string full = xml.substr(at + 1, stop - at - 1), local = full.substr(full.find(':') + 1);
        if (local != name || full[0] == '/') continue;
        const auto close = xml.find('>', stop);
        if (close == std::string::npos) return t;
        t.found = true;
        t.attributes = xml.substr(stop, close - stop);
        if (xml[close - 1] == '/') return t;
        if (const auto end = xml.find("</" + full, close); end != std::string::npos) t.text = xml.substr(close + 1, end - close - 1);
        return t;
    }
    return t;
}
static std::string attribute(const std::string& in, const std::string& name) {
    const auto at = in.find(name + "=");
    if (at == std::string::npos || at + name.size() + 2 > in.size()) return "";
    const char q = in[at + name.size() + 1];
    const auto start = at + name.size() + 2, end = in.find(q, start);
    return (q == '"' || q == '\'') && end != std::string::npos ? unescape(in.substr(start, end - start)) : "";
}

// H:MM:SS with an optional fraction. -1 when it is no time.
static std::int64_t readTime(const std::string& s) {
    long h = 0, m = 0;
    double sec = 0;
    if (std::sscanf(s.c_str(), "%ld:%ld:%lf", &h, &m, &sec) != 3 || h < 0 || h > 99 || m < 0 || m > 59 || !(sec >= 0 && sec < 60)) return -1;
    return (h * 3600 + m * 60) * 1000 + std::int64_t(sec * 1000);
}
static std::string writeTime(std::int64_t ms) {
    char b[32];
    const long s = long(std::max<std::int64_t>(0, ms) / 1000);
    std::snprintf(b, sizeof b, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    return b;
}

// ---- the player ----

struct Media { std::string uri, meta, mime; Json info; };

// Only http inside the home network: the console must not be sent to fetch from itself or the internet.
static bool allowed(const std::string& uri) {
    Address a;
    in_addr ip{};
    return uri.size() <= 2048 && readUrl(uri, a) && inet_pton(AF_INET, a.host.c_str(), &ip) == 1 && privateAddress(ip, false) &&
        std::all_of(uri.begin(), uri.end(), [](char c) { return c > 0x20 && c < 0x7f && c != '"' && c != '\\' && c != '<' && c != '>'; });
}

static bool readMedia(const std::string& uri, const std::string& meta, Media& m) {
    if (!allowed(uri)) return false;
    m = Media();
    m.uri = uri;
    m.meta = meta;
    const Tag res = tag(meta, "res");
    const auto text = [&](const char* name) { return unescape(tag(meta, name).text); };
    std::string artist = text("artist"), art = text("albumArtURI");
    if (artist.empty()) artist = text("creator");
    if (!allowed(art)) art.clear();
    const auto length = readTime(attribute(res.attributes, "duration"));
    m.info = song(clip(uri, 512), text("title").empty() ? "Music from your phone" : text("title"), {artist}, text("album"), length, art);
    if (length <= 0) m.info.set("durationMs", Json());
    // http-get:*:audio/flac:...
    const std::string how = attribute(res.attributes, "protocolInfo");
    const auto one = how.find(':'), two = one == std::string::npos ? one : how.find(':', one + 1);
    if (two != std::string::npos) m.mime = how.substr(two + 1, how.find(':', two + 1) - two - 1);
    if (m.mime.rfind("audio/", 0) != 0) m.mime.clear();
    return true;
}

enum class Kind { AsIs, Flac, Other };
static Kind kind(const Media& m) {
    Address a;
    readUrl(m.uri, a);
    const std::string path = lower(a.path.substr(0, a.path.find('?')));
    const auto ends = [&](const std::string& e) { return path.size() > e.size() && path.compare(path.size() - e.size(), e.size(), e) == 0; };
    if (m.mime == "audio/flac" || m.mime == "audio/x-flac" || ends(".flac")) return Kind::Flac;
    if (m.mime == "audio/mp4" || m.mime == "audio/m4a" || m.mime == "audio/x-m4a" || m.mime == "audio/ogg" || m.mime == "audio/opus" || m.mime == "audio/vorbis") return Kind::Other;
    for (const char* e : {".m4a", ".mp4", ".ogg", ".oga", ".opus"}) if (ends(e)) return Kind::Other;
    return Kind::AsIs;
}

// The PS5's own slider has 20 steps. Phones are told the same, so one press there is one step here.
constexpr int stepSize = 5;
int steps(int volume) { return (volume + stepSize / 2) / stepSize; }

class Renderer {
public:
    void connected(const Api& api) { std::lock_guard g(lock_); api_ = api; active_ = false; queue_.clear(); leaving_ = waiting_ = 0; state_ = now_.uri.empty() ? "NO_MEDIA_PRESENT" : "STOPPED"; look(); }

    // Each returns 0 or a UPnP error code.
    int open(const std::string& uri, const std::string& meta) {
        std::lock_guard g(lock_);
        Media m;
        if (uri.empty()) { waiting_ = 0; halt(); now_ = next_ = Media(); state_ = "NO_MEDIA_PRESENT"; return 0; }
        if (!readMedia(uri, meta, m)) return 716;
        const bool goOn = state_ == "PLAYING" || state_ == "TRANSITIONING";
        leaving_ = 0;
        now_ = std::move(m);
        next_ = Media();
        opened_ = false;
        position_ = 0;
        length_ = -1;
        if (goOn) return start();
        state_ = "STOPPED";
        return 0;
    }
    int follow(const std::string& uri, const std::string& meta) {
        std::lock_guard g(lock_);
        next_ = Media();
        const bool good = uri.empty() || readMedia(uri, meta, next_);
        if (active_) showQueue();
        return good ? 0 : 716;
    }
    int play() { std::lock_guard g(lock_); return now_.uri.empty() ? 701 : start(); }
    int pause() {
        std::lock_guard g(lock_);
        if (state_ == "PAUSED_PLAYBACK") return 0;
        if (leaving_ || (state_ != "PLAYING" && state_ != "TRANSITIONING")) return 701;
        look();
        if (!playback(false, -1)) return 501;
        state_ = "PAUSED_PLAYBACK";
        return show() ? 0 : 501;
    }
    int volume() { std::lock_guard g(lock_); return volume_; }  // 0 to 100
    // Before the first song it waits for that song: only who plays may change the volume.
    int setVolume(int value) {
        std::lock_guard g(lock_);
        if (value < 0 || value > 100) return 402;
        volume_ = wanted_ = value;
        return !active_ || sendVolume() ? 0 : 501;
    }
    void hear() { std::lock_guard g(lock_); look(); }
    int stop() { std::lock_guard g(lock_); if (!now_.uri.empty()) { halt(); state_ = "STOPPED"; } return 0; }
    int seek(std::int64_t ms) {
        std::lock_guard g(lock_);
        if (ms < 0) return 711;
        if (now_.uri.empty() || leaving_) return 701;
        position_ = ms;
        // Before the first play there is nothing to jump in; start() uses the position.
        if (!opened_ || !active_) return 0;
        if (!playback(state_ == "PLAYING" || state_ == "TRANSITIONING", ms)) return 501;
        return show() ? 0 : 501;
    }
    int skip() {
        std::lock_guard g(lock_);
        if (next_.uri.empty()) return 711;
        return forward();
    }
    // Next, pressed on the PS5. Many phones keep their list to themselves, and there is no way to ask them for the
    // next song. They do send it when a song is over: so this song is over. It is shown at its end for a moment
    // first, as phones look about once a second and take a stop in the middle for a stop by the user.
    int finish() {
        std::lock_guard g(lock_);
        if (!next_.uri.empty()) return forward();
        if (leaving_ || waiting_) return 0;
        if (now_.uri.empty() || state_ == "STOPPED") return 701;
        if (opened_) look();
        if (!playback(false, -1)) return 501;
        opened_ = false;
        state_ = "PLAYING";
        position_ = std::max<std::int64_t>(0, length());
        leaving_ = nowMs() + 1500;
        waiting_ = nowMs() + 8000;
        return show() ? 0 : 501;
    }

    // A button on the PS5. Returns "" or why not.
    std::string button(const Json& c) {
        const std::string type = text(c, "type");
        {
            std::unique_lock g(lock_);
            if (air_) {
                g.unlock();
                if (type == "seek") return "Jump in the song on your phone";
                const char* b = type == "play" ? "play" : type == "pause" ? "pause" : type == "stop" ? "stop" : type == "next" ? "nextitem" : type == "previous" ? "previtem" : nullptr;
                return b ? taken(quint_air_press(b)) : "cannot do " + type;
            }
        }
        int r = 0;
        if (type == "play") r = play();
        else if (type == "pause") r = pause();
        else if (type == "stop") r = stop();
        else if (type == "seek") r = seek(c.find("positionMs")->integer());
        else if (type == "previous") r = seek(0);
        else if (type == "next") return finish() ? "Choose the next song on your phone" : "";
        else if (type == "playItem") {
            std::lock_guard g(lock_);
            const std::string id = text(c, "itemId");
            if (next_.uri.empty() || text(next_.info, "id") != id) return !now_.uri.empty() && text(now_.info, "id") == id ? "" : "no such item";
            r = forward();
        }
        else return "cannot do " + type;
        return r ? "the player refused, code " + std::to_string(r) : "";
    }
    void active(bool mine) {
        std::lock_guard g(lock_);
        if (mine || !active_) return;
        // Another addon took over: its sound must not be touched.
        active_ = opened_ = false;
        if (air_) { quint_air_end(); air_ = 0; }
        leaving_ = waiting_ = 0;
        if (!now_.uri.empty()) state_ = "STOPPED";
        position_ = 0;
    }
    // Twice a second: what does the output do?
    void tick() {
        std::lock_guard g(lock_);
        if (air()) return;
        if (leaving_ && nowMs() >= leaving_) { leaving_ = position_ = 0; state_ = "STOPPED"; }
        if (waiting_ && nowMs() >= waiting_) { waiting_ = 0; show(); }
        if (!active_ || !opened_ || state_ == "STOPPED") return;
        const std::string before = state_;
        const auto length = length_;
        const std::string is = look();
        if (is == "ended") {
            if (!next_.uri.empty()) { forward(); return; }
            state_ = "STOPPED";
            position_ = 0;
            waiting_ = nowMs() + 8000;
        } else if (is == "failed") {
            std::printf("no sound: %s\n", error_.c_str());
            state_ = "STOPPED";
            failed_ = true;
        } else if (state_ != "PAUSED_PLAYBACK" || is == "playing") state_ = is == "loading" ? "TRANSITIONING" : is == "playing" ? "PLAYING" : "PAUSED_PLAYBACK";
        if (state_ != before || length_ != length) show();
    }

    struct View { std::string state, uri, meta, nextUri, nextMeta; std::int64_t position = 0, length = -1; bool failed = false; };
    View view() {
        std::lock_guard g(lock_);
        if (active_ && opened_ && (state_ == "PLAYING" || state_ == "TRANSITIONING")) look();
        return {state_, now_.uri, now_.meta, next_.uri, next_.meta, position_, length(), failed_};
    }

private:
    std::int64_t length() const {
        const Json* d = now_.info.find("durationMs");
        return length_ >= 0 ? length_ : d && d->isInteger() ? d->integer() : -1;
    }
    bool activate() {
        if (active_) return true;
        Json out;
        if (api_.call("POST", "/v1/addons/" + std::string(ID) + "/activate", Json::object(), out) != 200) return false;
        active_ = true;
        opened_ = false;
        queue_.clear();  // the core forgets it
        if (wanted_ >= 0) sendVolume();
        return true;
    }
    // AirPlay: does an iPhone play, and what? True while it does.
    bool air() {
        Json s;
        std::string error;
        if (!Json::parse(taken(quint_air_look()), s, error) || !s.find("session")) return false;
        const auto session = s.find("session")->integer();
        if (session != air_) {
            if (air_ || active_) halt();
            const bool ended = air_ && !session;
            if (ended && active_) { Json n = Json::object(), out; n.set("state", "stopped"); api_.call("PUT", "/v1/now-playing", n, out); }
            airShown_.clear();
            airSource_.clear();
            air_ = session;
            if (session && !activate()) { quint_air_end(); air_ = 0; }
            if (!air_) return false;
            showQueue();
        }
        if (!session) return false;
        if (const Json* v = s.find("volume"); v->isInteger()) { volume_ = wanted_ = int(v->integer()); sendVolume(); }
        const bool playing = s.find("playing")->boolean();
        const std::string source = text(s, "source");
        std::string state = "paused";
        Json out;
        if (playing) {
            const std::string is = opened_ && source == airSource_ ? look() : "ended";
            if ((is == "ended" || is == "failed" || is.empty()) && (source != airSource_ || nowMs() >= airRetry_)) {
                Json a = Json::object();
                a.set("kind", "url");
                a.set("url", source);
                a.set("mimeType", "audio/wav");
                opened_ = api_.call("PUT", "/v1/audio/source", a, out) / 100 == 2 && playback(true, -1);
                airSource_ = source;
                airRetry_ = nowMs() + 5000;
            }
            state = is == "playing" ? "playing" : "buffering";
        } else if (opened_) {
            // What the console has in store must not be heard later.
            api_.call("DELETE", "/v1/audio/source", Json(), out);
            opened_ = false;
        }
        const auto at = s.find("positionMs")->integer(), length = s.find("durationMs")->integer();
        std::string what = state + "|" + std::to_string(length);
        for (const char* k : {"title", "artist", "album", "cover"}) what += "|" + text(s, k);
        const auto expected = airAt_ + (airState_ == "playing" ? nowMs() - airSince_ : 0);
        if (what == airShown_ && std::abs(at - expected) < 1500) return true;
        Json n = Json::object();
        n.set("state", state);
        n.set("itemId", clip("airplay:" + text(s, "title") + "/" + text(s, "artist") + "/" + text(s, "album"), 512));
        n.set("title", text(s, "title").empty() ? "AirPlay" : text(s, "title"));
        Json artists = Json::array();
        if (!text(s, "artist").empty()) artists.push(text(s, "artist"));
        n.set("artists", std::move(artists));
        if (!text(s, "album").empty()) n.set("album", text(s, "album"));
        if (!text(s, "cover").empty()) n.set("artUrl", text(s, "cover"));
        if (length > 0) n.set("durationMs", length);
        n.set("positionMs", at);
        n.set("shuffle", false);
        n.set("repeat", "off");
        if (const int r = api_.call("PUT", "/v1/now-playing", n, out); r != 204) { std::printf("now playing refused: %d %s\n", r, out.dump().c_str()); return true; }
        airShown_ = what;
        airState_ = state;
        airAt_ = at;
        airSince_ = nowMs();
        return true;
    }
    int start() {
        Json out;
        failed_ = false;
        leaving_ = waiting_ = 0;
        // Who comes last plays.
        if (air_) { quint_air_end(); air_ = 0; opened_ = false; }
        if (!activate()) return 501;
        const bool fresh = !opened_;
        if (fresh) {
            Json s = Json::object();
            s.set("kind", "url");
            const Kind is = kind(now_);
            const std::string wav = is == Kind::Flac ? wav_.address(now_.uri) : is == Kind::Other ? taken(quint_wav_address(now_.uri.c_str())) : "";
            s.set("url", wav.empty() ? now_.uri : wav);
            if (!wav.empty()) s.set("mimeType", "audio/wav");
            else if (!now_.mime.empty()) s.set("mimeType", now_.mime);
            if (const int r = api_.call("PUT", "/v1/audio/source", s, out); r / 100 != 2) { std::printf("source refused: %d %s\n", r, out.dump().c_str()); return 714; }
            opened_ = true;
            std::printf("playing %s as %s\n", now_.uri.c_str(), now_.mime.empty() ? "MP3 (not told)" : now_.mime.c_str());
        }
        if (!playback(true, fresh && position_ == 0 ? -1 : fresh ? position_ : -1)) return 501;
        state_ = "TRANSITIONING";
        return show() ? 0 : 501;
    }
    int forward() {
        now_ = std::move(next_);
        next_ = Media();
        opened_ = false;
        position_ = 0;
        length_ = -1;
        return start();
    }
    void halt() {
        if (active_ && opened_) { playback(false, -1); Json out; api_.call("DELETE", "/v1/audio/source", Json(), out); }
        opened_ = false;
        position_ = leaving_ = 0;
        state_ = "STOPPED";
        if (active_) show();
    }
    bool playback(bool on, std::int64_t ms) {
        Json p = Json::object(), out;
        p.set("playing", on);
        if (ms >= 0) p.set("positionMs", ms);
        return api_.call("PUT", "/v1/audio/playback", p, out) / 100 == 2;
    }
    bool sendVolume() {
        Json v = Json::object(), out;
        v.set("value", wanted_);
        wanted_ = -1;
        return api_.call("PUT", "/v1/audio/volume", v, out) == 204;
    }
    // Reads volume, position and length; returns the state of the output.
    std::string look() {
        Json out;
        if (api_.call("GET", "/v1/state", Json(), out) != 200) return "";
        const Json* a = out.find("audio");
        if (const Json* v = a ? a->find("volume") : nullptr; v && v->isInteger() && wanted_ < 0) volume_ = int(v->integer());
        // The position counts only while the source is ours.
        if (!active_ || !opened_) return "";
        if (!a || text(*a, "kind") != "url") return "";
        if (const Json* p = a->find("positionMs"); p && p->isInteger()) position_ = p->integer();
        if (const Json* d = a->find("durationMs"); d && d->isInteger() && d->integer() > 0) length_ = d->integer();
        error_ = text(*a, "error");
        return text(*a, "state");
    }
    bool show() {
        if (now_.uri.empty()) return true;
        Json n = Json::object(), out;
        // Between two songs the card stays.
        n.set("state", waiting_ ? "buffering" : state_ == "PLAYING" ? "playing" : state_ == "TRANSITIONING" ? "buffering" : state_ == "PAUSED_PLAYBACK" ? "paused" : "stopped");
        for (const auto& m : now_.info.members()) if (!m.second.isNull()) n.set(m.first == "id" ? "itemId" : m.first, m.second);
        if (length_ > 0) n.set("durationMs", length_);
        const Json* d = n.find("durationMs");
        n.set("positionMs", d ? std::min(position_, d->integer()) : position_);
        n.set("shuffle", false);
        n.set("repeat", "off");
        const int r = api_.call("PUT", "/v1/now-playing", n, out);
        if (r != 204) std::printf("now playing refused: %d %s\n", r, out.dump().c_str());
        showQueue();
        return r == 204;
    }
    // This song and, when the phone told it, the next one. AirPlay never does.
    void showQueue() {
        Json q = Json::object(), items = Json::array(), out;
        const auto add = [&](const Media& m) {
            Json j = Json::object();
            for (const auto& x : m.info.members()) if (!x.second.isNull()) j.set(x.first, x.second);
            items.push(std::move(j));
        };
        if (!air_ && !now_.uri.empty()) {
            add(now_);
            if (!next_.uri.empty() && text(next_.info, "id") != text(now_.info, "id")) add(next_);
        }
        q.set("currentIndex", items.items().empty() ? -1 : 0);
        q.set("items", std::move(items));
        const std::string s = q.dump();
        if (s != queue_ && api_.call("PUT", "/v1/queue", q, out) == 204) queue_ = s;
    }

    WavServer wav_;
    std::mutex lock_;
    Api api_;
    Media now_, next_;
    std::string queue_;  // as the core has it
    std::string state_ = "NO_MEDIA_PRESENT", error_;
    std::int64_t position_ = 0, length_ = -1;
    std::int64_t leaving_ = 0;  // until then a skipped song is shown at its end
    std::int64_t waiting_ = 0;  // until then the phone may send the next song
    int volume_ = 50, wanted_ = -1;  // 50 is what the console starts with
    bool active_ = false, opened_ = false, failed_ = false;
    std::int64_t air_ = 0, airRetry_ = 0, airAt_ = 0, airSince_ = 0;  // air_: the AirPlay session, 0 for none
    std::string airSource_, airShown_, airState_;
};

// ---- what is told about this device ----

static Renderer& renderer = *new Renderer;  // its threads outlive main
static std::mutex nameLock;
static std::string deviceName = "PS5", ownName = deviceName, uuid;

static const char* const AV = "urn:schemas-upnp-org:service:AVTransport:1";
static const char* const RC = "urn:schemas-upnp-org:service:RenderingControl:1";
static const char* const CM = "urn:schemas-upnp-org:service:ConnectionManager:1";
static const char* const DEVICE = "urn:schemas-upnp-org:device:MediaRenderer:1";
// MP3 and WAV play on 13.60 as they are, FLAC goes through common/wav.hpp and M4A and OGG through convert.rs.
static const char* const FORMATS = "http-get:*:audio/mpeg:*,http-get:*:audio/mp3:*,http-get:*:audio/wav:*,http-get:*:audio/x-wav:*,http-get:*:audio/flac:*,http-get:*:audio/x-flac:*,http-get:*:audio/mp4:*,http-get:*:audio/m4a:*,http-get:*:audio/x-m4a:*,http-get:*:audio/ogg:*,http-get:*:audio/opus:*";

static std::string name() { std::lock_guard g(nameLock); return deviceName; }

static cast::Videos& videos = *new cast::Videos(name);
static const char* const VIDEO_FORMATS = ",http-get:*:video/mp4:*,http-get:*:video/x-matroska:*,http-get:*:video/webm:*,http-get:*:video/mpeg:*,http-get:*:video/mp2t:*,http-get:*:video/vnd.dlna.mpeg-tts:*,http-get:*:video/avi:*,http-get:*:video/x-msvideo:*,http-get:*:video/quicktime:*,http-get:*:video/x-flv:*,http-get:*:application/x-mpegURL:*,http-get:*:application/vnd.apple.mpegurl:*,http-get:*:video/*:*";
static std::string formats() { return std::string(FORMATS) + (videos.there() ? VIDEO_FORMATS : ""); }

// What phones are told: about the video, if the last thing they sent was one.
static std::mutex videoLock;
static std::string videoUri, videoMeta;
static Renderer::View current() {
    if (!videos.playing()) return renderer.view();
    const auto s = videos.state();
    std::lock_guard g(videoLock);
    return {s.transport, videoUri, videoMeta, "", "", s.position, s.length, s.failed};
}
static int currentVolume() { return videos.playing() ? videos.state().volume : renderer.volume(); }
// True when this belongs to the video addon; then a holds its answer.
static bool passed(const std::string& action, const std::string& body, const std::string& peer, Reply& r) {
    if (action == "SetAVTransportURI") {
        const std::string uri = unescape(tag(body, "CurrentURI").text), meta = unescape(tag(body, "CurrentURIMetaData").text), how = attribute(tag(meta, "res").attributes, "protocolInfo");
        const auto one = how.find(':'), two = one == std::string::npos ? one : how.find(':', one + 1);
        if (!videos.there() || !cast::isVideo(uri, unescape(tag(meta, "class").text), two == std::string::npos ? "" : how.substr(two + 1))) { videos.stop(); return false; }
        renderer.stop();
        std::lock_guard g(videoLock);
        videoUri = uri;
        videoMeta = meta;
    } else if (!videos.playing()) return false;
    r = videos.pass(action, body, peer);
    return r.status != 0;
}

static std::string description() {
    std::string s = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root xmlns=\"urn:schemas-upnp-org:device-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion><device><deviceType>" + std::string(DEVICE) +
        "</deviceType><friendlyName>" + escape(name()) + "</friendlyName><manufacturer>Quint</manufacturer><modelName>Quint Cast</modelName><modelNumber>1</modelNumber><UDN>uuid:" + uuid + "</UDN>"
        "<dlna:X_DLNADOC xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">DMR-1.50</dlna:X_DLNADOC>"
        "<iconList><icon><mimetype>image/png</mimetype><width>512</width><height>512</height><depth>24</depth><url>/icon.png</url></icon></iconList><serviceList>";
    for (const auto& [type, n] : {std::pair{AV, "AVTransport"}, {RC, "RenderingControl"}, {CM, "ConnectionManager"}})
        s += "<service><serviceType>" + std::string(type) + "</serviceType><serviceId>urn:upnp-org:serviceId:" + n + "</serviceId><SCPDURL>/" + n + ".xml</SCPDURL><controlURL>/" + n + "/control</controlURL><eventSubURL>/" + n + "/event</eventSubURL></service>";
    return s + "</serviceList></device></root>";
}

// Actions with their arguments: ">" goes in, "<" comes out, then the state variable.
using Actions = std::vector<std::pair<std::string, std::vector<std::string>>>;
static const std::map<std::string, Actions> services = {
    {"AVTransport", {
        {"SetAVTransportURI", {">InstanceID", ">CurrentURI", ">CurrentURIMetaData"}}, {"SetNextAVTransportURI", {">InstanceID", ">NextURI", ">NextURIMetaData"}},
        {"GetMediaInfo", {">InstanceID", "<NrTracks", "<MediaDuration", "<CurrentURI", "<CurrentURIMetaData", "<NextURI", "<NextURIMetaData", "<PlayMedium", "<RecordMedium", "<WriteStatus"}},
        {"GetTransportInfo", {">InstanceID", "<CurrentTransportState", "<CurrentTransportStatus", "<CurrentSpeed"}},
        {"GetPositionInfo", {">InstanceID", "<Track", "<TrackDuration", "<TrackMetaData", "<TrackURI", "<RelTime", "<AbsTime", "<RelCount", "<AbsCount"}},
        {"GetDeviceCapabilities", {">InstanceID", "<PlayMedia", "<RecMedia", "<RecQualityModes"}}, {"GetTransportSettings", {">InstanceID", "<PlayMode", "<RecQualityMode"}},
        {"GetCurrentTransportActions", {">InstanceID", "<Actions"}}, {"Stop", {">InstanceID"}}, {"Play", {">InstanceID", ">Speed"}}, {"Pause", {">InstanceID"}},
        {"Seek", {">InstanceID", ">Unit", ">Target"}}, {"Next", {">InstanceID"}}, {"Previous", {">InstanceID"}}}},
    {"RenderingControl", {{"GetVolume", {">InstanceID", ">Channel", "<CurrentVolume"}}, {"SetVolume", {">InstanceID", ">Channel", ">DesiredVolume"}}, {"GetMute", {">InstanceID", ">Channel", "<CurrentMute"}}, {"ListPresets", {">InstanceID", "<CurrentPresetNameList"}}}},
    {"ConnectionManager", {{"GetProtocolInfo", {"<Source", "<Sink"}}, {"GetCurrentConnectionIDs", {"<ConnectionIDs"}},
        {"GetCurrentConnectionInfo", {">ConnectionID", "<RcsID", "<AVTransportID", "<ProtocolInfo", "<PeerConnectionManager", "<PeerConnectionID", "<Direction", "<Status"}}}},
};

static std::string scpd(const std::string& service) {
    std::map<std::string, std::string> variables;
    std::string s = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion><actionList>";
    for (const auto& [action, args] : services.at(service)) {
        s += "<action><name>" + action + "</name><argumentList>";
        for (const auto& a : args) {
            const std::string n = a.substr(1), type = n == "InstanceID" || n == "Track" || n == "NrTracks" || n == "CurrentVolume" || n == "DesiredVolume" ? "ui4" : n == "CurrentMute" ? "boolean" : n.find("ID") != std::string::npos && service == "ConnectionManager" ? "i4" : "string";
            // Names from the standard for the ones that apps look up.
            const std::string v = n == "CurrentTransportState" ? "TransportState" : n == "CurrentVolume" || n == "DesiredVolume" ? "Volume" : n == "CurrentMute" ? "Mute" : n == "Sink" ? "SinkProtocolInfo" : n == "Source" ? "SourceProtocolInfo" :
                n == "Unit" ? "A_ARG_TYPE_SeekMode" : "A_ARG_TYPE_" + n;
            variables[v] = type;
            s += "<argument><name>" + n + "</name><direction>" + (a[0] == '>' ? "in" : "out") + "</direction><relatedStateVariable>" + v + "</relatedStateVariable></argument>";
        }
        s += "</argumentList></action>";
    }
    s += "</actionList><serviceStateTable>";
    if (service != "ConnectionManager") s += "<stateVariable sendEvents=\"yes\"><name>LastChange</name><dataType>string</dataType></stateVariable>";
    for (const auto& [v, type] : variables) {
        s += "<stateVariable sendEvents=\"no\"><name>" + v + "</name><dataType>" + type + "</dataType>";
        if (v == "A_ARG_TYPE_SeekMode") s += "<allowedValueList><allowedValue>REL_TIME</allowedValue><allowedValue>ABS_TIME</allowedValue></allowedValueList>";
        if (v == "Volume") s += "<allowedValueRange><minimum>0</minimum><maximum>20</maximum><step>1</step></allowedValueRange>";
        s += "</stateVariable>";
    }
    return s + "</serviceStateTable></scpd>";
}

using Values = std::vector<std::pair<std::string, std::string>>;
// 0 and the answers, or a UPnP error code.
static int act(const std::string& service, const std::string& action, const std::string& body, Values& out) {
    const auto in = [&](const char* n) { return unescape(tag(body, n).text); };
    const auto& known = services.at(service);
    if (std::none_of(known.begin(), known.end(), [&](const auto& a) { return a.first == action; })) return 401;
    if (service == "ConnectionManager") {
        if (action == "GetProtocolInfo") out = {{"Source", ""}, {"Sink", formats()}};
        else if (action == "GetCurrentConnectionIDs") out = {{"ConnectionIDs", "0"}};
        else out = {{"RcsID", "0"}, {"AVTransportID", "0"}, {"ProtocolInfo", ""}, {"PeerConnectionManager", ""}, {"PeerConnectionID", "-1"}, {"Direction", "Input"}, {"Status", "OK"}};
        return 0;
    }
    if (in("InstanceID") != "0") return 718;
    if (service == "RenderingControl") {
        if (action == "GetVolume") out = {{"CurrentVolume", std::to_string(steps(currentVolume()))}};
        else if (action == "SetVolume") {
            const std::string v = in("DesiredVolume");
            const int to = v.empty() || v.size() > 3 || v.find_first_not_of("0123456789") != std::string::npos ? -1 : std::atoi(v.c_str()) * stepSize;
            return to < 0 || to > 100 ? 402 : !videos.playing() ? renderer.setVolume(to) : videos.volume(to) ? 0 : 501;
        }
        else if (action == "GetMute") out = {{"CurrentMute", "0"}};
        else out = {{"CurrentPresetNameList", "FactoryDefaults"}};
        return 0;
    }
    if (action == "SetAVTransportURI") return renderer.open(in("CurrentURI"), in("CurrentURIMetaData"));
    if (action == "SetNextAVTransportURI") return renderer.follow(in("NextURI"), in("NextURIMetaData"));
    if (action == "Play") return renderer.play();
    if (action == "Pause") return renderer.pause();
    if (action == "Stop") return renderer.stop();
    if (action == "Next") return renderer.skip();
    if (action == "Previous") return renderer.seek(0);
    if (action == "Seek") {
        const std::string unit = in("Unit");
        return unit == "REL_TIME" || unit == "ABS_TIME" ? renderer.seek(readTime(in("Target"))) : 710;
    }
    const auto v = current();
    const std::string length = v.length >= 0 ? writeTime(v.length) : "0:00:00", tracks = v.uri.empty() ? "0" : "1";
    if (action == "GetTransportInfo") out = {{"CurrentTransportState", v.state}, {"CurrentTransportStatus", v.failed ? "ERROR_OCCURRED" : "OK"}, {"CurrentSpeed", "1"}};
    else if (action == "GetPositionInfo") out = {{"Track", tracks}, {"TrackDuration", length}, {"TrackMetaData", v.meta}, {"TrackURI", v.uri}, {"RelTime", writeTime(v.position)}, {"AbsTime", writeTime(v.position)}, {"RelCount", "2147483647"}, {"AbsCount", "2147483647"}};
    else if (action == "GetMediaInfo") out = {{"NrTracks", tracks}, {"MediaDuration", length}, {"CurrentURI", v.uri}, {"CurrentURIMetaData", v.meta}, {"NextURI", v.nextUri}, {"NextURIMetaData", v.nextMeta}, {"PlayMedium", "NETWORK"}, {"RecordMedium", "NOT_IMPLEMENTED"}, {"WriteStatus", "NOT_IMPLEMENTED"}};
    else if (action == "GetDeviceCapabilities") out = {{"PlayMedia", "NETWORK"}, {"RecMedia", "NOT_IMPLEMENTED"}, {"RecQualityModes", "NOT_IMPLEMENTED"}};
    else if (action == "GetTransportSettings") out = {{"PlayMode", "NORMAL"}, {"RecQualityMode", "NOT_IMPLEMENTED"}};
    else out = {{"Actions", v.uri.empty() ? "" : "Play,Pause,Stop,Seek,Next,Previous"}};
    return 0;
}

// ---- events: phones subscribe and are told when something changes ----

struct Subscription { std::string service, callback; std::int64_t until = 0; unsigned count = 0; };
static std::mutex subscriptionLock;
static std::map<std::string, Subscription> subscriptions;

static std::string lastChange(const std::string& service) {
    if (service == "ConnectionManager") return "<e:property><SourceProtocolInfo></SourceProtocolInfo></e:property><e:property><SinkProtocolInfo>" + escape(formats()) + "</SinkProtocolInfo></e:property><e:property><CurrentConnectionIDs>0</CurrentConnectionIDs></e:property>";
    std::string s = "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/" + std::string(service == "AVTransport" ? "AVT" : "RCS") + "/\"><InstanceID val=\"0\">";
    if (service == "AVTransport") {
        const auto v = current();
        const std::string length = v.length >= 0 ? writeTime(v.length) : "0:00:00";
        for (const auto& [k, x] : Values{{"TransportState", v.state}, {"TransportStatus", v.failed ? "ERROR_OCCURRED" : "OK"}, {"CurrentPlayMode", "NORMAL"}, {"NumberOfTracks", v.uri.empty() ? "0" : "1"}, {"CurrentTrack", v.uri.empty() ? "0" : "1"},
                {"CurrentTrackDuration", length}, {"CurrentMediaDuration", length}, {"CurrentTrackURI", v.uri}, {"AVTransportURI", v.uri}, {"CurrentTrackMetaData", v.meta}, {"NextAVTransportURI", v.nextUri}, {"CurrentTransportActions", v.uri.empty() ? "" : "Play,Pause,Stop,Seek,Next,Previous"}})
            s += "<" + k + " val=\"" + escape(x) + "\"/>";
    } else s += "<Volume channel=\"Master\" val=\"" + std::to_string(steps(currentVolume())) + "\"/><Mute channel=\"Master\" val=\"0\"/>";
    return "<e:property><LastChange>" + escape(s + "</InstanceID></Event>") + "</LastChange></e:property>";
}

static void tell(const std::string& service, const std::string& onlySid) {
    std::vector<std::pair<std::string, Subscription>> to;
    {
        std::lock_guard g(subscriptionLock);
        for (auto it = subscriptions.begin(); it != subscriptions.end();) {
            if (it->second.until < nowMs()) { it = subscriptions.erase(it); continue; }
            if (it->second.service == service && (onlySid.empty() || it->first == onlySid)) { to.push_back(*it); it->second.count = it->second.count == 0xFFFFFFFFu ? 1 : it->second.count + 1; }
            ++it;
        }
    }
    if (to.empty()) return;
    const std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">" + lastChange(service) + "</e:propertyset>";
    for (const auto& [sid, s] : to)
        request("NOTIFY", s.callback, "Content-Type: text/xml; charset=\"utf-8\"\r\nNT: upnp:event\r\nNTS: upnp:propchange\r\nSID: " + sid + "\r\nSEQ: " + std::to_string(s.count) + "\r\n", body, 1024);
}

static std::string newUuid() {
    unsigned char b[16];
    arc4random_buf(b, sizeof b);
    char out[40];
    std::snprintf(out, sizeof out, "%02x%02x%02x%02x-%02x%02x-4%01x%02x-a%01x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4], b[5], b[6] & 15, b[7], b[8] & 15, b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return out;
}

// ---- the web server ----

struct Answer { int status = 200; std::string head, body, type = "text/xml; charset=\"utf-8\""; std::string sendTo; };

static Answer answer(const std::string& method, const std::string& path, const std::map<std::string, std::string>& head, const std::string& body, const std::string& peer) {
    const auto h = [&](const char* n) { const auto it = head.find(n); return it == head.end() ? std::string() : it->second; };
    Answer a;
    if (method == "GET" || method == "HEAD") {
        if (path == "/device.xml") { a.body = description(); return a; }
        if (path == "/icon.png") {
            std::ifstream f(dir + "/addons/" + ID + "/icon.png", std::ios::binary);
            a.body.assign((std::istreambuf_iterator<char>(f)), {});
            a.type = "image/png";
            if (!a.body.empty()) return a;
        }
        for (const auto& s : services) if (path == "/" + s.first + ".xml") { a.body = scpd(s.first); return a; }
        a.status = 404;
        return a;
    }
    const auto slash = path.find('/', 1);
    const std::string service = slash == std::string::npos ? "" : path.substr(1, slash - 1), what = slash == std::string::npos ? "" : path.substr(slash);
    if (!services.count(service)) { a.status = 404; return a; }
    if (method == "POST" && what == "/control") {
        // "urn:...:service:AVTransport:1#Play". A web page cannot send this header to another site.
        const std::string call = h("soapaction");
        const auto hash = call.find('#');
        if (hash == std::string::npos || call.find(":" + service + ":") == std::string::npos) { a.status = 400; return a; }
        const std::string action = call.substr(hash + 1, call.find('"', hash) - hash - 1);
        if (Reply r; service == "AVTransport" && passed(action, body, peer, r)) {
            if (action.rfind("Get", 0) != 0) std::printf("%s: %s, for the video: %d\n", peer.c_str(), clip(action, 40).c_str(), r.status);
            a.status = r.status;
            a.body = r.body;
            a.head = "EXT:\r\n";
            return a;
        }
        Values values;
        const int code = act(service, action, body, values);
        const std::string open = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>", shut = "</s:Body></s:Envelope>";
        if (code) {
            std::printf("%s asked %s: error %d\n", peer.c_str(), clip(action, 40).c_str(), code);
            a.status = 500;
            a.body = open + "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>" + std::to_string(code) + "</errorCode><errorDescription>" +
                (code == 716 ? "Only addresses in the home network can be played" : "Not possible") + "</errorDescription></UPnPError></detail></s:Fault>" + shut;
            return a;
        }
        if (action.rfind("Get", 0) != 0) std::printf("%s: %s\n", peer.c_str(), action.c_str());
        const std::string type = service == "AVTransport" ? AV : service == "RenderingControl" ? RC : CM;
        a.body = open + "<u:" + action + "Response xmlns:u=\"" + type + "\">";
        for (const auto& [k, v] : values) a.body += "<" + k + ">" + escape(v) + "</" + k + ">";
        a.body += "</u:" + action + "Response>" + shut;
        a.head = "EXT:\r\n";
        return a;
    }
    if (what == "/event" && (method == "SUBSCRIBE" || method == "UNSUBSCRIBE")) {
        std::lock_guard g(subscriptionLock);
        std::string sid = h("sid");
        const auto it = subscriptions.find(sid);
        if (method == "UNSUBSCRIBE") { if (it == subscriptions.end()) a.status = 412; else subscriptions.erase(it); return a; }
        if (sid.empty()) {
            const std::string back = h("callback");
            const auto end = back.find('>');
            Address to;
            // Events only go to the device that asked, so nobody can aim them at somebody else.
            if (back.empty() || back[0] != '<' || end == std::string::npos || !readUrl(back.substr(1, end - 1), to) || to.host != peer || h("nt") != "upnp:event" || back.find_first_of("\r\n") != std::string::npos) { a.status = 412; return a; }
            if (subscriptions.size() >= 16) { a.status = 503; return a; }
            sid = "uuid:" + newUuid();
            subscriptions[sid] = {service, back.substr(1, end - 1), 0, 0};
            a.sendTo = sid;
        } else if (it == subscriptions.end()) { a.status = 412; return a; }
        subscriptions[sid].until = nowMs() + 1800 * 1000;
        a.head = "SID: " + sid + "\r\nTIMEOUT: Second-1800\r\n";
        return a;
    }
    a.status = 405;
    return a;
}

static std::atomic<int> guests{0};

static void serveOne(int s, std::string peer) {
    const timeval limit{10, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    std::string in;
    const auto until = nowMs() + 15000;
    char part[8192];
    for (std::size_t end = std::string::npos, need = 0; nowMs() < until && in.size() < 300000;) {
        if (end == std::string::npos && (end = in.find("\r\n\r\n")) != std::string::npos) {
            std::map<std::string, std::string> head;
            for (std::size_t at = in.find("\r\n") + 2; at < end;) {
                const auto stop = in.find("\r\n", at);
                const std::string l = in.substr(at, stop - at);
                if (const auto c = l.find(':'); c != std::string::npos) { auto v = l.substr(c + 1); v.erase(0, v.find_first_not_of(" \t")); head[lower(l.substr(0, c))] = v; }
                at = stop + 2;
            }
            need = std::strtoul(head["content-length"].c_str(), nullptr, 10);
            if (need > 262144) break;
            if (lower(head["expect"]) == "100-continue") send(s, "HTTP/1.1 100 Continue\r\n\r\n", 25, 0);
            while (in.size() < end + 4 + need && nowMs() < until) {
                const auto n = recv(s, part, sizeof part, 0);
                if (n <= 0) break;
                in.append(part, std::size_t(n));
            }
            if (in.size() < end + 4 + need) break;
            const auto one = in.find(' '), two = in.find(' ', one + 1);
            if (one == std::string::npos || two == std::string::npos || two > end) break;
            const std::string method = in.substr(0, one);
            const Answer a = answer(method, in.substr(one + 1, two - one - 1), head, in.substr(end + 4, need), peer);
            const char* why = a.status == 200 ? "OK" : a.status == 500 ? "Internal Server Error" : a.status == 404 ? "Not Found" : a.status == 412 ? "Precondition Failed" : "Error";
            std::string out = "HTTP/1.1 " + std::to_string(a.status) + " " + why + "\r\nServer: PS5 UPnP/1.0 Quint/1.0\r\nConnection: close\r\nContent-Type: " + a.type + "\r\nContent-Length: " + std::to_string(a.body.size()) + "\r\n" + a.head + "\r\n" + (method == "HEAD" ? "" : a.body);
            for (std::size_t at = 0; at < out.size();) { const auto n = send(s, out.data() + at, out.size() - at, 0); if (n <= 0) break; at += std::size_t(n); }
            shutdown(s, SHUT_WR);
            close(s);
            s = -1;
            // The first event goes out after the answer that names the subscription.
            if (!a.sendTo.empty()) { nap(100); tell(in.substr(one + 2, in.find('/', one + 2) - one - 2), a.sendTo); }
            break;
        }
        const auto n = recv(s, part, sizeof part, 0);
        if (n <= 0) break;
        in.append(part, std::size_t(n));
    }
    if (s >= 0) close(s);
    --guests;
}

static void web(int listener) {
    for (;;) {
        sockaddr_in from{};
        socklen_t size = sizeof from;
        const int s = accept(listener, reinterpret_cast<sockaddr*>(&from), &size);
        if (s < 0) { nap(200); continue; }
        char peer[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &from.sin_addr, peer, sizeof peer);
        if (!privateAddress(from.sin_addr, true) || guests >= 16) { close(s); continue; }
        ++guests;
        std::thread(serveOne, s, std::string(peer)).detach();
    }
}

// ---- being found: SSDP ----

static std::string localAddress(const sockaddr_in& to) {
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in me{};
    socklen_t size = sizeof me;
    char out[INET_ADDRSTRLEN] = "";
    if (s >= 0 && connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof to) == 0 && getsockname(s, reinterpret_cast<sockaddr*>(&me), &size) == 0 && me.sin_addr.s_addr) inet_ntop(AF_INET, &me.sin_addr, out, sizeof out);
    if (s >= 0) close(s);
    return out;
}

static std::vector<std::pair<std::string, std::string>> targets() {  // what is searched for, and the full name
    const std::string u = "uuid:" + uuid;
    std::vector<std::pair<std::string, std::string>> out = {{"upnp:rootdevice", u + "::upnp:rootdevice"}, {u, u}};
    for (const char* t : {DEVICE, AV, RC, CM}) out.emplace_back(t, u + "::" + t);
    return out;
}

static void announce(int s, bool alive) {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &to.sin_addr);
    sockaddr_in outside = to;
    const std::string me = localAddress(outside);
    if (me.empty()) return;
    in_addr via{};
    inet_pton(AF_INET, me.c_str(), &via);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &via, sizeof via);
    for (const auto& [nt, usn] : targets()) {
        const std::string text = "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nNT: " + nt + "\r\nNTS: ssdp:" + (alive ? "alive" : "byebye") + "\r\nUSN: " + usn + "\r\n" +
            (alive ? "CACHE-CONTROL: max-age=1800\r\nLOCATION: http://" + me + ":" + std::to_string(port) + "/device.xml\r\nSERVER: PS5 UPnP/1.0 Quint/1.0\r\n" : "") + "\r\n";
        sendto(s, text.data(), text.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    }
}

static int openGroup(std::uint16_t number) {
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    const int on = 1;
    const unsigned char hops = number == 5353 ? 255 : 4;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof hops);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(number);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s < 0 || bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a)) { std::printf("cannot use UDP %u, errno %d\n", unsigned(number), errno); if (s >= 0) close(s); return -1; }
    return s;
}

static void ssdp(int s, int mdns) {
    std::string joined;
    std::int64_t next = 0;
    int early = 0;
    for (;;) {
        if (nowMs() >= next) {
            // The address can come later or change, so joining is repeated.
            sockaddr_in group{};
            group.sin_family = AF_INET;
            group.sin_port = htons(1900);
            inet_pton(AF_INET, "239.255.255.250", &group.sin_addr);
            const std::string me = localAddress(group);
            if (!me.empty() && me != joined) {
                ip_mreq m{};
                m.imr_multiaddr = group.sin_addr;
                inet_pton(AF_INET, me.c_str(), &m.imr_interface);
                const int r = setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
                std::printf("reachable at http://%s:%u/device.xml, search %s\n", me.c_str(), unsigned(port), r == 0 ? "on" : "not possible");
                if (mdns >= 0) { inet_pton(AF_INET, "224.0.0.251", &m.imr_multiaddr); setsockopt(mdns, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m); }
                joined = me;
            }
            announce(s, true);
            // Wi-Fi loses such messages now and then, and nobody sends them again. A phone that lost one should not
            // have to wait for its own next search.
            next = nowMs() + (joined.empty() ? 5000 : early < 3 ? 1000 : 10000);
            if (!joined.empty() && early < 3) ++early;
        }
        pollfd p{s, POLLIN, 0};
        if (poll(&p, 1, 1000) <= 0) continue;
        char in[2048];
        sockaddr_in from{};
        socklen_t size = sizeof from;
        const auto n = recvfrom(s, in, sizeof in, 0, reinterpret_cast<sockaddr*>(&from), &size);
        if (n <= 0 || !privateAddress(from.sin_addr, true)) continue;
        const std::string q(in, std::size_t(n)), low = lower(q);
        if (q.rfind("M-SEARCH", 0) != 0 || low.find("ssdp:discover") == std::string::npos) continue;
        const auto at = low.find("\r\nst:");
        if (at == std::string::npos) continue;
        std::string st = q.substr(at + 5, q.find("\r\n", at + 5) - at - 5);
        st.erase(0, st.find_first_not_of(" \t"));
        while (!st.empty() && (st.back() == ' ' || st.back() == '\t')) st.pop_back();
        const std::string me = localAddress(from);
        if (me.empty()) continue;
        const auto known = targets();
        if (st != "ssdp:all" && std::none_of(known.begin(), known.end(), [&](const auto& t) { return t.first == st; })) continue;
        // Twice, as one can get lost.
        for (int i = 0; i < 2; ++i, nap(50)) for (const auto& [nt, usn] : known) if (st == nt || st == "ssdp:all") {
            const std::string text = "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\nLOCATION: http://" + me + ":" + std::to_string(port) + "/device.xml\r\nSERVER: PS5 UPnP/1.0 Quint/1.0\r\nST: " + nt + "\r\nUSN: " + usn + "\r\n\r\n";
            sendto(s, text.data(), text.size(), 0, reinterpret_cast<sockaddr*>(&from), sizeof from);
        }
    }
}

// ---- the core ----

// False: turned off.
static bool serveCore(const std::function<bool()>& stop, const std::string& file) {
    const Json keys = readJson("keys.json");
    const Json *url = keys.find("url"), *key = keys.find("adminKey");
    if (!url || !key) return true;
    Api api;
    api.port = std::uint16_t(std::atoi(url->string().c_str() + url->string().rfind(':') + 1));
    api.token = key->string();
    Json manifest, out;
    std::string error;
    Json::parse(R"({"version":"1","capabilities":["transport","queue.read","audio.url"]})", manifest, error);
    manifest.set("id", ID);
    manifest.set("name", "Cast");
    if (api.call("POST", "/v1/addons", manifest, out) != 201) return true;
    const Api admin = api;
    api.token = out.find("token")->string();
    if (api.call("GET", "/v1/state", Json(), out) != 200) return true;
    std::uint64_t since = std::uint64_t(out.find("seq")->number());
    // The name set in Quint. An older Quint has none; then it is a setting here.
    bool shared = false;
    const auto rename = [&] {
        Json s;
        const Json* n = api.call("GET", "/v1/status", Json(), s) == 200 ? s.find("deviceName") : nullptr;
        shared = n;
        const std::string want = n && n->isString() ? clip(n->string(), 60) : ownName;
        { std::lock_guard g(nameLock); if (want == deviceName) return; deviceName = want; }
        quint_air_rename(want.c_str());
    };
    rename();
    const auto publish = [&] {
        Json fields = Json::array(), form = Json::object(), none;
        Json how = field("how", "info", "How to use it"), f = field("name", "text", "Name of this PS5", "This is what you see on your phone.");
        how.set("value", "Play music in an app that can cast to DLNA speakers and choose \"" + name() + "\" there. In Mornye: Audio Output, Other TVs and speakers. On an iPhone, iPad or Mac: the AirPlay button. Phone and PS5 have to be on the same network.");
        f.set("value", name());
        fields.push(std::move(how));
        if (!shared) fields.push(std::move(f));
        form.set("fields", std::move(fields));
        return api.call("PUT", "/v1/settings", form, none) == 204;
    };
    if (!publish()) return true;
    renderer.connected(api);
    std::puts("ready");
    std::string told;
    int toldVolume = currentVolume();
    while (!stop()) {
        const int status = api.call("GET", "/v1/events/poll?since=" + std::to_string(since) + "&timeoutMs=500", Json(), out);
        if (status != 200) { std::printf("lost the core, status %d\n", status); return true; }
        since = std::uint64_t(out.find("lastSeq")->number());
        for (const auto& e : out.find("events")->items()) {
            const std::string type = e.find("type")->string();
            if (type == "activeChanged") {
                // Several changes can wait here; what counts is who is active now.
                Json s;
                if (api.call("GET", "/v1/state", Json(), s) == 200) { const Json* a = s.find("activeAddon"); renderer.active(a && !a->isNull() && text(*a, "id") == ID); }
            }
            if (type == "stateChanged") for (const auto& part : e.find("changed")->items()) {
                if (part.string() == "audio") renderer.hear();
                if (part.string() == "addons" && turnedOff(admin, ID)) { renderer.stop(); api.call("DELETE", "/v1/addons/" + std::string(ID), Json(), out); return false; }
                if (part.string() == "preferences") { rename(); if (!publish()) return true; }
            }
            if (type != "command") continue;
            const Json& c = *e.find("command");
            std::string problem;
            if (text(c, "type") == "setting") {
                const std::string v = text(c, "value");
                if (text(c, "key") == "name" && !v.empty()) {
                    { std::lock_guard g(nameLock); ownName = deviceName = clip(v, 60); }
                    quint_air_rename(name().c_str());
                    Json j = Json::object();
                    j.set("name", name());
                    j.set("uuid", uuid);
                    problem = save(file, j) ? "Saved. Search again on your phone." : "The name could not be saved";
                    if (!publish()) return true;
                } else problem = "Type a name first";
            } else problem = renderer.button(c);
            const bool good = problem.empty() || problem.rfind("Saved", 0) == 0;
            Json result = Json::object(), none;
            result.set("ok", good);
            if (!problem.empty()) result.set("message", problem);
            api.call("POST", "/v1/commands/" + e.find("id")->string() + "/result", result, none);
        }
        renderer.tick();
        const auto v = current();
        const std::string now = v.state + "|" + v.uri + "|" + v.nextUri + "|" + std::to_string(v.length);
        if (now != told) { told = now; std::thread(tell, "AVTransport", "").detach(); }
        if (const int v2 = currentVolume(); v2 != toldVolume) { toldVolume = v2; std::thread(tell, "RenderingControl", "").detach(); }
    }
    api.call("DELETE", "/v1/addons/" + std::string(ID), Json(), out);
    return true;
}

int main(int argc, char** argv) {
    begin(ID, argc, argv);
    const Installed installed(ID);
    const std::string file = dir + "/addons/" + ID + "/settings.json";
    const Json saved = readJson(std::string("addons/") + ID + "/settings.json");
    if (saved.isObject()) { if (!text(saved, "name").empty()) deviceName = ownName = text(saved, "name"); uuid = text(saved, "uuid"); }
    if (uuid.size() != 36) {
        uuid = newUuid();
        Json j = Json::object();
        j.set("name", deviceName);
        j.set("uuid", uuid);
        save(file, j);
    }
    // A test on the PC picks its own port.
    if (const char* p = std::getenv("CAST_PORT")) port = std::uint16_t(std::atoi(p));
    const int listener = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (listener < 0 || bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(listener, 16)) { std::printf("cannot listen on port %u, errno %d\n", unsigned(port), errno); return 1; }
    std::thread(web, listener).detach();
    const int search = openGroup(1900), mdns = openGroup(5353);
    // The number of the speaker comes from the uuid, so it stays the same.
    std::uint8_t id[6];
    for (std::size_t i = 0; i < 6; ++i) id[i] = std::uint8_t(std::strtoul(uuid.substr(uuid.size() - 12 + i * 2, 2).c_str(), nullptr, 16));
    if (quint_air_start(name().c_str(), id, std::uint16_t(port + 2), mdns)) std::printf("AirPlay on port %u\n", unsigned(port + 2));
    if (search >= 0) std::thread(ssdp, search, mdns).detach();
    std::thread([] { videos.run(); }).detach();
    const auto stop = [&] { return installed.gone(); };
    while (!stop() && serveCore(stop, file)) if (!stop()) nap(1000);
    if (search >= 0) announce(search, false);
    quint_air_bye();
    std::puts("stopped");
    std::fflush(stdout);
    _exit(0);
}
