// SPDX-License-Identifier: GPL-3.0-or-later
// What every C++ addon needs: talking to the core, a player for lists of songs with an address,
// settings, and ending when the addon is uninstalled or updated. Uses only the core's API.
#pragma once
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <memory>
#include <iterator>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "../../core/json.hpp"

namespace addon {
using mb::Json;

// Before 0.3 the folder had another name; an addon may be newer than the Quint that runs it.
inline std::string dir = access("/data/quint", F_OK) != 0 && access("/data/ps5-music-bridge", F_OK) == 0 ? "/data/ps5-music-bridge" : "/data/quint";

inline std::int64_t nowMs() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return std::int64_t(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

inline Json readJson(const std::string& name) {
    std::ifstream f(dir + "/" + name, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), {});
    Json j;
    std::string error;
    return Json::parse(text, j, error) ? j : Json();
}

struct Api {
    std::uint16_t port = 0;
    std::string token;

    // Status 0: the core could not be reached or gave no complete answer.
    int call(const std::string& method, const std::string& path, const Json& body, Json& answer) const {
        answer = Json();
        const int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) return 0;
        const timeval limit{15, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const std::string data = body.isNull() ? "" : body.dump();
        std::string text = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\nAuthorization: Bearer " + token +
            "\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(data.size()) + "\r\n\r\n" + data;
        bool good = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
        for (std::size_t at = 0; good && at < text.size();) {
            const auto n = send(s, text.data() + at, text.size() - at, 0);
            if (n <= 0) good = false; else at += std::size_t(n);
        }
        std::string in;
        char part[4096];
        for (;;) {
            const auto n = good ? recv(s, part, sizeof part, 0) : -1;
            if (n < 0) good = false;
            if (n <= 0) break;
            in.append(part, std::size_t(n));
        }
        close(s);
        const auto end = in.find("\r\n\r\n");
        if (!good || end == std::string::npos || in.compare(0, 9, "HTTP/1.1 ") != 0) return 0;
        std::string error;
        if (end + 4 < in.size() && !Json::parse(std::string_view(in).substr(end + 4), answer, error)) return 0;
        return std::atoi(in.c_str() + 9);
    }
};

struct List {
    std::string id, name;
    std::vector<Json> items;         // as the API wants them
    std::vector<std::string> urls;   // of the items, empty: no sound
};

struct Service {
    std::string id, name;
    std::vector<List> lists;
    std::function<bool()> stop;      // asked about once a second
    // Settings page: the fields to show, and what to do with a changed one ("" or a message for the user).
    // It has ten seconds; longer work belongs into a thread of the addon, whose result `tick` picks up.
    std::function<Json()> fields;
    std::function<std::string(const std::string& key, const Json* value)> set;
    // Called about once a second: which of these did it change? They are then sent to the core again.
    enum Changed : unsigned { Nothing = 0, Fields = 1, Lists = 2, Song = 4 };
    std::function<unsigned()> tick;
    std::function<void(Json& nowPlaying)> dress = nullptr;  // may change what is shown of the current song
};

inline std::string text(const Json& j, const char* name) {
    const Json* v = j.find(name);
    return v && v->isString() ? v->string() : "";
}

class Player {
public:
    Player(Api& api, const Service& service) : api_(api), lists_(service.lists), dress_(service.dress) { load(0); }

    // The lists were replaced. A song that plays goes on, unless nothing is left.
    void listsChanged() {
        if (!lists_.empty() && !order_.empty()) { list_ = std::size_t(-1); return; }
        open_.clear();
        queued_.clear();
        state_ = "stopped";
        base_ = 0;
        waiting_ = shuffle_ = false;
        load(0);
    }

    // The core forgets the player's state and source when another addon takes over.
    void activated() { open_.clear(); go(0, "paused"); send(true); }
    void deactivated() { state_ = "stopped"; base_ = 0; waiting_ = false; }

