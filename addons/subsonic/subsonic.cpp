// SPDX-License-Identifier: GPL-3.0-or-later
// Music from a Subsonic or OpenSubsonic server (Navidrome, Gonic, ...) in the home network,
// the same servers Mornye can use. Liked songs, playlists, a random mix and the newest albums.
#include <mutex>
#include <set>
#include <thread>

#include "../common/addon.hpp"
#include "../common/http.hpp"
#include "../common/md5.hpp"
using namespace addon;

static const char* const ID = "subsonic";
constexpr std::size_t maxSongs = 1000, maxLists = 100, newest = 20;

static const Json* at(const Json* j, const char* name) { return j && j->isObject() ? j->find(name) : nullptr; }
static std::string str(const Json* j, const char* name) {
    const Json* v = at(j, name);
    return !v ? "" : v->isString() ? v->string() : v->isInteger() ? std::to_string(v->integer()) : "";
}

class Library {
public:
    Library() : file_(dir + "/addons/" + ID + "/settings.json") {
        const Json s = readJson(std::string("addons/") + ID + "/settings.json");
        if (s.isObject()) { server_ = text(s, "server"); user_ = text(s, "user"); salt_ = text(s, "salt"); token_ = text(s, "token"); }
        if (ready()) load();
    }
    ~Library() { if (worker_.joinable()) worker_.join(); }

    Json fields() {
        std::lock_guard g(lock_);
        Json out = Json::array();
        auto add = [&](Json f, Json value) { f.set("value", std::move(value)); out.push(std::move(f)); };
        add(field("status", "info", "Status"), status_);
        add(field("server", "text", "Server address", "For example http://192.168.1.50:4533. Only http for now, so use it inside your home network."), server_);
        add(field("user", "text", "User name"), user_);
        add(field("password", "password", "Password", "Saving it logs you in. The password itself is not kept, only the login made from it."), !token_.empty());
        out.push(field("reload", "button", "Load my music again"));
        if (!token_.empty()) out.push(field("logout", "button", "Log out"));
        return out;
    }

    std::string set(const std::string& key, const Json* value) {
        if (busy()) return "Still loading, one moment";
        const std::string v = value && value->isString() ? value->string() : "";
        if (key == "reload") {
            if (!ready()) return "Log in first";
            load();
            return "";
        }
        std::lock_guard g(lock_);
        if (key == "server") {
            std::string s = v.find("://") == std::string::npos && !v.empty() ? "http://" + v : v;
            while (!s.empty() && s.back() == '/') s.pop_back();
            Address a;
            if (!readUrl(s, a)) return "This has to be an address like http://192.168.1.50:4533";
            // The old login must not go to a different server.
            if (s != server_) forget();
            server_ = s;
        } else if (key == "user") {
            if (v != user_) forget();
            user_ = v;
        } else if (key == "logout") forget();
        else if (key == "password") {
            if (server_.empty() || user_.empty()) return "Fill in the server and the user name first";
            unsigned char random[8];
            arc4random_buf(random, sizeof random);
            salt_.clear();
            char b[3];
            for (const auto c : random) { std::snprintf(b, sizeof b, "%02x", c); salt_ += b; }
            token_ = md5(v + salt_);
            Json r;
            if (const auto problem = ask("ping", "", r); !problem.empty()) { forget(); store(); return problem; }
            status_ = "Logged in. Loading your music...";
        }
        news_ |= Service::Fields;
        if (!store()) return "The settings could not be saved";
        if (key == "password") start();
        return "";
    }

