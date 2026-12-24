// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Stateful stereo s16 linear resampler, for local files that aren't 48 kHz (most are 44.1 kHz)
// and the test tone. Spotify arrives at 48 kHz already (fake libpulse resamples it).
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace sr {

class LinearResampler {
 public:
  LinearResampler(uint32_t inRate, uint32_t outRate)
      : step_(static_cast<double>(inRate) / static_cast<double>(outRate)) {}

  void reset() {
    pos_ = 0.0;
    prev_[0] = prev_[1] = 0;
  }

  // Converts up to inFrames into at most outCap frames.
  // *inUsed = input frames fully consumed (caller advances its input by this).
  // Returns output frames produced.
  size_t process(const int16_t* in, size_t inFrames, int16_t* out, size_t outCap,
                 size_t* inUsed) {
    size_t produced = 0;
    // Frame index -1 refers to prev_ (last frame of the previous call).
    while (produced < outCap) {
      const double fl = std::floor(pos_);
      const long i0 = static_cast<long>(fl);
      if (i0 + 1 >= static_cast<long>(inFrames)) break;
      const double frac = pos_ - fl;
      for (int c = 0; c < 2; ++c) {
        const int a = (i0 < 0) ? prev_[c] : in[i0 * 2 + c];
        const int b = in[(i0 + 1) * 2 + c];
        out[produced * 2 + c] = static_cast<int16_t>(std::lrint(a + (b - a) * frac));
      }
      ++produced;
      pos_ += step_;
    }
    long used = static_cast<long>(std::floor(pos_)) + 1;
    if (used < 0) used = 0;
    if (used > static_cast<long>(inFrames)) used = static_cast<long>(inFrames);
    if (used > 0) {
      prev_[0] = in[(used - 1) * 2];
      prev_[1] = in[(used - 1) * 2 + 1];
      pos_ -= static_cast<double>(used);
    }
    *inUsed = static_cast<size_t>(used);
    return produced;
  }

 private:
  double step_;
  double pos_ = 0.0;
  int16_t prev_[2] = {0, 0};
};

}  // namespace sr
