// SPDX-License-Identifier: GPL-3.0-or-later
//
// Threads of one playback:
//   reader   opens the address, puts packets into the queues, seeks
//   pictures decodes, shrinks to the size of the PiP window, draws subtitles
//   sound    decodes, converts to 48 kHz stereo, fills the ring in the menus
//   show     once per refresh of the screen: picks the picture that belongs to the sound heard NOW
//
// The sound that has really been played is the only clock. The picture follows it, so both stay
// together whatever the network, the decoder or the game do. If the sound stops, the picture stops.
#include "player.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include "av1.h"
#include "menus/sound.h"
#include "plane.h"
#include "subs.h"
#include "web.h"

#define RATE 48000
#define GRAIN 256
#define SOUND_AHEAD (RATE * 3 / 10)          /* sound in the ring; short, so seeking reacts fast */
#define SOUND_LATENCY (3.0 * GRAIN / RATE)   /* when `played` moves, the grain it counts waits behind two others */
#define QUEUE_BYTES (48u << 20)
#define QUEUE_SECONDS 30.0
#define RESUME_SECONDS 2.0                   /* wanted after running dry */
#define PICTURES 6
#define MARKS 256
#define MARGIN 48

struct packet { struct packet *next; AVPacket *p; int serial; };
struct queue { struct packet *first, *last; int count; size_t bytes; double newest, oldest; };
struct picture { uint32_t *px; int w, h; double pts; int serial; };
struct mark { int64_t at; double pts; int serial; };

struct play {
    pthread_t reader, pictures, sound, show;
    atomic_int quit;
    char url[2048], headers[4096], subs_url[2048], next_subs[2048];
    double start_at;

    AVFormatContext *f;
    int v, a, s;
    AVCodecContext *vc, *ac;
    struct av1 *av1;                     /* decodes instead of vc */
    double origin;                      /* time in the file where it begins */

    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct queue vq, aq;
    int serial;                         /* grows with every seek; older data is thrown away */
    int eof, seek_wanted, new_audio, new_subs;
    double seek_to, target;
    double io_deadline, read_since;     /* read_since: when the running read began, or 0 */

    struct picture pic[PICTURES];
    int head, count, video_done, audio_done;

    struct mark mark[MARKS];            /* which time in the file each piece of the ring has */
    int marks;
    int64_t last_played; double last_at;
    int has_sound;                      /* the sound clock is in use */
    double wall; int wall_set;          /* clock of files without sound */
    int buffering, primed;              /* primed: 1 pictures ready, 2 sound ready */
};

static struct {
    pthread_mutex_t ctl;                /* one start or stop at a time */
    pthread_mutex_t lock;               /* the status below */
    struct play *now;
    struct pip_status st;
    int paused;
    double sum, worst, since; int n;
} P = {.ctl = PTHREAD_MUTEX_INITIALIZER, .lock = PTHREAD_MUTEX_INITIALIZER,
       .st = {.volume = 100, .corner = 1, .x = 100, .subs_on = 1, .subs_size = 100, .size = 33, .opacity = 100}};

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }

static void problem(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&P.lock);
    vsnprintf(P.st.problem, sizeof P.st.problem, fmt, ap);
    pthread_mutex_unlock(&P.lock);
    va_end(ap);
    printf("player: %s\n", P.st.problem);
}

/* ---- packets ---- */

