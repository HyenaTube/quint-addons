// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "block_mapper.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "../platform/platform.hpp"
#include "boot/boot_bin.h"
#include "game_kernel.hpp"
#include "game_memory.hpp"

namespace sr {

namespace {

bool emptyWindow(GameMemory& mem, uint64_t gap) {
  uint8_t bytes[sizeof kBoot];
  if (!mem.read(gap, bytes, sizeof bytes)) {
    logf("native: bootstrap window %#llx: read failed", (unsigned long long)gap);
    return false;
  }
  for (size_t i = 0; i < sizeof bytes; ++i) {
    if (!bytes[i]) continue;
    const size_t aligned = i & ~size_t(7);
    uint64_t word;
    std::memcpy(&word, bytes + aligned, sizeof word);
    logf("native: bootstrap window %#llx: first nonzero byte at +%#zx (qword at +%#zx = %#llx)",
         (unsigned long long)gap, i, aligned, (unsigned long long)word);
    return false;
  }
  return true;
}

}  // namespace

double BlockMapper::now() const {
  if (now_) return now_();
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void BlockMapper::sleep(double s) const {
  if (sleep_) return sleep_(s);
  std::this_thread::sleep_for(std::chrono::duration<double>(s));
}

uint64_t BlockMapper::map(const BlockSpec& s) {
  why_ = nullptr, retry_ = false, reused_ = false;
  // An earlier run in this game process already made it: reuse. Someone else's mapping: skip.
  std::vector<uint64_t> free;
  for (uint64_t b : s.blocks) {
    const int pb = kern_.protection(b, s.size);
    if (pb < 0) {
      free.push_back(b);
      continue;
    }
    if (!s.ours || !s.ours(b)) {
      logf("native: %#llx is already mapped by something else: not using it", (unsigned long long)b);
      continue;
    }
    if (pb != 7 && !kern_.setProtection(b, s.size, 7)) return fail("existing block: protection change failed", false);
    if (kern_.protection(b, s.size) != 7) return fail("existing block is not RWX", false);
    reused_ = true;
    return b;
  }
  if (free.empty()) return fail("every block address is taken by something else", false);
  BlockSpec t = s;
  if (!s.gaps.empty()) {  // the bootstrap window: the first free candidate, picked before any write
    t.gap = 0;
    // In order, except that once a shared window is in use (another mod works there), the
    // remaining shared ones are tried only after all the others: don't race that mod for its area.
    const size_t shared = std::min(s.sharedGaps, s.gaps.size());
    size_t i = 0;
    while (i < shared && !t.gap) {  // the shared ones in order, until one is in use
      const uint64_t g = s.gaps[i++];
      if (!emptyWindow(mem_, g)) break;
      t.gap = g;
    }
    for (size_t j = shared; j < s.gaps.size() && !t.gap; ++j)  // then the others
      if (emptyWindow(mem_, s.gaps[j])) t.gap = s.gaps[j];
    for (; i < shared && !t.gap; ++i)  // the rest of the shared ones last
      if (emptyWindow(mem_, s.gaps[i])) t.gap = s.gaps[i];
    if (!t.gap) return fail("no free bootstrap window", false);
  }
  for (uint64_t b : free) {
    const uint64_t got = mapAt(t, b);
    if (got || !refused_) return got;
    logf("native: the game's mmap refused %#llx: trying the next address", (unsigned long long)b);
  }
  return 0;  // (why_: the last refusal)
}

uint64_t BlockMapper::mapAt(const BlockSpec& s, uint64_t block) {
  why_ = nullptr, retry_ = false, refused_ = false;
  // 1. libkernel's mmap / __error in the game, cross-checked against the game's own imports
  const uint64_t fnMmap = kern_.libkernelSymbol(kNidMmap);
  const uint64_t fnMprot = kern_.libkernelSymbol(kNidMprotect), fnErr = kern_.libkernelSymbol(kNidError);
  uint64_t gotMprot = 0, gotErr = 0;
  mem_.read(s.gotMprotect, &gotMprot, 8);
  mem_.read(s.gotError, &gotErr, 8);
  if (!fnMmap || !fnMprot || fnMprot != gotMprot || !fnErr || fnErr != gotErr) {
    logf("native: libkernel lookup: mmap %#llx, sceKernelMprotect %#llx (GOT %#llx), __error %#llx (GOT %#llx)",
         (unsigned long long)fnMmap, (unsigned long long)fnMprot, (unsigned long long)gotMprot,
         (unsigned long long)fnErr, (unsigned long long)gotErr);
    return fail("libkernel lookup does not match the game's imports", true);
  }

  // 2. the gap and the slot
  uint8_t zero[sizeof kBoot] = {};
  if (!emptyWindow(mem_, s.gap)) return fail("bootstrap gap not free", false);
  uint64_t old = 0;
  if (!mem_.read(s.slot, &old, 8) || !old || old == s.gap) return fail("wave player slot unreadable", true);
  const int p0 = kern_.protection(s.gap, sizeof kBoot);
  if (p0 < 0) return fail("bootstrap gap protection unreadable", false);
  logf("native: using bootstrap window %#llx (protection %d)", (unsigned long long)s.gap, p0);
  if (!kern_.setProtection(s.gap, sizeof kBoot, 7) || kern_.protection(s.gap, sizeof kBoot) != 7) {
    kern_.setProtection(s.gap, sizeof kBoot, p0);
    // Seen right after a game start (live 2026-12-10: refused 24 s after the game appeared,
    // granted 5 min later): transient, so retry soon.
    return fail("no RWX for the bootstrap gap", true);
  }
  uint8_t img[sizeof kBoot];
  std::memcpy(img, kBoot, sizeof img);
  auto put = [&](unsigned off, uint64_t v) { std::memcpy(img + off, &v, 8); };
  put(kBootOld, old);
  put(kBootMmap, fnMmap);
  put(kBootError, fnErr);
  put(kBootBlk, block);
  put(kBootSize, s.size);
  uint8_t back[sizeof img] = {};
  if (!mem_.write(s.gap, img, sizeof img) || !mem_.read(s.gap, back, sizeof back) || std::memcmp(back, img, sizeof img)) {
    mem_.write(s.gap, zero, sizeof zero);
    kern_.setProtection(s.gap, sizeof kBoot, p0);
    return fail("bootstrap write failed", true);
  }

  // 3. one live swap; the first audio call maps the block (flag 2)
  const double t0 = now();
  mem_.write(s.slot, &s.gap, 8);
  uint32_t flag = 0;
  while (now() - t0 < 5) {
    mem_.read(s.gap + kBootFlag, &flag, 4);
    if (flag == 2) break;
    sleep(0.002);
  }
  const double took = now() - t0;
  uint64_t s8 = 0;
  bool restored = false;
  if (mem_.read(s.slot, &s8, 8) && s8 == s.gap) restored = mem_.write(s.slot, &old, 8) && mem_.read(s.slot, &s8, 8) && s8 == old;

  // 4. cleanup once nothing can be on the bootstrap any more
  sleep(1);
  mem_.read(s.gap + kBootFlag, &flag, 4);
  uint64_t result = 0;
  uint32_t err = 0;
  mem_.read(s.gap + kBootResult, &result, 8);
  mem_.read(s.gap + kBootErr, &err, 4);
  if (restored && flag != 1) {
    mem_.write(s.gap, zero, sizeof zero);
    kern_.setProtection(s.gap, sizeof kBoot, p0);
  } else {
    logf("native: bootstrap left in place (flag %u, slot %s)", flag, restored ? "restored" : "changed by someone else");
  }
  if (flag == 0) return fail("no audio call reached the bootstrap in 5 s (game paused?)", true);
  logf("native: game's mmap returned %#llx (errno %u) after %.1f ms", (unsigned long long)result, err, took * 1000);
  if (result != block) return refused_ = true, fail("mmap in the game failed", false);
  if (!kern_.setProtection(block, s.size, 7) || kern_.protection(block, s.size) != 7)
    return fail("block protection change failed", false);
  return block;
}

}  // namespace sr
