// SPDX-License-Identifier: GPL-3.0-or-later
// Quint as a station on GTA VI's radio wheel. No source of music: while the station is on, this addon is
// where the sound of the active addon goes. The station in the game is radio305/ (see NOTICE).
#include <cstdarg>
#include <optional>

#include "cover.hpp"
#include "feed.hpp"
#include "radio305/platform/platform.hpp"

#ifdef __PROSPERO__
#include <sys/sysctl.h>
#include <sys/user.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#include "radio305/sink/native_sink.hpp"
#pragma GCC diagnostic pop
extern "C" int sceKernelSendNotificationRequest(int, void*, std::size_t, int);
#endif
using namespace addon;
using gta::Feed, gta::Heard, gta::Picture;

static const char* const ID = "gta6";

#define FILE_IN(name, path) __asm__(".section .rodata\n.global " #name "\n" #name ":\n.incbin \"" path "\"\n.byte 0\n.global " #name "_end\n" #name "_end:\n.previous\n"); extern "C" const char name[], name##_end[];
FILE_IN(quint_logo, "console/quint/icon0.png")
FILE_IN(game_addresses, "addons/gta6/radio305/game/sigs/PPSA38500-01.002.001.txt")

namespace sr {
const std::string& dataDir() { static const std::string d = dir + "/addons/" + ID; return d; }
void logf(const char* fmt, ...) {
    static std::mutex lock;
    static long lines = 0;
    std::lock_guard g(lock);
    if (++lines > 20000) return;  // a day of trouble must not fill the disk
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::printf("[%lld.%03lld] %s\n", static_cast<long long>(nowMs() / 1000), static_cast<long long>(nowMs() % 1000), b);
}
void notify(const std::string& message) {
#ifdef __PROSPERO__
    struct { char head[45], message[3075]; } r{};
    std::snprintf(r.message, sizeof r.message, "%s", message.c_str());
    sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
#endif
    logf("notify: %s", message.c_str());
}
bool readFile(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}
bool writeFilePrivate(const std::string& path, const std::string& data) {
    const std::string part = path + ".new";
    unlink(part.c_str());
    const int f = open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (f < 0) return false;
    const bool good = write(f, data.data(), data.size()) == ssize_t(data.size());
    if ((close(f) == 0) & good && rename(part.c_str(), path.c_str()) == 0) return true;
    unlink(part.c_str());
    return false;
}
const char* builtinSigsText() { return game_addresses; }
const char* builtinSigsName() { return "version 01.002.001"; }
}  // namespace sr

static Picture logo() { static const Picture p = gta::unpack(quint_logo, std::size_t(quint_logo_end - quint_logo - 1)); return p; }

// Another payload can have a station of its own in the same place. Both at once does not work.
struct Rival { std::string name, file; };

#ifdef __PROSPERO__
// Quint's station in the game. Made when it is wanted, and everything in the game is put back when it goes.
class Station {
public:
    explicit Station(sr::PcmPipeline& pipe, std::function<void(int)> skip) : kernel_(sr::makePs5GameKernel(*memory_)), sink_(*memory_, *kernel_, tables()) {
        sink_.setTakeover(true);
        sink_.setChannel("Quint");
        sink_.setOnInput([skip = std::move(skip)](sr::TriggerGesture::Event e) {
            if (e == sr::TriggerGesture::Event::Next) skip(1);
            if (e == sr::TriggerGesture::Event::Previous) skip(-1);
        });
        picture(logo());
        started_ = sink_.start(pipe);
    }
    ~Station() { sink_.stop(); }
    bool started() const { return started_; }
    bool ready() const { return sink_.installed() && sink_.takeoverStatus() == sr::StationTakeover::Status::Active; }
    bool aside() const { return sink_.installed() && sink_.takeoverStatus() == sr::StationTakeover::Status::SteppedAside; }
    bool wrongVersion() const { return sink_.sigsRefused(); }
    bool onAir() const { return ready() && sink_.onAir(); }
    std::uint32_t queued() const { return sink_.queued(); }
    void hold(bool on) { sink_.setHold(on); }
    void loudness(int db) { sink_.setBoostDb(float(db)); }
    void picture(const Picture& p) { if (!p.empty()) sink_.setPicture(p); }
    void text(const std::string& title, const std::string& artist) { sr::NowPlaying n; n.title = title; n.artist = artist; sink_.onNowPlaying(n); }

