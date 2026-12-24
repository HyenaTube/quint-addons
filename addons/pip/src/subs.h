// SPDX-License-Identifier: GPL-3.0-or-later
// Subtitles, drawn into the small picture. Text (SRT, ASS, WebVTT, mov_text) and pictures (PGS, VobSub, DVB).
#pragma once
#include <stdint.h>
struct AVFormatContext;
struct AVPacket;
void subs_origin(double seconds);           /* time in the file where it begins */
int subs_open(struct AVFormatContext *f, int stream); /* subtitles inside the video */
int subs_load(const char *url, const char *headers);  /* a file of its own */
void subs_fonts(struct AVFormatContext *f); /* takes the fonts that came inside the video */
void subs_look(int percent, int delay_ms);
void subs_packet(const struct AVPacket *k);
void subs_flush(void);                      /* after a seek */
void subs_clear(void);
void subs_draw(uint32_t *rgba, int w, int h, double pts);
