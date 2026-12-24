// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Takes over one of the game's radio stations for our audio, with data writes plus the one
// "no track" hook (docs/gta6-radio-re.md: unlock, name, now-playing; all proven live):
//
//  - unlock: a hidden station (asset+1 bit 0x10) goes onto the wheel. Clear the bit, order
//    asset+0xC = highest wheel order + 1000 (last place), stereo effect asset+0x2C = 0xFFFFFFFF,
//    move it in the station list to index `wheel`, wheel count + 1. Only with the wheel closed.
//  - name: the station's text objects point at our string "channel~n~title~n~artist". Two
//    buffers in our block: the new text goes into the spare one, then one pointer write per
//    object switches over, so the game never draws a half-written string.
//  - now-playing line: NoTrackHook answers "no track" for this station, so the game's own song
//    for it never shows under our text.
//
// step() makes all three true and keeps them true (idempotent; a cheap re-check once a second).
// It runs on the thread that feeds the audio, so nothing in it may stall: the text lookup goes
// in slices (kScanSlice stores per call; at start, every 2 minutes, and when an object goes
// away). The original values live in our block (kOffState), so a later run in the same game
// session can still undo after a crash. undo() puts everything back.
//
// Another mod already managing the station (the hook's entry holds someone else's bytes, as
// VI-Patch's does): step() stands aside and writes nothing. If that mod hooks in while the station
// is ours (mid-session), step() first puts back what is ours: the name text at once, the unlock
// once the radio wheel is closed (Status::SteppedAside meanwhile; the hook is theirs now and stays).
// A station the game itself shows on the wheel is used as it is (name + hook only; the list is
// never touched).
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "no_track.hpp"
#include "song_line.hpp"
#include "text_store.hpp"

namespace sr {

class GameMemory;

struct TakeoverAddrs {  // absolute addresses (module base + signature value) and field offsets
  uint64_t mgrGlobal = 0;  // radio_mgr: the global holding the radio manager pointer
  uint32_t count = 0, list = 0, wheel = 0, callbacks = 0, asset = 0;
  uint64_t currentTrack = 0;  // station_current_track
  uint64_t textVtable = 0;    // module base + text_object_vtable
  TextStoreAddrs text;
};

class StationTakeover {
 public:
  // In our block: two text buffers, the no-track stub, our saved state.
  static constexpr uint64_t kOffText0 = 0x30000, kOffText1 = 0x30400, kTextMax = 0x400;
  static constexpr uint64_t kOffStub = 0x38000, kOffState = 0x38200;
  static constexpr unsigned kMaxTextObjects = 8;
  static constexpr unsigned kScanSlice = 24;      // live text stores per step() (~5 ms on the console)
  static constexpr double kRescanS = 120;

  enum class Status { Waiting, Active, SteppedAside };

  StationTakeover(GameMemory& mem, const TakeoverAddrs& a, uint64_t block, uint32_t stationHash,
                  const SongLineAddrs* songLine = nullptr);

  // What our station shows. Sink thread only (step() writes it to the game). hint: our own line
  // under an empty one, kept as it is (game markup allowed, e.g. ~INPUT_SCRIPT_RT~ glyphs).
  void setText(const std::string& channel, const std::string& title, const std::string& artist,
               const std::string& hint = "");
  Status step(double now);
  // Everything back: text pointers, the hook, the unlock (waits up to wheelWaitS for the wheel
  // to be closed; if it stays open the station stays on the wheel, playing its own music).
  void undo(double wheelWaitS, const std::function<void(double)>& sleepFor);
  const char* why() const { return why_; }
  uint64_t station() const { return st_; }
  bool songLineOurs() const { return songLayout_; }
  bool songLineChanged() const { return songChanged_; }  // since the last step()

  // "channel~n~title~n~artist[~n~~n~hint]"; channel, title and artist made safe for the game's
  // text format ('~' starts its markup).
  static std::string format(const std::string& channel, const std::string& title, const std::string& artist,
                            const std::string& hint = "");

  // = our saved state at block + kOffState
  struct Saved {
    char magic[4];  // "TKOV"
    uint32_t hash;
    uint64_t station;
    uint32_t unlocked, origIndex, wheelAfter, origOrder, origEffect;
    uint8_t origFlags, active, pad[2];
    uint32_t nText, pad2;
    uint64_t textObj[kMaxTextObjects], textOrig[kMaxTextObjects];
  };
  static_assert(kOffState + sizeof(Saved) <= SongLine::kOffState);
  static_assert(kOffText1 + kTextMax <= SongLine::kOffText && SongLine::kOffText + 4 * SongLine::kTextSize <= kOffStub);

 private:
  struct Mgr {
    uint64_t ptr = 0;
    uint32_t count = 0, wheel = 0;
    int index = -1;
    uint64_t station = 0, asset = 0;
  };
  bool readMgr(Mgr& g);
  bool wheelOpen(uint64_t mgr);
  bool unlock(const Mgr& g);
  bool undoUnlock(const Mgr& g);
  int restoreText();       // text objects still on our buffers -> their original strings; how many
  bool release(const Mgr& g);  // another mod took over: ours back; false = the unlock waits for the wheel
  void adopt(const std::vector<uint64_t>& objs);
  void pointAll();
  bool writeText();
  bool save();
  Status stepStation(double now);
  uint64_t buf(int i) const { return block_ + (i ? kOffText1 : kOffText0); }
  const char* wait(const char* r) { return why_ = r; }

  GameMemory& m_;
  TakeoverAddrs a_;
  uint64_t block_;
  uint32_t hash_;
  NoTrackHook hook_;
  TextObjectScan scan_;
  Saved s_{};
  uint64_t st_ = 0;
  int index_ = -1;  // the station's list index last time (the cheap check)
  std::string want_, shown_;
  std::optional<SongLine> songLine_;
  std::string fallback_, compact_;
  bool songLayout_ = false, songChanged_ = false;
  bool loaded_ = false, aside_ = false, active_ = false, releasing_ = false;
  double next_ = 0, nextScan_ = 0;
  const char* why_ = "not started";
};

}  // namespace sr
