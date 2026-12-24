// SPDX-License-Identifier: GPL-3.0-or-later
// The PS5's player takes MP3 and WAV only. This little server on 127.0.0.1 hands it a
// FLAC from the home network as WAV, decoded while it plays. Jumping works: a place in the WAV is a
// sample, and the frame with that sample is searched in the FLAC.
#pragma once
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "addon.hpp"
#include "flac.hpp"
#include "http.hpp"

namespace addon {

// The body of a GET, from any place in the file. Goes on after a broken connection.
class Download {
public:
    explicit Download(std::string url, std::uint64_t at = 0) : url_(std::move(url)), at_(at) {}
    ~Download() { shut(); }
    Download(const Download&) = delete;
    Download& operator=(const Download&) = delete;
    std::uint64_t size = 0;  // of the whole file, known after the first read

    std::size_t read(unsigned char* to, std::size_t n) {
        for (int tries = 0; tries < 3; ++tries) {
            if (size && at_ >= size) return 0;
            if (s_ < 0 && !start()) { nap(200); continue; }
            const auto got = recv(s_, to, n, 0);
            if (got > 0) { at_ += std::uint64_t(got); return std::size_t(got); }
            shut();
            if (!size) return 0;
        }
        return 0;
    }

private:
    void shut() { if (s_ >= 0) close(s_); s_ = -1; }
    bool start() {
        Address a;
        addrinfo want{}, *found = nullptr;
        want.ai_family = AF_INET;
        want.ai_socktype = SOCK_STREAM;
        if (!readUrl(url_, a) || getaddrinfo(a.host.c_str(), a.port.c_str(), &want, &found) || !found) return false;
        s_ = socket(AF_INET, SOCK_STREAM, 0);
        const timeval limit{15, 0};
        if (s_ >= 0) { setsockopt(s_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit); setsockopt(s_, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit); }
        const bool there = s_ >= 0 && connect(s_, found->ai_addr, found->ai_addrlen) == 0;
        freeaddrinfo(found);
        const std::string q = "GET " + a.path + " HTTP/1.1\r\nHost: " + a.host + (a.port == "80" ? "" : ":" + a.port) + "\r\nConnection: close\r\nUser-Agent: Quint\r\nRange: bytes=" + std::to_string(at_) + "-\r\n\r\n";
        std::string head;
        char c;
        if (!there || send(s_, q.data(), q.size(), 0) != ssize_t(q.size())) { shut(); return false; }
        while (head.size() < 16384 && (head.size() < 4 || head.compare(head.size() - 4, 4, "\r\n\r\n") != 0)) { if (recv(s_, &c, 1, 0) != 1) { shut(); return false; } head += c; }
        const int status = head.size() > 12 ? std::atoi(head.c_str() + 9) : 0;
        const std::string low = lower(head);
        const auto value = [&](const char* name) { const auto p = low.find(std::string("\r\n") + name + ":"); return p == std::string::npos ? std::string() : low.substr(p + std::strlen(name) + 3, low.find("\r\n", p + 2) - p - std::strlen(name) - 3); };
        if ((status != 200 && status != 206) || value("transfer-encoding").find("chunked") != std::string::npos) { std::printf("the phone answered %d\n", status); shut(); return false; }
        const std::uint64_t length = std::strtoull(value("content-length").c_str(), nullptr, 10);
        if (status == 206) { const auto r = value("content-range"); size = std::strtoull(r.c_str() + std::min(r.size(), r.find('/') == std::string::npos ? r.size() : r.find('/') + 1), nullptr, 10); if (!size && length) size = at_ + length; return true; }
        size = length;
        // The server cannot jump: read up to the place.
        char skip[16384];
        for (std::uint64_t left = at_; left;) { const auto n = recv(s_, skip, std::min<std::uint64_t>(left, sizeof skip), 0); if (n <= 0) { shut(); return false; } left -= std::uint64_t(n); }
        return true;
    }
    std::string url_;
    std::uint64_t at_;
    int s_ = -1;
};

// 88.2, 96, 176.4 and 192 kHz become 44.1 or 48 kHz: a low pass, then every 2nd or 4th sample.
class Halve {
public:
    explicit Halve(unsigned by) : by_(by) {
        if (by == 1) return;
        const int n = int(by) * 24;
        double sum = 0;
        for (int i = -n; i <= n; ++i) {
            const double x = 3.14159265358979 * i * 0.92 / by, w = 0.42 + 0.5 * std::cos(3.14159265358979 * i / n) + 0.08 * std::cos(2 * 3.14159265358979 * i / n);
            taps_.push_back((i ? std::sin(x) / x : 1) * w);
            sum += taps_.back();
        }
        for (auto& t : taps_) t /= sum;
        past_.assign(taps_.size(), 0);
    }
    // Calls out(value) for each sample that is left.
    template <class F> void put(double v, F out) {
        if (by_ == 1) { out(v); return; }
        past_[at_] = v;
        at_ = (at_ + 1) % past_.size();
        if (count_++ % by_) return;
        double sum = 0;
        for (std::size_t i = 0; i < taps_.size(); ++i) sum += taps_[i] * past_[(at_ + i) % past_.size()];
        out(sum);
    }
private:
    unsigned by_;
    std::vector<double> taps_, past_;
    std::size_t at_ = 0, count_ = 0;
};

class WavServer {
public:
    // Port 0 when it could not start.
    WavServer() {
        listener_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof a;
        if (listener_ < 0 || bind(listener_, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(listener_, 8) || getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &size)) { std::puts("no server for FLAC"); return; }
        port_ = ntohs(a.sin_port);
        std::thread([this] { for (;;) { const int s = accept(listener_, nullptr, nullptr); if (s < 0) nap(200); else std::thread([this, s] { serve(s); close(s); }).detach(); } }).detach();
    }
    // The address to give to the core for this FLAC. Older ones stop working after a few more.
    std::string address(const std::string& flac) {
        if (!port_) return flac;
        std::lock_guard g(lock_);
        const unsigned n = ++count_;
        urls_[n] = flac;
        while (urls_.size() > 4) urls_.erase(urls_.begin());
        return "http://127.0.0.1:" + std::to_string(port_) + "/" + std::to_string(n) + ".wav";
    }

private:
    static bool put(int s, const void* data, std::size_t n) {
        for (std::size_t at = 0; at < n;) { const auto r = send(s, static_cast<const char*>(data) + at, n - at, 0); if (r <= 0) return false; at += std::size_t(r); }
        return true;
    }
    static Flac::Read from(const std::shared_ptr<Download>& d) { return [d](unsigned char* p, std::size_t n) { return d->read(p, n); }; }

