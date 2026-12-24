// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Make-up gain with a peak limiter, applied to s16 stereo before it reaches the game.
// Spotify delivers loudness-normalised audio (about -14 LUFS), noticeably quieter than
// GTA's own stations, which are mastered like real radio. A fixed boost brings it up;
// the limiter keeps peaks under ~-0.8 dBFS so the boost never clips. The limiter reacts
// within one block (attack) and recovers over about a second (release).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace sr {

class Leveler {
 public:
  static constexpr float kCeiling = 30000.0f;
  static constexpr size_t kBlock = 256;  // frames

  // Any thread (the station switch changes it while audio plays).
  void setBoostDb(float db) { gain_ = std::pow(10.0f, std::clamp(db, -24.0f, 18.0f) / 20.0f); }
  float boost() const { return gain_; }
  float limiterGain() const { return lim_; }
  // Lowest limiter gain and highest input peak (0..32768) since the last call; resets both.
  // Same thread as process().
  float takeMinLimiter() { const float m = minLim_; minLim_ = 1.0f; return m; }
  int takePeak() { const int p = peakIn_; peakIn_ = 0; return p; }

  void process(int16_t* s, size_t frames) {
    const float gain = gain_;
    if (gain == 1.0f && lim_ >= 1.0f) {
      // Unity and not limiting: nothing to do (the input already fits).
      return;
    }
    for (size_t off = 0; off < frames; off += kBlock) {
      const size_t n = std::min(kBlock, frames - off);
      int16_t* b = s + off * 2;
      int peak = 0;
      for (size_t i = 0; i < n * 2; ++i) peak = std::max(peak, std::abs(int(b[i])));
      peakIn_ = std::max(peakIn_, peak);
      const float g0 = prev_;
      float target = lim_;
      if (float(peak) * gain * target > kCeiling) target = kCeiling / (float(peak) * gain);
      // Attack: instantly down to what this block needs; release: slowly back toward 1.
      // Ramp from the previous gain only when rising, so a loud block is never overshot.
      const float g1 = gain * target;
      for (size_t i = 0; i < n; ++i) {
        const float g = g1 < g0 ? g1 : g0 + (g1 - g0) * float(i) / float(n);
        for (int c = 0; c < 2; ++c) {
          const float v = float(b[i * 2 + c]) * g;
          b[i * 2 + c] = int16_t(std::clamp(v, -32768.0f, 32767.0f));
        }
      }
      prev_ = g1;
      minLim_ = std::min(minLim_, target);
      lim_ = target + (1.0f - target) * 0.01f;  // ~1 s release at 48 kHz / 256
    }
  }

 private:
  std::atomic<float> gain_{1.0f};
  float lim_ = 1.0f;   // limiter gain, <= 1
  float prev_ = 1.0f;  // total gain applied at the end of the last block
  float minLim_ = 1.0f;
  int peakIn_ = 0;
};

}  // namespace sr
