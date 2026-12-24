// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// The payload SDK's kernel read/write (kernel_copyin/out, and everything built on it:
// kernel_proc_copyin/out's physical fallback, kernel_get/set_vmem_protection, ucred and dynlib
// helpers) goes through ONE pipe + overlapped socket pair per process, with no lock: each call
// first points the pipe at a kernel address, then reads or writes through it. Two threads
// interleaving that sends one thread's data to the other's address: corrupted kernel memory.
// (2026-12-09: radio305's two sink threads raced; game reads failed at random and the
// console's shell and storage locked up.) Every kernel_* call in this process takes this lock.
#include <cstdint>
#include <mutex>

namespace sr {

std::mutex& kernelLock();

// How game memory was reached: the mdbg system call (no shared state) or the pipe fallback.
struct KernelRwStats {
  uint64_t mdbg = 0, fallback = 0, failed = 0;
};
KernelRwStats kernelRwStats();

}  // namespace sr
