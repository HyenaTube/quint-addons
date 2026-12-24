// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Glue between the sources (push, s16 stereo) and the sink (pull, the sink's rate).
// Backpressure: when the sink stops pulling (pause menu, loading), pushInput() returns
// less than offered and the source waits (local files) or drops (live Spotify capture).
//
// The ring is lock-free single-producer / single-consumer. The consumer (the sink thread)
// never blocks. Two sources can push (Spotify's net thread and the file player, around an
// input switch both may be in pushInput for a moment), so producers take pushMu_ — never
// contended in steady state, and never taken by the consumer.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

#include "resampler.hpp"
#include "spsc_ring.hpp"

namespace sr {

struct AudioFormat {
  uint32_t sampleRate = 48000;
  uint32_t channels = 2;  // interleaved s16 only, for now
};

struct PipelineStats {
  std::atomic<uint64_t> framesIn{0};
  std::atomic<uint64_t> framesOut{0};
  std::atomic<uint64_t> underrunFrames{0};
  std::atomic<uint64_t> flushes{0};
};

class PcmPipeline {
 public:
  PcmPipeline(uint32_t inRate, AudioFormat out, uint32_t bufferMs = 750);

  // ---- producer side (any source thread; serialized) ----
  // Returns BYTES of input consumed; the source re-offers the remainder later.
  size_t pushInput(const uint8_t* data, size_t bytes);

  // Any thread. Drop everything buffered (seek / skip / new context).
  // Producer refuses input until the consumer has performed the discard, so
  // stale audio can't leak past a flush.
  void requestFlush();

  // ---- consumer side (sink thread) ----
  // Fills exactly `frames` frames; zero-pads on underrun.
  // Returns frames that came from real audio.
  size_t pull(int16_t* out, size_t frames);
  // Like pull() but never pads: returns only real frames (up to maxFrames).
  // For sinks that queue into their own buffer (the game-side ring).
  size_t pullAvailable(int16_t* out, size_t maxFrames);

  // Bumped on every requestFlush(); sinks with their own downstream buffer
  // compare it to know when to drop that buffer too.
  uint64_t flushGeneration() const { return stats_.flushes.load(std::memory_order_acquire); }

  // ms since the sink last pulled; used by the off-air drain policy.
  int64_t msSinceLastPull() const;

  const AudioFormat& outFormat() const { return out_; }
  size_t bufferedFrames() const { return ring_.readable(); }
  const PipelineStats& stats() const { return stats_; }

 private:
  using Clock = std::chrono::steady_clock;

  const uint32_t inRate_;
  const AudioFormat out_;
  SpscFrameRing<int16_t, 2> ring_;
  std::mutex pushMu_;                  // producers only (see the top)
  LinearResampler resampler_;          // producer-owned
  std::vector<int16_t> scratch_;       // producer-owned
  std::atomic<bool> flushPending_{false};
  std::atomic<bool> resetResampler_{false};
  std::atomic<int64_t> lastPullNs_{0};
  PipelineStats stats_;
};

}  // namespace sr