    void serve(int s) {
        // While paused the player does not read, for hours if it has to.
        const timeval limit{6 * 3600, 0};
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
        std::string q;
        char part[2048];
        while (q.find("\r\n\r\n") == std::string::npos && q.size() < 8192) { const auto n = recv(s, part, sizeof part, 0); if (n <= 0) return; q.append(part, std::size_t(n)); }
        const bool headOnly = q.rfind("HEAD ", 0) == 0;
        const auto slash = q.find('/');
        std::string url;
        { std::lock_guard g(lock_); const auto it = urls_.find(unsigned(std::strtoul(q.c_str() + slash + 1, nullptr, 10))); if (it != urls_.end()) url = it->second; }
        auto source = std::make_shared<Download>(url);
        Flac flac(from(source));
        if (url.empty() || !flac.open() || !flac.total) {
            if (!url.empty()) std::puts("this FLAC cannot be read");
            const char* no = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            put(s, no, std::strlen(no));
            return;
        }
        const unsigned by = flac.rate > 96000 ? 4 : flac.rate > 48000 ? 2 : 1, rate = flac.rate / by, channels = std::min(flac.channels, 2u), step = channels * 2;
        const std::uint64_t frames = (flac.total + by - 1) / by, data = std::min<std::uint64_t>(frames * step, 0xFFFFFF00u / step * step), size = data + 44;
        std::uint64_t first = 0;
        const auto r = lower(q).find("\r\nrange: bytes=");
        const bool ranged = r != std::string::npos;
        if (ranged) first = std::strtoull(q.c_str() + r + 15, nullptr, 10);
        std::string head = first >= size ? "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" + std::to_string(size) + "\r\nContent-Length: 0\r\n" :
            std::string(ranged ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(first) + "-" + std::to_string(size - 1) + "/" + std::to_string(size) + "\r\n" : "HTTP/1.1 200 OK\r\n") +
            "Content-Type: audio/wav\r\nAccept-Ranges: bytes\r\nContent-Length: " + std::to_string(size - first) + "\r\n";
        head += "Connection: close\r\n\r\n";
        if (!put(s, head.data(), head.size()) || first >= size || headOnly) return;

        std::string start = "RIFF";
        const auto number = [&](std::uint64_t v, int n) { for (int i = 0; i < n; ++i) start += char(v >> (8 * i) & 255); };
        number(data + 36, 4); start += "WAVEfmt "; number(16, 4); number(1, 2); number(channels, 2); number(rate, 4); number(rate * step, 4); number(step, 2); number(16, 2); start += "data"; number(data, 4);
        if (first < 44 && !put(s, start.data() + first, 44 - std::size_t(first))) return;
        std::uint64_t skip = first > 44 ? first - 44 : 0, left = data - skip;  // bytes of sound
        const std::uint64_t target = skip / step * by;                         // sample in the FLAC
        std::vector<std::vector<std::int32_t>> block;
        std::uint64_t at = 0;
        bool have = false;
        if (target > flac.rate * 5ull && source->size > flac.firstFrame) {
            const double perSample = double(source->size - flac.firstFrame) / double(flac.total);
            double back = perSample * flac.rate * 2;
            double guess = double(flac.firstFrame) + perSample * double(target);
            for (int i = 0; i < 8 && !have; ++i) {
                const double to = guess - back;
                if (to <= double(flac.firstFrame)) break;
                source = std::make_shared<Download>(url, std::uint64_t(to));
                flac.jump(from(source));
                if (!flac.frame(block, at)) { guess = to; back *= 2; continue; }
                if (at > target) { guess = to - perSample * double(at - target); back *= 2; continue; }
                // Far too early: decoding all of it would take a while, so jump closer.
                if (target - at > flac.rate * 20ull && i < 5) { guess = to + back + perSample * double(target - at) * 0.9; continue; }
                have = true;
            }
            if (!have) { source = std::make_shared<Download>(url, flac.firstFrame); flac.jump(from(source)); }
        }
        std::vector<Halve> filter(channels, Halve(by));
        std::string out;
        const double scale = std::pow(2.0, 16 - int(flac.bits));
        std::uint64_t next = target;  // the sample that has to come next
        while (left && (have || flac.frame(block, at))) {
            have = false;
            const std::uint64_t n = block[0].size();
            if (at + n <= next) continue;
            // A hole in the file becomes silence, so that the time stays right.
            for (; next < at && next + by < flac.total; ++next) for (unsigned c = 0; c < channels; ++c) filter[c].put(0, [&](double) { out += '\0'; out += '\0'; });
            for (std::uint64_t i = next - at; i < n; ++i) for (unsigned c = 0; c < channels; ++c) filter[c].put(block[c][i] * scale, [&](double v) {
                const long x = std::lround(std::min(32767.0, std::max(-32768.0, v)));
                out += char(x & 255);
                out += char(x >> 8 & 255);
            });
            next = at + n;
            std::size_t begin = 0;
            if (skip % step) { begin = std::min<std::size_t>(out.size(), skip % step); skip = 0; }
            const std::size_t give = std::size_t(std::min<std::uint64_t>(out.size() - begin, left));
            if (!put(s, out.data() + begin, give)) return;
            left -= give;
            out.clear();
        }
        out.assign(65536, '\0');
        while (left) { const auto n = std::size_t(std::min<std::uint64_t>(left, out.size())); if (!put(s, out.data(), n)) return; left -= n; }
    }

    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::mutex lock_;
    std::map<unsigned, std::string> urls_;
    unsigned count_ = 0;
};

}  // namespace addon
