// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

#include <array>
#include <string>

#include "text_store.hpp"
#include "track_info.hpp"

namespace sr {

class NoTrackHook;

struct SongLineAddrs {
  uint64_t mgrGlobal = 0, tuned = 0, textVtable = 0;
  TextStoreAddrs text;
  TrackInfoAddrs track;
};

// Uses the stock marker and dictionary keys; never changes the game stream or UI cache.
class SongLine {
 public:
  static constexpr uint64_t kOffText = 0x30800, kTextSize = 0x400, kOffState = 0x38300;

  SongLine(GameMemory& mem, const SongLineAddrs& a, uint64_t block)
      : mem_(mem), a_(a), block_(block) {}
  void setText(const std::string& title, const std::string& artist);
  bool step(double now, uint64_t station, NoTrackHook& hook);  // true if visible content changed
  bool restore();  // also recovers an earlier run's journal, including interrupted publication
  static void recoverWhileDisabled(GameMemory& mem, uint64_t block, uint64_t textVtable);
  bool ours() const { return ours_; }

 private:
  struct Text {
    uint64_t object = 0, original = 0;
  };
  struct Saved {
    uint64_t magic = 0, station = 0;
    int32_t marker = 0;
    uint32_t store = SongTextLookup::kUnknownStore;
    std::array<Text, 2> texts{};
  };
  static_assert(sizeof(Saved) <= 0x100);
  enum class Lookup { Idle, Title, Artist, Ready, Missing };

  bool load();
  bool restorePointers();
  bool tunedTo(uint64_t station);
  bool isBuffer(size_t field, uint64_t pointer) const;
  bool inBuffers(uint64_t pointer) const;
  uint64_t buffer(size_t field, unsigned slot) const;
  bool getText(uint64_t object, uint64_t (&words)[2]);
  bool changePointer(uint64_t object, uint64_t before, uint64_t after);
  bool adopt(uint64_t station);
  bool point(uint64_t station, unsigned slot, bool& changed);
  bool publish(uint64_t station);
  void startLookup(const TrackInfo& info);

  GameMemory& mem_;
  SongLineAddrs a_;
  uint64_t block_;
  Saved saved_;
  TrackInfo marker_;
  SongTextLookup search_;
  Lookup lookup_ = Lookup::Idle;
  std::array<uint64_t, 2> objects_{};
  std::array<std::string, 2> want_, shown_;
  uint32_t store_ = SongTextLookup::kUnknownStore;
  unsigned slot_ = 0;
  double nextPoll_ = 0;
  bool loaded_ = false, restoring_ = true, ours_ = false;
};

}  // namespace sr
