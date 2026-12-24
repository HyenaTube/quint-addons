// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// The game's localized text, looked up by hash the way the game does it (docs/gta6-radio-re.md,
// "Station name"): a pool of text stores (signatures text_store.*; live ones marked in a bitmap),
// each a Swiss table {u32 group count, u64 groups}; a group is 16 control bytes (h & 0x7F, high
// bit = empty) and 16 slots {u32 key, u32 pad, u64 object}. A text object is {vtable, char*}:
// redirecting its char* renames that text everywhere the game shows it.
//
// A full lookup touches every live store (~4,000 reads, ~0.8 s through the kernel on the
// console), so TextObjectScan does it in slices: callers that also feed audio never stall.
#include <cstdint>
#include <cstddef>
#include <vector>

namespace sr {

class GameMemory;

struct TextStoreAddrs {  // absolute addresses of the globals (module base + signature value)
  uint64_t count = 0, bitmap = 0, pool = 0, stride = 0;
};

class TextObjectScan {
 public:
  // Reads the pool's globals and live bitmap; false (and not running) if they aren't plausible.
  bool begin(GameMemory& m, const TextStoreAddrs& a, uint32_t hash, uint32_t maxCount = 0x3FFFFF);
  bool beginAt(GameMemory& m, const TextStoreAddrs& a, uint32_t hash, uint32_t store);
  // Looks at up to maxStores more live stores; true once all have been seen (then not running).
  bool step(GameMemory& m, unsigned maxStores, unsigned maxGroups = ~0u);
  bool running() const { return running_; }
  const std::vector<uint64_t>& found() const { return found_; }
  uint32_t storeAt(size_t i) const { return foundStores_[i]; }

 private:
  bool readPool(GameMemory& m, const TextStoreAddrs& a, uint32_t maxCount, uint64_t& bitmap);
  bool running_ = false;
  uint32_t hash_ = 0, count_ = 0, stride_ = 0, next_ = 0;
  uint32_t groupCount_ = 0, group_ = 0, probes_ = 0;
  uint64_t pool_ = 0, groups_ = 0;
  std::vector<uint8_t> bits_;
  std::vector<uint64_t> found_;
  std::vector<uint32_t> foundStores_;
};

// A class-checked lookup of one song text. Try a remembered store first; if it misses,
// search the live pool with a fixed read budget per step. Store indices are hints, not pointers.
class SongTextLookup {
 public:
  static constexpr uint32_t kUnknownStore = UINT32_MAX;
  void begin(uint32_t hash, uint32_t remembered);
  bool step(GameMemory& m, const TextStoreAddrs& a, uint64_t vtable);
  uint64_t object() const { return object_; }
  uint32_t store() const { return store_; }

 private:
  enum class Phase { Fast, Slow, Scan, Done };
  Phase phase_ = Phase::Done;
  uint32_t hash_ = 0, store_ = kUnknownStore;
  uint64_t object_ = 0;
  size_t checked_ = 0;
  TextObjectScan scan_;
};

// Every text object for `hash`, across all live stores, in one go (tools; not for audio threads).
std::vector<uint64_t> findTextObjects(GameMemory& m, const TextStoreAddrs& a, uint32_t hash);

}  // namespace sr