    // GTA VI's process, or -1.
    static int game() {
        static const auto m = sr::makePs5GameMemory(sr::kGta6TitleId);
        return m->attach() ? m->pid() : -1;
    }
    static bool runs(const char* part) {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
        std::size_t size = 0;
        if (sysctl(mib, 4, nullptr, &size, nullptr, 0)) return false;
        std::vector<char> b(size + 4096);
        size = b.size();
        if (sysctl(mib, 4, b.data(), &size, nullptr, 0)) return false;
        for (std::size_t at = 0; at < size;) {
            const auto* p = reinterpret_cast<const kinfo_proc*>(&b[at]);
            if (p->ki_structsize <= 0) break;
            if (std::strstr(p->ki_comm, part)) return true;
            at += std::size_t(p->ki_structsize);
        }
        return false;
    }
private:
    static std::vector<sr::NativeSink::SigTable> tables() {
        sr::SigValues v;
        v.parse(sr::builtinSigsText());
        return {{"built in", v}};
    }
    std::unique_ptr<sr::GameMemory> memory_ = sr::makePs5GameMemory(sr::kGta6TitleId);
    std::unique_ptr<sr::GameKernel> kernel_;
    sr::NativeSink sink_;
    bool started_ = false;
};
static const struct { const char *name, *part, *file; } rivals[] = {{"Leonida Enhanced Edition", "leonida", "/data/leonida-ee/settings.txt"}, {"VI-Patch", "vipatch", "/data/vi-patch/vipatch.txt"}, {"VI-Patch", "vi-patch", "/data/vi-patch/vipatch.txt"}};
#else
// For the tests: files in the folder say what the "game" does, and the sound goes into another one.
class Station {
public:
    Station(sr::PcmPipeline& pipe, std::function<void(int)> skip) : pipe_(pipe), skip_(std::move(skip)), thread_([this] { run(); }) {}
    ~Station() { quit_ = true; thread_.join(); }
    bool started() const { return true; }
    bool ready() const { return there("tuned") || there("wheel"); }
    bool aside() const { return false; }
    bool wrongVersion() const { return false; }
    bool onAir() const { return there("tuned"); }
    std::uint32_t queued() const { return 0; }
    void hold(bool on) { hold_ = on; }
    void loudness(int) {}
    void picture(const Picture& p) { const auto* c = &p.at((128 * 256 + 128) * 4); sr::logf("picture: %zu, %d %d %d", p.size(), c[0], c[1], c[2]); }
    void text(const std::string& title, const std::string& artist) { sr::logf("wheel: Quint / %s / %s", title.c_str(), artist.c_str()); }
    static int game() { struct stat s{}; return stat((dir + "/game").c_str(), &s) == 0 ? int(s.st_ino & 0xFFFFFF) + 1 : -1; }
    static bool runs(const char* part) { return there(part); }
private:
    static bool there(const std::string& name) { return access((dir + "/" + name).c_str(), F_OK) == 0; }
    void run() {
        std::vector<std::int16_t> b(480 * 2);
        FILE* out = std::fopen((dir + "/heard.pcm").c_str(), "wb");
        while (!quit_) {
            const auto n = onAir() && !hold_ ? pipe_.pullAvailable(b.data(), 480) : 0;
            if (out) std::fwrite(b.data(), 4, n, out), std::fflush(out);
            if (unlink((dir + "/r2").c_str()) == 0) skip_(1);
            nap(10);
        }
        if (out) std::fclose(out);
    }
    sr::PcmPipeline& pipe_;
    std::function<void(int)> skip_;
    std::atomic<bool> quit_{false}, hold_{false};
    std::thread thread_;
};
static const struct { const char *name, *part, *file; } rivals[] = {{"Leonida Enhanced Edition", "leonida", "leonida.txt"}};
#endif

static const char* const starts[] = {"When GTA VI starts", "Only when I turn it on"};
static const char* const levels[] = {"Quiet", "Normal", "Loud"};
static const int decibels[] = {0, 6, 10};

