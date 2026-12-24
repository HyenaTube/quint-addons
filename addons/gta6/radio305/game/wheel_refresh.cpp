// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "wheel_refresh.hpp"

#include <algorithm>
#include <cstring>

#include "../platform/platform.hpp"

namespace sr {

namespace {
constexpr uint32_t kBucket = 0x210;  // 16 control bytes + 16 slots of 0x20
constexpr uint32_t kMaxBuckets = 64, kMaxCap = 64, kMaxWheel = 64;
constexpr double kQuiet = 0.15, kGap = 0.6, kServeTimeout = 2.0;
bool same(const WheelRefresh::Queue& a, const WheelRefresh::Queue& b) { return !std::memcmp(&a, &b, sizeof a); }
}  // namespace

// The listener's slot in the manager's table (+0x30 bucket count, low 28 bits; +0x38 table):
// one bucket read per call, so the sink thread never waits long.
bool WheelRefresh::findSlot() {
  if (!table_ || scanB_ >= buckets_) {
    uint64_t mgr = 0, tab = 0;
    uint32_t n = 0;
    if (!m_.read(a_.events, &mgr, 8) || !mgr || !m_.read(mgr + 0x38, &tab, 8) || !tab || !m_.read(mgr + 0x30, &n, 4))
      return false;
    table_ = tab, buckets_ = std::min<uint32_t>(n & 0xFFFFFFFu, kMaxBuckets), scanB_ = 0;
    if (!buckets_) return false;
  }
  uint8_t bk[kBucket];
  const uint64_t b = table_ + uint64_t(scanB_++) * kBucket;
  if (!m_.read(b, bk, sizeof bk)) return table_ = 0, false;
  for (int s = 0; s < 16; ++s) {
    Queue q;
    std::memcpy(&q, bk + 0x10 + s * 0x20, sizeof q);
    if (bk[s] < 0x80 && q.key == kListener) {
      slot_ = b + 0x10 + uint64_t(s) * 0x20;
      Queue chk;
      if (!readQueue(chk)) {
        logf("wheel refresh: the wheel's event queue at %#llx doesn't look sane (cap %u count %u head %u tail %u): off",
             (unsigned long long)slot_, q.cap, q.count, q.head, q.tail);
        slot_ = 0, off_ = true;
        return false;
      }
      logf("wheel refresh: the wheel's event queue is at %#llx (cap %u, head %u, tail %u, count %u)",
           (unsigned long long)slot_, chk.cap, chk.head, chk.tail, chk.count);
      return true;
    }
  }
  if (scanB_ >= buckets_) table_ = 0;  // not there yet (the wheel script makes it): again from the start
  return false;
}

bool WheelRefresh::readQueue(Queue& q) {
  return slot_ && m_.read(slot_, &q, sizeof q) && q.key == kListener && q.cap && q.cap <= kMaxCap &&
         q.head < q.cap && q.tail < q.cap && q.count <= q.cap && q.ring;
}

int WheelRefresh::stationIndex(uint64_t station) {
  uint64_t mgr = 0, st[kMaxWheel];
  uint32_t wheel = 0;
  if (!station || !m_.read(a_.mgrGlobal, &mgr, 8) || !mgr || !m_.read(mgr + a_.wheel, &wheel, 4) || !wheel ||
      wheel > kMaxWheel || !m_.read(mgr + a_.list, st, 8 * size_t(wheel)))
    return -1;
  for (uint32_t i = 0; i < wheel; ++i)
    if (st[i] == station) return int(i);
  return -1;
}

void WheelRefresh::fail(const char* why) {
  logf("wheel refresh: %s", why);
  if (++fails_ >= 2 && !off_) off_ = true, logf("wheel refresh: off for this game session (2 failures)");
}

void WheelRefresh::watchLog(double now, const Queue& q, uint64_t station) {
  if (watchLines_ >= 12 || (now < nextWatch_ && same(q, last_))) return;
  nextWatch_ = now + 2, ++watchLines_;
  Event e{};
  const bool rd = m_.read(q.ring + uint64_t((q.tail + q.cap - 1) % q.cap) * sizeof e, &e, sizeof e);
  logf("wheel refresh (watch): queue cap %u head %u tail %u count %u; last event %s id %08x index %u list %016llx arg %u; "
       "our station index %d",
       q.cap, q.head, q.tail, q.count, rd ? "" : "(unreadable)", e.id, e.index, (unsigned long long)e.list, e.arg,
       stationIndex(station));
}

void WheelRefresh::step(double now, bool open, uint64_t station, uint32_t held) {
  if (mode_ == Mode::Off || off_) return;
  if (open && !wasOpen_) openSince_ = now, watchLines_ = 0, nextWatch_ = 0;
  wasOpen_ = open;
  if (!open && stage_ == Stage::Idle) {
    pending_ = false;  // a closed wheel builds the label fresh the next time it opens
    return;
  }
  if (!slot_) {
    findSlot();
    return;
  }
  Queue q;
  if (!readQueue(q)) {
    slot_ = 0;
    if (stage_ == Stage::Sent) fail("the queue changed while our event was in it");
    stage_ = Stage::Idle;
    return;
  }
  if (!same(q, last_) || q.count) quietSince_ = now;
  if (held != lastHeld_ || (held & 3)) padSince_ = now;  // L2 / R2 (0x1 / 0x2) must be up
  lastHeld_ = held;

  if (stage_ == Stage::Sent) {
    last_ = q;
    const uint32_t h1 = (head0_ + 1) % q.cap;
    if (!q.count && q.head == h1 && q.tail == h1) {
      ++served_, fails_ = 0, stage_ = Stage::Idle;
      logf("wheel refresh: label rebuilt (event served in %.0f ms)", (now - sentAt_) * 1000);
      return;
    }
    if (q.count == 1 && q.head == head0_ && q.tail == h1) {
      if (now - sentAt_ < kServeTimeout) return;
      Event e{};
      Queue q2;
      const uint32_t back[3] = {0, head0_, head0_};  // count, head, tail as before ours
      const bool ours = m_.read(q.ring + uint64_t(head0_) * sizeof e, &e, sizeof e) && e.id == kSelect && e.index == sentIndex_;
      const bool out = ours && readQueue(q2) && same(q2, q) && m_.write(slot_ + 0xC, back, sizeof back);
      stage_ = Stage::Idle;
      fail(out ? "our event wasn't served in 2 s: taken back out" : "our event wasn't served in 2 s and couldn't be taken out");
      return;
    }
    // more came after ours: the player moved the wheel; their selection stands (it follows ours)
    logf("wheel refresh: the wheel queued its own event as well (head %u tail %u count %u): left to the game", q.head,
         q.tail, q.count);
    stage_ = Stage::Idle;
    return;
  }

  if (!open) return;
  if (mode_ == Mode::Watch) watchLog(now, q, station);
  last_ = q;
  if (!pending_ || now - openSince_ < kQuiet || now - quietSince_ < kQuiet || now - padSince_ < kQuiet ||
      now - lastSent_ < kGap)
    return;
  pending_ = false;
  lastSent_ = now;
  if (q.head != q.tail) {
    logf("wheel refresh: the wheel's queue is empty but head %u != tail %u: left alone", q.head, q.tail);
    return;
  }
  const int idx = stationIndex(station);
  Event lastEv{};
  if (idx < 0 || !m_.read(q.ring + uint64_t((q.tail + q.cap - 1) % q.cap) * sizeof lastEv, &lastEv, sizeof lastEv)) return;
  if (lastEv.id != kSelect || uint32_t(lastEv.list) != kRadioList || lastEv.index != uint32_t(idx)) {
    logf("wheel refresh: the wheel's last event (id %08x index %u list %08x) isn't a selection of our station (%d): no refresh",
         lastEv.id, lastEv.index, uint32_t(lastEv.list), idx);
    return;
  }
  const Event ev{kSelect, uint32_t(idx), lastEv.list, 0, lastEv.arg};  // the wheel's own values, our index
  if (mode_ == Mode::Watch) {
    logf("wheel refresh (watch): would queue a selection of index %d now (list %016llx arg %u); nothing written", idx,
         (unsigned long long)ev.list, ev.arg);
    return;
  }
  Queue q1;  // fresh, right before the write: the window for a push by the game stays ~0.2 ms
  if (!readQueue(q1) || !same(q1, q)) return;
  const uint64_t at = q.ring + uint64_t(q.tail) * sizeof ev;
  if (!m_.write(at, &ev, sizeof ev)) return fail("the event write failed");
  Queue q2;
  if (!readQueue(q2) || !same(q2, q)) {  // the game pushed meanwhile: its event is the one in the queue now
    Event e{};
    const bool clobbered = q2.count && m_.read(at, &e, sizeof e) && !std::memcmp(&e, &ev, sizeof e);
    return fail(clobbered ? "the wheel pushed during our write: our event may have replaced theirs"
                          : "the wheel pushed during our write: theirs stands, ours not sent");
  }
  const uint32_t push[3] = {1, q.head, (q.tail + 1) % q.cap};  // count, head, tail: one write, as the game's push leaves them
  if (!m_.write(slot_ + 0xC, push, sizeof push)) return fail("the queue write failed");
  stage_ = Stage::Sent, head0_ = q.head, sentAt_ = now, sentIndex_ = uint32_t(idx);
  logf("wheel refresh: queued a selection of our station (index %d) to rebuild its label", idx);
}

}  // namespace sr
