// SPDX-License-Identifier: GPL-3.0-or-later
// A pretend screen (60 Hz) and pretend sound (a 48 kHz clock) for tests on Linux.
// It "hears" and "sees" the sync clip: white picture and loud sound at the same moment, and prints
// how far apart they come out. PIP_LOSE_SOUND=n makes the menus "restart" after n seconds.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "menus/sound.h"
#include "plane.h"

#define RING 65536
static int16_t ring[RING * 2];
static int64_t wr, rd, dry, beat_n;
static int open_, hold_, gain_ = 256, lost, loud;
static double flash_at, beep_at, worst;
static int flashes;
static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void compare(void) {
    if (flash_at && beep_at && fabs(flash_at - beep_at) < 0.4) {
        const double d = (flash_at - beep_at) * 1000;
        if (fabs(d) > fabs(worst)) worst = d;
        printf("host: picture %+.1f ms after sound (worst %+.1f, %d)\n", d, worst, ++flashes);
        flash_at = beep_at = 0;
    }
}
static void *speaker(void *a) {
    (void)a;
    const double t0 = now();
    int64_t n = 0;
    int64_t last_beat = -1; int still = 0;
    while (open_ && still < 600) {
        const double due = t0 + (double)n * 256 / 48000, w = due - now();
        if (w > 0) usleep((useconds_t)(w * 1e6));
        n++;
        pthread_mutex_lock(&m);
        still = beat_n == last_beat ? still + 1 : 0;
        last_beat = beat_n;
        int peak = 0;
        if (!hold_ && wr - rd >= 256) {
            for (int i = 0; i < 512; i++) { int v = abs(ring[(rd * 2 + i) % (RING * 2)] * gain_ / 256); if (v > peak) peak = v; }
            rd += 256;
        } else if (!hold_) dry++;
        /* handed over now, heard two grains later: like the port in the console */
        if (peak > 1000 && !loud) { beep_at = now() + 2 * 256.0 / 48000; compare(); }
        loud = peak > 1000;
        pthread_mutex_unlock(&m);
    }
    open_ = 0;
    return NULL;
}
int sound_open(int t) {
    (void)t;
    static pthread_t th; static int once;
    if (once) { open_ = 0; pthread_join(th, NULL); }
    once = 1;
    wr = rd = dry = 0; open_ = 1; hold_ = 0;
    if (pthread_create(&th, NULL, speaker, NULL)) return -1;
    if (getenv("PIP_LOSE_SOUND") && !lost) lost = atoi(getenv("PIP_LOSE_SOUND")) * 48000;
    return 0;
}
const char *sound_problem(void) { return "host"; }
const char *sound_route(void) { return "host"; }
int sound_alive(void) { return open_; }
int sound_room(void) { return RING - 1024 - (int)(wr - rd); }
int sound_write(const int16_t *p, int n) {
    pthread_mutex_lock(&m);
    if (lost > 0 && rd > lost) { lost = -1; open_ = 0; }
    int rc = open_ ? n : -1;
    if (rc > 0) { for (int i = 0; i < n * 2; i++) ring[(wr * 2 + i) % (RING * 2)] = p[i]; wr += n; beat_n++; }
    pthread_mutex_unlock(&m);
    return rc;
}
int64_t sound_queued(void) { return wr - rd; }
int64_t sound_played(void) { return rd; }
int64_t sound_written(void) { return wr; }
int64_t sound_dry(void) { return dry; }
void sound_drop(void) { pthread_mutex_lock(&m); if (wr > rd + 512) wr = rd + 512; pthread_mutex_unlock(&m); }
void sound_hold(int on) { hold_ = on; }
void sound_beat(void) { beat_n++; }
void sound_gain(int p) { gain_ = p * 256 / 100; }
void sound_close(void) { open_ = 0; }

static int up; static double t0; static int white;
int plane_open(void) { up = 1; t0 = now(); return 0; }
void plane_close(void) { up = 0; }
void plane_wait(void) { const double t = now() - t0, n = (floor(t * 60) + 1) / 60; usleep((useconds_t)((n - t) * 1e6) + 1); }
int plane_show(const uint32_t *s, int w, int h, int x, int y, int o) {
    if (!up || x < 0 || y < 0 || x + w > PLANE_W || y + h > PLANE_H) { printf("host: BAD WINDOW %dx%d at %d,%d up %d\n", w, h, x, y, up); return -1; }
    unsigned sum = 0;
    for (int i = 0; i < w * h; i++) sum += s[i] >> 8 & 255;         /* reads all of it, for the memory checker */
    const int lit = sum / (unsigned)(w * h) > 128;
    const char *shot = getenv("PIP_SHOT");
    static int n;
    if (shot && ++n == 60) {
        FILE *f = fopen(shot, "wb");
        if (f) { fprintf(f, "P6 %d %d 255\n", w, h); for (int i = 0; i < w * h; i++) fwrite(&s[i], 1, 3, f); fclose(f); }
    }
    pthread_mutex_lock(&m);
    /* seen from the next refresh on */
    if (lit && !white) { const double t = now() - t0; flash_at = t0 + (floor(t * 60) + 1) / 60; compare(); }
    white = lit;
    pthread_mutex_unlock(&m);
    (void)o;
    return 0;
}
