// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Our own RWX block inside the game, made without stopping it (docs/gta6-radio-re.md,
// "Our own block, no ptrace"; proven live by radio-probe bootmap, 2026-12-09):
//
//  1. libkernel's mmap and __error in the game, looked up through the kernel and trusted only
//     if the same lookup agrees with two of the game's own GOT entries;
//  2. the one-shot bootstrap (src/game/boot/boot.s) written into a free bss gap made RWX;
//  3. one live 8-byte swap of the radio wave player's vtable slot 0 to it: the first audio-thread
//     call maps the block at a fixed address (MAP_FIXED|MAP_EXCL, never over anything) and goes
//     on into the old slot like every other call;
//  4. the slot put back as soon as that happened (only if it still holds the bootstrap), the
//     bootstrap removed, the block made RWX by the kernel.
//
// The block's address comes from a short list of candidates (BlockSpec::blocks), tried in order:
//  - a candidate that is already mapped is reused only if it is provably ours (BlockSpec::ours:
//    an earlier run in the same game process); mapped by something else = skipped, never touched;
//  - else the first free one is mapped; if the game's mmap refuses it (MAP_EXCL: someone took it
//    in the meantime), the next free one.
#include <cstdint>
#include <functional>
#include <vector>

namespace sr {

class GameMemory;
class GameKernel;

struct BlockSpec {   // absolute addresses in the game
  uint64_t slot = 0;         // wave player vtable slot 0
  uint64_t gap = 0;          // 0x100 bytes of zeros for the bootstrap
  std::vector<uint64_t> gaps;  // or candidates: the first that reads all zero is used (chosen
                               // before anything is written; none free = refused)
  size_t sharedGaps = 0;       // the first this many candidates sit where other mods keep data too:
                               // once one of them is in use, the rest of them are tried last
  std::vector<uint64_t> blocks;           // where our block may go, in order of preference
  std::function<bool(uint64_t)> ours;     // a mapped candidate holds our block (reuse it)
  uint64_t size = 0;
  uint64_t gotMprotect = 0;  // the game's GOT entries for sceKernelMprotect / __error (cross-check)
  uint64_t gotError = 0;
};

class BlockMapper {
 public:
  static constexpr const char* kNidMmap = "BPE9s9vQQXo";
  static constexpr const char* kNidMprotect = "vSMAm3cxYTY";
  static constexpr const char* kNidError = "9BcDykPmo1I";

  BlockMapper(GameMemory& mem, GameKernel& kern) : mem_(mem), kern_(kern) {}
  // Clock and sleep, replaceable for tests (default: steady clock, real sleep).
  void setTime(std::function<double()> now, std::function<void(double)> sleep) {
    now_ = std::move(now), sleep_ = std::move(sleep);
  }

  // The block's address once it is mapped RWX (made now or reused); 0 if not (why() says why;
  // retryable() = worth trying again later, e.g. no audio calls while the game was paused).
  uint64_t map(const BlockSpec& s);
  const char* why() const { return why_; }
  bool retryable() const { return retry_; }
  bool reused() const { return reused_; }
  double now() const;
  void sleep(double s) const;

 private:
  uint64_t fail(const char* why, bool retry) { why_ = why, retry_ = retry; return 0; }
  uint64_t mapAt(const BlockSpec& s, uint64_t block);  // the bootstrap for one address

  GameMemory& mem_;
  GameKernel& kern_;
  std::function<double()> now_;
  std::function<void(double)> sleep_;
  const char* why_ = nullptr;
  bool retry_ = false, reused_ = false, refused_ = false;  // refused_: the game's mmap said no to that address
};

}  // namespace sr