    // False when the core did not take it.
    bool send(bool queueToo) {
        if (order_.empty()) return true;
        Json n = song();
        Json np = Json::object(), out;
        np.set("state", state_ == "playing" && waiting_ ? "buffering" : state_);
        for (const auto& m : n.members()) np.set(m.first == "id" ? "itemId" : m.first, m.first == "id" && extra_ ? Json(now_.id) : m.second);
        np.set("positionMs", position());
        np.set("shuffle", shuffle_);
        np.set("repeat", repeat_);
        if (dress_) dress_(np);
        if (api_.call("PUT", "/v1/now-playing", np, out) != 204) return false;
        if (!queueToo) return true;
        Json q = Json::object(), items = Json::array();
        // In the order they play: the list up to now, the current song, the queued ones, the rest of the list.
        // The core takes up to 1000 songs.
        const std::size_t before = extra_ ? at_ + 1 : at_, from = before > 100 ? before - 100 : 0;
        for (std::size_t i = from; i < before; ++i) items.push(songs_[order_[i]]);
        items.push(extra_ ? now_.entry : songs_[order_[at_]]);
        for (const auto& x : queued_) items.push(x.entry);
        for (std::size_t i = at_ + 1; i < order_.size() && items.items().size() < 1000; ++i) items.push(songs_[order_[i]]);
        q.set("items", std::move(items));
        q.set("currentIndex", std::uint64_t(before - from));
        return api_.call("PUT", "/v1/queue", q, out) == 204;
    }

    std::string run(const Json& c) {
        const std::string type = c.find("type")->string();
        bool queueToo = false;
        if (order_.empty() && type != "playItem") return type == "stop" ? "" : "there is nothing to play yet";
        if (type == "play") go(position(), "playing");
        else if (type == "pause") go(position(), "paused");
        else if (type == "stop") go(0, "stopped");
        else if (type == "next") { step(1); queueToo = true; }
        else if (type == "previous") { step(-1); queueToo = true; }
        else if (type == "seek" && isLive()) return "live radio has no other places";
        else if (type == "seek") go(std::min(c.find("positionMs")->integer(), duration()), state_);
        else if (type == "setRepeat") repeat_ = c.find("mode")->string();
        else if (type == "setShuffle") { reorder(c.find("on")->boolean()); queueToo = true; }
        else if (type == "playItem") {
            // Its place in the queue: everything after it still comes after it.
            if (!c.find("playlistId")) {
                const auto q = std::find_if(queued_.begin(), queued_.end(), [&](const Queued& x) { return x.entry.find("id")->string() == c.find("itemId")->string(); });
                if (q != queued_.end()) { take(std::size_t(q - queued_.begin())); go(0, "playing"); return send(true) ? "" : "the core did not take the new state"; }
                if (extra_ && now_.entry.find("id")->string() == c.find("itemId")->string()) { go(0, "playing"); return send(true) ? "" : "the core did not take the new state"; }
            }
            const auto find = [&] {
                return std::find_if(order_.begin(), order_.end(), [&](unsigned i) { return songs_[i].find("id")->string() == c.find("itemId")->string(); });
            };
            if (const Json* id = c.find("playlistId")) {
                const auto l = std::find_if(lists_.begin(), lists_.end(), [&](const List& x) { return x.id == id->string(); });
                if (l == lists_.end()) return "no such playlist";
                if (find() == order_.end() || list_ != std::size_t(l - lists_.begin())) load(std::size_t(l - lists_.begin()));
            }
            auto it = find();
            if (it == order_.end()) return "no such item";
            at_ = std::size_t(it - order_.begin());
            extra_ = false;
            if (shuffle_ && c.find("playlistId")) reorder(true);
            go(0, "playing");
            queueToo = true;
        } else if (type == "queueAdd") {
            if (state_ == "stopped") return "Play something first";
            if (queued_.size() >= 100) return "The queue is full";
            Queued x;
            if (!known(plain(c.find("itemId")->string()), x)) return "no such item";
            // The core wants every entry once, and a song can be queued twice.
            Json entry = Json::object();
            for (const auto& m : x.entry.members()) entry.set(m.first, m.first == "id" ? Json(x.id + "#q" + std::to_string(++number_)) : m.second);
            x.entry = std::move(entry);
            const Json* index = c.find("index");
            const auto first = std::int64_t(std::min<std::size_t>(extra_ ? at_ + 1 : at_, 100)) + 1;
            const auto place = index ? std::clamp<std::int64_t>(index->integer() - first, 0, std::int64_t(queued_.size())) : std::int64_t(queued_.size());
            queued_.insert(queued_.begin() + place, std::move(x));
            queueToo = true;
        } else if (type == "queueRemove" || type == "queueMove") {
            const auto q = std::find_if(queued_.begin(), queued_.end(), [&](const Queued& x) { return x.entry.find("id")->string() == c.find("itemId")->string(); });
            if (q == queued_.end()) return "only songs that were added to the queue can be changed";
            Queued x = std::move(*q);
            queued_.erase(q);
            if (type == "queueMove") {
                const auto first = std::int64_t(std::min<std::size_t>(extra_ ? at_ + 1 : at_, 100)) + 1;
                queued_.insert(queued_.begin() + std::clamp<std::int64_t>(c.find("index")->integer() - first, 0, std::int64_t(queued_.size())), std::move(x));
            }
            queueToo = true;
        } else return "cannot do " + type;
        return send(queueToo) ? "" : "the core did not take the new state";
    }

