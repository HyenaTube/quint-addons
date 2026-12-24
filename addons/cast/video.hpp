// SPDX-License-Identifier: GPL-3.0-or-later
// Phones should see this PS5 once. If the addon Picture-in-Picture runs too, it hides from DLNA while it hears from
// here every few seconds, and videos are passed on to it as the phone sent them. Without it nothing changes, and it
// shows itself again when this addon is gone: neither needs the other.
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#include "../common/addon.hpp"
#include "../common/http.hpp"

namespace cast {
using mb::Json;

// By what the phone says about it, else by the ending. `type` is the class, `mime` from protocolInfo.
inline bool isVideo(const std::string& uri, const std::string& type, const std::string& mime) {
    if (type.find("videoItem") != std::string::npos) return true;
    if (type.find("audioItem") != std::string::npos || type.find("imageItem") != std::string::npos) return false;
    if (mime.rfind("video/", 0) == 0) return true;
    if (mime.rfind("audio/", 0) == 0 || mime.rfind("image/", 0) == 0) return false;
    const std::string path = addon::lower(uri.substr(0, uri.find_first_of("?#")));
    for (const std::string e : {".mp4", ".m4v", ".mkv", ".webm", ".avi", ".mov", ".ts", ".m2ts", ".mpg", ".mpeg", ".wmv", ".flv", ".3gp", ".ogv", ".m3u8"})
        if (path.size() > e.size() && path.compare(path.size() - e.size(), e.size(), e) == 0) return true;
    return false;
}

class Videos {
public:
    struct State { std::string transport = "NO_MEDIA_PRESENT"; std::int64_t position = 0, length = -1; int volume = 100; bool failed = false; };

    explicit Videos(std::function<std::string()> name) : name_(std::move(name)) {
        if (const char* p = std::getenv("PIP_PORT")) first_ = std::atoi(p);  // a test on the PC
    }
    void run() {
        for (;;) { look(); addon::nap(playing_ ? 500 : 2000); }
    }
    bool there() const { return port_ != 0; }
    // The phone's last item is a video, so what it asks is about that.
    bool playing() const { return playing_ && port_; }
    State state() const { std::lock_guard g(lock_); return state_; }

    // As the phone sent it. Status 0: it is gone.
    addon::Reply pass(const std::string& action, const std::string& body, const std::string& peer) {
        auto r = addon::request("POST", at() + "/dlna/avt", "SOAPAction: \"urn:schemas-upnp-org:service:AVTransport:1#" + action + "\"\r\nX-Quint-Peer: " + peer + "\r\nContent-Type: text/xml\r\n", body, 1 << 20);
        if (r.status == 200 && action == "SetAVTransportURI") playing_ = true;
        if (action.rfind("Get", 0) != 0) look();
        return r;
    }
    bool volume(int value) {
        const bool good = addon::request("POST", at() + "/api/volume?value=" + std::to_string(value), "", "", 65536).status == 200;
        look();
        return good;
    }
    // Music comes: who comes last plays.
    void stop() {
        if (playing_.exchange(false) && port_) addon::request("POST", at() + "/api/stop", "", "", 65536);
    }

private:
    std::string at() const { return "http://127.0.0.1:" + std::to_string(port_.load()); }
    void look() {
        const int now = port_;
        if (now && ask(now)) return;
        for (int p = first_; p < first_ + 4; ++p) if (p != now && ask(p)) { port_ = p; return; }
        port_ = 0;
        playing_ = false;
    }
    bool ask(int port) {
        const auto r = addon::request("POST", "http://127.0.0.1:" + std::to_string(port) + "/api/front?name=" + addon::encoded(name_()), "", "", 4096);
        Json j;
        std::string error;
        if (r.status != 200 || !Json::parse(r.body, j, error) || !j.find("front")) return false;  // an older one does not know this
        State s;
        s.transport = addon::text(j, "transport");
        const auto number = [&](const char* n) { const Json* v = j.find(n); return v && v->isInteger() ? v->integer() : 0; };
        s.position = number("positionMs");
        s.length = number("durationMs") > 0 ? number("durationMs") : -1;
        s.volume = int(number("volume"));
        const Json* f = j.find("failed");
        s.failed = f && f->isBool() && f->boolean();
        std::lock_guard g(lock_);
        state_ = std::move(s);
        return true;
    }
    const std::function<std::string()> name_;
    int first_ = 8766;
    std::atomic<int> port_{0};
    std::atomic<bool> playing_{false};
    mutable std::mutex lock_;
    State state_;
};
}  // namespace cast