class Radio {
public:
    Radio(Api admin, std::string file) : admin_(std::move(admin)), file_(std::move(file)) {
        const Json j = parsedFile();
        const auto read = [&](const char* key, int most, int normal) { const Json* v = j.find(key); return v && v->isInteger() && v->integer() >= 0 && v->integer() < most ? int(v->integer()) : normal; };
        start_ = read("start", 2, 0);
        level_ = read("level", 3, 1);
        cover_ = read("songCover", 2, 0);
    }

    // Registers and works until the core goes away or a stop is asked for.
    void serve(const std::function<bool()>& stop) {
        Json manifest, out;
        std::string error;
        Json::parse(R"({"id":"gta6","name":"GTA VI Radio","version":"1","capabilities":["audio.output"]})", manifest, error);
        if (admin_.call("POST", "/v1/addons", manifest, out) != 201) return;
        api_ = admin_;
        api_.token = text(out, "token");
        if (api_.call("GET", "/v1/state", Json(), out) != 200) return;
        std::uint64_t since = std::uint64_t(out.find("seq")->number());
        song(out);
        form_.clear();
        air_ = Air::Off;
        std::puts("gta6 ready");
        for (std::int64_t second = 0; !stop();) {
            const bool busy = air_ == Air::On || asked_ || (station_ && station_->ready());
            const int status = api_.call("GET", "/v1/events/poll?since=" + std::to_string(since) + "&timeoutMs=" + (busy ? "150" : "1000"), Json(), out);
            if (status != 200) { std::printf("lost the core, status %d\n", status); release(false); return; }
            since = std::uint64_t(out.find("lastSeq")->number());
            const Json* reset = out.find("reset");
            bool look = reset && reset->isBool() && reset->boolean();
            const Json events = *out.find("events");
            for (const auto& e : events.items()) {
                const std::string type = text(e, "type");
                if (type == "output") wish(e);
                if (type == "stateChanged") for (const auto& c : e.find("changed")->items()) look |= c.string() == "nowPlaying";
                if (type == "command") command(e);
            }
            if (look && api_.call("GET", "/v1/state", Json(), out) == 200) song(out);
            if (nowMs() - second >= 1000) {
                second = nowMs();
                // Also tells whether the user turned this addon off.
                Json want = Json::object();
                want.set("active", air_ != Air::Off);
                const int s = api_.call("PUT", "/v1/output", want, out);
                if (s != 200 && s != 409) { release(false); return; }
                const Json* on = out.find("enabled");
                enabled_ = s == 200 && on && on->boolean();
                if (s == 409) release(false);
                follow();
            }
            onAir();
            tell();
            showCover();
            if (!publish()) { release(false); return; }
        }
        release(true);
        api_.call("DELETE", "/v1/addons/gta6", Json(), out);
    }
    void end() { feed_.stop(); station_.reset(); }

private:
    // Silent: the sound comes here, but is not heard.
    enum class Air { Off, On, Silent };

    Json parsedFile() const { std::string s, e; Json j; return sr::readFile(file_, s) && Json::parse(s, j, e) ? j : Json::object(); }
    bool store() const {
        Json j = Json::object();
        j.set("start", start_);
        j.set("level", level_);
        j.set("songCover", cover_);
        return save(file_, j);
    }

    /* ---- the game ---- */