    unsigned tick(std::vector<List>& lists) {
        std::lock_guard g(lock_);
        if (news_ & Service::Lists) lists = std::move(lists_), lists_.clear();
        return std::exchange(news_, 0u);
    }

private:
    bool ready() { std::lock_guard g(lock_); return !token_.empty(); }
    bool busy() { std::lock_guard g(lock_); return busy_; }
    void load() { std::lock_guard g(lock_); start(); }
    // With the lock held.
    void start() {
        if (busy_) return;
        busy_ = true;
        status_ = "Loading your music...";
        news_ |= Service::Fields;
        if (worker_.joinable()) worker_.join();
        worker_ = std::thread([this] { fetch(); });
    }
    void forget() {
        token_.clear();
        salt_.clear();
        lists_.clear();
        status_ = "Not logged in";
        news_ |= Service::Lists | Service::Fields;
    }
    bool store() {
        Json j = Json::object();
        j.set("server", server_);
        j.set("user", user_);
        j.set("salt", salt_);
        j.set("token", token_);
        return save(file_, j);
    }
    // Server, user and login do not change while the worker runs: set() refuses then.
    std::string url(const std::string& call, const std::string& more) const {
        return server_ + "/rest/" + call + "?u=" + encoded(user_) + "&t=" + token_ + "&s=" + salt_ + "&v=1.16.1&c=Quint&f=json" + more;
    }
    std::string ask(const std::string& call, const std::string& more, Json& out) const {
        const Reply r = get(url(call, more));
        if (!r.status) return "The server does not answer";
        Json j;
        std::string error;
        if (r.status != 200 || !Json::parse(r.body, j, error)) return "This does not look like a Subsonic server (answer " + std::to_string(r.status) + ")";
        const Json* top = at(&j, "subsonic-response");
        if (!top) return "This does not look like a Subsonic server";
        if (str(top, "status") != "ok") { const auto m = str(at(top, "error"), "message"); return m.empty() ? "The server refused" : clip(m, 300); }
        out = *top;
        return "";
    }
    List list(const std::string& id, const std::string& name, const Json* songs) const {
        List l{id, clip(name.empty() ? "Untitled" : name, 500), {}, {}};
        std::set<std::string> seen;
        if (songs && songs->isArray()) for (const auto& s : songs->items()) {
            const std::string sid = str(&s, "id"), art = str(&s, "coverArt");
            if (sid.empty() || sid.size() > 400 || !seen.insert(sid).second) continue;
            const Json* seconds = at(&s, "duration");
            l.items.push_back(song(sid, str(&s, "title"), {str(&s, "artist")}, str(&s, "album"), seconds && seconds->isInteger() ? seconds->integer() * 1000 : 0,
                art.empty() ? "" : url("getCoverArt", "&size=600&id=" + encoded(art))));
            // The console surely plays MP3; the server turns anything else into it.
            l.urls.push_back(url("stream", "&format=mp3&maxBitRate=320&estimateContentLength=true&id=" + encoded(sid)));
            if (l.items.size() == maxSongs) break;
        }
        return l;
    }
    void fetch() {
        std::vector<List> all;
        Json r;
        std::string problem = ask("getStarred2", "", r);
        auto add = [&](List l) { if (!l.items.empty()) all.push_back(std::move(l)); };
        if (problem.empty()) add(list("liked", "Liked songs", at(at(&r, "starred2"), "song")));
        if (problem.empty()) problem = ask("getPlaylists", "", r);
        if (problem.empty()) {
            const Json names = r;
            if (const Json* p = at(at(&names, "playlists"), "playlist"); p && p->isArray()) for (const auto& one : p->items()) {
                if (all.size() >= maxLists) break;
                if (ask("getPlaylist", "&id=" + encoded(str(&one, "id")), r).empty()) add(list("p:" + str(&one, "id"), str(&one, "name"), at(at(&r, "playlist"), "entry")));
            }
            if (ask("getRandomSongs", "&size=100", r).empty()) add(list("random", "Random mix", at(at(&r, "randomSongs"), "song")));
            if (ask("getAlbumList2", "&type=newest&size=" + std::to_string(newest), r).empty()) {
                const Json albums = r;
                if (const Json* a = at(at(&albums, "albumList2"), "album"); a && a->isArray()) for (const auto& one : a->items())
                    if (ask("getAlbum", "&id=" + encoded(str(&one, "id")), r).empty()) add(list("a:" + str(&one, "id"), str(&one, "name"), at(at(&r, "album"), "song")));
            }
        }
        std::lock_guard g(lock_);
        busy_ = false;
        news_ |= Service::Fields;
        if (problem.empty()) {
            status_ = all.empty() ? "Logged in, but there are no songs" : "Logged in, " + std::to_string(all.size()) + " playlists and albums";
            lists_ = std::move(all);
            news_ |= Service::Lists;
        } else status_ = problem;
        std::printf("%s\n", status_.c_str());
    }

    const std::string file_;
    std::mutex lock_;
    std::thread worker_;
    std::string server_, user_, salt_, token_, status_ = "Not logged in";
    std::vector<List> lists_;
    unsigned news_ = 0;
    bool busy_ = false;
};

int main(int argc, char** argv) {
    begin(ID, argc, argv);
    const Installed installed(ID);
    Library library;
    Service s;
    s.id = ID;
    s.name = "Network Music";
    s.stop = [&] { return installed.gone(); };
    s.fields = [&] { return library.fields(); };
    s.set = [&](const std::string& key, const Json* value) { return library.set(key, value); };
    s.tick = [&] { return library.tick(s.lists); };
    run(s);
}
