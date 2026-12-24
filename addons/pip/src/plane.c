// SPDX-License-Identifier: GPL-3.0-or-later
#include "plane.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "sce.h"
#include "tilemap.inc"

#define BUS_OVERLAY 1
#define BUFS 3 /* one shown, one waiting for the refresh, one to draw into */
#define ONE ((((size_t)4 * 9 * PS5_TILE_SIZE * 4) + 0x1ffff) & ~(size_t)0x1ffff)
#define RADIUS 14

int sceVideoOutWaitVblank(int handle);

struct rect { int x, y, w, h; };
static struct {
    int h, next;
    intptr_t pa;
    void *va;
    int64_t flips;
    struct rect was[BUFS];
} p = {.h = -1};

static uint32_t *buffer(int i) { return (uint32_t *)((char *)p.va + ONE * (size_t)i); }

int plane_open(void) {
    if (p.h >= 0) return 0;
    int rc = sceKernelAllocateMainDirectMemory(ONE * BUFS, 0x20000, 3, &p.pa);
    if (rc) { p.pa = 0; return rc; }
    p.va = NULL;
    if ((rc = sceKernelMapDirectMemory(&p.va, ONE * BUFS, 0x33, 0, p.pa, 0x20000))) goto fail;
    memset(p.va, 0, ONE * BUFS);
    memset(p.was, 0, sizeof p.was);
    if ((rc = p.h = sceVideoOutOpen(0xFF, BUS_OVERLAY, 0, NULL)) < 0) goto fail;
    PS5_VideoBuf b[BUFS];
    memset(b, 0, sizeof b);
    for (int i = 0; i < BUFS; i++) b[i].data = buffer(i);
    PS5_VideoAttr at;
    memset(&at, 0, sizeof at);
    sceVideoOutSetBufferAttribute2(&at, PS5_VIDEO_ATTR_BGRA_TILED, 0, PLANE_W, PLANE_H, 0, 0, 0);
    if ((rc = sceVideoOutRegisterBuffers2(p.h, 0, 0, b, BUFS, &at, 0, NULL))) goto fail;
    sceVideoOutSetFlipRate(p.h, 0);
    p.next = 0;
    return 0;
fail:
    plane_close();
    return rc < 0 ? rc : -rc;
}

void plane_close(void) {
    if (p.h >= 0) sceVideoOutClose(p.h);
    p.h = -1;
    if (p.pa) sceKernelReleaseDirectMemory(p.pa, ONE * BUFS); /* unmaps too */
    p.pa = 0;
    p.va = NULL;
}

static inline size_t tile(int x, int y) { return (size_t)(x / 512) * PS5_TILE_SIZE + (size_t)(y / 128) * PLANE_W * 128; }

static void clear(uint32_t *d, struct rect r) {
    for (int y = r.y; y < r.y + r.h; y++)
        for (int x = r.x; x < r.x + r.w; x++) d[tile(x, y) + PS5_tilemap[y % 128][x % 512]] = 0;
}

int plane_show(const uint32_t *s, int w, int h, int px, int py, int opacity) {
    if (p.h < 0 || w < 1 || h < 1 || px < 0 || py < 0 || px + w > PLANE_W || py + h > PLANE_H) return -1;
    uint32_t *d = buffer(p.next);
    struct rect now = {px, py, w, h}, *was = &p.was[p.next];
    if (was->w && memcmp(was, &now, sizeof now)) clear(d, *was);
    *was = now;
    const uint32_t alpha = (uint32_t)opacity << 24;
    const int round = w < PLANE_W;
    for (int y = 0; y < h; y++) {
        const int sy = py + y;
        const uint32_t *in = s + (size_t)y * (size_t)w;
        int cut = 0; /* transparent pixels at both ends of the row: rounded corners */
        int dy = y < RADIUS ? RADIUS - y : y >= h - RADIUS ? y - (h - RADIUS) + 1 : 0;
        if (round && dy) while (cut < RADIUS && (RADIUS - cut) * (RADIUS - cut) + dy * dy > RADIUS * RADIUS + RADIUS) cut++;
        for (int x = 0; x < w;) {
            const int sx = px + x;
            int run = 512 - sx % 512;
            if (run > w - x) run = w - x;
            uint32_t *t = d + tile(sx, sy);
            const __typeof__(PS5_tilemap[0][0]) *m = &PS5_tilemap[sy % 128][sx % 512];
            for (int i = 0; i < run; i++) {
                const int c = x + i;
                t[m[i]] = c < cut || c >= w - cut ? 0 : (in[c] & 0xffffffu) | alpha;
            }
            x += run;
        }
    }
    int rc = sceVideoOutSubmitFlip(p.h, p.next, 1, ++p.flips);
    p.next = (p.next + 1) % BUFS;
    return rc;
}

void plane_wait(void) {
    if (p.h < 0 || sceVideoOutWaitVblank(p.h)) usleep(8000);
}
