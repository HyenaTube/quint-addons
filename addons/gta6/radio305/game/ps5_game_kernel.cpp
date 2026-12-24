// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// GameKernel on the PS5: the payload SDK's kernel helpers (kstuff). Proven live with
// tools/radio-probe modes bssexec, bootmap and mixnative (2026-12-09).
#include "game_kernel.hpp"

#include "game_memory.hpp"

#ifdef SR_PS5
#include "kernel_lock.hpp"
#include <sys/types.h>

#include <ps5/kernel.h>

namespace sr {

namespace {

class Ps5GameKernel final : public GameKernel {
 public:
  explicit Ps5GameKernel(GameMemory& mem) : mem_(mem) {}

  // Every SDK kernel call under the process-wide lock (kernel_lock.hpp: they share one primitive).
  int protection(uint64_t va, size_t n) override {
    const int pid = mem_.pid();
    std::lock_guard<std::mutex> lk(kernelLock());
    return pid > 0 ? kernel_get_vmem_protection(pid_t(pid), intptr_t(va), n) : -1;
  }
  bool setProtection(uint64_t va, size_t n, int prot) override {
    const int pid = mem_.pid();
    std::lock_guard<std::mutex> lk(kernelLock());
    return pid > 0 && kernel_set_vmem_protection(pid_t(pid), intptr_t(va), n, prot) == 0;
  }
  uint64_t libkernelSymbol(const char* nid) override {
    const int pid = mem_.pid();
    if (pid <= 0) return 0;
    std::lock_guard<std::mutex> lk(kernelLock());
    uint32_t h = 0;
    for (const char* lib : {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"})
      if (!kernel_dynlib_handle(pid_t(pid), lib, &h)) return uint64_t(kernel_dynlib_resolve(pid_t(pid), h, nid));
    return 0;
  }

 private:
  GameMemory& mem_;
};

}  // namespace

std::unique_ptr<GameKernel> makePs5GameKernel(GameMemory& mem) { return std::make_unique<Ps5GameKernel>(mem); }

}  // namespace sr

#else

namespace sr {
std::unique_ptr<GameKernel> makePs5GameKernel(GameMemory&) { return nullptr; }
}  // namespace sr

#endif
