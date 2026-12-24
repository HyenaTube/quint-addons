// SPDX-License-Identifier: GPL-3.0-or-later
// The sound thread inside SceShellUI. Position independent, no relocations, no library but what the
// player looked up for it.
#include "cave.h"
typedef int (*open_fn)(int, int, int, uint32_t, uint32_t, uint32_t);
typedef int (*output_fn)(int, const void *);
typedef int (*close_fn)(int);
typedef int (*sleep_fn)(unsigned);
__attribute__((section(".entry"), used)) void *pip_run(void *arg) {
    volatile struct pip_cave *c = arg;
    output_fn output = (output_fn)c->audio_output;
    int h = ((open_fn)c->audio_open)(0xFF, (int)c->port_type, 0, PIP_GRAIN, 48000, 1);
    c->handle = h;
    if (h < 0) { c->state = 2; return 0; }
    uint64_t beat = c->beat;
    unsigned still = 0;                     /* grains (5.3 ms) since the beat moved */
    while (!c->stop && still < 600) {
        if (c->beat != beat) { beat = c->beat; still = 0; } else still++;
        uint64_t rd = c->rd, wr = __atomic_load_n(&c->wr, __ATOMIC_ACQUIRE);
        int g = (int)c->gain;
        if (!c->hold && wr - rd >= PIP_GRAIN && wr - rd <= PIP_RING) {
            for (unsigned i = 0; i < PIP_GRAIN * 2; i++)
                c->out[i] = (int16_t)(c->ring[((rd % PIP_RING) * 2 + i) % (PIP_RING * 2)] * g / 256);
            __atomic_store_n(&c->rd, rd + PIP_GRAIN, __ATOMIC_RELEASE);
        } else {
            for (unsigned i = 0; i < PIP_GRAIN * 2; i++) c->out[i] = 0;
            if (!c->hold) c->dry++;
        }
        int rc = output(h, (const void *)c->out);   /* waits until the grain before is done */
        c->last = rc;
        if (rc < 0) ((sleep_fn)c->usleep_fn)(5000);
    }
    output(h, 0);
    ((close_fn)c->audio_close)(h);
    __atomic_store_n(&c->state, 2, __ATOMIC_RELEASE);
    return 0;
}
