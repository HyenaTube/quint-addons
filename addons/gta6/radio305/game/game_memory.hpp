// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Read/write another process's memory (the game). The PS5 implementation uses the
// payload SDK's debugger copyin/copyout; tests use a fake.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace sr {

class GameMemory {
 public:
  virtual ~GameMemory() = default;
  // (Re)locate the game process. Returns true if attached.
  virtual bool attach() = 0;
  virtual bool attached() const = 0;
  virtual bool read(uint64_t va, void* dst, size_t n) = 0;
  virtual bool write(uint64_t va, const void* src, size_t n) = 0;
  // The attached process (PS5 pid); -1 if none / not applicable.
  virtual int pid() const { return -1; }
};

inline constexpr const char* kGta6TitleId = "PPSA38500";  // GTA VI (the signatures are for v01.002.001)

// PS5: finds the eboot.bin process whose title id == titleId. nullptr off-console.
std::unique_ptr<GameMemory> makePs5GameMemory(const std::string& titleId);

}  // namespace sr
