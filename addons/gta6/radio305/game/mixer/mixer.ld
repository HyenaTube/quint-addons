/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
/* Flat image: the hook at +0, everything else after it, all below +0x1000. */
SECTIONS {
  . = 0;
  .text : { *(.text.hook) *(.text*) *(.rodata*) *(.data*) *(.bss*) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
  st = 0x1000;
  blk = 0x2000;
  ring = 0x4000;
}