    // Follows what the output really does with the current song.
    void listen() {
        Json out;
        if (silent() || state_ != "playing" || api_.call("GET", "/v1/state", Json(), out) != 200) return;
        const Json& audio = *out.find("audio");
        const Json* s = audio.find("state");
        if (!s) return;
        const std::string is = s->string();
        const auto at = audio.find("positionMs")->integer();
        if (is == "ended") return ended();
        if (is == "failed" || is == "paused") {
            if (is == "failed") { std::printf("no sound: %s\n", audio.find("error")->string().c_str()); std::fflush(stdout); }
            base_ = at;
            state_ = "paused";
            if (isLive()) open_.clear();
            waiting_ = false;
            send(false);
            return;
        }
        const bool wait = is == "loading";
        if (wait == waiting_ && (wait || std::abs(at - position()) < 700)) return;
        base_ = at;
        since_ = nowMs();
        waiting_ = wait;
        send(false);
    }

    // Time until the song ends or the output has to be looked at, or -1 when nothing runs.
    std::int64_t left() const { return state_ == "playing" && !silent() ? 500 : state_ == "playing" ? std::max<std::int64_t>(0, duration() - position()) : -1; }
    bool silent() const { return order_.empty() || url().empty(); }
    void ended() {
        if (isLive()) open_.clear();
        if (repeat_ == "one" || isLive()) go(0, "playing");
        else if (repeat_ == "off" && queued_.empty() && at_ + 1 == order_.size()) { extra_ = false; at_ = 0; go(0, "paused"); }
        else step(1);
        send(true);
    }

private:
    struct Queued { Json entry; std::string id, url; };  // entry: the song with an id of its own; id: that of the song
    // Without the ending of a queue entry.
    static std::string plain(const std::string& id) {
        const auto at = id.rfind("#q");
        return at != std::string::npos && at + 2 < id.size() && id.find_first_not_of("0123456789", at + 2) == std::string::npos ? id.substr(0, at) : id;
    }
    bool known(const std::string& id, Queued& out) const {
        const auto in = [&](const std::vector<Json>& songs, const std::vector<std::string>& urls) {
            for (std::size_t i = 0; i < songs.size(); ++i) if (songs[i].find("id")->string() == id) { out = {songs[i], id, urls[i]}; return true; }
            return false;
        };
        return in(songs_, urls_) || std::any_of(lists_.begin(), lists_.end(), [&](const List& l) { return in(l.items, l.urls); });
    }
    // Plays the queued song n; those before it are passed over.
    void take(std::size_t n) {
        now_ = std::move(queued_[n]);
        queued_.erase(queued_.begin(), queued_.begin() + std::ptrdiff_t(n) + 1);
        extra_ = true;
    }
    void load(std::size_t list) {
        extra_ = false;
        list_ = list;
        songs_.clear();
        urls_.clear();
        if (list < lists_.size()) { songs_ = lists_[list].items; urls_ = lists_[list].urls; }
        order_.resize(songs_.size());
        std::iota(order_.begin(), order_.end(), 0u);
        at_ = 0;
    }
    const std::string& url() const { return extra_ ? now_.url : urls_[order_[at_]]; }
    const Json& song() const { return extra_ ? now_.entry : songs_[order_[at_]]; }
    // Radio has no length. Paused, it is closed: it goes on with what is on air then.
    bool isLive() const { return !song().find("durationMs"); }
    std::int64_t duration() const { return isLive() ? 604800000 : song().find("durationMs")->integer(); }
    std::int64_t position() const { return std::min(duration(), base_ + (state_ == "playing" && !waiting_ ? nowMs() - since_ : 0)); }
    void go(std::int64_t ms, const std::string& state) {
        if (order_.empty()) return;
        if (isLive() && !silent()) {
            Json out;
            const bool on = state == "playing", fresh = open_ != url();
            if (!on && !open_.empty()) { api_.call("DELETE", "/v1/audio/source", Json(), out); open_.clear(); }
            if (!on || fresh) { base_ = 0; since_ = nowMs(); }
            state_ = state;
            if (!on || !fresh) return;
            waiting_ = true;
            Json source = Json::object(), p = Json::object();
            source.set("kind", "url");
            source.set("url", url());
            source.set("mimeType", "audio/wav");
            api_.call("PUT", "/v1/audio/source", source, out);
            open_ = url();
            p.set("playing", true);
            api_.call("PUT", "/v1/audio/playback", p, out);
            return;
        }
        const bool same = open_ == url(), jump = !same || std::abs(ms - position()) > 50;
        base_ = ms;
        since_ = nowMs();
        state_ = state;
        waiting_ = state == "playing" && !silent();
        Json out;
        if (!same) {
            Json source = Json::object();
            source.set("kind", "url");
            source.set("url", url());
            if (silent()) api_.call("DELETE", "/v1/audio/source", Json(), out);
            else api_.call("PUT", "/v1/audio/source", source, out);
            open_ = url();
        }
        if (silent()) return;
        Json p = Json::object();
        p.set("playing", state == "playing");
        if (jump) p.set("positionMs", ms);
        api_.call("PUT", "/v1/audio/playback", p, out);
    }
    void step(int by) {
        if (by > 0 && !queued_.empty()) take(0);
        // Back from a queued song: to the one of the list before it.
        else if (by < 0 && extra_) extra_ = false;
        else { extra_ = false; at_ = (at_ + order_.size() + std::size_t(by + int(order_.size()))) % order_.size(); }
        go(0, state_);
    }
    // The current song keeps playing; the others are mixed after it, or put back in order.
    void reorder(bool on) {
        const unsigned now = order_[at_];
        shuffle_ = on;
        std::iota(order_.begin(), order_.end(), 0u);
        at_ = now;
        if (!on) return;
        std::swap(order_[0], order_[now]);
        at_ = 0;
        std::shuffle(order_.begin() + 1, order_.end(), std::mt19937(arc4random()));
    }
    Api& api_;
    const std::vector<List>& lists_;
    const std::function<void(Json&)>& dress_;
    std::size_t list_ = 0;  // the one that plays
    std::vector<Json> songs_;
    std::vector<std::string> urls_;  // of songs_, empty: no sound
    std::string open_;               // what the core has as its source
    std::vector<unsigned> order_;
    std::size_t at_ = 0;
    std::vector<Queued> queued_;     // play next, before the list goes on
    Queued now_;                     // the queued song that plays, if extra_; the list waits at at_
    bool extra_ = false;
    unsigned number_ = 0;
    std::string state_ = "paused", repeat_ = "all";
    bool shuffle_ = false;
    bool waiting_ = false;  // asked to play, not heard yet
    std::int64_t base_ = 0, since_ = 0;
};

inline void nap(int ms) { usleep(unsigned(ms) * 1000); }

inline std::string encoded(const std::string& in) {
    std::string out;
    char b[4];
    for (const char c : in) { std::snprintf(b, sizeof b, "%%%02X", unsigned(static_cast<unsigned char>(c))); out += b; }
    return out;
}

// The first `max` characters, cut between characters.
inline std::string clip(const std::string& s, std::size_t max) {
    std::size_t i = 0;
    for (std::size_t n = 0; i < s.size(); ++i) if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80 && n++ == max) break;
    return s.substr(0, i);
}