    void follow() {
        const int game = Station::game();
        if (game != game_) {
            sr::logf("GTA VI: %s", game > 0 ? "running" : "not running");
            game_ = game;
            on_ = game > 0 && start_ == 0;
            blocked_.reset();
            told_ = explained_ = false;
        }
        // Looked at once per game: what the other payload has put into the game stays until the game ends.
        if (game_ > 0 && !blocked_) blocked_ = rival();
        if (game_ <= 0 || blocked_) seen_ = rival();
        const bool want = enabled_ && on_ && game_ > 0 && !(blocked_ && *blocked_);
        if (want && !station_) {
            station_ = std::make_unique<Station>(pipe_, [this](int by) { send(by > 0 ? "next" : "previous"); });
            station_->loudness(decibels[level_]);
            titles_.clear();
            showSong();
        // The music itself is stopped by onAir(), as with leaving the car.
        } else if (!want && station_) station_.reset();
        if (station_ && station_->ready() && !told_) { told_ = true; sr::notify("Quint is on the radio in GTA VI"); }
    }
    // The payload that wants the same station, if it runs and its settings say so.
    std::optional<Rival> rival() const {
        for (const auto& r : rivals) {
            std::string s;
            const std::string file = *r.file == '/' ? r.file : dir + "/" + r.file;
            if (Station::runs(r.part) && sr::readFile(file, s) && ("\n" + s).find("\nCustom radio=1") != std::string::npos) return Rival{r.name, file};
        }
        return std::nullopt;
    }
    // Only when the user asks for it: one number in the other payload's settings, which it reads at every start of the game.
    std::string silence() {
        const auto r = rival();
        if (!r) return "Its radio is off already. Close GTA VI and start it again";
        std::string s;
        if (!sr::readFile(r->file, s)) return "Its settings could not be read";
        const auto at = ("\n" + s).find("\nCustom radio=1");
        if (at == std::string::npos) return "Its settings could not be read";
        if (!sr::writeFilePrivate(sr::dataDir() + "/before-" + r->file.substr(r->file.rfind('/') + 1), s)) return "The old settings could not be kept";
        s[at + 13] = '0';
        const int f = open(r->file.c_str(), O_WRONLY);
        const bool good = f >= 0 && pwrite(f, &s[at + 13], 1, off_t(at + 13)) == 1;
        if (f >= 0) close(f);
        seen_ = rival();
        return good ? "" : "Its settings could not be changed";
    }

    /* ---- the sound ---- */

    // While GTA VI runs with the radio on, music is heard in the game's radio or not at all: never over the PS5's own
    // player. Without the game this addon leaves the sound alone.
    bool holds() const {
        return enabled_ && game_ > 0 && on_ && !(blocked_ && *blocked_) && !(station_ && (station_->wrongVersion() || station_->aside()));
    }
    void onAir() {
        const bool air = station_ && station_->onAir(), hold = holds();
        // Turned off in the store: the core has given the sound back already.
        if (!enabled_) { release(false); return; }
        if (air_ == Air::Off) {
            if (!air && !hold) return;
            Json want = Json::object(), out;
            want.set("active", true);
            if (api_.call("PUT", "/v1/output", want, out) != 200) return;
            air_ = Air::Silent;
            pausedAt_ = quietAt_ = 0;
            asked_ = playing_;
        }
        if (air && air_ != Air::On) {
            air_ = Air::On;
            sr::logf("the station is on");
            // Tuning in starts the music, like any radio. It may still be on its way to a pause.
            if (!playing_ || pausedAt_) send("play");
            pausedAt_ = 0;
        } else if (!air && air_ == Air::On) {
            sr::logf("the station is off");
            air_ = Air::Silent;
            quietAt_ = 0;
        }
        if (air_ != Air::Silent) return;
        // Paused again and again until it has really stopped: a phone can send its next song just after a pause.
        if (asked_) {
            quietAt_ = 0;
            if (nowMs() - pausedAt_ > 1000) {
                if (hold && !explained_ && (!station_ || !station_->ready())) { explained_ = true; sr::notify("Music plays on the radio in GTA VI: pick Quint there"); }
                pausedAt_ = nowMs();
                send("pause");
            }
        } else if (!quietAt_) quietAt_ = nowMs();
        else if (!hold && nowMs() - quietAt_ > 3000) release(true);
    }
    void release(bool say) {
        feed_.stop();
        open_ = asked_ = false;
        pausedAt_ = quietAt_ = 0;
        if (air_ == Air::Off) return;
        air_ = Air::Off;
        Json want = Json::object(), out;
        want.set("active", false);
        if (say) api_.call("PUT", "/v1/output", want, out);
    }

