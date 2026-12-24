// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "native_sink.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>

#include "../art/bc7.hpp"
#include "../art/cover_art.hpp"
#include "../game/mixer/mixer_bin.h"
#include "../platform/platform.hpp"

namespace sr {

namespace {

// = struct St in src/game/mixer/mixer.c
struct MixerState {
  uint64_t old, mixer, engine;
  uint32_t poolOff, tickOff, target, wpos, rpos, lastTick;
  float gain;
  uint32_t calls, hits, ticks, under, enabled;
  uint64_t owner;  // at +0x48 (natural alignment, as in mixer.c)
  uint32_t ownerTick, silenced, switches;
  uint32_t jobSeq;  // +0x5C: copy jobs (the wheel icon), see mixer.c
  uint64_t jobSrc, jobDst, jobSlot, jobTex;
  uint32_t jobLen, jobDone, jobOk, jobRefused, jobBusy;
  float lastL, lastR;  // +0x94: the fade-out's start
  uint32_t quiet;      // +0x9C
};
static_assert(offsetof(MixerState, quiet) == 0x9C && offsetof(MixerState, wpos) == 0x24 && offsetof(MixerState, rpos) == 0x28 &&
                  offsetof(MixerState, gain) == 0x30 && offsetof(MixerState, enabled) == 0x44 &&
                  offsetof(MixerState, owner) == 0x48 && offsetof(MixerState, switches) == 0x58 &&
                  offsetof(MixerState, jobSeq) == 0x5C && offsetof(MixerState, jobSrc) == 0x60 &&
                  offsetof(MixerState, jobLen) == 0x80 && offsetof(MixerState, jobBusy) == 0x90,
              "MixerState must match mixer.c");
static_assert(SongLine::kOffState + 0x100 <= StationIcon::kOffState);

double steadyNow() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

void NativeSink::sleepS(double s) { mapper_.sleep(s); }

// Picks the signature table for the running game: the first whose live checks match. Tables
// without checks require an explicit opt-in. A table whose checks fail is never used.
bool NativeSink::chooseSigs() {
  if (!sigsOrigin_.empty()) return true;
  if (sigsRefused_) return false;
  const SigTable* unchecked = nullptr;
  std::string others;
  for (const auto& t : tables_) {
    const auto v = t.values.verify(mem_, kModuleBase);
    using K = SigValues::Verdict::Kind;
    if (v.kind == K::Unreadable) return false;  // the game isn't readable yet: decide later
    if (v.kind == K::Match) {
      if (!others.empty()) logf("native: signatures:%s", others.c_str());
      logf("native: signatures: %s (%d of %d live checks match)", t.origin.c_str(), v.matched, v.total);
      sigs_ = t.values;
      sigsOrigin_ = t.origin;
      return true;
    }
    if (v.kind == K::NoChecks) {
      if (allowUnchecked_ && !unchecked && t.values.size()) unchecked = &t;
      if (!allowUnchecked_) logf("native: signatures: %s skipped (no live checks)", t.origin.c_str());
      continue;
    }
    char b[160];
    std::snprintf(b, sizeof b, " %s is for another game version (%d of %d live checks match);", t.origin.c_str(),
                  v.matched, v.total);
    others += b;
  }
  if (!others.empty()) logf("native: signatures:%s", others.c_str());
  if (unchecked) {
    logf("native: signatures: %s has no live checks: using it because sigs_unchecked=1", unchecked->origin.c_str());
    sigs_ = unchecked->values;
    sigsOrigin_ = unchecked->origin;
    return true;
  }
  logf("native: no signature table fits this game version: not installing (built for %s; a gta6-sigs.txt from "
       "sigscan export adds another version)", builtinSigsName());
  notify(std::string("Quint: this GTA VI version isn't supported (built for ") + builtinSigsName() + ")");
  sigsRefused_ = true;
  return false;
}

bool NativeSink::resolve() {
  if (resolved_) return true;
  if (!chooseSigs()) return false;
  const struct {
    const char* n;
    uint64_t* v;
  } need[] = {{"wave_player_vtable", &a_.vt}, {"wave_player_generate", &a_.gen}, {"mixer", &a_.mixer},
              {"mixer.pool", &a_.pool},       {"audio_engine", &a_.engine},     {"audio_engine.tick", &a_.tick},
              {"radio_mgr", &a_.mgr},         {"radio_mgr.count", &a_.count},   {"radio_mgr.list", &a_.list},
              {"station.asset", &a_.asset},   {"image.bss_end", &a_.bssEnd},    {"import.sceKernelMprotect", &a_.gotMprot},
              {"import.__error", &a_.gotErr}};
  for (const auto& x : need)
    if (!sigs_.get(x.n, *x.v)) {
      logf("native: signature value '%s' missing (gta6-sigs.txt from sigscan export)", x.n);
      return false;
    }
  if (takeover_) {
    const struct {
      const char* n;
      uint64_t* v;
    } tk[] = {{"radio_mgr.wheel", &a_.wheel},          {"radio_mgr.callbacks", &a_.callbacks},
              {"station_current_track", &a_.currentTrack}, {"text_store.count", &a_.tCount},
              {"text_store.bitmap", &a_.tBitmap},      {"text_store.pool", &a_.tPool},
              {"text_store.stride", &a_.tStride},      {"pad0", &a_.pad0},
              {"pad.held", &a_.padHeld},               {"callback_vtable", &a_.cbVtable},
              {"radio_mgr.tuned", &a_.tuned},           {"text_object_vtable", &a_.textVtable}};
    for (const auto& x : tk)
      if (!sigs_.get(x.n, *x.v)) {
        logf("native: signature value '%s' missing (the station takeover needs a newer gta6-sigs.txt)", x.n);
        return false;
      }
    if (songLineOn_ && !loadTrackInfoAddrs(songLineAddrs_.track, kModuleBase, [this](const char* key, uint64_t& value) {
          if (sigs_.get(key, value)) return true;
          logf("native: signature value '%s' missing: song_line disabled (refresh gta6-sigs.txt)", key);
          return false;
        }))
      songLineOn_ = false;
    if (iconOn_) {
      const struct {
        const char* n;
        uint64_t* v;
      } ic[] = {{"radio_mgr.ui", &a_.ui},           {"radio_mgr.ui_count", &a_.uiCount}, {"icon_index.buckets", &a_.iconBuckets},
                {"icon_index.counts", &a_.iconCounts}, {"icon_index.pages", &a_.iconPages}, {"icon_slots", &a_.iconSlots},
                {"icon_texture_vtable", &a_.iconVt}};
      for (const auto& x : ic)
        if (iconOn_ && !sigs_.get(x.n, *x.v)) {
          logf("native: signature value '%s' missing: no album art on the wheel icon", x.n);
          iconOn_ = false;
        }
    }
    if (liveLabel_ != WheelRefresh::Mode::Off && !sigs_.get("script_events", a_.events)) {
      logf("native: signature value 'script_events' missing: no live label (the wheel shows a new song when reopened)");
      liveLabel_ = WheelRefresh::Mode::Off;
    }
  }
  // Each window must fit wholly inside its padding: the bss tail page after the bss end, or (only
  // for the audited image, cross-checked by its GOT entries and a checked signature file) the
  // RELRO segment's page padding.
  gaps_.clear();
  sharedGaps_ = 0;
  for (int i = 0; i < kGapChoices; ++i) {
    const uint64_t gap = gapFor(a_.bssEnd, i);
    if (!gap || gap > UINT64_MAX - kModuleBase - 0x100) continue;
    const bool tail = i < kBssGapChoices;
    if (!tail && (!sigs_.checks() || a_.gotMprot != kAuditedGotMprotect || a_.gotErr != kAuditedGotError)) continue;
    const uint64_t lo = tail ? a_.bssEnd : kRelroFileEnd;
    const uint64_t hi = tail ? (a_.bssEnd + 0x3FFF) & ~0x3FFFull : kRelroMapEnd;
    if (gap < lo || gap + 0x100 > hi) continue;
    gaps_.push_back(kModuleBase + gap);
    if (tail) ++sharedGaps_;
  }
  if (gaps_.empty()) {
    logf("native: no room for a bootstrap window (bss end %#llx)", (unsigned long long)a_.bssEnd);
    return false;
  }
  return resolved_ = true;
}

// The target station's sound id (station +0x8), from the radio manager's station list.
int NativeSink::targetSoundId() {
  uint64_t mgr = 0;
  uint32_t count = 0;
  if (!mem_.read(kModuleBase + a_.mgr, &mgr, 8) || !mgr || !mem_.read(mgr + a_.count, &count, 4) || !count ||
      count > 512)
    return -1;
  std::vector<uint64_t> list(count);
  if (!mem_.read(mgr + a_.list, list.data(), 8 * size_t(count))) return -1;
  for (uint64_t st : list) {
    uint64_t asset = 0;
    uint32_t hash = 0;
    uint16_t id = 0;
    if (st && mem_.read(st + a_.asset, &asset, 8) && asset && mem_.read(asset + 8, &hash, 4) && hash == hash_ &&
        mem_.read(st + 8, &id, 2))
      return id;
  }
  return -1;
}

bool NativeSink::isOurBlock(uint64_t b) {
  uint64_t tag[2] = {};
  if (mem_.read(b + kOffTag, tag, sizeof tag) && !std::memcmp(tag, kTag, 8) && tag[1] == b) return true;
  uint64_t mixer = 0, engine = 0;  // a block from before the tag: our mixer's state names the game's mixer
  return mem_.read(b + kOffState + offsetof(MixerState, mixer), &mixer, 8) &&
         mem_.read(b + kOffState + offsetof(MixerState, engine), &engine, 8) && mixer == kModuleBase + a_.mixer &&
         engine == kModuleBase + a_.engine;
}

bool NativeSink::install(double now) {
  if (!resolve()) return false;
  auto why = [&](const char* r) {  // each reason once, until it changes
    if (lastWhy_ != r) logf("native: not installed yet: %s", r);
    lastWhy_ = r;
    return false;
  };
  const int target = targetSoundId();
  if (target < 0) return why("radio not loaded (our station isn't in the list yet)");
  // 0xFFFF = no sound id yet (the station is listed before it's set up, e.g. early in a game start:
  // live 2026-12-10, our mixer then caught ~140 unrelated players a tick and silenced them).
  if (target == 0xFFFF) return why("our station has no sound id yet (the radio is still loading)");
  const uint64_t slotVa = kModuleBase + a_.vt;
  std::vector<uint64_t> blocks;
  for (int i = 0; i < kBlockChoices; ++i) blocks.push_back(kModuleBase + blockFor(a_.bssEnd, i));
  uint64_t old = 0;
  if (!mem_.read(slotVa, &old, 8) || !old) return why("wave player slot 0 unreadable");
  // Our mixer from an earlier run still installed (the payload died before uninstalling): take
  // it out of the chain first, so its block is never rewritten while the game runs it.
  if (std::find(blocks.begin(), blocks.end(), old) != blocks.end() && isOurBlock(old)) {
    uint64_t prev = 0;
    if (!mem_.read(old + kOffState + offsetof(MixerState, old), &prev, 8) || !prev)
      return why("slot 0 holds our block but its chain pointer is unreadable");
    logf("native: an earlier mixer is still installed: unhooking it (chained to %#llx)", (unsigned long long)prev);
    mem_.write(slotVa, &prev, 8);
    sleepS(1);
    old = prev;
  }
  const bool isGen = old == kModuleBase + a_.gen;
  if (!isGen && !(old >= kModuleBase && old < kModuleBase + 0x10000000) && old < 0x100000000ull) {
    logf("native: wave player slot 0 holds %#llx: unexpected, not installing", (unsigned long long)old);
    nextTry_ = now + 30;
    return false;
  }
  lastWhy_ = nullptr;

  BlockSpec spec;
  spec.slot = slotVa;
  spec.gaps = gaps_;
  spec.sharedGaps = sharedGaps_;
  spec.blocks = blocks;
  spec.ours = [this](uint64_t b) { return isOurBlock(b); };
  spec.size = kBlockSize;
  spec.gotMprotect = kModuleBase + a_.gotMprot;
  spec.gotError = kModuleBase + a_.gotErr;
  const uint64_t block = mapper_.map(spec);
  if (!block) {
    const std::string why = mapper_.why() ? mapper_.why() : "?";
    if (lastMapWhy_ != why)  // each reason once, until it changes
      logf("native: no block in the game: %s%s", why.c_str(), mapper_.retryable() ? " (retrying)" : "");
    lastMapWhy_ = why;
    nextTry_ = now + (mapper_.retryable() ? 10 : 300);
    return false;
  }
  lastMapWhy_.clear();
  if (mapper_.reused()) logf("native: reusing our block at %#llx", (unsigned long long)block);
  {  // our mark (also on a block from before the tag)
    uint64_t tag[2] = {0, block};
    std::memcpy(tag, kTag, 8);
    mem_.write(block + kOffTag, tag, sizeof tag);
  }

  // A reused block that something still calls: another mod's hook (started after an earlier run
  // of ours) took our mixer as its "original". Installing in front of it would make
  // the two call each other forever. Stay behind it: refresh the mixer in place, slot untouched.
  if (mapper_.reused()) {
    uint32_t c0 = 0, c1 = 0;
    mem_.read(block + kOffState + offsetof(MixerState, calls), &c0, 4);
    sleepS(0.3);
    mem_.read(block + kOffState + offsetof(MixerState, calls), &c1, 4);
    if (c1 != c0) {
      std::vector<uint8_t> head(sizeof kMixer);
      uint64_t chain = 0;
      if (!mem_.read(block, head.data(), head.size()) || std::memcmp(head.data(), kMixer, sizeof kMixer) ||
          !mem_.read(block + kOffState + offsetof(MixerState, old), &chain, 8) || !chain) {
        logf("native: an older mixer in our block is still called by %#llx: not touching it (restart the game)",
             (unsigned long long)old);
        nextTry_ = now + 300;
        return false;
      }
      const uint32_t tgt = uint32_t(target), on = 1;
      const float g = float(volume_.load()) / 100.0f / 32768.0f;
      const uint64_t mixerVa = kModuleBase + a_.mixer, engineVa = kModuleBase + a_.engine;
      uint32_t rpos = 0;
      mem_.read(block + kOffState + offsetof(MixerState, rpos), &rpos, 4);
      mem_.write(block + kOffState + offsetof(MixerState, mixer), &mixerVa, 8);
      mem_.write(block + kOffState + offsetof(MixerState, engine), &engineVa, 8);
      mem_.write(block + kOffState + offsetof(MixerState, target), &tgt, 4);
      mem_.write(block + kOffState + offsetof(MixerState, gain), &g, 4);
      mem_.write(block + kOffState + offsetof(MixerState, wpos), &rpos, 4);  // empty ring
      mem_.write(block + kOffState + offsetof(MixerState, enabled), &on, 4);
      block_ = block, old_ = chain, pid_ = mem_.pid(), target_ = target;
      w_ = rpos, airSeen_ = false, airT_ = -10, gainDirty_ = false;
      lastCalls_ = c1, lastTick_ = 0, behind_ = true, nextCheck_ = 0;
      statTicks_ = statHits_ = statUnder_ = statSil_ = statSw_ = 0;
      seenFlushGen_ = pipe_ ? pipe_->flushGeneration() : 0;
      logf("native: our mixer is still called by %#llx (it chained to us): staying behind it, station sound id %d",
           (unsigned long long)old, target);
      return true;
    }
  }

  std::vector<uint8_t> back(sizeof kMixer);
  MixerState st{};
  st.old = old;
  st.mixer = kModuleBase + a_.mixer;
  st.engine = kModuleBase + a_.engine;
  st.poolOff = uint32_t(a_.pool);
  st.tickOff = uint32_t(a_.tick);
  st.target = uint32_t(target);
  st.gain = float(volume_.load()) / 100.0f / 32768.0f;
  st.enabled = 1;
  MixerState chk{};
  if (!mem_.write(block, kMixer, sizeof kMixer) || !mem_.read(block, back.data(), back.size()) ||
      std::memcmp(back.data(), kMixer, sizeof kMixer) || !mem_.write(block + kOffState, &st, sizeof st) ||
      !mem_.read(block + kOffState, &chk, sizeof chk) || std::memcmp(&chk, &st, sizeof st)) {
    logf("native: writing the mixer failed");
    nextTry_ = now + 10;
    return false;
  }
  // One live write: the game picks it up on its next call. No stop needed for 8 aligned bytes.
  uint64_t now8 = 0;
  if (!mem_.write(slotVa, &block, 8) || !mem_.read(slotVa, &now8, 8) || now8 != block) {
    logf("native: installing the mixer failed (slot holds %#llx)", (unsigned long long)now8);
    if (now8 == block) mem_.write(slotVa, &old, 8);
    nextTry_ = now + 10;
    return false;
  }
  block_ = block, old_ = old, pid_ = mem_.pid(), target_ = target;
  w_ = 0, airSeen_ = false, airT_ = -10, gainDirty_ = false;
  lastCalls_ = 0, lastTick_ = 0, behind_ = false, nextCheck_ = 0;
  statTicks_ = statHits_ = statUnder_ = statSil_ = statSw_ = 0;  // a new block counts from 0
  seenFlushGen_ = pipe_ ? pipe_->flushGeneration() : 0;
  logf("native: mixer installed at %#llx (station sound id %d, chained to %#llx%s)", (unsigned long long)block, target,
       (unsigned long long)old, isGen ? ": GenerateFrame" : ": another mod's hook");
  return true;
}

void NativeSink::setChannel(const std::string& name) {
  std::lock_guard<std::mutex> l(textMu_);
  channel_ = name;
  ++textGen_;
}

void NativeSink::onNowPlaying(const NowPlaying& np) {
  std::lock_guard<std::mutex> l(textMu_);
  title_ = np.title, artist_ = np.artist;
  ++textGen_;
}

// The station takeover, once our block is in the game: made per game session, stepped from
// the sink thread (it throttles its own checks; a new song goes out at once).
void NativeSink::stepTakeover(double now) {
  if (!tk_) {
    TakeoverAddrs t;
    t.mgrGlobal = kModuleBase + a_.mgr;
    t.count = uint32_t(a_.count), t.list = uint32_t(a_.list), t.wheel = uint32_t(a_.wheel);
    t.callbacks = uint32_t(a_.callbacks), t.asset = uint32_t(a_.asset);
    t.currentTrack = kModuleBase + a_.currentTrack;
    t.textVtable = kModuleBase + a_.textVtable;
    t.text = {kModuleBase + a_.tCount, kModuleBase + a_.tBitmap, kModuleBase + a_.tPool, kModuleBase + a_.tStride};
    if (songLineOn_) {
      songLineAddrs_.mgrGlobal = t.mgrGlobal;
      songLineAddrs_.tuned = a_.tuned;
      songLineAddrs_.textVtable = t.textVtable;
      songLineAddrs_.text = t.text;
    }
    tk_ = std::make_unique<StationTakeover>(mem_, t, block_, hash_, songLineOn_ ? &songLineAddrs_ : nullptr);
    tkTextGen_ = 0, tkWhy_ = nullptr;
    wr_.reset();
    icon_.reset();
    if (liveLabel_ != WheelRefresh::Mode::Off)
      wr_ = std::make_unique<WheelRefresh>(
          mem_, WheelRefresh::Addrs{kModuleBase + a_.events, kModuleBase + a_.mgr, uint32_t(a_.list), uint32_t(a_.wheel)},
          liveLabel_);
  }
  {
    std::lock_guard<std::mutex> l(textMu_);
    // a change goes out once it has held for 0.1 s: a channel switch sets the name, then the song
    // (one write, never "new channel / old song")
    if (tkTextGen_ != textGen_ && pendGen_ != textGen_) pendGen_ = textGen_, pendSince_ = now;
    if (tkTextGen_ != textGen_ && now - pendSince_ >= 0.1) {
      // the trigger hint with the game's own glyphs (only when we handle the triggers)
      std::string hint;
      if (onInput_ && hint_)
        hint = !skippable_                                     ? (channels_ > 1 ? kHintInputOnly : "")
               : channels_ > 1                                 ? kHintInputs
                                                               : kHintSkip;
      tk_->setText(channel_, title_, artist_, hint);
      tkTextGen_ = textGen_;
      if (wr_) wr_->request();  // the open wheel keeps its label until told to rebuild it
    }
  }
  const StationTakeover::Status was = tkStatus_;
  tkStatus_ = tk_->step(now);
  if (wr_ && tk_->songLineChanged()) wr_->request();
  if (tkStatus_ == StationTakeover::Status::SteppedAside && was != tkStatus_ && icon_) {
    icon_->restore();  // another mod took the station: its own icon back too (one 64 KB write)
    icon_.reset();
  }
  if (tk_->why() != tkWhy_ && tk_->why()) logf("native: station takeover: %s", tk_->why());
  tkWhy_ = tk_->why();
}

// The radio wheel is open (its script's station callback is registered: count > 0 and an entry
// of the callback class; none for the weapon wheel, phone, map or pause menu) and our station is
// the one tuned / highlighted in it.
bool NativeSink::wheelOnOurs() {
  uint64_t mgr = 0, arr = 0, tuned = 0;
  uint32_t count = 0;
  if (!tk_ || !tk_->station() || !mem_.read(kModuleBase + a_.mgr, &mgr, 8) || !mgr ||
      !mem_.read(mgr + a_.callbacks + 0x14, &count, 4) || !count || count > 16 ||
      !mem_.read(mgr + a_.callbacks + 0x18, &arr, 8) || !arr)
    return false;
  uint64_t ent[4] = {};
  const uint32_t n = std::min<uint32_t>(count, 4);
  if (!mem_.read(arr, ent, 8 * size_t(n))) return false;
  bool open = false;
  for (uint32_t i = 0; i < n && !open; ++i) {
    uint64_t vt = 0;
    open = ent[i] && mem_.read(ent[i], &vt, 8) && vt == kModuleBase + a_.cbVtable;
  }
  return open && mem_.read(mgr + a_.tuned, &tuned, 8) && tuned == tk_->station();
}

// Every 20 ms with the station ours: the wheel state, and the pad only while it matters.
void NativeSink::pollInput(double now) {
  if (!onInput_ || now < nextPoll_) return;
  nextPoll_ = now + (wasOpen_ || gesture_.active() ? 0.01 : 0.02);  // every loop while the wheel is open
  const bool open = tkStatus_ == StationTakeover::Status::Active && wheelOnOurs();
  if (open != wasOpen_) logf("native: radio wheel %s on our station", open ? "open" : "closed");
  wasOpen_ = open;
  uint32_t held = 0;
  if (open || gesture_.active()) mem_.read(kModuleBase + a_.pad0 + a_.padHeld, &held, 4);
  if (wr_) wr_->step(now, open, tk_ ? tk_->station() : 0, held);
  if (!open && !gesture_.active()) {
    gesture_.feed(int64_t(now * 1000), false, 0);
    return;
  }
  const TriggerGesture::Event e = gesture_.feed(int64_t(now * 1000), open, held);
  if (e == TriggerGesture::Event::None) return;
  static const char* const kName[] = {"", "L2: previous", "R2: next", "L2+R2: next input"};
  logf("native: wheel %s", kName[int(e)]);
  {
    std::lock_guard<std::mutex> l(inputMu_);
    if (inputQ_.size() < 8) inputQ_.push_back(e);
  }
  inputCv_.notify_one();
}

// Loudness of what goes to the game, in 100 ms slices (RMS, dBFS): the quietest and loudest
// slice per stats window, and every sudden jump (> 8 dB over the last ~3 s average, above
// -40 dBFS) with its time, so a level spike someone hears can be told apart from the game's own
// mixing (which happens after us).
void NativeSink::meter(const int16_t* s, size_t frames, double now) {
  for (size_t i = 0; i < frames; ++i) {
    const double l = s[2 * i], r = s[2 * i + 1];
    lvSum_ += l * l + r * r;
    if (++lvN_ < 4800) continue;
    const double db = 10.0 * std::log10(lvSum_ / (2.0 * lvN_) / (32768.0 * 32768.0) + 1e-12);
    lvSum_ = 0, lvN_ = 0;
    lvMin_ = std::min(lvMin_, db), lvMax_ = std::max(lvMax_, db);
    if (db < -50) lvNextLog_ = std::max(lvNextLog_, now + 3);  // silence (a skip, a song's start): not a spike
    if (lvAvg_ > -200 && db > -40 && db > lvAvg_ + 8 && now >= lvNextLog_) {
      logf("native: LEVEL JUMP +%.1f dB (%.1f dBFS after ~%.1f dBFS)", db - lvAvg_, db, lvAvg_);
      ++lvJumps_, lvNextLog_ = now + 1;
    }
    lvAvg_ = lvAvg_ < -200 ? db : lvAvg_ + (db - lvAvg_) * 0.033;  // ~3 s (30 slices)
  }
}

void NativeSink::uninstall() {
  if (!block_) return;
  if (icon_ && mem_.attached() && mem_.pid() == pid_) icon_->restore();
  icon_.reset();
  if (tk_ && mem_.attached() && mem_.pid() == pid_) tk_->undo(2.0, [this](double s) { sleepS(s); });
  tk_.reset();
  if (mem_.attached() && mem_.pid() == pid_) {
    const uint64_t slotVa = kModuleBase + a_.vt;
    uint64_t cur = 0;
    bool restored = false;
    if (mem_.read(slotVa, &cur, 8) && cur == block_) restored = mem_.write(slotVa, &old_, 8);
    // Threads already inside the mixer finish first; then nothing new mixes even if the slot
    // couldn't be put back (another mod chained in front of us): pass-through only.
    sleepS(1);
    const uint32_t off = 0;
    mem_.write(block_ + kOffState + offsetof(MixerState, enabled), &off, 4);
    logf("native: mixer uninstalled %s, disabled; block kept at %#llx", restored ? "ok" : "(slot changed: left chained)",
         (unsigned long long)block_);
  }
  block_ = 0;
}

bool NativeSink::writeFrames(const int16_t* f, uint32_t n) {
  while (n) {
    const uint32_t at = w_ & (kRingFrames - 1);
    const uint32_t k = std::min(n, kRingFrames - at);
    if (!mem_.write(block_ + kOffRing + uint64_t(at) * 4, f, size_t(k) * 4)) return false;
    w_ += k, f += size_t(k) * 2, n -= k;
  }
  return mem_.write(block_ + kOffState + offsetof(MixerState, wpos), &w_, 4);
}

void NativeSink::step(double now) {
  if (!block_) onAir_ = false, queued_ = 0;
  if (!mem_.attached()) {
    block_ = 0;
    if (now >= nextTry_) {
      nextTry_ = now + 3;
      if (mem_.attach()) logf("native: game attached");
    }
    return;
  }
  if (block_ && mem_.pid() != pid_) {  // a new game process: the old block went with the old one
    logf("native: game restarted");
    block_ = 0;
  }
  if (!block_) {
    tk_.reset();  // a new block (or game) gets a new takeover; its saved state is in the block
    icon_.reset();
    if (now >= nextTry_) {
      nextTry_ = now + 3;
      if (!install(now)) mem_.attach();  // a closed game can keep "reading" zeros: look it up again
    }
    return;
  }
  const uint64_t slotVa = kModuleBase + a_.vt;
  if (now >= nextCheck_) {  // still ours? (another mod may hook again at game start)
    nextCheck_ = now + 1;
    uint64_t cur = 0;
    if (!mem_.read(slotVa, &cur, 8) || !cur) {
      logf("native: game gone");
      block_ = 0;
      mem_.attach();
      return;
    }
    // The station's sound id can change (set late, or the radio rebuilt): follow it; 0xFFFF (none)
    // matches nothing in the mixer.
    const int t = targetSoundId();
    if (t >= 0 && t != target_) {
      const uint32_t v = uint32_t(t);
      if (mem_.write(block_ + kOffState + offsetof(MixerState, target), &v, 4)) {
        logf("native: our station's sound id changed %d -> %d", target_, t);
        target_ = t;
      }
    }
    // Another hook in slot 0: if it still calls us (it took our mixer as its "original"),
    // putting ourselves in front of it would make the two call each other forever. Chain in
    // front only once it's proven to bypass us: the game's mixer ticks, our calls don't.
    uint32_t calls = 0, tick = 0;
    uint64_t eng = 0;
    mem_.read(block_ + kOffState + offsetof(MixerState, calls), &calls, 4);
    if (mem_.read(kModuleBase + a_.engine, &eng, 8) && eng) mem_.read(eng + a_.tick, &tick, 4);
    if (cur == block_) {
      behind_ = false;
    } else if (calls != lastCalls_) {
      if (!behind_) logf("native: slot 0 now %#llx, which still calls our mixer: staying behind it", (unsigned long long)cur);
      behind_ = true;
    } else if (tick != lastTick_) {
      logf("native: slot 0 replaced by %#llx, which bypasses us: chaining in front of it", (unsigned long long)cur);
      mem_.write(block_ + kOffState + offsetof(MixerState, old), &cur, 8);
      old_ = cur;
      mem_.write(slotVa, &block_, 8);
      behind_ = false;
    }
    lastCalls_ = calls, lastTick_ = tick;
  }
  if (takeover_) stepTakeover(now), pollInput(now), stepIcon(now);
  if (now >= nextStats_) {  // the audio's health, every 5 s (one read): players per tick, underruns, limiter
    nextStats_ = now + 5;
    MixerState ms{};
    if (mem_.read(block_ + kOffState, &ms, sizeof ms)) {
      const uint32_t dt = ms.ticks - statTicks_, dh = ms.hits - statHits_, du = ms.under - statUnder_;
      const uint32_t dsil = ms.silenced - statSil_, dsw = ms.switches - statSw_;
      if (statTicks_ && (dsil || dsw))
        logf("native: a second player of our station: %u call(s) given silence, %u owner change(s)", dsil, dsw);
      statSil_ = ms.silenced, statSw_ = ms.switches;
      const float lim = leveler_.takeMinLimiter();
      const int peak = leveler_.takePeak();
      // logged when something is off (a second player, underruns, a jump, hard limiting), else once a minute
      const bool odd = dt && (dh != dt || du || lvJumps_ || lim < 0.7f);
      if (statTicks_ && (dt || du) && (odd || now >= nextSummary_)) nextSummary_ = now + 60, logf("native: 5 s: %u ticks, %.2f players/tick, %u underrun(s), input peak %.1f dBFS, limiter down to %.1f dB, "
             "output %.0f..%.0f dBFS (100 ms RMS), %u jump(s)",
             dt, dt ? double(dh) / double(dt) : 0.0, du, peak ? 20.0 * std::log10(double(peak) / 32768.0) : -99.0,
             20.0 * std::log10(double(lim)), lvMin_ < 900 ? lvMin_ : -99.0, lvMax_ > -900 ? lvMax_ : -99.0, lvJumps_);
      lvMin_ = 999, lvMax_ = -999, lvJumps_ = 0;
      statTicks_ = ms.ticks, statHits_ = ms.hits, statUnder_ = ms.under;
    }
  }
  if (gainDirty_.exchange(false)) {
    const float g = float(volume_.load()) / 100.0f / 32768.0f;
    mem_.write(block_ + kOffState + offsetof(MixerState, gain), &g, 4);
  }
  static_assert(offsetof(MixerState, ticks) == offsetof(MixerState, rpos) + 20);
  uint32_t look[6] = {};  // rpos .. ticks
  if (!mem_.read(block_ + kOffState + offsetof(MixerState, rpos), look, sizeof look)) return;
  const uint32_t rpos = look[0];
  if (airSeen_ && look[5] != airTicks_) airT_ = now;
  airTicks_ = look[5], airSeen_ = true;
  const bool air = now - airT_ < 0.6;
  if (air != onAir_) logf("native: %s", air ? "on air" : "off air");
  onAir_ = air;
  const uint64_t gen = pipe_->flushGeneration();
  if (gen != seenFlushGen_) {  // skip / seek: drop what is queued in the game
    seenFlushGen_ = gen;
    w_ = rpos;
    mem_.write(block_ + kOffState + offsetof(MixerState, wpos), &w_, 4);
  }
  uint32_t queued = w_ - rpos;
  if (queued > kRingFrames) {
    w_ = rpos;
    mem_.write(block_ + kOffState + offsetof(MixerState, wpos), &w_, 4);
    queued = 0;
  }
  queued_ = queued;
  if (queued < kHighWater && !hold_) {
    queued_ = kHighWater;  // never too few while they are on their way
    const size_t got = pipe_->pullAvailable(scratch_.data(), std::min<size_t>(kHighWater - queued, scratch_.size() / 2));
    if (got) leveler_.process(scratch_.data(), got), meter(scratch_.data(), got, now);
    if (got && !writeFrames(scratch_.data(), uint32_t(got))) {
      logf("native: ring write failed");
      block_ = 0;
    }
    queued_ = w_ - rpos;
  }
}

// ---- album art on the wheel icon ----
void NativeSink::queueArt(const std::vector<uint8_t>& rgba) {
  {
    std::lock_guard<std::mutex> l(artMu_);
    artIn_ = rgba, artPending_ = true;  // latest wins
  }
  artCv_.notify_one();
}

// Sink thread: the icon follows the takeover (same game session, same block).
void NativeSink::stepIcon(double now) {
  if (!iconOn_ || tkStatus_ != StationTakeover::Status::Active) return;
  if (!icon_) {
    icon_ = std::make_unique<StationIcon>(
        mem_,
        StationIcon::Addrs{kModuleBase + a_.mgr, uint32_t(a_.ui), uint32_t(a_.uiCount), kModuleBase + a_.iconBuckets,
                           kModuleBase + a_.iconCounts, kModuleBase + a_.iconPages, kModuleBase + a_.iconSlots,
                           kModuleBase + a_.iconVt, block_ + kOffState},
        block_, hash_, dataDir() + "/icon-orig.bin");
    iconGen_ = ~0ull, iconWhy_ = nullptr;
  }
  if (iconGen_ != artGen_.load()) {
    std::lock_guard<std::mutex> l(artMu_);
    icon_->setPicture(art_);
    iconGen_ = artGen_.load();
  }
  icon_->step(now, wasOpen_);
  if (icon_->why() != iconWhy_ && icon_->why()) logf("native: icon: %s", icon_->why());
  iconWhy_ = icon_->why();
}

bool NativeSink::prepare(PcmPipeline& pipe) {
  pipe_ = &pipe;
  scratch_.resize(size_t(kHighWater) * 2);
  seenFlushGen_ = pipe.flushGeneration();
  // The table is chosen against the running game; before it's readable, install() decides later.
  if (!chooseSigs()) return !sigsRefused_;
  return resolve();
}

bool NativeSink::start(PcmPipeline& pipe) {
  if (!prepare(pipe)) return false;
  running_ = true;
  if (onInput_)
    inputThread_ = std::thread([this] {  // wheel commands (e.g. Soloist's next) off the audio thread
      std::unique_lock<std::mutex> l(inputMu_);
      while (running_) {
        inputCv_.wait(l, [this] { return !running_ || !inputQ_.empty(); });
        while (running_ && !inputQ_.empty()) {
          const TriggerGesture::Event e = inputQ_.front();
          inputQ_.pop_front();
          l.unlock();
          onInput_(e);
          l.lock();
        }
      }
    });
  if (takeover_ && iconOn_)
    artThread_ = std::thread([this] {  // cover -> 256x256 -> BC7 in the game's layout, never on the sink thread
      std::unique_lock<std::mutex> l(artMu_);
      while (running_) {
        artCv_.wait(l, [this] { return !running_ || artPending_; });
        if (!running_) break;
        std::vector<uint8_t> in;
        in.swap(artIn_);
        artPending_ = false;
        l.unlock();
        std::shared_ptr<const std::vector<uint8_t>> pic;
        if (in.size() == size_t(bc7::kIconSide) * bc7::kIconSide * 4) {
          const double t0 = steadyNow();
          pic = std::make_shared<const std::vector<uint8_t>>(bc7::encodeIcon(in.data()));
          logf("native: icon: picture encoded (256x256 BC7) in %.0f ms", (steadyNow() - t0) * 1000);
        }
        l.lock();
        art_ = std::move(pic);
        ++artGen_;
      }
    });
  thread_ = std::thread([this] {
    while (running_) {
      step(steadyNow());
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    uninstall();
  });
  logf("native: sink started, waiting for the game's radio");
  return true;
}

void NativeSink::stop() {
  if (!running_.exchange(false)) return;
  {
    std::lock_guard<std::mutex> l(inputMu_);
  }
  inputCv_.notify_all();
  if (inputThread_.joinable()) inputThread_.join();
  {
    std::lock_guard<std::mutex> l(artMu_);
  }
  artCv_.notify_all();
  if (artThread_.joinable()) artThread_.join();
  if (thread_.joinable()) thread_.join();
}

}  // namespace sr
