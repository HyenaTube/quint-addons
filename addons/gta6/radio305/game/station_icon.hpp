// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Album art on our station's own wheel icon, data only (docs/gta6-radio-re.md, "Album art").
//
// The station's icon is a streamed texture: 256x256 BC7 = 64 KB in the game's tile layout
// (src/art/bc7.*). We find it from the station's UI entry (icon key) -> asset row -> streaming
// slot -> texture, and write our picture into its pixels. No pointer is ever changed, no code
// runs: the game keeps streaming the icon in and out as it likes, and whenever it (re)loads the
// original, we notice and write ours again.
//
// - The original pixels are saved once per game session, before our first write, into a file
//   tagged with the game's pid (state record in our block at +0x38400): a payload restart keeps
//   them, so the original is never confused with our picture, and setPicture(nullptr) or
//   restore() puts it back.
// - Fast path: the picture is staged in our block (+0x18000, 64 KB; the kernel write takes ~40 ms
//   but nothing draws from there), then our mixer in the game copies it into the texture in
//   microseconds (a copy job, mixer.c), checking the texture itself right before. Not done in
//   0.5 s (the mixer isn't called: no radio playing) = one direct 64 KB write instead.
// - Everything the write depends on (slot -> texture, in use, texture class, tile size / count,
//   size, pixel address) is read again right before every 4 KB tile written.
// - A check reads one 4 KB tile every 0.1 s while the wheel is open (1 s otherwise) and compares
//   it with what should be there.
// - Without the mixer, a picture goes in with one 64 KB write right after the check (16 small
//   ones drew visibly, live 2026-12-10); saving the original is sliced, one tile per step.
// - Only a 256x256 icon (16 tiles of 0x1000) is written; anything else is left alone.
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "game_memory.hpp"

namespace sr {

class StationIcon {
 public:
  static constexpr uint64_t kOffStaging = 0x18000, kOffState = 0x38400;  // in our block
  static constexpr size_t kBytes = 0x10000, kTile = 0x1000, kTiles = 16;
  static constexpr uint32_t kCheckTile = 5;  // near the middle: covers differ there, not just in the corners
  struct Addrs {
    uint64_t mgrGlobal = 0;  // VA of the radio manager pointer
    uint32_t ui = 0, uiCount = 0;
    uint64_t buckets = 0, counts = 0, pages = 0, slots = 0, texVtable = 0;  // VAs
    uint64_t job = 0;  // VA of the mixer's state (copy job at +0x5C, mixer.c); 0 = direct writes only
  };
  StationIcon(GameMemory& m, Addrs a, uint64_t block, uint32_t hash, std::string origPath)
      : m_(m), a_(a), block_(block), hash_(hash), origPath_(std::move(origPath)) {}

  // Any thread: the picture to show (kBytes of BC7 in the game's layout), or null = the station's
  // own icon again.
  void setPicture(std::shared_ptr<const std::vector<uint8_t>> bc7);
  // Sink thread, every loop. fast = the wheel is open (the game streams icons in then).
  void step(double now, bool fast);
  // On exit: the original back, if ours is in the texture (bounded: one pass over the tiles).
  void restore();

  uint32_t written() const { return written_; }  // pictures fully written
  const char* why() const { return why_; }

 private:
  struct Saved {
    char magic[4];
    uint32_t hash, haveOrig, ours;  // ours = our picture may be in the texture
  };
  struct Res {
    uint64_t slot = 0, tex = 0, px = 0;
    bool operator==(const Res& o) const { return slot == o.slot && tex == o.tex && px == o.px; }
  };
  enum class Stage { Start, Idle, SaveOrig, Write, JobWait };
  bool loadOrig();
  bool saveOrigFile();
  void finish(bool ours, const char* how, double ms);
  bool findRow();
  bool resident(Res& r);   // the chain from the cached row, all checks
  bool still(const Res& r) { Res now; return resident(now) && now == r; }
  void save();
  void wait(const char* why) { why_ = why; }

  GameMemory& m_;
  Addrs a_;
  uint64_t block_;
  uint32_t hash_;
  std::string origPath_;
  std::mutex mu_;
  std::shared_ptr<const std::vector<uint8_t>> want_;  // guarded by mu_
  uint64_t wantGen_ = 0;                              // guarded by mu_

  Stage stage_ = Stage::Start;
  Saved s_{};
  std::vector<uint8_t> orig_;
  uint64_t row_ = 0;
  Res res_;
  uint32_t tile_ = 0;
  std::shared_ptr<const std::vector<uint8_t>> writing_;  // what the Write stage puts in (null = the original)
  uint64_t writingGen_ = 0, shownGen_ = ~0ull;           // shownGen_ = the generation fully in the texture
  static constexpr uint64_t kOrigId = ~1ull;
  uint64_t staged_ = ~0ull;                              // what the staging buffer holds (a generation, kOrigId)
  uint32_t jobSeq_ = 0, jobOk0_ = 0, jobRef0_ = 0;
  double jobT_ = 0, jobStart_ = 0;
  bool jobLate_ = false;
  double next_ = 0;
  uint32_t written_ = 0, misses_ = 0;
  const char* why_ = nullptr;
};

}  // namespace sr
