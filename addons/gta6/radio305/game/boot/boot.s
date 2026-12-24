/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
# One-shot bootstrap (docs/gta6-radio-re.md, "No ptrace on the game").
#
# Lives in the eboot's free bss gap and is entered as the radio wave player's vtable slot 0
# (GenerateFrame(this)) while the slot is temporarily pointed at it. Exactly one caller wins the
# request word and calls the game's own libkernel mmap(blk, size, RW, ANON|PRIVATE|FIXED|EXCL)
# on its own (audio) thread, then touches every page so the physical-write path finds them.
# Every call, the winner's included, then continues into the old slot 0, so audio never stops.
#
# Position independent; everything it needs sits in the data block at +0xC0, filled in by the
# payload before the slot swap. No register an argument could live in is changed on the way to
# the old slot (r11 and rax are scratch at a function entry, and GenerateFrame is not variadic).
#
# flag: 0 = waiting, 1 = taken (mmap running), 2 = done (result/err valid)
.intel_syntax noprefix
.text
.globl _start
_start:
    cmp     dword ptr [rip + flag], 0
    jne     chain                       # fast path after the first call: no locked op
    xor     eax, eax
    mov     r11d, 1
    lock cmpxchg dword ptr [rip + flag], r11d
    jne     chain                       # another thread won
    push    rdi                         # entry rsp = 8 (mod 16); 7 pushes -> aligned for the call
    push    rsi
    push    rdx
    push    rcx
    push    r8
    push    r9
    push    rbx
    mov     rdi, qword ptr [rip + blk]
    mov     rsi, qword ptr [rip + size]
    mov     edx, 3                      # PROT_READ | PROT_WRITE (RWX is set later by the kernel)
    mov     ecx, 0x5012                 # MAP_ANON 0x1000 | MAP_EXCL 0x4000 | MAP_FIXED 0x10 | MAP_PRIVATE 0x2
    mov     r8, -1
    xor     r9d, r9d
    mov     rax, qword ptr [rip + fn_mmap]
    call    rax
    mov     qword ptr [rip + result], rax
    cmp     rax, qword ptr [rip + blk]
    jne     failed
    mov     rcx, qword ptr [rip + size]
    xor     edx, edx
touch:
    mov     byte ptr [rax + rdx], 0
    add     rdx, 0x1000
    cmp     rdx, rcx
    jb      touch
    jmp     done
failed:
    mov     rax, qword ptr [rip + fn_error]
    test    rax, rax
    jz      done
    call    rax                         # int* __error(void)
    mov     eax, dword ptr [rax]
    mov     dword ptr [rip + err], eax
done:
    mov     dword ptr [rip + flag], 2
    pop     rbx
    pop     r9
    pop     r8
    pop     rcx
    pop     rdx
    pop     rsi
    pop     rdi
chain:
    jmp     qword ptr [rip + old]

.org 0xC0
flag:     .long 0       # +0xC0
err:      .long 0       # +0xC4
result:   .quad 0       # +0xC8
old:      .quad 0       # +0xD0  old slot 0
fn_mmap:  .quad 0       # +0xD8  libkernel mmap in the game
fn_error: .quad 0       # +0xE0  libkernel __error in the game (0 = skip)
blk:      .quad 0       # +0xE8  block address (fixed)
size:     .quad 0       # +0xF0  block size
.org 0x100
