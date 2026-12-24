// SPDX-License-Identifier: GPL-3.0-or-later
// FLAC decoder (RFC 9639), written for this project. Reads a stream from any place in the file:
// it looks for the next frame whose checksums are right.
#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace addon {

class Flac {
public:
    // Puts up to n bytes at the pointer; 0 at the end or on an error.
    using Read = std::function<std::size_t(unsigned char*, std::size_t)>;
    unsigned rate = 0, channels = 0, bits = 0, maxBlock = 0;
    std::uint64_t total = 0;       // samples per channel, 0: unknown
    std::uint64_t firstFrame = 0;  // where the first frame is in the file
    std::string md5;               // of the samples, as hex

    explicit Flac(Read read) : read_(std::move(read)) {}

    // Reads the head of the file.
    bool open() {
        std::uint64_t at = 0;
        auto skip = [&](std::uint64_t n) { for (at += n; n && !over_; --n) byte(); };
        unsigned char m[4];
        for (auto& b : m) b = static_cast<unsigned char>(byte());
        at = 4;
        if (!std::memcmp(m, "ID3", 3)) {  // some programs put a tag of MP3 in front
            byte(); byte();
            std::uint64_t n = 0;
            for (int i = 0; i < 4; ++i) n = n << 7 | (byte() & 127);
            at = 10;
            skip(n);
            for (auto& b : m) b = static_cast<unsigned char>(byte());
            at += 4;
        }
        if (over_ || std::memcmp(m, "fLaC", 4)) return false;
        for (bool last = false; !last;) {
            const unsigned h = byte();
            std::uint64_t n = byte() << 16;
            n |= byte() << 8;
            n |= byte();
            at += 4;
            last = h >> 7;
            if ((h & 127) == 0 && n >= 34) {
                maxBlock = byte() << 8; maxBlock |= byte();
                maxBlock = byte() << 8; maxBlock |= byte();
                for (int i = 0; i < 6; ++i) byte();
                std::uint64_t v = 0;
                for (int i = 0; i < 8; ++i) v = v << 8 | byte();
                rate = unsigned(v >> 44);
                channels = unsigned(v >> 41 & 7) + 1;
                bits = unsigned(v >> 36 & 31) + 1;
                total = v & 0xFFFFFFFFFull;
                md5.clear();
                for (int i = 0; i < 16; ++i) { static const char* const x = "0123456789abcdef"; const unsigned b = byte(); md5 += x[b >> 4]; md5 += x[b & 15]; }
                at += 34;
                n -= 34;
            }
            skip(n);
            if (over_) return false;
        }
        firstFrame = at;
        return rate > 0 && bits >= 4 && maxBlock >= 16;
    }
    // Continues with another reader at some place of the same file.
    void jump(Read read) { read_ = std::move(read); in_.clear(); pos_ = 0; over_ = false; }

    // Decodes the next good frame: samples[channel][i], beginning at sample `start`. False at the end.
    bool frame(std::vector<std::vector<std::int32_t>>& samples, std::uint64_t& start) {
        for (;;) {
            // Keep what is not used yet, so that a false start can go back.
            if (pos_ > 1 << 16) { in_.erase(in_.begin(), in_.begin() + long(pos_)); pos_ = 0; }
            const std::size_t from = pos_;
            const unsigned a = byte();
            if (over_) return false;
            if (a != 0xFF || (peek() & 0xFE) != 0xF8) continue;
            const bool good = decode(from, samples, start);
            if (good) return true;
            over_ = false;
            pos_ = from + 1;
        }
    }

private:
    unsigned byte() {
        if (pos_ >= in_.size() && !more()) { over_ = true; return 0; }
        return in_[pos_++];
    }
    unsigned peek() { return pos_ < in_.size() || more() ? in_[pos_] : 0; }
    bool more() {
        const std::size_t had = in_.size();
        in_.resize(had + 65536);
        const std::size_t n = read_ ? read_(in_.data() + had, 65536) : 0;
        in_.resize(had + n);
        return n > 0;
    }

