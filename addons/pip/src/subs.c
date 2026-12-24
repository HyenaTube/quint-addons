// SPDX-License-Identifier: GPL-3.0-or-later
#include "subs.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <ass/ass.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

extern const char pip_font[], pip_font_end[];

/* One picture of picture subtitles (Blu-ray, DVD, DVB), on a canvas of cw x ch. */
struct shot { double at, end; int x, y, w, h, cw, ch; uint32_t *px; };
#define SHOTS 256

static struct {
    pthread_mutex_t lock;
    struct shot shot[SHOTS];
    int shots, bitmap;
    ASS_Library *lib;
    ASS_Renderer *ren;
    ASS_Track *track;
    AVCodecContext *dec;
    AVRational tb;
    double origin, begin;       /* begin: what is taken off the times of this track */
    int own_file, fonts;        /* fonts: some of the last video are loaded */
    int size, delay;
} S = {.lock = PTHREAD_MUTEX_INITIALIZER, .size = 100};

static void quiet(int level, const char *fmt, va_list ap, void *data) { (void)level; (void)fmt; (void)ap; (void)data; }

static int library(void) {
    if (S.ren) return 0;
    if (!S.lib && !(S.lib = ass_library_init())) return -1;
    ass_set_message_cb(S.lib, quiet, NULL);
    ass_add_font(S.lib, "DejaVu Sans", pip_font, (int)(pip_font_end - pip_font));
    if (!(S.ren = ass_renderer_init(S.lib))) return -1;
    ass_set_fonts(S.ren, NULL, "DejaVu Sans", ASS_FONTPROVIDER_NONE, NULL, 0);
    return 0;
}

static void drop_shots(void) {
    for (int i = 0; i < S.shots; i++) free(S.shot[i].px);
    S.shots = 0;
}
static void drop(void) {
    drop_shots();
    S.bitmap = 0;
    avcodec_free_context(&S.dec);
    if (S.track) ass_free_track(S.track);
    S.track = NULL;
    S.own_file = 0;
}

static int start(const AVStream *st) {
    const AVCodecDescriptor *d = avcodec_descriptor_get(st->codecpar->codec_id);
    if (!d || !(d->props & (AV_CODEC_PROP_TEXT_SUB | AV_CODEC_PROP_BITMAP_SUB)) || library()) return -1;
    const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
    if (!c || !(S.dec = avcodec_alloc_context3(c))) return -1;
    avcodec_parameters_to_context(S.dec, st->codecpar);
    S.dec->pkt_timebase = S.tb = st->time_base;
    S.bitmap = !(d->props & AV_CODEC_PROP_TEXT_SUB);
    if (avcodec_open2(S.dec, c, NULL) < 0 || !(S.track = ass_new_track(S.lib))) { drop(); return -1; }
    if (S.dec->subtitle_header) ass_process_codec_private(S.track, (char *)S.dec->subtitle_header, S.dec->subtitle_header_size);
    return 0;
}

static void keep(const AVSubtitle *sub, double at, double end) {
    /* Each one replaces what is still there, and an empty one only takes it away. */
    for (int i = 0; i < S.shots; i++) if (S.shot[i].at < at && S.shot[i].end > at) S.shot[i].end = at;
    for (unsigned i = 0; i < sub->num_rects; i++) {
        const AVSubtitleRect *r = sub->rects[i];
        if (r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1]) continue;
        uint32_t *px = malloc((size_t)r->w * (size_t)r->h * 4);
        if (!px) return;
        for (int y = 0; y < r->h; y++)
            for (int x = 0; x < r->w; x++) px[(size_t)y * (size_t)r->w + (size_t)x] = ((const uint32_t *)(const void *)r->data[1])[r->data[0][y * r->linesize[0] + x]];
        if (S.shots == SHOTS) { free(S.shot[0].px); memmove(S.shot, S.shot + 1, sizeof *S.shot * (SHOTS - 1)); S.shots--; }
        const int cw = S.dec->width > 0 ? S.dec->width : 720, ch = S.dec->height > 0 ? S.dec->height : 576;
        S.shot[S.shots++] = (struct shot){at, end, r->x, r->y, r->w, r->h, cw, ch, px};
    }
}