static void q_clear(struct queue *q) {
    for (struct packet *k = q->first, *n; k; k = n) { n = k->next; av_packet_free(&k->p); free(k); }
    memset(q, 0, sizeof *q);
}
static double q_seconds(const struct queue *q) { return q->count > 1 && q->newest > q->oldest ? q->newest - q->oldest : 0; }
/* Takes the content of k. */
static void q_put(struct play *p, struct queue *q, AVPacket *k, double t) {
    struct packet *n = calloc(1, sizeof *n);
    if (!n || !(n->p = av_packet_alloc())) { free(n); av_packet_unref(k); return; }
    av_packet_move_ref(n->p, k);
    n->serial = p->serial;
    if (!q->first) { q->first = n; q->oldest = q->newest = t; } else q->last->next = n;
    q->last = n;
    q->count++;
    q->bytes += (size_t)n->p->size;
    if (t > q->newest) q->newest = t;
    pthread_cond_broadcast(&p->cond);
}
/* 1 packet, 0 end of the file, -1 quit */
static int q_get(struct play *p, struct queue *q, AVRational tb, AVPacket *out, int *serial) {
    int rc = -1;
    pthread_mutex_lock(&p->lock);
    while (!p->quit) {
        struct packet *k = q->first;
        if (k) {
            q->first = k->next;
            if (!q->first) q->last = NULL;
            q->count--;
            q->bytes -= (size_t)k->p->size;
            const int64_t ts = k->p->dts != AV_NOPTS_VALUE ? k->p->dts : k->p->pts;
            if (ts != AV_NOPTS_VALUE) q->oldest = (double)ts * av_q2d(tb);
            av_packet_move_ref(out, k->p);
            *serial = k->serial;
            av_packet_free(&k->p);
            free(k);
            pthread_cond_broadcast(&p->cond);
            rc = 1;
            break;
        }
        if (p->eof) { *serial = p->serial; rc = 0; break; }
        pthread_cond_wait(&p->cond, &p->lock);
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}
/* After the end: sleep until a seek or quit. */
static void wait_serial(struct play *p, int serial) {
    pthread_mutex_lock(&p->lock);
    while (!p->quit && p->serial == serial) pthread_cond_wait(&p->cond, &p->lock);
    pthread_mutex_unlock(&p->lock);
}

/* ---- the clock ---- */

/* Time in the file of the sound that leaves the console now. Call with the lock held. */
static int sound_clock(struct play *p, double *out) {
    const int64_t played = sound_played();
    const double t = now_s();
    if (played != p->last_played) { p->last_played = played; p->last_at = t; }
    double inside = t - p->last_at;                 /* `played` moves in steps of 5.3 ms */
    if (inside > (double)GRAIN / RATE) inside = (double)GRAIN / RATE;
    const struct mark *best = NULL;
    for (int i = p->marks - 1; i >= 0 && i > p->marks - MARKS; i--) {
        const struct mark *m = &p->mark[i % MARKS];
        if (m->serial != p->serial) break;
        best = m;
        if (m->at <= played) break;
    }
    if (!best) return 0;
    *out = best->pts + (double)(played - best->at) / RATE + inside - SOUND_LATENCY;
    return 1;
}

/* ---- reader ---- */

static int stop_io(void *arg) {
    struct play *p = arg;
    /* Cutting a read short can lose bytes, so a seek does that only to one that hangs. */
    return p->quit || (p->seek_wanted && p->read_since > 0 && now_s() > p->read_since + 3) || (p->io_deadline > 0 && now_s() > p->io_deadline);
}

static void track_name(const AVStream *st, char *o, size_t n) {
    const AVDictionaryEntry *l = av_dict_get(st->metadata, "language", NULL, 0), *t = av_dict_get(st->metadata, "title", NULL, 0);
    snprintf(o, n, "%s%s%s (%s%s)", l ? l->value : "", l && t ? " " : "", t ? t->value : l ? "" : "Track",
             avcodec_get_name(st->codecpar->codec_id), st->codecpar->ch_layout.nb_channels > 2 ? ", surround" : "");
}
static void list_tracks(struct play *p) {
    pthread_mutex_lock(&P.lock);
    int n = 0;
    for (unsigned i = 0; i < p->f->nb_streams && n < 31; i++) {
        const AVStream *st = p->f->streams[i];
        const int t = st->codecpar->codec_type;
        if (t != AVMEDIA_TYPE_AUDIO && t != AVMEDIA_TYPE_SUBTITLE) continue;
        struct pip_track *k = &P.st.track[n++];
        k->id = (int)i;
        k->kind = t == AVMEDIA_TYPE_AUDIO ? 'a' : 's';
        k->on = (int)i == (t == AVMEDIA_TYPE_AUDIO ? p->a : p->s);
        track_name(st, k->name, sizeof k->name);
    }
    if (p->subs_url[0]) {
        struct pip_track *k = &P.st.track[n++];
        *k = (struct pip_track){.id = 1000, .kind = 's', .on = p->s == 1000};
        snprintf(k->name, sizeof k->name, "From the sender");
    }
    P.st.tracks = n;
    pthread_mutex_unlock(&P.lock);
}

/* The best picture that is not larger than 1080p: the window is small, more would be wasted work. */
static int pick_video(AVFormatContext *f) {
    int best = -1, score = -1;
    for (unsigned i = 0; i < f->nb_streams; i++) {
        const AVStream *st = f->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || (st->disposition & AV_DISPOSITION_ATTACHED_PIC)) continue;
        const int h = st->codecpar->height, s = h <= 1088 ? 10000 + h : 9000 - h / 4;
        if (s > score) { score = s; best = (int)i; }
    }
    return best;
}

static AVCodecContext *open_codec(struct play *p, int i, int threads) {
    const AVCodecParameters *par = p->f->streams[i]->codecpar;
    const AVCodec *c = avcodec_find_decoder(par->codec_id);
    AVCodecContext *x = c ? avcodec_alloc_context3(c) : NULL;
    if (!x) return NULL;
    avcodec_parameters_to_context(x, par);
    x->pkt_timebase = p->f->streams[i]->time_base;
    x->thread_count = threads;
    if (avcodec_open2(x, c, NULL) < 0) avcodec_free_context(&x);
    return x;
}

static void use_streams(struct play *p) {
    for (unsigned i = 0; i < p->f->nb_streams; i++)
        p->f->streams[i]->discard = (int)i == p->v || (int)i == p->a || (int)i == p->s ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
}
static void open_subs(struct play *p, int id) {
    subs_clear();
    p->s = id;
    if (id < 0) return;
    if (id == 1000) {
        if (subs_load(p->subs_url, p->headers)) { p->s = -1; problem("The subtitles could not be loaded"); }
    } else if (subs_open(p->f, id)) { p->s = -1; problem("These subtitles cannot be read"); }
}

/* The subtitles inside the file to begin with: the full English ones, else what the file prefers. */
static int pick_subs(AVFormatContext *f) {
    int best = -1, score = 0;
    for (unsigned i = 0; i < f->nb_streams; i++) {
        const AVStream *st = f->streams[i];
        const AVCodecDescriptor *d = avcodec_descriptor_get(st->codecpar->codec_id);
        if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE || !d || !(d->props & (AV_CODEC_PROP_TEXT_SUB | AV_CODEC_PROP_BITMAP_SUB))) continue;
        const AVDictionaryEntry *l = av_dict_get(st->metadata, "language", NULL, 0), *t = av_dict_get(st->metadata, "title", NULL, 0);
        int s = d->props & AV_CODEC_PROP_TEXT_SUB ? 10 : 9;   /* text looks better in a small window */
        if (l && !strncasecmp(l->value, "en", 2)) s += 6;
        if (st->disposition & AV_DISPOSITION_DEFAULT) s += 3;
        if (st->disposition & AV_DISPOSITION_FORCED || (t && (strcasestr(t->value, "sign") || strcasestr(t->value, "song") || strcasestr(t->value, "forced")))) s -= 8;
        if (s > score) { score = s; best = (int)i; }
    }
    return best;
}

static void *sound_thread(void *arg);
static void *picture_thread(void *arg);
static void *show_thread(void *arg);

/* What a server that FFmpeg cannot read really says: for the log only. */
static void look_at(struct play *p) {
    char host[128], path[1500] = "/", b[512], req[2048];
    int port = 80;
    if (sscanf(p->url, "http://%127[^:/]:%d%1499[^\n]", host, &port, path) < 2 && sscanf(p->url, "http://%127[^:/]%1499[^\n]", host, path) < 1) return;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) return;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    const struct timeval tv = {6, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) web_log("player: %s:%d does not take connections: %s", host, port, strerror(errno));
    else {
        const int n = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", path, host, port);
        send(fd, req, (size_t)n, 0);
        const ssize_t k = recv(fd, b, sizeof b - 1, 0);
        if (k <= 0) web_log("player: %s:%d connects but says nothing (%s)", host, port, k ? strerror(errno) : "closed");
        else {
            char hex[100] = "";
            b[k] = 0;
            for (int i = 0; i < 24 && i < k; i++) snprintf(hex + i * 3, 4, "%02x ", (unsigned char)b[i]);
            web_log("player: %s:%d answers %s| %.400s", host, port, hex, b);
        }
    }
    close(fd);
}