    std::uint64_t take(unsigned n) {
        while (have_ < n) { hold_ = hold_ << 8 | byte(); have_ += 8; }
        have_ -= n;
        const std::uint64_t v = n == 0 ? 0 : hold_ >> have_ & (~0ull >> (64 - n));
        return v;
    }
    std::int64_t takeSigned(unsigned n) {
        if (!n) return 0;
        const std::uint64_t v = take(n);
        return v >> (n - 1) & 1 ? std::int64_t(v) - (std::int64_t(1) << n) : std::int64_t(v);
    }
    // Zeros before the next one; -1 when there are too many.
    std::int64_t zeros() { for (std::int64_t n = 0; n < 1 << 26; ++n) { if (over_) return -1; if (take(1)) return n; } return -1; }

    bool decode(std::size_t from, std::vector<std::vector<std::int32_t>>& out, std::uint64_t& start) {
        const unsigned strategy = byte() & 1, a = byte(), b = byte();
        unsigned size = a >> 4, r = a & 15;
        const unsigned layout = b >> 4, depth = b >> 1 & 7;
        if (!size || r == 15 || layout > 10 || depth == 3 || b & 1) return false;
        std::uint64_t number = byte();
        if (number >= 0x80) {
            unsigned more = 0;
            while (more < 7 && number >> (6 - more) & 1) ++more;
            if (!more || number == 0xFF) return false;
            number &= (1u << (6 - more)) - 1;
            for (unsigned i = 0; i < more; ++i) { const unsigned c = byte(); if (c >> 6 != 2) return false; number = number << 6 | (c & 63); }
        }
        if (size == 6) size = byte() + 1;
        else if (size == 7) { size = byte() << 8; size |= byte(); ++size; }
        else size = size == 1 ? 192 : size < 6 ? 576u << (size - 2) : 256u << (size - 8);
        if (r == 12) byte(); else if (r > 12) { byte(); byte(); }
        unsigned crc = 0;
        for (std::size_t i = from; i < pos_; ++i) { crc ^= in_[i]; for (int k = 0; k < 8; ++k) crc = crc & 128 ? (crc << 1 ^ 7) & 255 : crc << 1; }
        if (byte() != crc || over_) return false;
        const unsigned count = layout < 8 ? layout + 1 : 2;
        static const unsigned depths[] = {0, 8, 12, 0, 16, 20, 24, 32};
        const unsigned width = depth ? depths[depth] : bits;
        if (count != channels || width != bits || size > (maxBlock ? maxBlock : 65535)) return false;
        start = strategy ? number : number * maxBlock;

        have_ = 0;
        wide_.resize(count);
        for (unsigned c = 0; c < count; ++c) {
            const bool side = (layout == 8 && c == 1) || (layout == 9 && c == 0) || (layout == 10 && c == 1);
            wide_[c].resize(size);
            if (!subframe(wide_[c], width + side)) return false;
        }
        have_ = 0;  // the rest of the last byte
        unsigned sum = 0;
        for (std::size_t i = from; i < pos_; ++i) { sum ^= unsigned(in_[i]) << 8; for (int k = 0; k < 8; ++k) sum = sum & 0x8000 ? (sum << 1 ^ 0x8005) & 0xFFFF : sum << 1; }
        unsigned told = byte() << 8;
        told |= byte();
        if (told != sum || over_) return false;

        out.resize(count);
        for (auto& o : out) o.resize(size);
        for (unsigned i = 0; i < size; ++i) {
            if (layout < 8) { for (unsigned c = 0; c < count; ++c) out[c][i] = std::int32_t(wide_[c][i]); continue; }
            std::int64_t x = wide_[0][i], y = wide_[1][i];
            if (layout == 8) y = x - y;
            else if (layout == 9) x += y;
            else { const std::int64_t mid = x * 2 | (y & 1), s = y; x = (mid + s) >> 1; y = (mid - s) >> 1; }
            out[0][i] = std::int32_t(x);
            out[1][i] = std::int32_t(y);
        }
        return true;
    }

