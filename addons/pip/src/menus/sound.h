// SPDX-License-Identifier: GPL-3.0-or-later
// Sound that is heard over a running game: 48 kHz stereo s16, played by a thread inside SceShellUI.
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int sound_open(int port_type);              /* 0: ready. Anything else: see sound_problem() */
const char *sound_problem(void);
const char *sound_route(void);              /* how the thread got there */
int sound_alive(void);                      /* 0 when the menus restarted or the thread ended */
int sound_room(void);                       /* frames that fit now */
int sound_write(const int16_t *pcm, int frames); /* frames taken, -1 when it is gone */
int64_t sound_queued(void);                 /* frames written and not played yet */
int64_t sound_played(void);                 /* frames played since sound_open */
int64_t sound_dry(void);                    /* grains played as silence because nothing was there */
void sound_drop(void);                      /* throw away what is queued (seek, pause) */
void sound_gain(int percent);
void sound_close(void);
#ifdef __cplusplus
}
#endif
int64_t sound_written(void);      /* frames handed over since the start; sound_played() reaches this */
void sound_hold(int on);          /* pause: silence, and sound_played() stands still */
void sound_beat(void);            /* call at least every second while nothing is written */