/* way 0: as players do. 1: without asking for a part, for simple servers in phone apps that stumble over it. */
static int open_way(struct play *p, int way, double patience) {
    AVDictionary *o = NULL;
    if (!(p->f = avformat_alloc_context())) return AVERROR(ENOMEM);
    p->f->interrupt_callback = (AVIOInterruptCB){stop_io, p};
    p->io_deadline = now_s() + patience;
    if (!strncasecmp(p->url, "http", 4)) {
        av_dict_set(&o, "reconnect", "1", 0);
        av_dict_set(&o, "reconnect_on_network_error", "1", 0);
        av_dict_set(&o, "reconnect_delay_max", "4", 0);
        av_dict_set(&o, "rw_timeout", "15000000", 0);
        av_dict_set(&o, "icy", "0", 0);
        if (way) av_dict_set(&o, "seekable", "0", 0);
        av_dict_set(&o, "protocol_whitelist", "http,https,tcp,tls,crypto,data,httpproxy", 0);
        av_dict_set(&o, "allowed_extensions", "ALL", 0);     /* HLS pieces with odd names */
        if (p->headers[0]) av_dict_set(&o, "headers", p->headers, 0);
        if (!strcasestr(p->headers, "user-agent:")) av_dict_set(&o, "user_agent", "Mozilla/5.0 (PlayStation 5) ps5-pip", 0);
    } else av_dict_set(&o, "protocol_whitelist", "file,crypto,data", 0);
    int rc = avformat_open_input(&p->f, p->url, NULL, &o);   /* frees and clears p->f when it fails */
    av_dict_free(&o);
    if (rc >= 0) { p->io_deadline = now_s() + 30; rc = avformat_find_stream_info(p->f, NULL); if (rc < 0) avformat_close_input(&p->f); }
    return rc;
}

static int open_all(struct play *p) {
    const int web = !strncasecmp(p->url, "http", 4);
    const double began = now_s();
    web_log("player: opening %.900s", p->url);
    int rc = open_way(p, 0, 25);
    if (rc < 0 && !p->quit && web && rc != AVERROR_HTTP_NOT_FOUND && rc != AVERROR_HTTP_UNAUTHORIZED && rc != AVERROR_HTTP_FORBIDDEN) {
        web_log("player: no luck after %.1f s: %s; trying the simple way", now_s() - began, rc == AVERROR_EXIT ? "no answer" : av_err2str(rc));
        look_at(p);
        if (!p->quit) rc = open_way(p, 1, 20);
    }
    if (p->quit) { web_log("player: stopped by the sender while opening, after %.1f s", now_s() - began); return -1; }
    if (rc < 0) { problem("Cannot open the video: %s", rc == AVERROR_EXIT ? "the sender does not answer" : av_err2str(rc)); return -1; }
    /* A stream made while it is sent has no length: its end is the end, asking again would start it over. */
    if (web && p->f->pb && avio_size(p->f->pb) <= 0) av_opt_set(p->f->pb, "reconnect", "0", AV_OPT_SEARCH_CHILDREN);
    web_log("player: open after %.1f s: %s", now_s() - began, p->f->iformat->name);
    for (unsigned i = 0; i < p->f->nb_streams; i++) {
        const AVCodecParameters *c = p->f->streams[i]->codecpar;
        web_log("player: stream %u: %s %s %dx%d", i, av_get_media_type_string(c->codec_type) ? av_get_media_type_string(c->codec_type) : "?", avcodec_get_name(c->codec_id), c->width, c->height);
    }
    p->v = pick_video(p->f);
    p->a = av_find_best_stream(p->f, AVMEDIA_TYPE_AUDIO, -1, p->v, NULL, 0);
    if (p->a < 0) p->a = -1;
    if (p->v < 0 && p->a < 0) { problem("There is no video or sound at this address"); return -1; }
    if (p->v >= 0 && !(p->vc = open_codec(p, p->v, 3))) {
        problem("This picture format is not supported: %s", avcodec_get_name(p->f->streams[p->v]->codecpar->codec_id));
        return -1;
    }
    if (p->v >= 0 && p->vc->codec_id == AV_CODEC_ID_AV1 && !(p->av1 = av1_open(p->f->streams[p->v]->codecpar, 4))) { problem("The AV1 decoder does not start"); return -1; }
    if (p->a >= 0 && !(p->ac = open_codec(p, p->a, 1))) { problem("This sound format is not supported"); p->a = -1; }
    p->origin = p->f->start_time != AV_NOPTS_VALUE ? (double)p->f->start_time / AV_TIME_BASE : 0;
    subs_origin(p->origin);
    if (p->a >= 0) {
        if (!sound_alive() && sound_open(0)) {
            problem("No sound: %s", sound_problem());
            avcodec_free_context(&p->ac);
            p->a = -1;
        } else {
            sound_hold(1);
            sound_drop();
            sound_gain(P.st.muted ? 0 : P.st.volume);
            p->has_sound = 1;
        }
    }
    subs_fonts(p->f);
    open_subs(p, p->subs_url[0] ? 1000 : P.st.subs_on ? pick_subs(p->f) : -1);
    use_streams(p);
    pthread_mutex_lock(&P.lock);
    P.st.duration = p->f->duration > 0 ? (double)p->f->duration / AV_TIME_BASE : 0;
    if (p->v >= 0) snprintf(P.st.video, sizeof P.st.video, "%s %dx%d", avcodec_get_name(p->vc->codec_id), p->vc->width, p->vc->height);
    if (p->a >= 0) snprintf(P.st.audio, sizeof P.st.audio, "%s %d ch", avcodec_get_name(p->ac->codec_id), p->ac->ch_layout.nb_channels);
    snprintf(P.st.sound, sizeof P.st.sound, "%s", p->has_sound ? sound_route() : "none");
    const AVDictionaryEntry *t = av_dict_get(p->f->metadata, "title", NULL, 0);
    if (!P.st.title[0] && t) snprintf(P.st.title, sizeof P.st.title, "%s", t->value);
    pthread_mutex_unlock(&P.lock);
    list_tracks(p);
    return 0;
}

