// SPDX-License-Identifier: GPL-3.0-or-later
// AV1 by dav1d, with the same steps as FFmpeg's decoders: its own AV1 decoder needs a graphics chip.
#pragma once
struct av1;
struct AVCodecParameters;
struct AVFrame;
struct AVPacket;
struct av1 *av1_open(const struct AVCodecParameters *par, int threads);
void av1_close(struct av1 *a);
void av1_flush(struct av1 *a);
int av1_send(struct av1 *a, const struct AVPacket *k);     /* NULL: no more */
int av1_receive(struct av1 *a, struct AVFrame *f);         /* 0, or negative when it needs more */
