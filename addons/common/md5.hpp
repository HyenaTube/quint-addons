// SPDX-License-Identifier: GPL-3.0-or-later
// MD5 (RFC 1321), only because the Subsonic login asks for it. As hex.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace addon {
inline std::string md5(std::string s) {
    static const unsigned turn[] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    std::uint32_t h[] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const std::uint64_t bits = std::uint64_t(s.size()) * 8;
    s += char(0x80);
    while (s.size() % 64 != 56) s += char(0);
    for (unsigned i = 0; i < 8; ++i) s += char(bits >> (8 * i) & 255);
    for (std::size_t at = 0; at < s.size(); at += 64) {
        std::uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3];
        for (unsigned i = 0; i < 16; ++i) { w[i] = 0; for (unsigned k = 0; k < 4; ++k) w[i] |= std::uint32_t(static_cast<unsigned char>(s[at + i * 4 + k])) << (8 * k); }
        for (unsigned i = 0; i < 64; ++i) {
            const std::uint32_t f = i < 16 ? (b & c) | (~b & d) : i < 32 ? (d & b) | (~d & c) : i < 48 ? b ^ c ^ d : c ^ (b | ~d);
            const unsigned g = i < 16 ? i : i < 32 ? (5 * i + 1) % 16 : i < 48 ? (3 * i + 5) % 16 : 7 * i % 16, r = turn[i / 16 * 4 + i % 4];
            const std::uint32_t x = a + f + std::uint32_t(std::floor(std::fabs(std::sin(double(i + 1))) * 4294967296.0)) + w[g];
            a = d; d = c; c = b;
            b += x << r | x >> (32 - r);
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }
    std::string out;
    char t[3];
    for (const auto v : h) for (unsigned i = 0; i < 4; ++i) { std::snprintf(t, sizeof t, "%02x", unsigned(v >> (8 * i) & 255)); out += t; }
    return out;
}
}  // namespace addon