static void do_seek(struct play *p, double to) {
    const int64_t ts = (int64_t)((to + p->origin) * AV_TIME_BASE);
    p->io_deadline = now_s() + 30;
    /* A read that was cut short for this seek leaves its error behind. */
    if (p->f->pb) p->f->pb->error = p->f->pb->eof_reached = 0;
    int rc = avformat_seek_file(p->f, -1, INT64_MIN, ts, ts, 0);
    if (rc < 0) rc = avformat_seek_file(p->f, -1, INT64_MIN, ts, INT64_MAX, 0);
    pthread_mutex_lock(&p->lock);
    if (rc >= 0) {
        q_clear(&p->vq);
        q_clear(&p->aq);
        p->serial++;
        p->target = to + p->origin;
        p->eof = p->video_done = p->audio_done = p->count = 0;
        p->primed = p->buffering = p->wall_set = 0;
        if (p->has_sound) { sound_hold(1); sound_drop(); }
        subs_flush();
    } else printf("player: seek failed: %s\n", av_err2str(rc));
    pthread_cond_broadcast(&p->cond);
    pthread_mutex_unlock(&p->lock);
}

static void *reader_thread(void *arg) {
    struct play *p = arg;
    p->target = -1e18;
    if (open_all(p)) {
        pthread_mutex_lock(&P.lock);
        if (!p->quit) P.st.state = PIP_FAILED;
        pthread_mutex_unlock(&P.lock);
        return NULL;
    }
    if (p->start_at > 1) do_seek(p, p->start_at);
    const int has_v = p->v >= 0 && !pthread_create(&p->pictures, NULL, picture_thread, p);
    const int has_a = p->a >= 0 && !pthread_create(&p->sound, NULL, sound_thread, p);
    const int has_s = !pthread_create(&p->show, NULL, show_thread, p);
    AVPacket *k = av_packet_alloc();
    int errors = 0;
    while (!p->quit) {
        pthread_mutex_lock(&p->lock);
        const int full = p->vq.bytes + p->aq.bytes > QUEUE_BYTES ||
            ((p->v < 0 || q_seconds(&p->vq) > QUEUE_SECONDS) && (p->a < 0 || q_seconds(&p->aq) > QUEUE_SECONDS));
        if (!p->seek_wanted && p->new_audio == -2 && p->new_subs == -2 && (full || p->eof)) {
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_nsec += 100000000;
            if (t.tv_nsec >= 1000000000) { t.tv_nsec -= 1000000000; t.tv_sec++; }
            pthread_cond_timedwait(&p->cond, &p->lock, &t);
            pthread_mutex_unlock(&p->lock);
            continue;
        }
        int seek = p->seek_wanted;
        const int na = p->new_audio, ns = p->new_subs;
        double to = p->seek_to;
        p->seek_wanted = 0;
        p->new_audio = p->new_subs = -2;
        if (p->next_subs[0]) { strcpy(p->subs_url, p->next_subs); p->next_subs[0] = 0; }
        pthread_mutex_unlock(&p->lock);
        if (na != -2 || ns != -2) {                  /* another track: go on with it at the same place */
            if (na >= 0 && p->a >= 0) p->a = na;     /* the sound thread opens the new decoder */
            if (ns != -2) open_subs(p, ns);
            use_streams(p);
            list_tracks(p);
            /* What was read ahead lacks the new track; a file of its own is there at once. */
            if (!seek && (na != -2 || (ns >= 0 && ns != 1000))) { seek = 1; to = P.st.position; }
        }
        if (seek) do_seek(p, to);
        p->io_deadline = now_s() + 40;
        p->read_since = now_s();
        const int rc = av_read_frame(p->f, k);
        p->read_since = 0;
        if (rc < 0) {
            if (p->quit) break;
            if (p->seek_wanted) continue;
            if (rc == AVERROR_EXIT && p->f->pb) p->f->pb->error = p->f->pb->eof_reached = 0;
            if (rc == AVERROR(EAGAIN)) { usleep(10000); continue; }
            if (rc != AVERROR_EOF && ++errors < 5) { usleep(300000); continue; }
            if (rc != AVERROR_EOF) problem("The connection ended: %s", av_err2str(rc));
            pthread_mutex_lock(&p->lock);
            p->eof = 1;
            pthread_cond_broadcast(&p->cond);
            pthread_mutex_unlock(&p->lock);
            continue;
        }
        errors = 0;
        if (p->seek_wanted) { av_packet_unref(k); continue; }
        const int64_t ts = k->dts != AV_NOPTS_VALUE ? k->dts : k->pts;
        const int i = k->stream_index;
        if (i == p->s) subs_packet(k);
        pthread_mutex_lock(&p->lock);
        struct queue *q = i == p->v ? &p->vq : i == p->a ? &p->aq : NULL;
        if (q) q_put(p, q, k, ts == AV_NOPTS_VALUE ? q->newest : (double)ts * av_q2d(p->f->streams[i]->time_base));
        pthread_mutex_unlock(&p->lock);
        av_packet_unref(k);
    }
    av_packet_free(&k);
    pthread_mutex_lock(&p->lock);
    pthread_cond_broadcast(&p->cond);
    pthread_mutex_unlock(&p->lock);
    if (has_v) pthread_join(p->pictures, NULL);
    if (has_a) pthread_join(p->sound, NULL);
    if (has_s) pthread_join(p->show, NULL);
    return NULL;
}

/* ---- sound ---- */

