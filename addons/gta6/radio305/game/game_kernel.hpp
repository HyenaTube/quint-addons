// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Kernel-side help for the process GameMemory is attached to (PS5: kstuff through the payload
// SDK). Nothing here stops the game: ptrace stops break GTA VI (docs/gta6-radio-re.md).
#include <cstddef>
#include <cstdint>
#include <memory>

namespace sr {

class GameMemory;

class GameKernel {
 public:
  virtual ~GameKernel() = default;
  // Protection of the map entry holding va (1 R, 2 W, 4 X); -1 if nothing is mapped there.
  virtual int protection(uint64_t va, size_t n) = 0;
  // Sets the protection of the map entry (or entries) covering [va, va+n).
  virtual bool setProtection(uint64_t va, size_t n, int prot) = 0;
  // Address of a libkernel export in the game, by NID (e.g. "BPE9s9vQQXo" = mmap); 0 if none.
  virtual uint64_t libkernelSymbol(const char* nid) = 0;
};

// PS5: works on whatever process `mem` is attached to at the time of each call. nullptr off-console.
std::unique_ptr<GameKernel> makePs5GameKernel(GameMemory& mem);

}  // namespace sr
