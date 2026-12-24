// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "text_store.hpp"

#include <cstring>

#include "game_memory.hpp"

namespace sr {

bool TextObjectScan::readPool(GameMemory& m, const TextStoreAddrs& a, uint32_t maxCount, uint64_t& bitmap) {
  running_ = false;
  found_.clear();
  foundStores_.clear();
  groupCount_ = 0;
  return m.read(a.count, &count_, 4) && m.read(a.bitmap, &bitmap, 8) && m.read(a.pool, &pool_, 8) &&
         m.read(a.stride, &stride_, 4) && count_ && count_ <= maxCount && bitmap && pool_ && stride_ && stride_ < 0x1000;
}

bool TextObjectScan::begin(GameMemory& m, const TextStoreAddrs& a, uint32_t hash, uint32_t maxCount) {
  uint64_t bitmap = 0;
  if (!readPool(m, a, maxCount, bitmap)) return false;
  bits_.assign((count_ + 7) / 8, 0);
  if (!m.read(bitmap, bits_.data(), bits_.size())) return false;
  hash_ = hash, next_ = 0, running_ = true;
  return true;
}

bool TextObjectScan::beginAt(GameMemory& m, const TextStoreAddrs& a, uint32_t hash, uint32_t store) {
  uint64_t bitmap = 0;
  uint8_t byte = 0;
  if (!readPool(m, a, 0x3FFFFF, bitmap) || store >= count_ ||
      !m.read(bitmap + store / 8, &byte, 1) || !(byte & (1u << (store % 8))))
    return false;
  bits_.clear();  // an empty bitmap represents a single, already validated index
  hash_ = hash, next_ = store, count_ = store + 1, running_ = true;
  return true;
}

bool TextObjectScan::step(GameMemory& m, unsigned maxStores, unsigned maxGroups) {
  if (!running_) return true;
  const uint8_t h7 = hash_ & 0x7F;
  for (unsigned seen = 0; next_ < count_ && seen < maxStores && maxGroups; ++next_) {
    const uint32_t idx = next_;
    if (!bits_.empty() && !(bits_[idx >> 3] >> (idx & 7) & 1)) continue;
    ++seen;
    if (!groupCount_) {
      uint64_t store = 0, table = 0;
      uint32_t count = 0;
      if (!m.read(pool_ + uint64_t(idx) * stride_, &store, 8) || !store || !m.read(store, &table, 8) || !table ||
          !m.read(table, &count, 4) || !count || count > 0x10000 || (count & (count - 1)) ||
          !m.read(table + 8, &groups_, 8) || !groups_)
        continue;
      groupCount_ = count;
      group_ = (hash_ >> 7) & (count - 1), probes_ = 0;
    }
    for (; probes_ < groupCount_; ++probes_, group_ = (group_ + 1) & (groupCount_ - 1)) {
      if (!maxGroups) return false;  // resume this store on the next step
      --maxGroups;
      uint8_t grp[0x110];
      if (!m.read(groups_ + uint64_t(group_) * 0x110, grp, sizeof grp)) break;
      bool empty = false, hit = false;
      for (int i = 0; i < 16; ++i) {
        if (grp[i] & 0x80) empty = true;
        uint32_t key;
        std::memcpy(&key, grp + 0x10 + i * 16, 4);
        if (grp[i] != h7 || key != hash_) continue;
        uint64_t obj = 0;
        std::memcpy(&obj, grp + 0x10 + i * 16 + 8, 8);
        if (obj) {
          found_.push_back(obj);
          foundStores_.push_back(idx);
        }
        hit = true;
      }
      if (hit || empty) break;
    }
    groupCount_ = 0;
  }
  if (next_ >= count_) running_ = false;
  return !running_;
}

void SongTextLookup::begin(uint32_t hash, uint32_t remembered) {
  hash_ = hash, store_ = remembered, object_ = 0, checked_ = 0;
  scan_ = {};
  phase_ = remembered == kUnknownStore ? Phase::Slow : Phase::Fast;
}

bool SongTextLookup::step(GameMemory& m, const TextStoreAddrs& a, uint64_t vtable) {
  if (phase_ == Phase::Done) return true;
  if (phase_ == Phase::Fast) {
    if (!checked_ && !scan_.running() && !scan_.beginAt(m, a, hash_, store_)) {
      phase_ = Phase::Slow;
      return false;
    }
  } else if (phase_ == Phase::Slow) {
    if (!scan_.begin(m, a, hash_, 65536)) return phase_ = Phase::Done, true;
    phase_ = Phase::Scan;
  }
  const bool done = scan_.step(m, 8, 16);
  for (; checked_ < scan_.found().size(); ++checked_) {
    uint64_t vt = 0;
    const uint64_t obj = scan_.found()[checked_];
    if (!m.read(obj, &vt, 8) || vt != vtable) continue;
    object_ = obj, store_ = scan_.storeAt(checked_), phase_ = Phase::Done;
    return true;
  }
  if (done && phase_ == Phase::Fast) {
    checked_ = 0, phase_ = Phase::Slow;
    return false;
  }
  if (done) phase_ = Phase::Done;
  return done;
}

std::vector<uint64_t> findTextObjects(GameMemory& m, const TextStoreAddrs& a, uint32_t hash) {
  TextObjectScan s;
  if (!s.begin(m, a, hash)) return {};
  while (!s.step(m, ~0u)) {
  }
  return s.found();
}

}  // namespace sr