/* Puts n frames into the ring and remembers which time they have. */
static void sound_put(struct play *p, const int16_t *pcm, int n, double pts, int serial) {
    for (int from = 0; from < n && !p->quit;) {
        if (sound_queued() >= SOUND_AHEAD) {
            pthread_mutex_lock(&p->lock);
            const int same = p->serial == serial;
            if (same) p->primed |= 2;
            pthread_mutex_unlock(&p->lock);
            if (!same) return;
            usleep(4000);
            continue;
        }
        const int c = n - from > 1024 ? 1024 : n - from;
        /* All under the lock, so that no seek comes between the check, the write and the mark. */
        pthread_mutex_lock(&p->lock);
        if (p->serial != serial) { pthread_mutex_unlock(&p->lock); return; }
        const struct mark m = {sound_written(), pts + (double)from / RATE, serial};
        const int w = sound_write(pcm + from * 2, c);
        if (w > 0) p->mark[p->marks++ % MARKS] = m;
        pthread_mutex_unlock(&p->lock);
        if (w >= 0) { from += w; continue; }
        printf("player: the sound went away\n");     /* the menus restarted: put the thread in again */
        for (int i = 0; i < 20 && !p->quit; i++) usleep(100000);
        if (p->quit) return;
        if (sound_open(0)) { problem("The sound was lost: %s", sound_problem()); continue; }
        sound_gain(P.st.muted ? 0 : P.st.volume);
        pthread_mutex_lock(&p->lock);
        p->marks = 0;
        pthread_mutex_unlock(&p->lock);
    }
}

static void *sound_thread(void *arg) {
    struct play *p = arg;
    AVPacket *k = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    SwrContext *swr = NULL;
    AVChannelLayout in = {0};
    int in_rate = 0, in_fmt = -1, stream = p->a, serial = -1;
    int16_t *pcm = malloc(RATE * 4);
    double next = 0;                                 /* for sound without times */
    while (!p->quit && pcm) {
        int s;
        const int got = q_get(p, &p->aq, p->f->streams[stream]->time_base, k, &s);
        if (got < 0) break;
        if (s != serial) {
            const int want = p->a;
            AVCodecContext *n = want != stream ? open_codec(p, want, 1) : NULL;
            if (n) { avcodec_free_context(&p->ac); p->ac = n; stream = want; } else avcodec_flush_buffers(p->ac);
            swr_free(&swr);
            serial = s;
        }
        if (avcodec_send_packet(p->ac, got ? k : NULL) < 0 && got) { av_packet_unref(k); continue; }
        av_packet_unref(k);
        while (!p->quit && avcodec_receive_frame(p->ac, fr) >= 0) {
            double pts = fr->best_effort_timestamp != AV_NOPTS_VALUE ? (double)fr->best_effort_timestamp * av_q2d(p->ac->pkt_timebase) : next;
            next = pts + (double)fr->nb_samples / fr->sample_rate;
            if (next <= p->target) { av_frame_unref(fr); continue; }
            if (!swr || fr->sample_rate != in_rate || fr->format != in_fmt || av_channel_layout_compare(&fr->ch_layout, &in)) {
                const AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
                swr_free(&swr);
                av_channel_layout_uninit(&in);
                av_channel_layout_copy(&in, &fr->ch_layout);
                in_rate = fr->sample_rate;
                in_fmt = fr->format;
                if (swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_S16, RATE, &fr->ch_layout, fr->format, fr->sample_rate, 0, NULL) < 0 || swr_init(swr) < 0) {
                    problem("This sound cannot be converted (%d Hz, %d channels, format %d)", fr->sample_rate, fr->ch_layout.nb_channels, fr->format);
                    swr_free(&swr);
                    av_frame_unref(fr);
                    continue;
                }
            }
            pts -= (double)swr_get_delay(swr, RATE) / RATE;
            uint8_t *o[1] = {(uint8_t *)pcm};
            const int n = swr_convert(swr, o, RATE, (const uint8_t **)fr->extended_data, fr->nb_samples);
            av_frame_unref(fr);
            /* After a seek, start exactly at the place asked for. */
            const int skip = pts < p->target ? (int)((p->target - pts) * RATE) : 0;
            if (n > skip) sound_put(p, pcm + skip * 2, n - skip, pts + (double)skip / RATE, serial);
        }
        if (!got) {
            /* The thread in the menus plays whole grains only: fill up the last one. */
            static const int16_t silence[GRAIN * 2];
            const int rest = (int)(sound_written() % GRAIN);
            if (rest) sound_put(p, silence, GRAIN - rest, next, serial);
            pthread_mutex_lock(&p->lock);
            if (p->serial == serial) { p->audio_done = 1; p->primed |= 2; }
            pthread_mutex_unlock(&p->lock);
            wait_serial(p, serial);
        }
    }
    free(pcm);
    swr_free(&swr);
    av_channel_layout_uninit(&in);
    av_frame_free(&fr);
    av_packet_free(&k);
    return NULL;
}

/* ---- pictures ---- */

static void window(double dar, int *w, int *h) {
    double W = PLANE_W * P.st.size / 100.0, H = W / dar;
    if (H > PLANE_H) { H = PLANE_H; W = H * dar; }
    *w = W < 64 ? 64 : (int)W & ~1;
    *h = H < 36 ? 36 : (int)H & ~1;
}

