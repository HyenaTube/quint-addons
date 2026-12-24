// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// "No track" for our stations: the radio wheel's now-playing line stays empty on a station we
// took over, so the game's own song for it never shows (docs/gta6-radio-re.md, "Now-playing").
//
// The game's "current track of a station" (signature station_current_track) gets one 8-byte
// write at its entry: jmp rel32 to our stub (src/game/notrack/notrack.s) plus its own bytes
// 5..7. The stub answers NULL for the stations in its table and runs the replaced prologue for
// every other one. All state lives in our own block (never the game's bss).
//
//  - The entry must hold exactly the original bytes (else someone else hooked it: Foreign, and
//    nothing is written) or exactly our jump (already ours: only the table is updated).
//  - The stub is written and checked before the entry; the entry is one 8-byte write, checked.
//  - remove() puts the original bytes back only if the entry still holds our jump. The stub
//    stays intact, so a thread that is inside it finishes normally.
#include <cstdint>
#include <string>
#include <vector>

namespace sr {

class GameMemory;

class NoTrackHook {
 public:
  enum class Entry { Original, Ours, Foreign, Unreadable };
  struct Stats {
    uint64_t calls = 0, nulls = 0;
    uint32_t count = 0;
  };
  // The function's first 8 bytes in 01.002.001 (push rbp; mov rbp,rsp; push r14; push rbx; 48..).
  static constexpr uint8_t kOriginal[8] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48};
  static constexpr unsigned kStubSize = 0x100;

  // fn: the function's address; stub: kStubSize bytes in our RWX block, within +-2 GB of fn.
  NoTrackHook(GameMemory& mem, uint64_t fn, uint64_t stub) : m_(mem), fn_(fn), stub_(stub) {}

  // The 8 bytes our installed entry holds; false if the stub is out of rel32 reach.
  bool entryBytes(uint8_t out[8]) const;
  Entry entry();
  // Writes the stub (keeping its counters if ours is already there), the table, then the entry.
  bool install(const std::vector<uint64_t>& stations, std::string* why = nullptr);
  // Replaces the table of an installed stub (stations first, then the count).
  bool setStations(const std::vector<uint64_t>& stations);
  bool remove(std::string* why = nullptr);
  // Toggle an installed single-station table without rewriting either the stub or its entry.
  bool suppress(uint64_t station, bool on);
  bool stats(Stats& s);

 private:
  bool stubIsOurs();
  GameMemory& m_;
  uint64_t fn_, stub_;
};

}  // namespace sr
