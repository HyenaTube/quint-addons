// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "bc7.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sr::bc7 {

namespace {

// BC7 4-bit interpolation weights (out of 64).
constexpr int kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

struct Bits {
  uint8_t b[16] = {};
  int pos = 0;
  void put(uint32_t v, int n) {
    for (int i = 0; i < n; ++i, ++pos)
      if ((v >> i) & 1) b[pos >> 3] |= uint8_t(1u << (pos & 7));
  }
};
struct BitReader {
  const uint8_t* b;
  int pos = 0;
  uint32_t get(int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i, ++pos) v |= uint32_t((b[pos >> 3] >> (pos & 7)) & 1) << i;
    return v;
  }
};

inline int interp(int e0, int e1, int w) { return ((64 - w) * e0 + w * e1 + 32) >> 6; }

// Best 4-bit index for each pixel given 8-bit endpoints; returns total squared error.
long long fitIndices(const uint8_t px[64], const int e0[4], const int e1[4], uint8_t idx[16]) {
  int pal[16][4];
  for (int i = 0; i < 16; ++i)
    for (int c = 0; c < 4; ++c) pal[i][c] = interp(e0[c], e1[c], kW4[i]);
  long long total = 0;
  for (int p = 0; p < 16; ++p) {
    long long best = -1;
    for (int i = 0; i < 16; ++i) {
      long long e = 0;
      for (int c = 0; c < 4; ++c) {
        const int d = int(px[p * 4 + c]) - pal[i][c];
        e += d * d;
      }
      if (best < 0 || e < best) best = e, idx[p] = uint8_t(i);
    }
    total += best;
  }
  return total;
}

}  // namespace

void encodeBlockMode6(const uint8_t px[64], uint8_t out[16]) {
  // Principal axis of the 16 RGBA points (power iteration on the covariance), then the
  // extreme projections as the line's ends.
  double mean[4] = {};
  for (int p = 0; p < 16; ++p)
    for (int c = 0; c < 4; ++c) mean[c] += px[p * 4 + c] / 16.0;
  double cov[4][4] = {};
  for (int p = 0; p < 16; ++p)
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j) cov[i][j] += (px[p * 4 + i] - mean[i]) * (px[p * 4 + j] - mean[j]);
  double axis[4] = {1, 1, 1, 0.5};
  for (int it = 0; it < 8; ++it) {
    double n[4] = {};
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j) n[i] += cov[i][j] * axis[j];
    const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2] + n[3] * n[3]);
    if (len < 1e-9) break;
    for (int i = 0; i < 4; ++i) axis[i] = n[i] / len;
  }
  double lo = 1e9, hi = -1e9;
  for (int p = 0; p < 16; ++p) {
    double t = 0;
    for (int c = 0; c < 4; ++c) t += (px[p * 4 + c] - mean[c]) * axis[c];
    lo = std::min(lo, t), hi = std::max(hi, t);
  }
  double f0[4], f1[4];
  for (int c = 0; c < 4; ++c) f0[c] = mean[c] + lo * axis[c], f1[c] = mean[c] + hi * axis[c];

  // Quantize to 7 bits + p-bit: try the four p-bit pairs and keep the smallest error.
  long long bestErr = -1;
  int bq0[4] = {}, bq1[4] = {}, bp0 = 0, bp1 = 0;
  uint8_t bidx[16] = {};
  for (int p0 = 0; p0 < 2; ++p0)
    for (int p1 = 0; p1 < 2; ++p1) {
      int q0[4], q1[4], e0[4], e1[4];
      for (int c = 0; c < 4; ++c) {
        q0[c] = std::clamp(int(std::lround((f0[c] - p0) / 2.0)), 0, 127);
        q1[c] = std::clamp(int(std::lround((f1[c] - p1) / 2.0)), 0, 127);
        e0[c] = (q0[c] << 1) | p0;
        e1[c] = (q1[c] << 1) | p1;
      }
      uint8_t idx[16];
      const long long err = fitIndices(px, e0, e1, idx);
      if (bestErr < 0 || err < bestErr) {
        bestErr = err;
        std::memcpy(bq0, q0, sizeof q0), std::memcpy(bq1, q1, sizeof q1);
        bp0 = p0, bp1 = p1;
        std::memcpy(bidx, idx, 16);
      }
    }
  // Anchor rule: pixel 0's index has an implied top bit of 0. If it is >= 8, swap the ends.
  if (bidx[0] >= 8) {
    std::swap(bq0, bq1);
    std::swap(bp0, bp1);
    for (auto& i : bidx) i = uint8_t(15 - i);
  }
  Bits w;
  w.put(1u << 6, 7);  // mode 6
  for (int c = 0; c < 4; ++c) {
    w.put(uint32_t(bq0[c]), 7);
    w.put(uint32_t(bq1[c]), 7);
  }
  w.put(uint32_t(bp0), 1);
  w.put(uint32_t(bp1), 1);
  w.put(bidx[0], 3);
  for (int i = 1; i < 16; ++i) w.put(bidx[i], 4);
  std::memcpy(out, w.b, 16);
}

bool decodeBlockMode6(const uint8_t in[16], uint8_t px[64]) {
  BitReader r{in};
  if (r.get(7) != (1u << 6)) return false;
  int q0[4], q1[4];
  for (int c = 0; c < 4; ++c) q0[c] = int(r.get(7)), q1[c] = int(r.get(7));
  const int p0 = int(r.get(1)), p1 = int(r.get(1));
  int e0[4], e1[4];
  for (int c = 0; c < 4; ++c) e0[c] = (q0[c] << 1) | p0, e1[c] = (q1[c] << 1) | p1;
  for (int p = 0; p < 16; ++p) {
    const int i = int(r.get(p == 0 ? 3 : 4));
    for (int c = 0; c < 4; ++c) px[p * 4 + c] = uint8_t(interp(e0[c], e1[c], kW4[i]));
  }
  return true;
}

size_t iconBlockOffset(int bx, int by) {
  const int tile = (by / 16) * 4 + bx / 16;  // 4x4 tiles, row order
  const int x = bx % 16, y = by % 16;
  const int b = (y & 1) | ((y >> 1 & 1) << 1) | ((x & 1) << 2) | ((x >> 1 & 1) << 3) | ((y >> 2 & 1) << 4) |
                ((x >> 2 & 1) << 5) | ((y >> 3 & 1) << 6) | ((x >> 3 & 1) << 7);
  return size_t(tile) * 4096 + size_t(b) * 16;
}

std::vector<uint8_t> encodeIcon(const uint8_t* rgba) {
  std::vector<uint8_t> out(kIconBc7Bytes);
  uint8_t px[64];
  for (int by = 0; by < kIconSide / 4; ++by)
    for (int bx = 0; bx < kIconSide / 4; ++bx) {
      for (int y = 0; y < 4; ++y)
        std::memcpy(px + y * 16, rgba + (size_t(by * 4 + y) * kIconSide + size_t(bx * 4)) * 4, 16);
      encodeBlockMode6(px, &out[iconBlockOffset(bx, by)]);
    }
  return out;
}

}  // namespace sr::bc7