/* HDR (PQ or HLG, BT.2020) to what a normal picture looks like. */
static void hdr_to_sdr(uint32_t *px, int n, int hlg) {
    static float lin[2][256];
    static uint8_t out[4097];
    static int ready;
    if (!ready) {
        for (int i = 0; i < 256; i++) {
            const double e = i / 255.0, m = pow(e, 1 / 78.84375);
            lin[0][i] = (float)(pow(fmax(m - 0.8359375, 0) / (18.8515625 - 18.6875 * m), 1 / 0.1593017578125) * 10000 / 203);
            const double l = e <= 0.5 ? e * e / 3 : (exp((e - 0.55991073) / 0.17883277) + 0.28466892) / 12;
            lin[1][i] = (float)(pow(l, 1.2) * 1000 / 203);
        }
        for (int i = 0; i <= 4096; i++) {
            const double x = i / 4096.0;
            out[i] = (uint8_t)lrint(255 * (x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1 / 2.4) - 0.055));
        }
        ready = 1;
    }
    const float *L = lin[hlg];
    for (int i = 0; i < n; i++) {
        const uint32_t c = px[i];
        const float r0 = L[c & 255], g0 = L[c >> 8 & 255], b0 = L[c >> 16 & 255];
        float r = 1.6605f * r0 - 0.5876f * g0 - 0.0728f * b0, g = -0.1246f * r0 + 1.1329f * g0 - 0.0083f * b0,
              b = -0.0182f * r0 - 0.1006f * g0 + 1.1187f * b0;
        float top = r > g ? r : g;
        if (b > top) top = b;
        if (top > 0.7f) {                            /* roll the highlights off, keep the hue */
            const float k = (0.7f + 0.3f * (1 - 1 / (1 + (top - 0.7f) / 0.3f))) / top;
            r *= k; g *= k; b *= k;
        }
#define Q(v) (uint32_t)out[(v) <= 0 ? 0 : (v) >= 1 ? 4096 : (int)((v) * 4096)]
        px[i] = Q(r) | Q(g) << 8 | Q(b) << 16 | 0xff000000u;
#undef Q
    }
}

static int convert(struct SwsContext **sws, const AVFrame *fr, struct picture *o) {
    const double sar = fr->sample_aspect_ratio.num > 0 && fr->sample_aspect_ratio.den > 0 ? av_q2d(fr->sample_aspect_ratio) : 1;
    int w, h;
    window(fr->width * sar / fr->height, &w, &h);
    if (!o->px || o->w * o->h != w * h) {
        free(o->px);
        o->px = aligned_alloc(64, ((size_t)w * (size_t)h * 4 + 127) & ~(size_t)63);
    }
    o->w = w;
    o->h = h;
    *sws = sws_getCachedContext(*sws, fr->width, fr->height, fr->format, w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!o->px || !*sws) return -1;
    const int cs = fr->colorspace == AVCOL_SPC_BT2020_NCL || fr->colorspace == AVCOL_SPC_BT2020_CL ? SWS_CS_BT2020
        : fr->colorspace == AVCOL_SPC_BT709 || (fr->colorspace == AVCOL_SPC_UNSPECIFIED && fr->height >= 720) ? SWS_CS_ITU709 : SWS_CS_ITU601;
    sws_setColorspaceDetails(*sws, sws_getCoefficients(cs), fr->color_range == AVCOL_RANGE_JPEG, sws_getCoefficients(SWS_CS_ITU709), 1, 0, 1 << 16, 1 << 16);
    uint8_t *d[4] = {(uint8_t *)o->px};
    int l[4] = {w * 4};
    sws_scale(*sws, (const uint8_t *const *)fr->data, fr->linesize, 0, fr->height, d, l);
    if (fr->color_trc == AVCOL_TRC_SMPTE2084) hdr_to_sdr(o->px, w * h, 0);
    if (fr->color_trc == AVCOL_TRC_ARIB_STD_B67) hdr_to_sdr(o->px, w * h, 1);
    return 0;
}

static void *picture_thread(void *arg) {
    struct play *p = arg;
    AVPacket *k = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    struct SwsContext *sws = NULL;
    const AVStream *st = p->f->streams[p->v];
    const double tb = av_q2d(st->time_base), step = st->avg_frame_rate.num ? 1 / av_q2d(st->avg_frame_rate) : 0.04;
    double next = 0;
    int serial = -1;
    while (!p->quit) {
        int s;
        const int got = q_get(p, &p->vq, st->time_base, k, &s);
        if (got < 0) break;
        if (s != serial) { if (p->av1) av1_flush(p->av1); else avcodec_flush_buffers(p->vc); serial = s; }
        if ((p->av1 ? av1_send(p->av1, got ? k : NULL) : avcodec_send_packet(p->vc, got ? k : NULL)) < 0 && got) { av_packet_unref(k); continue; }
        av_packet_unref(k);
        while (!p->quit && (p->av1 ? av1_receive(p->av1, fr) : avcodec_receive_frame(p->vc, fr)) >= 0) {
            const double pts = fr->best_effort_timestamp != AV_NOPTS_VALUE ? (double)fr->best_effort_timestamp * tb : next;
            next = pts + step;
            if (pts + step / 2 < p->target) { av_frame_unref(fr); continue; }
            double c;
            pthread_mutex_lock(&p->lock);
            /* Behind the sound: leave this one out and save the work of shrinking it. */
            const int late = p->primed == 3 && p->has_sound && p->count && sound_clock(p, &c) && next < c - P.st.sync_ms / 1000.0;
            while (!late && !p->quit && p->count == PICTURES && p->serial == serial) pthread_cond_wait(&p->cond, &p->lock);
            const int stale = p->serial != serial, slot = (p->head + p->count) % PICTURES;
            pthread_mutex_unlock(&p->lock);
            if (late) { pthread_mutex_lock(&P.lock); P.st.dropped++; pthread_mutex_unlock(&P.lock); }
            if (stale || late || p->quit) { av_frame_unref(fr); continue; }
            struct picture *o = &p->pic[slot];       /* nobody else uses it until `count` includes it */
            const int bad = convert(&sws, fr, o);
            av_frame_unref(fr);
            if (bad) { problem("This picture cannot be converted"); continue; }
            o->pts = pts;
            o->serial = serial;
            subs_draw(o->px, o->w, o->h, pts);
            pthread_mutex_lock(&p->lock);
            if (p->serial == serial) { p->count++; if (p->count >= 3) p->primed |= 1; }
            pthread_mutex_unlock(&p->lock);
        }
        if (!got) {
            pthread_mutex_lock(&p->lock);
            if (p->serial == serial) { p->video_done = 1; p->primed |= 1; }
            pthread_mutex_unlock(&p->lock);
            wait_serial(p, serial);
        }
    }
    sws_freeContext(sws);
    av_frame_free(&fr);
    av_packet_free(&k);
    return NULL;
}

/* ---- show ---- */