// A song as the API wants it.
inline Json song(const std::string& id, const std::string& title, const std::vector<std::string>& artists, const std::string& album, std::int64_t durationMs, const std::string& artUrl) {
    Json j = Json::object(), names = Json::array();
    j.set("id", id);
    j.set("title", title.empty() ? "Untitled" : clip(title, 500));
    for (const auto& a : artists) if (!a.empty() && names.items().size() < 20) names.push(clip(a, 300));
    j.set("artists", std::move(names));
    if (!album.empty()) j.set("album", clip(album, 500));
    if (!artUrl.empty() && artUrl.size() <= 2048) j.set("artUrl", artUrl);
    j.set("durationMs", std::max<std::int64_t>(1000, durationMs));
    return j;
}

// A radio station: without a length it is live.
inline Json live(const std::string& id, const std::string& name, const std::string& about, const std::string& artUrl) {
    const Json s = song(id, name, {about}, "", 0, artUrl);
    Json j = Json::object();
    for (const auto& m : s.members()) if (m.first != "durationMs") j.set(m.first, m.second);
    return j;
}

// Replaces a file of the addon in one step; only its owner may read it, as it can hold a login.
inline bool save(const std::string& path, const Json& j) {
    const std::string part = path + ".new", text = j.dump() + "\n";
    unlink(part.c_str());
    const int f = open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (f < 0) return false;
    const bool good = write(f, text.data(), text.size()) == ssize_t(text.size());
    if ((close(f) == 0) & good && rename(part.c_str(), path.c_str()) == 0) return true;
    unlink(part.c_str());
    return false;
}