    void wish(const Json& e) {
        if (air_ == Air::Off) return;
        const auto source = e.find("source")->integer(), jump = e.find("jump")->integer();
        const bool open = e.find("open")->boolean();
        asked_ = e.find("playing")->boolean();
        if (station_) station_->hold(!asked_);
        if (!open) { feed_.stop(); open_ = false; return; }
        if (open_ && source == source_ && jump == jump_) return;
        source_ = source;
        jump_ = jump;
        open_ = true;
        // The length is that of the song on the card, which may still be the one before a new one. A new one starts at 0.
        const auto at = e.find("positionMs")->integer();
        feed_.start(text(e, "url"), at, at > 0 ? length_ : 0);
        toldAt_ = 0;
    }
    void tell() {
        if (air_ == Air::Off || !open_ || nowMs() - toldAt_ < 300) return;
        toldAt_ = nowMs();
        Heard h = feed_.heard(station_ ? station_->queued() : 0);
        if (!asked_ && h.state != "failed") h.state = "paused";
        if (h.state != last_) sr::logf("sound: %s %s", h.state.c_str(), h.error.c_str());
        last_ = h.state;
        Json j = Json::object(), out;
        j.set("source", source_);
        j.set("jump", jump_);
        j.set("state", h.state);
        j.set("positionMs", h.positionMs);
        if (h.durationMs > 0) j.set("durationMs", h.durationMs);
        if (!h.error.empty()) j.set("error", h.error);
        api_.call("PUT", "/v1/output/status", j, out);
    }

    void song(const Json& state) {
        const Json* n = state.find("nowPlaying");
        title_.clear();
        artist_.clear();
        art_.clear();
        length_ = 0;
        playing_ = false;
        if (n && n->isObject()) {
            const std::string is = text(*n, "state");
            playing_ = is == "playing" || is == "buffering";
            title_ = text(*n, "title");
            art_ = text(*n, "artUrl");
            if (const Json* a = n->find("artists")) for (const auto& x : a->items()) artist_ += (artist_.empty() ? "" : ", ") + x.string();
            if (const Json* d = n->find("durationMs")) length_ = d->integer();
        }
        showSong();
    }
    void showSong() {
        const std::string t = title_.empty() ? "Pick music in the PS5's Music menu" : title_;
        if (!station_ || titles_ == t + "\n" + artist_) return;
        titles_ = t + "\n" + artist_;
        station_->text(t, artist_);
    }
    // The song's cover in place of the logo. The one before stays until the new one is there.
    void showCover() {
        if (!station_) { coverOf_.reset(); return; }  // the next station starts with the logo
        const std::string want = cover_ ? art_ : "";
        if (!coverOf_ ? !want.empty() : *coverOf_ != want) {
            coverOf_ = want;
            covers_.want(want);
        }
        if (const auto p = covers_.take()) {
            if (p->empty() && !want.empty()) sr::logf("no cover from %s", want.c_str());
            station_->picture(p->empty() ? logo() : *p);
        }
    }
    // To the addon that plays. Also from the station's own thread.
    void send(const char* type) const {
        Json j = Json::object(), out;
        j.set("type", type);
        const int s = admin_.call("POST", "/v1/commands", j, out);
        if (s != 202) sr::logf("%s was refused, status %d", type, s);
    }

    /* ---- settings ---- */