static void feed(const AVPacket *k) {
    AVSubtitle sub;
    int got = 0;
    if (!S.dec || !S.track || k->pts == AV_NOPTS_VALUE || avcodec_decode_subtitle2(S.dec, &sub, &got, k) < 0 || !got) return;
    if (S.bitmap) {
        const double t = (double)k->pts * av_q2d(S.tb) - S.begin + sub.start_display_time / 1000.0;
        const int limited = sub.end_display_time && sub.end_display_time != UINT32_MAX;
        keep(&sub, t, limited ? t + (sub.end_display_time - sub.start_display_time) / 1000.0 : k->duration > 0 ? t + (double)k->duration * av_q2d(S.tb) : 1e12);
        avsubtitle_free(&sub);
        return;
    }
    const long long at = (long long)(((double)k->pts * av_q2d(S.tb) - S.begin) * 1000) + sub.start_display_time;
    long long len = (long long)((double)k->duration * av_q2d(S.tb) * 1000);
    if (len <= 0) len = sub.end_display_time && sub.end_display_time != UINT32_MAX ? sub.end_display_time - sub.start_display_time : 4000;
    for (unsigned i = 0; i < sub.num_rects; i++)
        if (sub.rects[i]->ass) ass_process_chunk(S.track, sub.rects[i]->ass, (int)strlen(sub.rects[i]->ass), at, len);
    avsubtitle_free(&sub);
}

void subs_origin(double s) { S.origin = s; }
void subs_look(int percent, int delay) { S.size = percent; S.delay = delay; }

void subs_fonts(AVFormatContext *f) {
    pthread_mutex_lock(&S.lock);
    drop();
    if (S.fonts) {
        ass_renderer_done(S.ren);
        ass_library_done(S.lib);
        S.ren = NULL;
        S.lib = NULL;
        S.fonts = 0;
    }
    if (!library()) {
        for (unsigned i = 0; i < f->nb_streams; i++) {
            const AVCodecParameters *c = f->streams[i]->codecpar;
            const AVDictionaryEntry *m = av_dict_get(f->streams[i]->metadata, "mimetype", NULL, 0), *n = av_dict_get(f->streams[i]->metadata, "filename", NULL, 0);
            if (c->codec_type != AVMEDIA_TYPE_ATTACHMENT || c->extradata_size <= 0) continue;
            if (c->codec_id != AV_CODEC_ID_TTF && c->codec_id != AV_CODEC_ID_OTF && !(m && strcasestr(m->value, "font"))) continue;
            ass_add_font(S.lib, n ? n->value : "font", (const char *)c->extradata, c->extradata_size);
            S.fonts++;
        }
        if (S.fonts) ass_set_fonts(S.ren, NULL, "DejaVu Sans", ASS_FONTPROVIDER_NONE, NULL, 0);
    }
    pthread_mutex_unlock(&S.lock);
}

int subs_open(AVFormatContext *f, int stream) {
    pthread_mutex_lock(&S.lock);
    drop();
    S.begin = S.origin;
    const int rc = start(f->streams[stream]);
    pthread_mutex_unlock(&S.lock);
    return rc;
}

int subs_load(const char *url, const char *headers) {
    AVFormatContext *f = NULL;
    AVDictionary *o = NULL;
    const int web = !strncasecmp(url, "http", 4);
    av_dict_set(&o, "protocol_whitelist", web ? "http,https,tcp,tls,crypto" : "file", 0);
    if (web) av_dict_set(&o, "rw_timeout", "10000000", 0);
    if (web && headers && headers[0]) av_dict_set(&o, "headers", headers, 0);
    int rc = avformat_open_input(&f, url, NULL, &o);
    av_dict_free(&o);
    if (rc < 0) return -1;
    int i = -1;
    if (avformat_find_stream_info(f, NULL) >= 0) i = av_find_best_stream(f, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);
    pthread_mutex_lock(&S.lock);
    drop();
    S.begin = 0;
    rc = i < 0 ? -1 : start(f->streams[i]);
    if (!rc) {
        AVPacket *k = av_packet_alloc();
        while (av_read_frame(f, k) >= 0) { if (k->stream_index == i) feed(k); av_packet_unref(k); }
        av_packet_free(&k);
        S.own_file = 1;
    }
    pthread_mutex_unlock(&S.lock);
    avformat_close_input(&f);
    return rc;
}

