// SPDX-License-Identifier: GPL-3.0-or-later
// Reads a song from its address (WAV or MP3, over plain HTTP) and fills a pipeline with it: 48 kHz, stereo.
#pragma once
#include <cmath>
#include <numeric>

#include "../common/wav.hpp"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#include "radio305/audio/pcm_pipeline.hpp"
#pragma GCC diagnostic pop

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#define DR_MP3_NO_STDIO
#define DR_MP3_IMPLEMENTATION
#include "../../core/third_party/dr_mp3.h"
#pragma GCC diagnostic pop

namespace gta {

// Any rate to 48 kHz: a windowed sinc, with exact places between the samples.
class ToRadio {
public:
    explicit ToRadio(unsigned rate) {
        const unsigned g = std::gcd(rate, 48000u);
        up_ = 48000 / g;
        down_ = rate / g;
        if (up_ == 1 && down_ == 1) return;
        const double cut = std::min(1.0, 48000.0 / rate) * 0.94, pi = 3.14159265358979;
        half_ = int(std::ceil(16 / std::min(1.0, 48000.0 / rate)));
        const std::size_t n = std::size_t(half_) * 2;
        taps_.resize(n * up_);
        for (unsigned p = 0; p < up_; ++p) {
            double sum = 0;
            for (std::size_t i = 0; i < n; ++i) {
                const double x = double(i) - half_ + 1 - double(p) / up_, w = 0.42 + 0.5 * std::cos(pi * x / half_) + 0.08 * std::cos(2 * pi * x / half_);
                const double v = (std::abs(x) < 1e-9 ? cut : std::sin(pi * x * cut) / (pi * x)) * (std::abs(x) < half_ ? w : 0);
                taps_[p * n + i] = float(v);
                sum += v;
            }
            for (std::size_t i = 0; i < n; ++i) taps_[p * n + i] = float(taps_[p * n + i] / sum);
        }
        in_.assign(n * 2, 0);
    }
    // Stereo frames in, stereo frames added to `out`.
    void put(const std::int16_t* s, std::size_t frames, std::vector<std::int16_t>& out) {
        if (taps_.empty()) { out.insert(out.end(), s, s + frames * 2); return; }
        in_.insert(in_.end(), s, s + frames * 2);
        const std::size_t n = std::size_t(half_) * 2;
        std::size_t at = 0;
        while ((at + n) * 2 <= in_.size()) {
            const float* t = &taps_[phase_ * n];
            const std::int16_t* p = &in_[at * 2];
            float l = 0, r = 0;
            for (std::size_t i = 0; i < n; ++i) { l += t[i] * p[i * 2]; r += t[i] * p[i * 2 + 1]; }
            for (const float v : {l, r}) out.push_back(std::int16_t(std::lround(std::clamp(v, -32768.0f, 32767.0f))));
            phase_ += down_;
            at += phase_ / up_;
            phase_ %= up_;
        }
        in_.erase(in_.begin(), in_.begin() + std::ptrdiff_t(at * 2));
    }
private:
    unsigned up_ = 1, down_ = 1, phase_ = 0;
    int half_ = 0;
    std::vector<float> taps_;
    std::vector<std::int16_t> in_;
};

struct Heard { std::string state = "loading"; std::int64_t positionMs = 0, durationMs = -1; std::string error; };

class Feed {
public:
    explicit Feed(sr::PcmPipeline& pipe) : pipe_(pipe) {}
    ~Feed() { stop(); }

    // `lengthMs` 0: not known. Whatever played before is gone at once.
    void start(const std::string& url, std::int64_t positionMs, std::int64_t lengthMs) {
        stop();
        auto j = std::make_shared<Job>();
        j->url = url;
        j->from = positionMs;
        j->length = lengthMs;
        std::lock_guard g(lock_);
        job_ = j;
        std::thread([this, j] { run(*j); j->over = true; }).detach();
    }
    void stop() {
        std::lock_guard g(lock_);
        if (!job_) return;
        // Under the lock that the job pushes with, so nothing of it comes after this.
        job_->quit = true;
        pipe_.requestFlush();
        job_.reset();
    }
    // `queued`: frames that already left the pipeline but were not heard yet.
    Heard heard(std::uint32_t queued) {
        std::lock_guard g(lock_);
        Heard h;
        if (!job_) { h.state = "paused"; return h; }
        const auto waiting = std::int64_t(pipe_.bufferedFrames()) + queued, given = job_->given.load();
        h.positionMs = job_->from + std::max<std::int64_t>(0, given - waiting) / 48;
        if (job_->length > 0) { h.durationMs = job_->length; h.positionMs = std::min(h.positionMs, job_->length); }
        if (!job_->error.empty()) { h.state = "failed"; h.error = job_->error; }
        // The game takes 256 frames at a time, so a last bit stays.
        else if (job_->done && waiting < 256) h.state = "ended";
        else if (given) h.state = "playing";
        return h;
    }

private:
    struct Job {
        std::string url, error;
        std::int64_t from = 0, length = 0;
        std::atomic<std::int64_t> given{0};
        std::atomic<bool> quit{false}, done{false}, over{false};
    };
    // Reads whole blocks, and first what was already looked at.
    struct Source {
        std::shared_ptr<addon::Download> d;
        std::string first;
        std::size_t read(void* to, std::size_t n) {
            const std::size_t k = std::min(n, first.size());
            std::memcpy(to, first.data(), k);
            first.erase(0, k);
            std::size_t at = k;
            while (at < n) { const auto r = d->read(static_cast<unsigned char*>(to) + at, n - at); if (!r) break; at += r; }
            return at;
        }
    };

