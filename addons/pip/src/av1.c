// SPDX-License-Identifier: GPL-3.0-or-later
#include "av1.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <dav1d/dav1d.h>
#include <libavcodec/avcodec.h>

struct av1 { Dav1dContext *c; uint8_t *head; size_t head_n; int fresh; };

static void quiet(void *cookie, const char *fmt, va_list ap) { (void)cookie; (void)fmt; (void)ap; }

struct av1 *av1_open(const AVCodecParameters *par, int threads) {
    struct av1 *a = calloc(1, sizeof *a);
    Dav1dSettings s;
    dav1d_default_settings(&s);
    s.n_threads = threads;
    s.logger.callback = quiet;
    if (!a || dav1d_open(&a->c, &s)) { free(a); return NULL; }
    /* "av1C": four bytes, then the sequence header, which some files have only there. */
    if (par->extradata_size > 4 && par->extradata[0] == 0x81 && (a->head = malloc((size_t)par->extradata_size - 4)))
        memcpy(a->head, par->extradata + 4, a->head_n = (size_t)par->extradata_size - 4);
    a->fresh = 1;
    return a;
}
void av1_close(struct av1 *a) {
    if (!a) return;
    dav1d_close(&a->c);
    free(a->head);
    free(a);
}
void av1_flush(struct av1 *a) { dav1d_flush(a->c); a->fresh = 1; }

static int give(struct av1 *a, const uint8_t *b, size_t n, int64_t pts) {
    Dav1dData d;
    uint8_t *to = dav1d_data_create(&d, n);
    if (!to) return -1;
    memcpy(to, b, n);
    d.m.timestamp = pts;
    const int rc = dav1d_send_data(a->c, &d);
    if (rc < 0) dav1d_data_unref(&d);
    return rc;
}
int av1_send(struct av1 *a, const AVPacket *k) {
    if (!k || !k->size) return 0;            /* asking for pictures again brings out the rest */
    if (a->fresh && a->head) give(a, a->head, a->head_n, AV_NOPTS_VALUE);
    a->fresh = 0;
    return give(a, k->data, (size_t)k->size, k->pts != AV_NOPTS_VALUE ? k->pts : k->dts);
}

static void done(void *opaque, uint8_t *data) { (void)data; dav1d_picture_unref(opaque); free(opaque); }

int av1_receive(struct av1 *a, AVFrame *f) {
    static const enum AVPixelFormat F[4][3] = {
        {AV_PIX_FMT_GRAY8, AV_PIX_FMT_GRAY10, AV_PIX_FMT_GRAY12}, {AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUV420P10, AV_PIX_FMT_YUV420P12},
        {AV_PIX_FMT_YUV422P, AV_PIX_FMT_YUV422P10, AV_PIX_FMT_YUV422P12}, {AV_PIX_FMT_YUV444P, AV_PIX_FMT_YUV444P10, AV_PIX_FMT_YUV444P12}};
    Dav1dPicture *p = calloc(1, sizeof *p);
    if (!p) return -1;
    const int rc = dav1d_get_picture(a->c, p);
    if (rc < 0) { free(p); return rc; }
    av_frame_unref(f);
    if (!(f->buf[0] = av_buffer_create(p->data[0], 1, done, p, AV_BUFFER_FLAG_READONLY))) { done(p, NULL); return -1; }
    for (int i = 0; i < 3; i++) { f->data[i] = p->data[i]; f->linesize[i] = (int)p->stride[i > 0]; }
    f->width = p->p.w;
    f->height = p->p.h;
    f->format = F[p->p.layout][p->p.bpc == 8 ? 0 : p->p.bpc == 10 ? 1 : 2];
    f->colorspace = (enum AVColorSpace)p->seq_hdr->mtrx;      /* the same numbers in both */
    f->color_primaries = (enum AVColorPrimaries)p->seq_hdr->pri;
    f->color_trc = (enum AVColorTransferCharacteristic)p->seq_hdr->trc;
    f->color_range = p->seq_hdr->color_range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    f->pts = f->best_effort_timestamp = p->m.timestamp;
    return 0;
}