void subs_packet(const AVPacket *k) {
    pthread_mutex_lock(&S.lock);
    feed(k);
    pthread_mutex_unlock(&S.lock);
}
void subs_flush(void) {
    pthread_mutex_lock(&S.lock);
    if (S.track && !S.own_file) ass_flush_events(S.track);
    if (!S.own_file) drop_shots();
    if (S.dec) avcodec_flush_buffers(S.dec);
    pthread_mutex_unlock(&S.lock);
}
void subs_clear(void) {
    pthread_mutex_lock(&S.lock);
    drop();
    pthread_mutex_unlock(&S.lock);
}

/* Draws one, each pixel the average of what it covers. The canvas is as wide as the video; one with cut-off bars is
 * less high, with the same middle. Enlarged from its middle and its edge that is nearer to the picture's edge. */
static void draw_shot(uint32_t *px, int w, int h, const struct shot *o) {
    const double base = (double)w / o->cw;
    double by = (w < 1000 ? 1.5 : 1.0) * S.size / 100;
    if (o->w * base * by > w * 0.96) by = w * 0.96 / (o->w * base);
    if (o->h * base * by > h * 0.96) by = h * 0.96 / (o->h * base);
    const double k = base * by, top = h / 2.0 + (o->y - o->ch / 2.0) * base, low = top + o->h * base, tall = o->h * k, wide = o->w * k;
    double y0 = top + low > h ? low - tall : top, x0 = (o->x + o->w / 2.0) * base - wide / 2;
    if (y0 + tall > h) y0 = h - tall;
    if (y0 < 0) y0 = 0;
    if (x0 + wide > w) x0 = w - wide;
    if (x0 < 0) x0 = 0;
    const int X = (int)x0, Y = (int)y0;
    for (int y = 0; y < (int)tall && Y + y < h; y++) {
        const int a0 = (int)(y / k), a1 = (int)fmin(o->h, fmax(a0 + 1, (y + 1) / k));
        for (int x = 0; x < (int)wide && X + x < w; x++) {
            const int b0 = (int)(x / k), b1 = (int)fmin(o->w, fmax(b0 + 1, (x + 1) / k));
            unsigned sum = 0, r = 0, g = 0, b = 0, n = 0;
            for (int v = a0; v < a1; v++)
                for (int u = b0; u < b1; u++) {
                    const uint32_t c = o->px[(size_t)v * (size_t)o->w + (size_t)u];
                    const unsigned a = c >> 24;
                    sum += a; r += (c >> 16 & 255) * a; g += (c >> 8 & 255) * a; b += (c & 255) * a; n++;
                }
            if (!sum || !n) continue;
            uint32_t *d = &px[(size_t)(Y + y) * (size_t)w + (size_t)(X + x)];
            const unsigned all = 255 * n, rest = all - sum, c = *d;
            *d = ((c & 255) * rest + r) / all | ((c >> 8 & 255) * rest + g) / all << 8 | ((c >> 16 & 255) * rest + b) / all << 16 | 0xff000000u;
        }
    }
}

void subs_draw(uint32_t *px, int w, int h, double pts) {
    pthread_mutex_lock(&S.lock);
    if (S.bitmap) {
        const double t = pts - S.origin - S.delay / 1000.0;
        for (int i = 0; i < S.shots; i++) if (S.shot[i].at <= t && t < S.shot[i].end) draw_shot(px, w, h, &S.shot[i]);
    } else if (S.track && S.ren) {
        ass_set_frame_size(S.ren, w, h);
        ass_set_font_scale(S.ren, (w < 1000 ? 1.5 : 1.0) * S.size / 100);  /* readable in the small window */
        int change;
        for (const ASS_Image *m = ass_render_frame(S.ren, S.track, (long long)((pts - S.origin) * 1000) - S.delay, &change); m; m = m->next) {
            const unsigned r = m->color >> 24, g = m->color >> 16 & 255, b = m->color >> 8 & 255, a = 255 - (m->color & 255);
            for (int y = 0; y < m->h; y++) {
                uint32_t *d = px + (size_t)(m->dst_y + y) * (size_t)w + m->dst_x;
                const uint8_t *s = m->bitmap + (size_t)y * (size_t)m->stride;
                for (int x = 0; x < m->w; x++) {
                    const unsigned k = s[x] * a / 255, n = 255 - k, c = d[x];
                    if (k) d[x] = ((c & 255) * n + r * k) / 255 | ((c >> 8 & 255) * n + g * k) / 255 << 8 | ((c >> 16 & 255) * n + b * k) / 255 << 16 | 0xff000000u;
                }
            }
        }
    }
    pthread_mutex_unlock(&S.lock);
}
