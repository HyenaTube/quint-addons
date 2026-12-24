// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Game addresses resolved from signatures on the PC (sigscan EBOOT export -> name=0x.. lines),
// loaded on the console. The game's code is execute-only, so signatures are resolved against
// the decrypted eboot; the payload checks the results against live data before using them.
//
// A table also carries check.<va>=<value> lines: rebased pointers (vtable slots) the export read
// from the eboot. verify() reads them in the running game; a table whose checks don't match
// belongs to another game version and must not be used.
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sr {

class GameMemory;

class SigValues {
 public:
  bool load(const std::string& path);   // false if the file is missing or empty
  bool parse(const std::string& text);  // the same, from a string (tests)
  bool get(const std::string& name, uint64_t& out) const;
  size_t size() const { return v_.size(); }  // values, without the checks
  size_t checks() const { return checks_.size(); }

  struct Verdict {
    enum class Kind { Match, Mismatch, Unreadable, NoChecks } kind = Kind::NoChecks;
    int total = 0, matched = 0;
  };
  // Reads every check at base + va; a match is base + value. Match needs >= 3/4 of them (a mod
  // may have hooked a slot or two); another game version matches next to none. Unreadable: the
  // game's memory couldn't be read at all (try again later).
  Verdict verify(GameMemory& mem, uint64_t base) const;

 private:
  std::map<std::string, uint64_t> v_;
  std::vector<std::pair<uint64_t, uint64_t>> checks_;  // va, expected (module-relative)
};

// The table for the game version this build supports, compiled in (src/game/sigs/).
const char* builtinSigsText();
const char* builtinSigsName();  // e.g. "PPSA38500 01.002.001"

}  // namespace sr