static void draw(const struct picture *o) {
    const int m = P.st.size >= 100 ? 0 : MARGIN;
    int x = m + (PLANE_W - 2 * m - o->w) * (P.st.size >= 100 ? 50 : P.st.x) / 100;
    int y = m + (PLANE_H - 2 * m - o->h) * (P.st.size >= 100 ? 50 : P.st.y) / 100;
    if (x < 0 || x + o->w > PLANE_W) x = (PLANE_W - o->w) / 2;
    if (y < 0 || y + o->h > PLANE_H) y = (PLANE_H - o->h) / 2;
    plane_show(o->px, o->w, o->h, x, y, P.st.opacity * 255 / 100);
}

static void *show_thread(void *arg) {
    struct play *p = arg;
    struct picture cur = {0};                        /* what is on the screen, to draw it again */
    int look = -1, held = 1, opened = 0, ended = 0, place = -1, opacity = -1;
    double last_t = now_s(), last_beat = 0;
    if (p->v >= 0) {
        const int rc = plane_open();
        if (rc) problem("The picture layer is not available (0x%x), sound only", (unsigned)rc); else opened = 1;
    }
    while (!p->quit) {
        if (opened) plane_wait(); else usleep(16000);
        const double t = now_s(), dt = t - last_t;
        last_t = t;
        double c = 0;
        int have, fresh = 0, skipped = 0;
        pthread_mutex_lock(&p->lock);
        const int need = (p->v >= 0 ? 1 : 0) | (p->has_sound ? 2 : 0), ready = (p->primed & need) == need;
        /* Running dry: wait until there is enough again instead of stuttering. */
        if (ready && !p->eof && (p->has_sound ? !p->aq.count && sound_queued() < 2 * GRAIN : !p->vq.count && !p->count)) p->buffering = 1;
        if (p->eof || p->vq.bytes + p->aq.bytes > QUEUE_BYTES / 2 ||
            ((p->a < 0 || q_seconds(&p->aq) > RESUME_SECONDS) && (p->v < 0 || q_seconds(&p->vq) > RESUME_SECONDS))) p->buffering = 0;
        const int hold = P.paused || p->buffering || !ready;
        if (p->has_sound) {
            if (hold != held) sound_hold(hold);
            have = sound_clock(p, &c);
        } else {
            if (!p->wall_set && p->count) { p->wall = p->pic[p->head].pts; p->wall_set = 1; }
            else if (!hold) p->wall += dt;
            have = p->wall_set;
            c = p->wall;
        }
        held = hold;
        /* A picture handed over now is seen after the next refresh, so take the one nearest to then. */
        const double due = c - P.st.sync_ms / 1000.0 + 1.0 / 60;
        while (p->count) {
            struct picture *o = &p->pic[p->head];
            if (o->serial == p->serial) {
                /* The first picture after a start or a seek is shown at once, the sound still waits. */
                if (look == p->serial && !(have && o->pts <= due + 0.5 / 60)) break;
                look = p->serial;
                const struct picture x = cur;        /* swap the memory, not the pixels */
                cur = *o;
                *o = x;
                skipped += fresh;
                fresh = 1;
            }
            p->head = (p->head + 1) % PICTURES;
            p->count--;
            pthread_cond_broadcast(&p->cond);
        }
        const int done = p->eof && (p->v < 0 || (p->video_done && !p->count)) && (!p->has_sound || (p->audio_done && sound_queued() < GRAIN));
        const double buffered = q_seconds(p->a >= 0 ? &p->aq : &p->vq);
        pthread_mutex_unlock(&p->lock);

        const int at = P.st.x * 1000 + P.st.y, moved = place != at || opacity != P.st.opacity;
        place = at;
        opacity = P.st.opacity;
        if (opened && cur.px && (fresh || moved)) draw(&cur);
        if (p->has_sound && t - last_beat > 0.25) { last_beat = t; sound_beat(); }

        pthread_mutex_lock(&P.lock);
        if (have && !p->seek_wanted) {
            double pos = c - p->origin;
            if (pos < 0) pos = 0;
            if (P.st.duration > 0 && pos > P.st.duration) pos = P.st.duration;
            P.st.position = pos;
        }
        P.st.buffered = buffered;
        P.st.dropped += skipped;
        if (fresh) { P.st.shown++; P.st.width = cur.w; P.st.height = cur.h; }
        if (fresh && !hold && have) {
            const double off = (cur.pts - due) * 1000;
            P.sum += off;
            P.n++;
            if (fabs(off) > fabs(P.worst)) P.worst = off;
        }
        if (t - P.since > 5) {
            P.st.av_ms = P.n ? P.sum / P.n : 0;
            P.st.av_worst_ms = P.worst;
            P.sum = P.worst = 0;
            P.n = 0;
            P.since = t;
        }
        P.st.state = done ? PIP_ENDED : P.paused ? PIP_PAUSED : !ready ? PIP_LOADING : p->buffering ? PIP_BUFFERING : PIP_PLAYING;
        pthread_mutex_unlock(&P.lock);
        if (done && !ended) { ended = 1; if (opened) plane_close(); opened = 0; }
        if (!done && ended) { ended = 0; if (p->v >= 0 && !plane_open()) opened = 1; }
    }
    if (opened) plane_close();
    free(cur.px);
    return NULL;
}

/* ---- control ---- */

static void end_play(void) {                         /* with P.ctl held */
    struct play *p = P.now;
    if (!p) return;
    p->quit = 1;
    if (p->has_sound) sound_hold(1);
    pthread_mutex_lock(&p->lock);
    pthread_cond_broadcast(&p->cond);
    pthread_mutex_unlock(&p->lock);
    pthread_join(p->reader, NULL);
    P.now = NULL;
    q_clear(&p->vq);
    q_clear(&p->aq);
    subs_clear();
    av1_close(p->av1);
    avcodec_free_context(&p->vc);
    avcodec_free_context(&p->ac);
    avformat_close_input(&p->f);
    for (int i = 0; i < PICTURES; i++) free(p->pic[i].px);
    pthread_mutex_destroy(&p->lock);
    pthread_cond_destroy(&p->cond);
    free(p);
}

void player_init(void) {
    avformat_network_init();
    av_log_set_level(AV_LOG_ERROR);
}