// Whether the user turned this addon off. One that phones can find ends then, and the core starts it again when it is
// turned on.
inline bool turnedOff(const Api& admin, const std::string& id) {
    Json l;
    if (admin.call("GET", "/v1/addons", Json(), l) == 200)
        for (const auto& a : l.find("addons")->items()) if (text(a, "id") == id) return !a.find("enabled")->boolean();
    return false;
}

inline Json field(const char* key, const char* type, const std::string& label, const std::string& help = "") {
    Json j = Json::object();
    j.set("key", key);
    j.set("type", type);
    j.set("label", label);
    if (!help.empty()) j.set("help", help);
    return j;
}

// True once the installed addon this program belongs to is gone or was replaced.
class Installed {
public:
    explicit Installed(const std::string& id) : path_(dir + "/addons/" + id + "/addon.json") { known_ = look(first_); }
    bool gone() const {
        struct stat now{};
        return known_ && (!look(now) || now.st_ino != first_.st_ino || now.st_mtime != first_.st_mtime);
    }
private:
    bool look(struct stat& s) const { return stat(path_.c_str(), &s) == 0; }
    std::string path_;
    struct stat first_{};
    bool known_ = false;
};

inline bool publishFields(const Api& api, const Service& service) {
    if (!service.fields) return true;
    Json form = Json::object(), out;
    form.set("fields", service.fields());
    return api.call("PUT", "/v1/settings", form, out) == 204;
}

// False only when the core is gone. What it refuses is written to the log: one bad list must not end the addon.
inline bool accepted(int status, const Json& answer, const std::string& what) {
    if (status == 204) return true;
    if (status == 422 || status == 413) {
        const Json* error = answer.find("error");
        std::printf("the core refused %s: %s\n", what.c_str(), error ? text(*error, "message").c_str() : "too large");
        std::fflush(stdout);
        return true;
    }
    return false;
}

inline bool publishLists(const Api& api, const Service& service) {
    Json out;
    Json lists = Json::object(), names = Json::array();
    std::set<std::string> known;  // the core takes every id once
    for (const auto& l : service.lists) {
        if (!known.insert(l.id).second) continue;
        Json j = Json::object();
        j.set("id", l.id);
        j.set("name", l.name);
        j.set("itemCount", std::uint64_t(l.items.size()));
        if (const Json* art = l.items.empty() ? nullptr : l.items[0].find("artUrl")) j.set("artUrl", *art);
        names.push(std::move(j));
    }
    lists.set("playlists", std::move(names));
    if (!accepted(api.call("PUT", "/v1/playlists", lists, out), out, "the lists")) return false;
    for (const auto& l : service.lists) {
        if (!known.erase(l.id)) continue;
        Json body = Json::object(), items = Json::array();
        for (const auto& i : l.items) items.push(i);
        body.set("items", std::move(items));
        const int status = api.call("PUT", "/v1/playlists/" + encoded(l.id) + "/items", body, out);
        if (status != 404 && !accepted(status, out, "a list")) return false;
    }
    return true;
}