    void command(const Json& e) {
        const Json& c = *e.find("command");
        std::string problem = "cannot do this";
        if (text(c, "type") == "setting") {
            const std::string key = text(c, "key");
            const Json* v = c.find("value");
            const auto pick = [&](const char* const* from, int n, int& to) {
                for (int i = 0; i < n; ++i) if (v && v->isString() && v->string() == from[i]) { to = i; return std::string(store() ? "" : "The settings could not be saved"); }
                return std::string("no such choice");
            };
            if (key == "start") problem = pick(starts, 2, start_);
            else if (key == "level") { problem = pick(levels, 3, level_); if (station_) station_->loudness(decibels[level_]); }
            else if (key == "cover") {
                cover_ = v && v->isBool() && v->boolean();
                problem = store() ? "" : "The settings could not be saved";
            } else if (key == "on") {
                problem = game_ > 0 ? "" : "Start GTA VI first";
                if (game_ > 0) on_ = v && v->isBool() && v->boolean();
                follow();
            } else if (key == "silence") problem = silence();
        }
        Json result = Json::object(), none;
        result.set("ok", problem.empty());
        if (!problem.empty()) result.set("message", problem);
        api_.call("POST", "/v1/commands/" + text(e, "id") + "/result", result, none);
    }
    std::string about() const {
        if (blocked_ && *blocked_) return seen_ ? (*blocked_)->name + " has its own radio in the game" : "Close GTA VI and start it again";
        if (game_ <= 0) return seen_ ? seen_->name + " will put its own radio into the game" : start_ == 0 ? "Waiting for GTA VI" : "GTA VI is not running";
        if (!on_) return "Off";
        if (station_ && station_->wrongVersion()) return "This version of GTA VI is not supported, only 01.002.001";
        if (station_ && station_->aside()) return "Another mod already uses the station";
        if (!station_ || !station_->ready()) return "Waiting for the game to load";
        return air_ == Air::On ? "Playing in the game" : "On the radio wheel: pick Quint";
    }
    bool publish() {
        Json list = Json::array();
        const auto add = [&](Json f, Json value) { f.set("value", std::move(value)); list.push(std::move(f)); };
        const auto choice = [&](const char* key, const char* label, const char* help, const char* const* from, int n, int now) {
            Json f = field(key, "choice", label, help), o = Json::array();
            for (int i = 0; i < n; ++i) o.push(from[i]);
            f.set("options", std::move(o));
            add(std::move(f), from[now]);
        };
        add(field("status", "info", "Station"), about());
        if (seen_) list.push(field("silence", "button", "Turn off the radio of " + seen_->name, "Two radios in the same place do not work. This sets \"Custom radio\" to 0 in its settings; everything else in it stays on. It counts from the next start of GTA VI."));
        add(field("on", "toggle", "Station in the game", "On or off for as long as GTA VI runs."), on_);
        choice("start", "Turn the station on", "While GTA VI runs with the station on, music plays only on its radio.", starts, 2, start_);
        add(field("cover", "toggle", "Album cover on the wheel", "Shows the cover of the song in place of the Quint logo."), cover_ != 0);
        choice("level", "Loudness", "Compared with the game's other stations.", levels, 3, level_);
        Json form = Json::object(), out;
        form.set("fields", std::move(list));
        const std::string now = form.dump();
        if (now == form_) return true;
        form_ = now;
        return api_.call("PUT", "/v1/settings", form, out) == 204;
    }

    const Api admin_;
    Api api_;
    const std::string file_;
    sr::PcmPipeline pipe_{48000, {48000, 2}, 500};
    Feed feed_{pipe_};
    std::unique_ptr<Station> station_;

    int start_ = 0, level_ = 1, cover_ = 0;
    bool enabled_ = true, on_ = false, told_ = false, explained_ = false;
    int game_ = -1;
    std::optional<std::optional<Rival>> blocked_;  // what was found when this game started; none: not looked yet
    std::optional<Rival> seen_;                    // what is there now

    Air air_ = Air::Off;
    std::int64_t pausedAt_ = 0, quietAt_ = 0, toldAt_ = 0, source_ = 0, jump_ = 0, length_ = 0;
    bool open_ = false, asked_ = false, playing_ = false;
    gta::Covers covers_;
    std::optional<std::string> coverOf_;  // whose cover was asked for last
    std::string title_, artist_, art_, titles_, last_, form_;
};

int main(int argc, char** argv) {
    begin(ID, argc, argv);
    const Installed installed(ID);
    const auto stop = [&] { return installed.gone(); };
    std::unique_ptr<Radio> radio;
    while (!stop()) {
        const Json keys = readJson("keys.json");
        const Json *url = keys.find("url"), *key = keys.find("adminKey");
        if (url && key) {
            Api admin;
            admin.port = std::uint16_t(std::atoi(url->string().c_str() + url->string().rfind(':') + 1));
            admin.token = key->string();
            radio = std::make_unique<Radio>(std::move(admin), dir + "/addons/" + ID + "/settings.json");
            radio->serve(stop);
            radio->end();
        }
        if (!stop()) nap(1000);
    }
    std::fflush(stdout);
    _exit(0);  // a thread may still wait for a server
}
