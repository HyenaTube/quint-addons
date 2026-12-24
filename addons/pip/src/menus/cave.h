// SPDX-License-Identifier: GPL-3.0-or-later
// Memory shared by the player and its sound thread inside SceShellUI. Only sound that comes from that
// process is mixed over a running game. The player writes PCM into the ring from outside (kernel_proc_copyin) and
// raises `wr`; the thread plays it and raises `rd`, which is also the clock for the picture.
#pragma once
#include <stdint.h>
#define PIP_CAVE_MAGIC 0x31444e5553504950ull /* "PIPSUND1" */
#define PIP_RING 65536u  /* frames, stereo s16, 1.4 s at 48 kHz */
#define PIP_GRAIN 256u
struct pip_cave {
    uint64_t magic;
    uint64_t audio_open, audio_output, audio_close, usleep_fn;
    uint64_t port_type;
    uint64_t wr, rd;             /* frames since the start; the ring holds wr - rd of them */
    uint64_t beat;               /* the player keeps changing this; standing still for 3 s ends the thread */
    uint64_t stop;
    uint64_t state;              /* 0 not started, 1 runs, 2 ended */
    int64_t handle, last;        /* result of open and of the last output */
    uint64_t dry;                /* grains without data */
    uint64_t gain;               /* 0..256 */
    uint64_t thread;
    uint64_t hold;               /* silence without moving rd: pause */
    int16_t out[PIP_GRAIN * 2];
    int16_t ring[PIP_RING * 2];
};