// Registers and serves commands until the core goes away or a stop is asked for.
inline void serve(Service& service) {
    const Json keys = readJson("keys.json");
    const Json *url = keys.find("url"), *key = keys.find("adminKey");
    if (!url || !key) return;
    Api api;
    api.port = std::uint16_t(std::atoi(url->string().c_str() + url->string().rfind(':') + 1));
    api.token = key->string();
    Json manifest, out;
    std::string error;
    Json::parse(R"({"version":"1","capabilities":["transport","shuffle","repeat","queue.read","queue.write","playlists.read","audio.url"]})", manifest, error);
    manifest.set("id", service.id);
    manifest.set("name", service.name);
    if (api.call("POST", "/v1/addons", manifest, out) != 201) return;
    api.token = out.find("token")->string();
    if (api.call("GET", "/v1/state", Json(), out) != 200) return;
    std::uint64_t since = std::uint64_t(out.find("seq")->number());
    const bool alone = out.find("activeAddon")->isNull() && !service.lists.empty();
    if (!publishFields(api, service) || !publishLists(api, service)) return;
    if (alone && api.call("POST", "/v1/addons/" + service.id + "/activate", Json::object(), out) != 200) return;
    Player player(api, service);
    std::printf("%s ready\n", service.id.c_str());
    std::fflush(stdout);
    while (!service.stop()) {
        const auto left = player.left();
        const auto wait = left < 0 ? 1000 : std::min<std::int64_t>(left, 1000);
        const int status = api.call("GET", "/v1/events/poll?since=" + std::to_string(since) + "&timeoutMs=" + std::to_string(wait), Json(), out);
        if (status != 200) { std::printf("lost the core, status %d\n", status); std::fflush(stdout); return; }
        since = std::uint64_t(out.find("lastSeq")->number());
        for (const auto& e : out.find("events")->items()) {
            if (e.find("type")->string() == "activeChanged") {
                const Json* id = e.find("addonId");
                if (id && id->isString() && id->string() == service.id) player.activated(); else player.deactivated();
            }
            if (e.find("type")->string() != "command") continue;
            const Json& command = *e.find("command");
            std::string problem;
            if (command.find("type")->string() == "setting") {
                problem = service.set ? service.set(command.find("key")->string(), command.find("value")) : "no settings";
                if (!publishFields(api, service)) return;
            } else problem = player.run(command);
            Json result = Json::object(), none;
            result.set("ok", problem.empty());
            if (!problem.empty()) result.set("message", problem);
            api.call("POST", "/v1/commands/" + e.find("id")->string() + "/result", result, none);
        }
        const unsigned news = service.tick ? service.tick() : 0;
        if (news & Service::Fields && !publishFields(api, service)) return;
        if (news & Service::Lists) {
            if (!publishLists(api, service)) { std::puts("lost the core while sending the lists"); std::fflush(stdout); return; }
            player.listsChanged();
        }
        if (news & Service::Song && !player.silent() && player.left() >= 0) player.send(false);
        if (!player.silent()) player.listen();
        else if (player.left() == 0) player.ended();
    }
    api.call("DELETE", "/v1/addons/" + service.id, Json(), out);
}

// Runs until the service asks to stop.
inline void run(Service& service) {
    while (!service.stop()) { serve(service); if (!service.stop()) nap(1000); }
}

// Common start of an installed addon: DIR from the command line on the PC, a log file on the console.
inline void begin([[maybe_unused]] const std::string& id, int argc, char** argv) {
    if (argc > 1) dir = argv[1];
    std::signal(SIGPIPE, SIG_IGN);
#ifdef __PROSPERO__
    if (!std::freopen((dir + "/addons/" + id + "/addon.log").c_str(), "w", stdout)) std::exit(1);
#endif
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
}

}  // namespace addon
