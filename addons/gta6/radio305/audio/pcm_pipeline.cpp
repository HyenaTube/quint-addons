// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "pcm_pipeline.hpp"

#include <algorithm>
#include <cstring>

namespace sr {

namespace {
constexpr size_t kScratchFrames = 1024;
}

PcmPipeline::PcmPipeline(uint32_t inRate, AudioFormat out, uint32_t bufferMs)
    : inRate_(inRate),
      out_(out),
      ring_(static_cast<size_t>(out.sampleRate) * bufferMs / 1000),
      resampler_(inRate, out.sampleRate),
      scratch_(kScratchFrames * 2) {
  lastPullNs_.store(Clock::now().time_since_epoch().count());
}

size_t PcmPipeline::pushInput(const uint8_t* data, size_t bytes) {
  if (flushPending_.load(std::memory_order_acquire)) return 0;
  std::lock_guard<std::mutex> l(pushMu_);
  if (resetResampler_.exchange(false)) resampler_.reset();

  const auto* in = reinterpret_cast<const int16_t*>(data);
  const size_t inFrames = bytes / (2 * sizeof(int16_t));
  size_t consumed = 0;

  if (inRate_ == out_.sampleRate) {
    consumed = ring_.write(in, inFrames);
  } else {
    while (consumed < inFrames) {
      const size_t outCap = std::min(kScratchFrames, ring_.writable());
      if (outCap == 0) break;
      size_t used = 0;
      const size_t produced =
          resampler_.process(in + consumed * 2, inFrames - consumed, scratch_.data(), outCap, &used);
      ring_.write(scratch_.data(), produced);  // always fits: outCap <= writable, single producer
      consumed += used;
      if (used == 0 && produced == 0) break;
    }
  }
  stats_.framesIn.fetch_add(consumed, std::memory_order_relaxed);
  return consumed * 2 * sizeof(int16_t);
}

void PcmPipeline::requestFlush() {
  flushPending_.store(true, std::memory_order_release);
  resetResampler_.store(true, std::memory_order_release);
  stats_.flushes.fetch_add(1, std::memory_order_release);
}

size_t PcmPipeline::pull(int16_t* out, size_t frames) {
  lastPullNs_.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
  if (flushPending_.load(std::memory_order_acquire)) {
    ring_.discard(ring_.readable());
    flushPending_.store(false, std::memory_order_release);
  }
  const size_t got = ring_.read(out, frames);
  if (got < frames) {
    std::memset(out + got * 2, 0, (frames - got) * 2 * sizeof(int16_t));
    stats_.underrunFrames.fetch_add(frames - got, std::memory_order_relaxed);
  }
  stats_.framesOut.fetch_add(got, std::memory_order_relaxed);
  return got;
}

size_t PcmPipeline::pullAvailable(int16_t* out, size_t maxFrames) {
  lastPullNs_.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
  if (flushPending_.load(std::memory_order_acquire)) {
    ring_.discard(ring_.readable());
    flushPending_.store(false, std::memory_order_release);
  }
  const size_t got = ring_.read(out, maxFrames);
  stats_.framesOut.fetch_add(got, std::memory_order_relaxed);
  return got;
}

int64_t PcmPipeline::msSinceLastPull() const {
  const int64_t now = Clock::now().time_since_epoch().count();
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             Clock::duration(now - lastPullNs_.load(std::memory_order_relaxed)))
      .count();
}

}  // namespace sr
