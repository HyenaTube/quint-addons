// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Lock-free single-producer / single-consumer ring of interleaved PCM frames.
// Producer: PcmPipeline::pushInput (serialized there). Consumer: the PcmSink's thread.
// Capacity is rounded up to a power of two, so indices are masked, never divided.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

namespace sr {

template <typename Sample, size_t Channels = 2>
class SpscFrameRing {
 public:
  explicit SpscFrameRing(size_t capacityFrames)
      : cap_(roundUpPow2(capacityFrames)), mask_(cap_ - 1), buf_(cap_ * Channels) {}

  SpscFrameRing(const SpscFrameRing&) = delete;
  SpscFrameRing& operator=(const SpscFrameRing&) = delete;

  size_t capacity() const { return cap_; }

  // Safe to call from either side; the value is a snapshot.
  size_t readable() const {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }
  size_t writable() const { return cap_ - readable(); }

  // Producer only. Returns frames written (may be < n when full).
  size_t write(const Sample* frames, size_t n) {
    const size_t head = head_.load(std::memory_order_relaxed);
    const size_t tail = tail_.load(std::memory_order_acquire);
    n = std::min(n, cap_ - (head - tail));
    if (n == 0) return 0;
    const size_t idx = head & mask_;
    const size_t first = std::min(n, cap_ - idx);
    std::memcpy(&buf_[idx * Channels], frames, first * kFrameBytes);
    std::memcpy(&buf_[0], frames + first * Channels, (n - first) * kFrameBytes);
    head_.store(head + n, std::memory_order_release);
    return n;
  }

  // Consumer only. Returns frames read (may be < n when empty).
  size_t read(Sample* out, size_t n) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    const size_t head = head_.load(std::memory_order_acquire);
    n = std::min(n, head - tail);
    if (n == 0) return 0;
    const size_t idx = tail & mask_;
    const size_t first = std::min(n, cap_ - idx);
    std::memcpy(out, &buf_[idx * Channels], first * kFrameBytes);
    std::memcpy(out + first * Channels, &buf_[0], (n - first) * kFrameBytes);
    tail_.store(tail + n, std::memory_order_release);
    return n;
  }

  // Consumer only. Drops up to n frames.
  size_t discard(size_t n) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    const size_t head = head_.load(std::memory_order_acquire);
    n = std::min(n, head - tail);
    tail_.store(tail + n, std::memory_order_release);
    return n;
  }

 private:
  static constexpr size_t kFrameBytes = sizeof(Sample) * Channels;
  static size_t roundUpPow2(size_t v) {
    size_t p = 1;
    while (p < v) p <<= 1;
    return p;
  }

  const size_t cap_;
  const size_t mask_;
  std::vector<Sample> buf_;
  // Monotonic counters (wrap at 2^64 — never in practice). Separate cache lines
  // so producer and consumer don't false-share.
  alignas(64) std::atomic<size_t> head_{0};
  alignas(64) std::atomic<size_t> tail_{0};
};

}  // namespace sr
