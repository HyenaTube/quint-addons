// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Live label: makes the open radio wheel rebuild our station's name after it changed.
//
// The wheel builds a station's label only when its selection changes (live 2026-12-10: our
// text was in place within 16 ms, the wheel kept the old one until the selection moved). A
// selection is a queued script event for the wheel's listener in the game's queued-script-event
// manager; one "select" event for the index that is already selected rebuilds the label
// without moving anything. The method and the game facts are documented by VI-Patch (credited
// there to lowbit's viradio); this is our own implementation (docs/gta6-radio-re.md).
//
// Safety, all checked on every step from fresh reads (nothing is written otherwise):
// - only with the wheel open on our station, its queue empty and unchanged for 150 ms, the
//   pad's buttons unchanged for 150 ms with L2 / R2 up, at most once per text change and
//   0.6 s apart;
// - the wheel's own last event must select our station (the highlight is on it); our event
//   copies its list value;
// - the event goes into the free slot first, then count / head / tail in one write, so a push
//   by the game in between leaves the queue consistent (its event in that slot, the same
//   count and tail);
// - not served in 2 s = taken back out if it is still the only one; 2 failures = off for this
//   game session. A broken queue (empty with head != tail) is left alone.
// Mode Watch logs what it sees and would do, and never writes.
#include <cstdint>

#include "game_memory.hpp"

namespace sr {

class WheelRefresh {
 public:
  enum class Mode { Off, Watch, On };
  static constexpr uint32_t kListener = 0x2C790E9Cu;  // the radio wheel script's event queue key (low 32 bits)
  static constexpr uint32_t kSelect = 0x984750E7u;    // event id: a selection
  static constexpr uint32_t kRadioList = 0x25F3C684u; // low half of a radio-entry selection's list value
  struct Queue {  // a slot of the manager's table, 0x20 bytes
    uint32_t key, keyHi, cap, count, head, tail;
    uint64_t ring;
  };
  struct Event {  // 24 bytes
    uint32_t id, index;
    uint64_t list;
    uint32_t zero, arg;
  };
  static_assert(sizeof(Queue) == 0x20 && sizeof(Event) == 24, "game layout");

  struct Addrs {
    uint64_t events = 0;     // VA of the queued-script-event manager pointer
    uint64_t mgrGlobal = 0;  // VA of the radio manager pointer
    uint32_t list = 0, wheel = 0;
  };
  WheelRefresh(GameMemory& m, Addrs a, Mode mode) : m_(m), a_(a), mode_(mode) {}

  // The label text changed: refresh it the next time it is safe (only while the wheel is open).
  void request() { pending_ = true; }
  // Every input poll (20 ms) from the sink thread. open = the radio wheel is open with our
  // station tuned; held = pad 0's held buttons.
  void step(double now, bool open, uint64_t station, uint32_t held);

  bool off() const { return off_; }
  uint32_t served() const { return served_; }

 private:
  enum class Stage { Idle, Sent };
  bool findSlot();          // one bucket per call
  bool readQueue(Queue& q);  // false = no sane slot (rescan)
  int stationIndex(uint64_t station);
  void fail(const char* why);
  void watchLog(double now, const Queue& q, uint64_t station);

  GameMemory& m_;
  Addrs a_;
  Mode mode_;
  uint64_t slot_ = 0, table_ = 0;
  uint32_t buckets_ = 0, scanB_ = 0;
  bool pending_ = false, off_ = false, wasOpen_ = false;
  Stage stage_ = Stage::Idle;
  Queue last_{};
  double openSince_ = 0, quietSince_ = 0, padSince_ = 0, lastSent_ = -10, sentAt_ = 0, nextWatch_ = 0;
  uint32_t lastHeld_ = 0, head0_ = 0, sentIndex_ = 0, fails_ = 0, served_ = 0, watchLines_ = 0;
};

}  // namespace sr
