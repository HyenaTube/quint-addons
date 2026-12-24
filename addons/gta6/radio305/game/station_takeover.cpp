// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "station_takeover.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "../platform/platform.hpp"
#include "game_memory.hpp"
#include "wheel_text.hpp"

namespace sr {

namespace {
constexpr uint8_t kHiddenBit = 0x10;    // asset+1: not on the wheel
constexpr uint64_t kAssetFlags = 0x1, kAssetOrder = 0xC, kAssetEffect = 0x2C;
constexpr unsigned kFieldMax = 80;       // bytes per text field

std::string clean(const std::string& in) { return wheelField(in, kFieldMax); }
}  // namespace

StationTakeover::StationTakeover(GameMemory& mem, const TakeoverAddrs& a, uint64_t block, uint32_t hash,
                                 const SongLineAddrs* songLine)
    : m_(mem), a_(a), block_(block), hash_(hash), hook_(mem, a.currentTrack, block + kOffStub) {
  want_ = format("Spotify", "", "");
  if (songLine) {
    songLine_.emplace(mem, *songLine, block);
    compact_ = fallback_ = want_;
  }
}

std::string StationTakeover::format(const std::string& channel, const std::string& title, const std::string& artist,
                                    const std::string& hint) {
  std::string s = clean(channel);
  if (s.empty()) s = "Spotify";
  for (const std::string& f : {clean(title), clean(artist)})
    if (!f.empty()) s += "~n~" + f;
  if (!hint.empty()) s += "~n~" + hint;  // right under the song (a hint starting with ~n~ adds a gap)
  return s;
}

void StationTakeover::setText(const std::string& channel, const std::string& title, const std::string& artist,
                              const std::string& hint) {
  want_ = format(channel, title, artist, hint);
  if (songLine_) {
    fallback_ = want_;
    compact_ = format(channel, "", "", hint);
    if (songLayout_) want_ = compact_;
    songLine_->setText(title, artist);
  }
}

bool StationTakeover::save() { return m_.write(block_ + kOffState, &s_, sizeof s_); }

bool StationTakeover::readMgr(Mgr& g) {
  if (!m_.read(a_.mgrGlobal, &g.ptr, 8) || !g.ptr || !m_.read(g.ptr + a_.count, &g.count, 4) ||
      !m_.read(g.ptr + a_.wheel, &g.wheel, 4) || !g.count || g.count > 512 || !g.wheel || g.wheel > g.count)
    return false;
  if (index_ >= 0 && uint32_t(index_) < g.count) {  // cheap: still where it was last time?
    uint64_t s = 0, asset = 0;
    uint32_t h = 0;
    if (m_.read(g.ptr + a_.list + uint64_t(index_) * 8, &s, 8) && s && m_.read(s + a_.asset, &asset, 8) && asset &&
        m_.read(asset + 8, &h, 4) && h == hash_) {
      g.index = index_, g.station = s, g.asset = asset;
      return true;
    }
  }
  std::vector<uint64_t> list(g.count);
  if (!m_.read(g.ptr + a_.list, list.data(), 8 * size_t(g.count))) return false;
  for (uint32_t i = 0; i < g.count; ++i) {
    uint64_t asset = 0;
    uint32_t h = 0;
    if (list[i] && m_.read(list[i] + a_.asset, &asset, 8) && asset && m_.read(asset + 8, &h, 4) && h == hash_) {
      g.index = int(i), g.station = list[i], g.asset = asset;
      return true;
    }
  }
  return false;
}

bool StationTakeover::wheelOpen(uint64_t mgr) {
  uint32_t n = 1;  // unreadable = treat as open
  m_.read(mgr + a_.callbacks + 0x14, &n, 4);  // the callback list {u32 cap, u32 count, u64 entries} at +0x10
  return n != 0;
}

bool StationTakeover::unlock(const Mgr& g) {
  if (wheelOpen(g.ptr)) return wait("waiting for the radio wheel to close (to unlock the station)"), false;
  std::vector<uint64_t> list(g.count);
  if (!m_.read(g.ptr + a_.list, list.data(), 8 * size_t(g.count))) return false;
  uint32_t maxOrder = 0;
  for (uint32_t i = 0; i < g.wheel; ++i) {
    uint64_t a = 0;
    uint32_t o = 0;
    if (list[i] && m_.read(list[i] + a_.asset, &a, 8) && a && m_.read(a + kAssetOrder, &o, 4)) maxOrder = std::max(maxOrder, o);
  }
  uint8_t flags = 0;
  uint32_t order = 0, effect = 0;
  if (!m_.read(g.asset + kAssetFlags, &flags, 1) || !m_.read(g.asset + kAssetOrder, &order, 4) ||
      !m_.read(g.asset + kAssetEffect, &effect, 4))
    return false;
  // Saved first: a crash halfway through can still be undone by the next run.
  s_.unlocked = 1, s_.origIndex = uint32_t(g.index), s_.wheelAfter = g.wheel + 1;
  s_.origFlags = flags, s_.origOrder = order, s_.origEffect = effect;
  if (!save()) return false;
  if (!(flags & kHiddenBit))
    logf("takeover: station %08x isn't flagged hidden (asset+1 %02x): moving it onto the wheel anyway (unproven)", hash_, flags);
  // the asset first (harmless on its own), then the list, then the count the wheel reads
  const uint8_t nf = uint8_t(flags & ~kHiddenBit);
  const uint32_t no = maxOrder + 1000, ne = 0xFFFFFFFFu, nw = g.wheel + 1;
  bool ok = m_.write(g.asset + kAssetFlags, &nf, 1) && m_.write(g.asset + kAssetOrder, &no, 4) &&
            m_.write(g.asset + kAssetEffect, &ne, 4);
  for (int i = g.index; ok && i > int(g.wheel); --i) ok = m_.write(g.ptr + a_.list + uint64_t(i) * 8, &list[size_t(i - 1)], 8);
  ok = ok && m_.write(g.ptr + a_.list + uint64_t(g.wheel) * 8, &g.station, 8) && m_.write(g.ptr + a_.wheel, &nw, 4);
  logf("takeover: station %08x unlocked %s: list index %d -> %u, wheel %u -> %u, order %u -> %u", hash_, ok ? "ok" : "FAILED",
       g.index, g.wheel, g.wheel, nw, order, no);
  return ok;
}

bool StationTakeover::undoUnlock(const Mgr& g) {
  const uint32_t w = s_.wheelAfter - 1;
  uint64_t at = 0;
  if (g.wheel != s_.wheelAfter || !m_.read(g.ptr + a_.list + uint64_t(w) * 8, &at, 8) || at != g.station ||
      s_.origIndex < w || s_.origIndex >= g.count) {
    logf("takeover: the station list changed since the unlock (wheel %u, expected %u): left as it is", g.wheel, s_.wheelAfter);
    return false;
  }
  std::vector<uint64_t> list(g.count);
  if (!m_.read(g.ptr + a_.list, list.data(), 8 * size_t(g.count))) return false;
  // the count first: the station leaves the wheel before anything moves
  bool ok = m_.write(g.ptr + a_.wheel, &w, 4);
  for (uint32_t i = w; ok && i < s_.origIndex; ++i) ok = m_.write(g.ptr + a_.list + uint64_t(i) * 8, &list[i + 1], 8);
  ok = ok && m_.write(g.ptr + a_.list + uint64_t(s_.origIndex) * 8, &g.station, 8) &&
       m_.write(g.asset + kAssetFlags, &s_.origFlags, 1) && m_.write(g.asset + kAssetOrder, &s_.origOrder, 4) &&
       m_.write(g.asset + kAssetEffect, &s_.origEffect, 4);
  logf("takeover: station back off the wheel %s (list index %u, wheel %u)", ok ? "ok" : "FAILED", s_.origIndex, w);
  return ok;
}

// Records newly found text objects of the station (with their original strings).
void StationTakeover::adopt(const std::vector<uint64_t>& objs) {
  for (uint64_t obj : objs) {
    uint64_t f[2] = {};
    if (!m_.read(obj, f, sizeof f) || f[0] != a_.textVtable) continue;
    unsigned i = 0;
    while (i < s_.nText && s_.textObj[i] != obj) ++i;
    if (i < s_.nText || s_.nText == kMaxTextObjects) continue;
    s_.textObj[i] = obj;
    s_.textOrig[i] = (f[1] == buf(0) || f[1] == buf(1)) ? 0 : f[1];  // 0 = unknown (never written back)
    ++s_.nText;
    save();
    logf("takeover: station name text object %#llx (was %#llx)", (unsigned long long)obj, (unsigned long long)f[1]);
  }
}

// Points every known text object at our current buffer (once it holds text). An object that is
// no longer a text object (the game freed it) is dropped and the lookup runs again.
void StationTakeover::pointAll() {
  if (shown_.empty()) return;
  const uint64_t ours = buf(s_.active);
  for (unsigned i = 0; i < s_.nText;) {
    uint64_t f[2] = {};
    if (!m_.read(s_.textObj[i], f, sizeof f) || f[0] != a_.textVtable) {
      logf("takeover: text object %#llx is gone: looking the name up again", (unsigned long long)s_.textObj[i]);
      s_.textObj[i] = s_.textObj[s_.nText - 1], s_.textOrig[i] = s_.textOrig[s_.nText - 1];
      --s_.nText;
      save();
      nextScan_ = 0;
      continue;
    }
    if (f[1] != ours) {
      if (f[1] != buf(0) && f[1] != buf(1)) {  // the game put a string back: that is the original now
        s_.textOrig[i] = f[1];
        save();
        logf("takeover: the game reset text object %#llx: pointing it at our text again", (unsigned long long)s_.textObj[i]);
      }
      m_.write(s_.textObj[i] + 8, &ours, 8);
    }
    ++i;
  }
}

bool StationTakeover::writeText() {
  const uint8_t spare = uint8_t(1 - s_.active);
  std::string t = want_.substr(0, kTextMax - 1);
  if (!m_.write(buf(spare), t.c_str(), t.size() + 1)) return false;
  const uint64_t p = buf(spare);
  for (unsigned i = 0; i < s_.nText; ++i) {
    uint64_t vt = 0;
    if (m_.read(s_.textObj[i], &vt, 8) && vt == a_.textVtable) m_.write(s_.textObj[i] + 8, &p, 8);
  }
  // An open wheel keeps the char* it read when it opened (live 2026-12-10: the song changed only
  // after reopening), but reads the string itself every frame (radio-probe `nameupdate`): so the
  // old buffer gets the new text too. A reader can never run off it: byte kTextMax-1 is always 0.
  m_.write(buf(s_.active), t.c_str(), t.size() + 1);
  {
    uint64_t now = 0;
    const bool rd = s_.nText && m_.read(s_.textObj[0] + 8, &now, 8);
    logf("takeover: text written to both buffers (now %#llx%s): \"%.60s\"", (unsigned long long)(rd ? now : 0),
         rd && now == p ? "" : ", NOT our pointer", t.c_str());
  }
  s_.active = spare;
  save();
  shown_ = want_;
  return true;
}

StationTakeover::Status StationTakeover::step(double now) {
  const Status status = stepStation(now);
  if (!songLine_) return status;
  songChanged_ = false;
  if (status == Status::Active) songChanged_ = songLine_->step(now, st_, hook_);
  else if (songLine_->ours()) {
    hook_.suppress(st_, true);
    songLine_->restore();
  }
  const bool showLine = status == Status::Active && songLine_->ours();
  if (showLine != songLayout_) {
    songLayout_ = showLine;
    want_ = showLine ? compact_ : fallback_;
    if (status == Status::Active && want_ != shown_ && s_.nText) writeText();
    songChanged_ = true;
    logf("takeover: song line %s", showLine ? "active" : "back to name text");
  }
  return status;
}

StationTakeover::Status StationTakeover::stepStation(double now) {
  if (aside_) return Status::SteppedAside;
  if (active_ && want_ != shown_ && s_.nText) writeText();  // new song: no need to wait for the check
  if (!releasing_ && scan_.running() && scan_.step(m_, kScanSlice)) {  // the text lookup, a slice per call
    adopt(scan_.found());
    if (s_.nText && want_ != shown_) writeText();
    pointAll();
  }
  if (now < next_) return releasing_ ? Status::SteppedAside : active_ ? Status::Active : Status::Waiting;
  next_ = now + 1;
  if (!loaded_) {  // state an earlier run left in our block (this game session)
    Saved prev{};
    if (m_.read(block_ + kOffState, &prev, sizeof prev) && !std::memcmp(prev.magic, "TKOV", 4) && prev.hash == hash_) {
      s_ = prev;
      logf("takeover: found an earlier run's state (unlocked %u, %u text object(s)): continuing from it", s_.unlocked, s_.nText);
    }
    loaded_ = true;
    if (songLine_) songLine_->restore();
    else SongLine::recoverWhileDisabled(m_, block_, a_.textVtable);
  }
  Mgr g;
  if (!readMgr(g)) return active_ = false, wait("radio not loaded (station not in the list yet)"), Status::Waiting;
  if (s_.station && s_.station != g.station) {  // the radio was rebuilt: the old objects are gone
    logf("takeover: the station object changed (%#llx -> %#llx): starting over", (unsigned long long)s_.station,
         (unsigned long long)g.station);
    s_ = Saved{};
    shown_.clear();
    active_ = false;
    if (songLine_) songLine_->restore();
  }
  index_ = g.index;
  if (!s_.station) {
    std::memcpy(s_.magic, "TKOV", 4);
    s_.hash = hash_, s_.station = g.station;
    save();
  }
  st_ = g.station;

  // 1. Is someone else (VI-Patch) managing the radio's song line? Then the station is theirs.
  const NoTrackHook::Entry e = hook_.entry();
  if (e == NoTrackHook::Entry::Foreign) {
    if (!release(g)) return wait("another mod took the station's song line: the unlock goes back once the radio wheel closes"), Status::SteppedAside;
    aside_ = true;
    return wait("another mod manages the station (VI-Patch?)"), Status::SteppedAside;
  }
  if (releasing_) {  // its hook went again before we were done: the station is ours as before
    logf("takeover: the other mod's hook is gone: taking the station again");
    releasing_ = false;
  }
  if (e == NoTrackHook::Entry::Unreadable) return wait("now-playing function unreadable"), Status::Waiting;
  // 2. on the wheel
  if (g.index >= int(g.wheel) && !unlock(g)) return active_ = false, Status::Waiting;
  // 3. no game song under our text
  std::string why;
  if (e != NoTrackHook::Entry::Ours || !active_) {
    if (!hook_.install({g.station}, &why)) {
      logf("takeover: no-track hook: %s", why.c_str());
      return wait("no-track hook failed"), Status::Waiting;
    }
    if (e != NoTrackHook::Entry::Ours) logf("takeover: no-track hook on for station %#llx", (unsigned long long)g.station);
  }
  // 4. our text: the lookup (in slices, above) at start, now and then, and when an object went
  if (!scan_.running() && now >= nextScan_) nextScan_ = now + (scan_.begin(m_, a_.text, hash_) ? kRescanS : 5);
  if (!s_.nText) return wait("looking up the station's name text"), Status::Waiting;
  if (want_ != shown_) writeText();
  pointAll();
  if (!s_.nText) return wait("looking up the station's name text"), Status::Waiting;
  if (!active_) logf("takeover: station %08x is ours: \"%s\"", hash_, shown_.c_str());
  active_ = true;
  why_ = nullptr;
  return Status::Active;
}

int StationTakeover::restoreText() {
  int back = 0;
  for (unsigned i = 0; i < s_.nText; ++i) {
    uint64_t p = 0;
    if (s_.textOrig[i] && m_.read(s_.textObj[i] + 8, &p, 8) && (p == buf(0) || p == buf(1)) &&
        m_.write(s_.textObj[i] + 8, &s_.textOrig[i], 8))
      ++back;
  }
  return back;
}

// Another mod's hook at the entry. Nothing of ours in the game (the usual case: it was there
// first): nothing to do. Else (it came mid-session, or an earlier run of ours left state): our
// text off the station now; no more writes from step(); the unlock undone when the wheel is shut.
bool StationTakeover::release(const Mgr& g) {
  const bool songRestored = !songLine_ || songLine_->restore();
  if (!releasing_) {
    releasing_ = true, active_ = false;
    if (!s_.nText && !s_.unlocked) {
      logf("takeover: another mod hooks the game's now-playing function (VI-Patch?): standing aside, nothing written");
      return songRestored;
    }
    const int back = restoreText();
    logf("takeover: another mod hooked the game's now-playing function (VI-Patch?) while the station was ours: "
         "standing aside; name text back on %d of %u object(s), the hook is theirs now",
         back, s_.nText);
  }
  if (!songRestored) return false;
  if (s_.unlocked) {
    if (wheelOpen(g.ptr)) return false;  // (the next step() looks again)
    undoUnlock(g);  // (leaves the list alone if it changed since)
  }
  s_ = Saved{};
  save();
  shown_.clear();
  return true;
}

void StationTakeover::undo(double wheelWaitS, const std::function<void(double)>& sleepFor) {
  if (aside_ || !loaded_) return;
  if (songLine_) {
    hook_.suppress(st_, true);
    if (!songLine_->restore()) logf("takeover: song line restore incomplete; recovery state kept");
    songLayout_ = false;
  }
  const int back = restoreText();
  std::string why;
  const char* hook = "was not on";
  if (hook_.entry() == NoTrackHook::Entry::Ours) hook = hook_.remove(&why) ? "removed" : "could not be removed: ";
  logf("takeover: name text back on %d of %u object(s); no-track hook %s%s", back, s_.nText, hook, why.c_str());
  if (s_.unlocked) {
    Mgr g;
    bool open = true;
    for (double t = 0; t < wheelWaitS && readMgr(g) && (open = wheelOpen(g.ptr)); t += 0.1) sleepFor(0.1);
    if (!readMgr(g) || g.station != s_.station) logf("takeover: station gone: unlock not undone");
    else if (open && wheelOpen(g.ptr)) logf("takeover: the radio wheel stays open: the station stays on it (playing its own music)");
    else undoUnlock(g);
  }
  s_ = Saved{};
  save();
  active_ = false, shown_.clear();
}

}  // namespace sr