    bool subframe(std::vector<std::int64_t>& s, unsigned width) {
        if (take(1)) return false;
        const unsigned type = unsigned(take(6));
        unsigned wasted = 0;
        if (take(1)) { const auto n = zeros(); if (n < 0 || n + 1 >= width) return false; wasted = unsigned(n) + 1; width -= wasted; }
        const std::size_t n = s.size();
        if (type == 0) { const auto v = takeSigned(width); for (auto& x : s) x = v; }
        else if (type == 1) { for (auto& x : s) { x = takeSigned(width); if (over_) return false; } }
        else if (type >= 8 && type <= 12) {
            const unsigned order = type - 8;
            if (order > n) return false;
            for (unsigned i = 0; i < order; ++i) s[i] = takeSigned(width);
            if (!residual(s, order)) return false;
            for (std::size_t i = order; i < n; ++i)
                s[i] += order == 0 ? 0 : order == 1 ? s[i - 1] : order == 2 ? 2 * s[i - 1] - s[i - 2] : order == 3 ? 3 * s[i - 1] - 3 * s[i - 2] + s[i - 3] : 4 * s[i - 1] - 6 * s[i - 2] + 4 * s[i - 3] - s[i - 4];
        } else if (type >= 32) {
            const unsigned order = type - 31;
            if (order > n) return false;
            for (unsigned i = 0; i < order; ++i) s[i] = takeSigned(width);
            const unsigned precision = unsigned(take(4)) + 1;
            const auto shift = takeSigned(5);
            if (precision == 16 || shift < 0) return false;
            std::int64_t k[32];
            for (unsigned i = 0; i < order; ++i) k[i] = takeSigned(precision);
            if (!residual(s, order)) return false;
            for (std::size_t i = order; i < n; ++i) {
                // Broken data could overflow; unsigned sums keep that harmless until the checksum sees it.
                std::uint64_t sum = 0;
                for (unsigned j = 0; j < order; ++j) sum += std::uint64_t(k[j]) * std::uint64_t(s[i - 1 - j]);
                s[i] = std::int64_t(std::uint64_t(s[i]) + std::uint64_t(std::int64_t(sum) >> shift));
            }
        } else return false;
        if (over_) return false;
        if (wasted) for (auto& x : s) x = std::int64_t(std::uint64_t(x) << wasted);
        // Nothing valid is larger; keeps the sums above in range.
        for (const auto x : s) if (x > std::int64_t(1) << 33 || x < -(std::int64_t(1) << 33)) return false;
        return true;
    }

    bool residual(std::vector<std::int64_t>& s, unsigned order) {
        const unsigned method = unsigned(take(2)), parts = unsigned(take(4)), width = method ? 5 : 4;
        const std::size_t n = s.size();
        if (method > 1 || n >> parts << parts != n || n >> parts < order) return false;
        std::size_t i = order;
        for (std::size_t p = 0; p < std::size_t(1) << parts; ++p) {
            const std::size_t end = (p + 1) * (n >> parts);
            const unsigned k = unsigned(take(width));
            if (k == (method ? 31u : 15u)) {
                const unsigned raw = unsigned(take(5));
                for (; i < end; ++i) { s[i] = takeSigned(raw); if (over_) return false; }
            } else for (; i < end; ++i) {
                const auto high = zeros();
                if (high < 0) return false;
                const std::uint64_t v = std::uint64_t(high) << k | take(k);
                s[i] = std::int64_t(v >> 1) ^ -std::int64_t(v & 1);
            }
        }
        return !over_;
    }

    Read read_;
    std::vector<unsigned char> in_;
    std::size_t pos_ = 0;
    std::uint64_t hold_ = 0;
    unsigned have_ = 0;
    bool over_ = false;
    std::vector<std::vector<std::int64_t>> wide_;
};

}  // namespace addon
