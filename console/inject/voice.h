// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Memory shared by a payload and our worker thread inside SceShellUI. The media functions only
 * work from inside that process, so the payload writes one call at a time here and the worker
 * makes it. All decisions stay in the payload; plain 64-bit fields, same layout on both sides.
 */
#pragma once
#include <stdint.h>

#define VOICE_MAGIC 0x3243494f56424d50ull /* "PMBVOIC2" */
#define VOICE_FILE "/data/quint/voice.txt" /* "<pid> <address of struct voice> <address of the event function>", in hex */

struct voice {
    uint64_t magic;
    uint64_t turns;            /* grows while the worker runs */
    uint64_t asked, answered;  /* the payload raises asked last; equal means free */
    uint64_t fn, arg[6], ret;
    double real;               /* a floating point argument */
    uint64_t beat;             /* the payload keeps changing this while it plays */
    uint64_t source, stop, remove; /* stopped and removed when the beat stands still for 5 s */
    uint64_t restore, restore_to;  /* then also called, with this value */
    uint64_t expired;          /* how often that happened */
    uint64_t events, event[64];/* codes from the media framework, newest at (events - 1) % 64 */
    uint8_t data[0x3000];      /* what pointer arguments point to */
};
