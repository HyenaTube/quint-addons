// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "no_track.hpp"

#include <cstring>

#include "game_memory.hpp"
#include "notrack/notrack_bin.h"

namespace sr {

static_assert(sizeof kNoTrack == NoTrackHook::kStubSize, "stub image size");

namespace {
void say(std::string* why, const char* s) {
  if (why) *why = s;
}
}  // namespace

bool NoTrackHook::entryBytes(uint8_t out[8]) const {
  const int64_t rel = int64_t(stub_) - int64_t(fn_ + 5);
  if (rel < INT32_MIN || rel > INT32_MAX) return false;
  const int32_t r = int32_t(rel);
  out[0] = 0xE9;
  std::memcpy(out + 1, &r, 4);
  std::memcpy(out + 5, kOriginal + 5, 3);  // bytes 5..7 unchanged: only 0..4 really differ
  return true;
}

NoTrackHook::Entry NoTrackHook::entry() {
  uint8_t cur[8], ours[8];
  if (!m_.read(fn_, cur, 8)) return Entry::Unreadable;
  if (!std::memcmp(cur, kOriginal, 8)) return Entry::Original;
  if (entryBytes(ours) && !std::memcmp(cur, ours, 8)) return Entry::Ours;
  return Entry::Foreign;
}

bool NoTrackHook::stubIsOurs() {
  uint8_t cur[kNoTrackResume];
  char magic[4];
  return m_.read(stub_, cur, sizeof cur) && !std::memcmp(cur, kNoTrack, sizeof cur) &&
         m_.read(stub_ + kNoTrackMagic, magic, 4) && !std::memcmp(magic, "NTRK", 4);
}

bool NoTrackHook::setStations(const std::vector<uint64_t>& st) {
  if (st.size() > kNoTrackMax) return false;
  uint64_t t[kNoTrackMax] = {};
  for (size_t i = 0; i < st.size(); ++i) t[i] = st[i];
  const uint32_t zero = 0, n = uint32_t(st.size());
  uint64_t back[kNoTrackMax];
  uint32_t nb = 0;
  if (m_.read(stub_ + kNoTrackCount, &nb, 4) && nb == n && m_.read(stub_ + kNoTrackStations, back, sizeof back) &&
      !std::memcmp(back, t, sizeof t))
    return true;  // already so: no write, no moment with an empty table
  // count 0 first: a caller in between sees no table, never a half-written one
  return m_.write(stub_ + kNoTrackCount, &zero, 4) && m_.write(stub_ + kNoTrackStations, t, sizeof t) &&
         m_.read(stub_ + kNoTrackStations, back, sizeof back) && !std::memcmp(back, t, sizeof t) &&
         m_.write(stub_ + kNoTrackCount, &n, 4) && m_.read(stub_ + kNoTrackCount, &nb, 4) && nb == n;
}

bool NoTrackHook::install(const std::vector<uint64_t>& st, std::string* why) {
  uint8_t ours[8];
  if (!entryBytes(ours)) return say(why, "stub out of jump range"), false;
  if (st.size() > kNoTrackMax) return say(why, "too many stations"), false;
  const Entry e = entry();
  if (e == Entry::Unreadable) return say(why, "function entry unreadable"), false;
  if (e == Entry::Foreign) return say(why, "function entry holds someone else's bytes (another hook): left alone"), false;
  if (e == Entry::Ours && stubIsOurs()) return setStations(st) || (say(why, "table write failed"), false);
  if (e == Entry::Ours) return say(why, "entry jumps to our stub address, but the stub is not ours"), false;

  if (!stubIsOurs()) {  // fresh stub (keeps counters of an earlier run otherwise)
    uint8_t back[kStubSize];
    if (!m_.write(stub_, kNoTrack, kStubSize) || !m_.read(stub_, back, sizeof back) || std::memcmp(back, kNoTrack, kStubSize))
      return say(why, "stub write failed"), false;
  }
  const uint64_t resume = fn_ + 7;
  uint64_t rb = 0;
  if (!m_.write(stub_ + kNoTrackResume, &resume, 8) || !m_.read(stub_ + kNoTrackResume, &rb, 8) || rb != resume)
    return say(why, "stub resume write failed"), false;
  if (!setStations(st)) return say(why, "table write failed"), false;
  if (!m_.write(fn_, ours, 8)) return say(why, "entry write failed"), false;
  if (entry() != Entry::Ours) {
    m_.write(fn_, kOriginal, 8);
    return say(why, "entry did not read back as ours: original bytes written back"), false;
  }
  return true;
}

bool NoTrackHook::remove(std::string* why) {
  const Entry e = entry();
  if (e == Entry::Original) return true;
  if (e != Entry::Ours) return say(why, e == Entry::Foreign ? "entry is someone else's now: left alone" : "entry unreadable"), false;
  if (!m_.write(fn_, kOriginal, 8) || entry() != Entry::Original) return say(why, "restore write failed"), false;
  return true;
}

bool NoTrackHook::suppress(uint64_t station, bool on) {
  uint64_t first = 0;
  uint32_t count = 0;
  if (!station || entry() != Entry::Ours || !stubIsOurs() ||
      !m_.read(stub_ + kNoTrackStations, &first, 8) || first != station ||
      !m_.read(stub_ + kNoTrackCount, &count, 4) || count > 1)
    return false;
  const uint32_t want = on ? 1 : 0;
  if (count == want) return true;
  uint32_t back = 0;
  return entry() == Entry::Ours &&
         m_.read(stub_ + kNoTrackStations, &first, 8) && first == station &&
         m_.read(stub_ + kNoTrackCount, &back, 4) && back == count &&
         m_.write(stub_ + kNoTrackCount, &want, 4) &&
         m_.read(stub_ + kNoTrackCount, &back, 4) && back == want;
}

bool NoTrackHook::stats(Stats& s) {
  return m_.read(stub_ + kNoTrackCalls, &s.calls, 8) && m_.read(stub_ + kNoTrackNulls, &s.nulls, 8) &&
         m_.read(stub_ + kNoTrackCount, &s.count, 4);
}

}  // namespace sr
