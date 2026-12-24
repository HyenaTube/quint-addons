/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
# "No track" for our stations (docs/gta6-radio-re.md, "Now-playing line").
#
# The game's "current track of a station" (signature station_current_track; rdi = station)
# feeds the radio wheel's now-playing line. Its entry is replaced by one 8-byte write: a jmp
# here, then its own bytes 5..7. For a station in our table this answers NULL (no track; all
# 19 callers handle that), so the line stays empty; for any other station it runs the 7
# prologue bytes it replaced and continues in the game's function.
#
# Position independent; lives in our own block (never in the game's bss, which the game
# clears), data at +0x80, filled in by the payload before the entry write. Only rax and r11
# (scratch at a function entry; the function isn't variadic) and the flags are used before the
# original prologue. The counters are plain increments: approximate under concurrency, for
# diagnostics only.
.intel_syntax noprefix
.text
.globl _start
_start:
    inc     qword ptr [rip + calls]
    mov     eax, dword ptr [rip + count]
    test    eax, eax
    jz      orig
    cmp     eax, 8
    ja      orig                        # corrupt count: behave like the game
    lea     r11, [rip + stations]
next:
    cmp     rdi, qword ptr [r11]
    je      none
    add     r11, 8
    dec     eax
    jnz     next
orig:
    push    rbp                         # the 7 bytes the entry write replaced
    mov     rbp, rsp
    push    r14
    push    rbx
    jmp     qword ptr [rip + resume]    # the game's function + 7
none:
    inc     qword ptr [rip + nulls]
    xor     eax, eax
    ret

.balign 0x80, 0xCC
resume:   .quad 0                       # +0x80  function + 7
calls:    .quad 0                       # +0x88  every call
nulls:    .quad 0                       # +0x90  answered NULL
count:    .long 0                       # +0x98  used entries in stations (0..8)
magic:    .ascii "NTRK"                 # +0x9C
stations: .fill 8, 8, 0                 # +0xA0  station pointers
.balign 0x100, 0