int player_play(const struct pip_request *r) {
    struct play *p;
    if (!r->url || !r->url[0] || strlen(r->url) >= sizeof p->url || !(p = calloc(1, sizeof *p))) return -1;
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->cond, NULL);
    snprintf(p->url, sizeof p->url, "%s", r->url);
    if (r->headers) snprintf(p->headers, sizeof p->headers, "%s", r->headers);
    if (r->subs) snprintf(p->subs_url, sizeof p->subs_url, "%s", r->subs);
    p->start_at = r->start;
    p->v = p->a = p->s = -1;
    p->new_audio = p->new_subs = -2;
    pthread_mutex_lock(&P.ctl);
    end_play();
    pthread_mutex_lock(&P.lock);
    P.st.state = PIP_LOADING;
    P.st.play++;
    P.st.problem[0] = P.st.video[0] = P.st.audio[0] = P.st.sound[0] = 0;
    P.st.position = r->start;
    P.st.duration = P.st.buffered = P.st.av_ms = P.st.av_worst_ms = P.sum = P.worst = 0;
    P.st.shown = P.st.dropped = P.st.tracks = P.n = P.paused = 0;
    P.since = now_s();
    snprintf(P.st.url, sizeof P.st.url, "%s", r->url);
    snprintf(P.st.title, sizeof P.st.title, "%s", r->title ? r->title : "");
    pthread_mutex_unlock(&P.lock);
    P.now = p;
    const int rc = pthread_create(&p->reader, NULL, reader_thread, p);
    if (rc) { P.now = NULL; free(p); problem("No thread"); P.st.state = PIP_FAILED; }
    pthread_mutex_unlock(&P.ctl);
    return rc ? -1 : 0;
}

void player_stop(void) {
    pthread_mutex_lock(&P.ctl);
    end_play();
    sound_close();
    pthread_mutex_lock(&P.lock);
    P.st.state = PIP_IDLE;
    P.st.title[0] = P.st.url[0] = P.st.problem[0] = 0;
    P.st.position = P.st.duration = P.st.buffered = 0;
    P.st.tracks = P.paused = 0;
    pthread_mutex_unlock(&P.lock);
    pthread_mutex_unlock(&P.ctl);
}

void player_pause(int on) {
    pthread_mutex_lock(&P.lock);
    P.paused = on < 0 ? !P.paused : on;
    pthread_mutex_unlock(&P.lock);
}

void player_seek(double to) {
    pthread_mutex_lock(&P.ctl);
    struct play *p = P.now;
    if (p && P.st.state != PIP_FAILED) {
        pthread_mutex_lock(&P.lock);
        if (P.st.duration > 0 && to > P.st.duration - 1) to = P.st.duration - 1;
        if (to < 0) to = 0;
        P.st.position = to;
        pthread_mutex_unlock(&P.lock);
        pthread_mutex_lock(&p->lock);
        p->seek_to = to;
        p->seek_wanted = 1;
        pthread_cond_broadcast(&p->cond);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_unlock(&P.ctl);
}

void player_track(char kind, int id) {
    pthread_mutex_lock(&P.ctl);
    struct play *p = P.now;
    int ok = kind == 's' && id == -1;
    pthread_mutex_lock(&P.lock);
    for (int i = 0; i < P.st.tracks; i++) ok |= P.st.track[i].kind == kind && P.st.track[i].id == id;
    pthread_mutex_unlock(&P.lock);
    if (kind == 's' && ok) P.st.subs_on = id >= 0;
    if (p && ok) {
        pthread_mutex_lock(&p->lock);
        if (kind == 'a') p->new_audio = id; else p->new_subs = id;
        pthread_cond_broadcast(&p->cond);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_unlock(&P.ctl);
}

static int within(int v, int a, int b) { return v < a ? a : v > b ? b : v; }
void player_volume(int v) { P.st.volume = within(v, 0, 100); if (!P.st.muted) sound_gain(P.st.volume); }
void player_mute(int on) { P.st.muted = on < 0 ? !P.st.muted : !!on; sound_gain(P.st.muted ? 0 : P.st.volume); }
void player_sync(int ms) { P.st.sync_ms = within(ms, -1000, 1000); }
void player_place(int corner, int size, int opacity) {
    if (corner >= 0 && corner <= 4) { P.st.corner = corner; P.st.x = corner == 4 ? 50 : corner & 1 ? 100 : 0; P.st.y = corner == 4 ? 50 : corner & 2 ? 100 : 0; }
    if (size >= 0) P.st.size = within(size, 10, 100);
    if (opacity >= 0) P.st.opacity = within(opacity, 10, 100);
}
void player_move(int x, int y) {
    if (x >= 0) P.st.x = within(x, 0, 100);
    if (y >= 0) P.st.y = within(y, 0, 100);
    x = P.st.x;
    y = P.st.y;
    P.st.corner = x == 50 && y == 50 ? 4 : x % 100 || y % 100 ? 5 : (x == 100) | (y == 100) << 1;
}
void player_subs_look(int on, int percent, int delay) {
    if (on >= 0) P.st.subs_on = !!on;
    if (percent >= 0) P.st.subs_size = within(percent, 50, 250);
    P.st.subs_delay = within(delay, -30000, 30000);
    subs_look(P.st.subs_size, P.st.subs_delay);
}
void player_subs(const char *url) {
    pthread_mutex_lock(&P.ctl);
    struct play *p = P.now;
    if (p && strlen(url) < sizeof p->next_subs) {
        pthread_mutex_lock(&p->lock);
        strcpy(p->next_subs, url);
        P.st.subs_on = 1;
        p->new_subs = 1000;
        pthread_cond_broadcast(&p->cond);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_unlock(&P.ctl);
}
void player_status(struct pip_status *s) {
    pthread_mutex_lock(&P.lock);
    *s = P.st;
    pthread_mutex_unlock(&P.lock);
    s->dry = (long)sound_dry();
}
const char *player_state_name(int s) {
    static const char *const n[] = {"idle", "loading", "playing", "paused", "buffering", "ended", "failed"};
    return s >= 0 && s < 7 ? n[s] : "?";
}
