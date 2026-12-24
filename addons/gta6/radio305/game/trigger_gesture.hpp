// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Wheel triggers for our station: L2 = previous, R2 = next, L2 + R2 together = next input.
//
// A gesture starts with a trigger pressed while the radio wheel is open on our station (a
// trigger already held when the wheel opens, e.g. the gas in a car, never starts one). It
// collects every trigger pressed until both are up, then fires once on release: that is what
// lets L2 + R2 mean something of its own without first firing a skip. "Up" must hold for
// kReleaseMs (the triggers are analog; their bits flicker near the threshold), and a gesture held
// longer than kMaxHoldMs is dropped (someone is braking, not skipping). No cooldown: the release
// debounce already rules out flicker, and quick taps are each a skip (live 2026-12-10: a 300 ms
// cooldown swallowed the second of two quick skips).
#include <cstdint>

namespace sr {

class TriggerGesture {
 public:
  enum class Event { None, Previous, Next, NextChannel };
  static constexpr uint32_t kL2 = 0x1, kR2 = 0x2;  // pad held word bits (live-measured)
  static constexpr int64_t kReleaseMs = 35, kMaxHoldMs = 1500;

  // One poll: the time, whether the wheel is open on our station, the pad's held word. The
  // caller may skip polls while the wheel is closed: whatever is held in the first poll with it
  // open counts as held before (not a press).
  Event feed(int64_t nowMs, bool wheelOnOurs, uint32_t held) {
    const uint32_t t = held & (kL2 | kR2);
    if (wheelOnOurs && !wasOpen_) last_ = t;
    wasOpen_ = wheelOnOurs;
    Event ev = Event::None;
    if (blocked_) {  // after a dropped long hold: nothing until both triggers are up
      if (!t) blocked_ = false;
    } else if (!active_) {
      if ((t & ~last_) && wheelOnOurs) active_ = true, mask_ = t, start_ = nowMs, upSince_ = -1;
    } else {
      mask_ |= t;
      if (t) {
        upSince_ = -1;
        if (nowMs - start_ > kMaxHoldMs) active_ = false, blocked_ = true;
      } else {
        if (upSince_ < 0) upSince_ = nowMs;
        if (nowMs - upSince_ >= kReleaseMs) {
          ev = mask_ == (kL2 | kR2) ? Event::NextChannel : mask_ == kR2 ? Event::Next : Event::Previous;
          active_ = false;
        }
      }
    }
    last_ = t;
    return ev;
  }
  bool active() const { return active_; }

 private:
  bool active_ = false, blocked_ = false, wasOpen_ = false;
  uint32_t mask_ = 0, last_ = 0;
  int64_t start_ = 0, upSince_ = -1;
};

}  // namespace sr
