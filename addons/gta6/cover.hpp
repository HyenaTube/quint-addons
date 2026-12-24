// SPDX-License-Identifier: GPL-3.0-or-later
// Album covers for the radio wheel: fetched and unpacked on a thread of their own, the newest wish first.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "radio305/art/cover_art.hpp"

extern "C" {
std::uint8_t* quint_gta6_fetch(const char* url, std::size_t* length);
void quint_gta6_free(std::uint8_t* at, std::size_t length);
}

namespace gta {
using Picture = std::vector<std::uint8_t>;  // 256x256 RGBA

inline Picture unpack(const void* data, std::size_t size) {
    Picture p;
    std::string why;
    if (!sr::decodeCover(static_cast<const std::uint8_t*>(data), size, p, why, 256)) p.clear();
    return p;
}

class Covers {
public:
    Covers() : thread_([this] { run(); }) {}
    ~Covers() {
        { std::lock_guard l(lock_); quit_ = true; }
        wake_.notify_one();
        thread_.join();
    }
    void want(const std::string& url) {
        { std::lock_guard l(lock_); url_ = url; done_.reset(); }
        wake_.notify_one();
    }
    // The picture asked for last, once. Empty: there is none, or it cannot be read.
    std::optional<Picture> take() { std::lock_guard l(lock_); return std::exchange(done_, std::nullopt); }
private:
    void run() {
        std::unique_lock l(lock_);
        for (;;) {
            wake_.wait(l, [this] { return quit_ || url_; });
            if (quit_) return;
            const std::string url = *std::exchange(url_, std::nullopt);
            l.unlock();
            Picture p;
            std::size_t n = 0;
            if (std::uint8_t* b = url.empty() ? nullptr : quint_gta6_fetch(url.c_str(), &n)) { p = unpack(b, n); quint_gta6_free(b, n); }
            l.lock();
            if (!url_) done_ = std::move(p);
        }
    }
    std::mutex lock_;
    std::condition_variable wake_;
    std::optional<std::string> url_;
    std::optional<Picture> done_;
    bool quit_ = false;
    std::thread thread_;
};
}  // namespace gta