    bool push(Job& j, const std::vector<std::int16_t>& s) {
        for (std::size_t at = 0; at < s.size();) {
            {
                std::lock_guard g(lock_);
                if (j.quit) return false;
                const auto n = pipe_.pushInput(reinterpret_cast<const std::uint8_t*>(&s[at]), (s.size() - at) * 2) / 2;
                j.given += std::int64_t(n / 2);
                at += n;
            }
            if (at < s.size()) addon::nap(10);
        }
        return !j.quit;
    }
    void fail(Job& j, const char* why) { std::lock_guard g(lock_); if (!j.quit) j.error = why; }

    void run(Job& j) {
        if (addon::lower(j.url.substr(0, 7)) != "http://") return fail(j, "the radio in the game plays http addresses only");
        Source s{std::make_shared<addon::Download>(j.url), ""};
        char head[12];
        if (s.read(head, 12) != 12) return fail(j, "the song could not be loaded");
        s.first.assign(head, 12);
        if (!std::memcmp(head, "RIFF", 4) && !std::memcmp(head + 8, "WAVE", 4)) wav(j, s); else mp3(j, s);
    }

    void wav(Job& j, Source& s) {
        unsigned char b[40];
        const auto u16 = [&](int i) { return unsigned(b[i] | b[i + 1] << 8); };
        const auto u32 = [&](int i) { return std::uint64_t(u16(i)) | std::uint64_t(u16(i + 2)) << 16; };
        s.read(b, 12);
        std::uint64_t at = 12;
        unsigned rate = 0, channels = 0;
        for (;;) {
            if (s.read(b, 8) != 8) return fail(j, "this sound cannot be read");
            at += 8;
            const auto size = u32(4);
            if (!std::memcmp(b, "data", 4)) break;
            const bool format = !std::memcmp(b, "fmt ", 4);
            if (size > 1u << 20 || (format && size < 16)) return fail(j, "this sound cannot be read");
            std::vector<unsigned char> chunk(std::size_t(size + (size & 1)));
            if (s.read(chunk.data(), chunk.size()) != chunk.size()) return fail(j, "this sound cannot be read");
            at += chunk.size();
            if (!format) continue;
            std::memcpy(b, chunk.data(), 16);
            channels = u16(2);
            rate = unsigned(u32(4));
            if (u16(14) != 16 || !channels || channels > 2 || rate < 8000 || rate > 192000) return fail(j, "this kind of WAV is not supported");
        }
        if (!rate) return fail(j, "this sound cannot be read");
        if (j.from > 0) s = Source{std::make_shared<addon::Download>(j.url, at + std::uint64_t(j.from) * rate / 1000 * channels * 2), ""};
        ToRadio to(rate);
        std::vector<std::int16_t> in(4096), two, out;
        while (!j.quit) {
            const auto n = s.read(in.data(), in.size() * 2 / (channels * 2) * (channels * 2)) / 2 / channels;
            if (!n) break;
            const std::int16_t* p = in.data();
            if (channels == 1) { two.resize(n * 2); for (std::size_t i = 0; i < n; ++i) two[i * 2] = two[i * 2 + 1] = in[i]; p = two.data(); }
            out.clear();
            to.put(p, n, out);
            if (!push(j, out)) return;
        }
        j.done = true;
    }

    void mp3(Job& j, Source& s) {
        if (j.from > 0 && j.length > 0 && s.d->size) {
            // The place in the file is a guess from the time: exact for a fixed bit rate, close for others.
            std::uint64_t tag = 0;
            const auto* h = reinterpret_cast<const unsigned char*>(s.first.data());
            if (!std::memcmp(h, "ID3", 3)) tag = 10 + (std::uint64_t(h[6] & 127) << 21 | std::uint64_t(h[7] & 127) << 14 | std::uint64_t(h[8] & 127) << 7 | (h[9] & 127));
            const auto all = s.d->size > tag ? s.d->size - tag : 0;
            s = Source{std::make_shared<addon::Download>(j.url, tag + std::uint64_t(double(all) * double(std::min(j.from, j.length)) / double(j.length))), ""};
        } else j.from = 0;
        const auto dec = std::make_unique<drmp3>();
        if (!drmp3_init(dec.get(), [](void* u, void* to, std::size_t n) { return static_cast<Source*>(u)->read(to, n); }, nullptr, nullptr, nullptr, &s, nullptr)) return fail(j, "this kind of sound is not supported");
        const unsigned channels = dec->channels;
        if (channels == 1 || channels == 2) {
            ToRadio to(dec->sampleRate);
            std::vector<std::int16_t> in(1152 * 2), two, out;
            while (!j.quit) {
                const auto n = std::size_t(drmp3_read_pcm_frames_s16(dec.get(), 1152, in.data()));
                if (!n) break;
                const std::int16_t* p = in.data();
                if (channels == 1) { two.resize(n * 2); for (std::size_t i = 0; i < n; ++i) two[i * 2] = two[i * 2 + 1] = in[i]; p = two.data(); }
                out.clear();
                to.put(p, n, out);
                if (!push(j, out)) break;
            }
            j.done = !j.quit;
        } else fail(j, "this kind of sound is not supported");
        drmp3_uninit(dec.get());
    }

    sr::PcmPipeline& pipe_;
    std::mutex lock_;
    std::shared_ptr<Job> job_;
};

}  // namespace gta
