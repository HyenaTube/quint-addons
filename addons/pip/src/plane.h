// SPDX-License-Identifier: GPL-3.0-or-later
// The picture-in-picture layer: video-out bus 1, which the console shows above the running app.
#pragma once
#include <stdint.h>
#define PLANE_W 1920
#define PLANE_H 1080
int plane_open(void);                 /* 0, or a negative error; fine when already open */
void plane_close(void);               /* gives the layer and its memory back */
/* Shows a w x h picture (R,G,B,A bytes) at x,y and clears whatever was elsewhere. opacity 0..255. */
int plane_show(const uint32_t *rgba, int w, int h, int x, int y, int opacity);
void plane_wait(void);                /* until the next refresh of the screen */
