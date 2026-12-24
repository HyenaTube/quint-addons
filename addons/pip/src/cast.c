// SPDX-License-Identifier: GPL-3.0-or-later
// A receiver for the Google Cast protocol (CASTV2): found by mDNS, then JSON messages over TLS.
// It has no certificate from Google and never claims one, so senders that insist on it (Chrome, apps with
// Google's own Cast library) refuse it. VLC asks too, but only waits for an answer of any kind.
#include "web.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "pip.h"
#include "player.h"

#define APP "CC1AD845"                       /* the Default Media Receiver: plays addresses */
#define NS "urn:x-cast:com.google.cast."
#define MESSAGE_MAX (1u << 20)
#define CLIENTS 8
#define TRACKS 24

static struct {
    pthread_mutex_t lock;
    int app;                                 /* "started" by a sender */
    unsigned session, play;                  /* play: the player's number of our video */
    char *id, *type, *stream, *metadata, *tracks; /* as the sender gave them; the last two are JSON */
    int track_id[TRACKS], track_count, active;
    char *track_url[TRACKS];
    int clients;
} C = {.lock = PTHREAD_MUTEX_INITIALIZER, .active = -1};

static int port;
static char dev[33];
static SSL_CTX *ctx;

/* ---- one sender ---- */

struct sender {
    int fd;
    SSL *ssl;
    char peer[INET_ADDRSTRLEN], name[128];   /* name: its id, for answers */
    unsigned load_request;                   /* the LOAD that has not failed or played yet */
    /* what it was told last */
    int state, volume, muted, app, active;
    unsigned play;
};

static size_t varint(unsigned char *o, size_t v) {
    size_t n = 0;
    do { o[n++] = (unsigned char)((v & 127) | (v > 127 ? 128 : 0)); v >>= 7; } while (v);
    return n;
}
static int send_message(struct sender *s, const char *from, const char *to, const char *ns, const void *data, size_t len, int binary) {
    const char *const part[] = {from, to, ns};
    unsigned char *b = malloc(len + 1024), *o;
    if (!b) return -1;
    o = b + 4;
    *o++ = 0x08; *o++ = 0;                                     /* protocol version */
    for (int i = 0; i < 3; i++) {
        const size_t l = strlen(part[i]);
        *o++ = (unsigned char)((i + 2) << 3 | 2);
        o += varint(o, l);
        memcpy(o, part[i], l);
        o += l;
    }
    *o++ = 0x28; *o++ = binary ? 1 : 0;
    *o++ = binary ? 0x3a : 0x32;
    o += varint(o, len);
    memcpy(o, data, len);
    o += len;
    const size_t n = (size_t)(o - b);
    const uint32_t be = htonl((uint32_t)(n - 4));
    memcpy(b, &be, 4);
    const int rc = SSL_write(s->ssl, b, (int)n) == (int)n ? 0 : -1;
    free(b);
    return rc;
}
static int say_json(struct sender *s, const char *from, const char *to, const char *ns, struct text *t) {
    const int rc = t->s ? send_message(s, from, to, ns, t->s, t->n, 0) : -1;
    free(t->s);
    return rc;
}
static void transport_id(char *o, size_t n) { snprintf(o, n, "pip-%u", C.session); }

static int receiver_status(struct sender *s, const char *to, unsigned request) {
    struct pip_status *p = malloc(sizeof *p);
    struct text t = {0};
    char id[32];
    if (!p) return -1;
    player_status(p);
    pthread_mutex_lock(&C.lock);
    transport_id(id, sizeof id);
    text_add(&t, "{\"type\":\"RECEIVER_STATUS\",\"requestId\":%u,\"status\":{", request);
    if (C.app)
        text_add(&t, "\"applications\":[{\"appId\":\"" APP "\",\"displayName\":\"Default Media Receiver\",\"isIdleScreen\":false,\"sessionId\":\"%s\",\"transportId\":\"%s\","
                 "\"namespaces\":[{\"name\":\"" NS "media\"}]}],", id, id);
    text_add(&t, "\"isActiveInput\":true,\"isStandBy\":false,\"volume\":{\"controlType\":\"attenuation\",\"level\":%.2f,\"muted\":%s,\"stepInterval\":0.05}}}", p->volume / 100.0, p->muted ? "true" : "false");
    s->app = C.app;
    pthread_mutex_unlock(&C.lock);
    s->volume = p->volume;
    s->muted = p->muted;
    free(p);
    return say_json(s, "receiver-0", to, NS "receiver", &t);
}

static int media_status(struct sender *s, const char *to, unsigned request) {
    struct pip_status *p = malloc(sizeof *p);
    struct text t = {0};
    char id[32];
    if (!p) return -1;
    player_status(p);
    pthread_mutex_lock(&C.lock);
    transport_id(id, sizeof id);
    text_add(&t, "{\"type\":\"MEDIA_STATUS\",\"requestId\":%u,\"status\":[", request);
    if (C.play) {
        const char *state = "IDLE", *why = NULL;
        if (p->play != C.play) why = "INTERRUPTED";            /* something else plays now */
        else if (p->state == PIP_IDLE) why = "CANCELLED";
        else if (p->state == PIP_ENDED) why = "FINISHED";
        else if (p->state == PIP_FAILED) why = "ERROR";
        else state = p->state == PIP_PLAYING ? "PLAYING" : p->state == PIP_PAUSED ? "PAUSED" : "BUFFERING";
        text_add(&t, "{\"mediaSessionId\":%u,\"playbackRate\":1,\"playerState\":\"%s\",", C.play, state);
        if (why) text_add(&t, "\"idleReason\":\"%s\",", why);
        text_add(&t, "\"currentTime\":%.3f,\"supportedMediaCommands\":15,\"volume\":{\"level\":%.2f,\"muted\":%s},\"currentItemId\":1,\"repeatMode\":\"REPEAT_OFF\",\"activeTrackIds\":[",
                 why ? 0.0 : p->position, p->volume / 100.0, p->muted ? "true" : "false");
        if (C.active >= 0) text_add(&t, "%d", C.active);
        text_add(&t, "],\"media\":{\"contentId\":");
        text_json(&t, C.id);
        text_add(&t, ",\"contentType\":");
        text_json(&t, C.type);
        text_add(&t, ",\"streamType\":");
        text_json(&t, C.stream);
        if (p->play == C.play && p->duration > 0) text_add(&t, ",\"duration\":%.3f", p->duration);
        if (C.metadata) text_add(&t, ",\"metadata\":%s", C.metadata);
        if (C.tracks) text_add(&t, ",\"tracks\":%s", C.tracks);
        text_add(&t, "}}");
    }
    text_add(&t, "]}");
    s->play = p->play;
    s->state = p->state;
    s->active = C.active;
    pthread_mutex_unlock(&C.lock);
    free(p);
    return say_json(s, id, to, NS "media", &t);
}
static int refuse(struct sender *s, const char *from, const char *ns, const char *type, const char *reason, unsigned request) {
    struct text t = {0};
    text_add(&t, "{\"type\":\"%s\",\"requestId\":%u,\"reason\":\"%s\"}", type, request, reason);
    return say_json(s, from, s->name, ns, &t);
}

static char *copy_text(const char *object, const char *key, const char *otherwise) {
    const char *v = json_find(object, key);
    char *o = malloc(2048);
    if (o && !(v && json_text(v, o, 2048) && o[0])) snprintf(o, 2048, "%s", otherwise);
    return o;
}
static char *copy_json(const char *object, const char *key, char kind) {
    const char *v = json_find(object, key), *e = v && *v == kind ? json_skip(v) : NULL;
    return e ? strndup(v, (size_t)(e - v)) : NULL;
}
static double number(const char *object, const char *key, double otherwise) {
    char b[64];
    const char *v = json_find(object, key);
    return v && json_text(v, b, sizeof b) && b[0] ? atof(b) : otherwise;
}
/* The first of "activeTrackIds" that is a subtitle track of ours, -1: none, -2: the key is missing. */
static int wanted_track(const char *object) {
    const char *v = json_find(object, "activeTrackIds");
    if (!v || *v != '[') return -2;
    for (v = json_space(v + 1); *v && *v != ']';) {
        char *e;
        const long id = strtol(v, &e, 10);
        if (e == v) break;
        for (int i = 0; i < C.track_count; i++) if (C.track_id[i] == id) return (int)id;
        v = json_space(e);
        if (*v == ',') v = json_space(v + 1);
    }
    return -1;
}

static int load(struct sender *s, const char *m) {
    const char *item = m, *media = json_find(m, "media");
    if (!media && (item = json_find(m, "items")) && *item == '[') {  /* a queue: the one it starts with */
        item = json_space(item + 1);
        for (int i = (int)number(m, "startIndex", 0); i > 0 && *item == '{'; i--) {
            const char *n = json_skip(item);
            if (!n || *(n = json_space(n)) != ',') break;
            item = json_space(n + 1);
        }
        media = *item == '{' ? json_find(item, "media") : NULL;
    }
    if (!media || *media != '{') return -1;
    char *raw = copy_text(media, "contentUrl", ""), *url = malloc(2048), *subs = NULL;
    if (raw && !raw[0]) { free(raw); raw = copy_text(media, "contentId", ""); }
    if (!raw || !url) { free(raw); free(url); return -1; }
    web_fix_url(raw, s->peer, url, 2048);
    if (strncasecmp(url, "http://", 7) && strncasecmp(url, "https://", 8)) { free(raw); free(url); return -1; }

    pthread_mutex_lock(&C.lock);
    free(C.id); free(C.type); free(C.stream); free(C.metadata); free(C.tracks);
    for (int i = 0; i < C.track_count; i++) free(C.track_url[i]);
    C.track_count = 0;
    C.id = raw;
    C.type = copy_text(media, "contentType", "video/mp4");
    C.stream = copy_text(media, "streamType", "BUFFERED");
    C.metadata = copy_json(media, "metadata", '{');
    C.tracks = copy_json(media, "tracks", '[');
    if (C.tracks)
        for (const char *k = json_space(C.tracks + 1); *k == '{' && C.track_count < TRACKS;) {
            char *type = copy_text(k, "type", ""), *u = copy_text(k, "trackContentId", ""), *fixed = malloc(2048);
            if (type && u && fixed && !strcasecmp(type, "TEXT") && !strncasecmp(u, "http", 4)) {
                web_fix_url(u, s->peer, fixed, 2048);
                C.track_id[C.track_count] = (int)number(k, "trackId", -1);
                C.track_url[C.track_count++] = fixed;
                fixed = NULL;
            }
            free(type); free(u); free(fixed);
            if (!(k = json_skip(k)) || *(k = json_space(k)) != ',') break;
            k = json_space(k + 1);
        }
    C.active = wanted_track(item);
    if (C.active < 0 && item != m) C.active = wanted_track(m);
    if (C.active < 0) C.active = -1;
    for (int i = 0; i < C.track_count; i++) if (C.track_id[i] == C.active) subs = strdup(C.track_url[i]);
    char title[512] = "";
    if (C.metadata) {
        char *t = copy_text(C.metadata, "title", ""), *show = copy_text(C.metadata, "seriesTitle", "");
        if (t && show) snprintf(title, sizeof title, "%.200s%s%.300s", show, show[0] && t[0] ? " - " : "", t);
        free(t); free(show);
    }
    pthread_mutex_unlock(&C.lock);

    /* Only a bare false: VLC sends the text "false" and counts on it being true, as in JavaScript. */
    const char *v = json_find(item, "autoplay");
    const int wait = v && *v == 'f';
    const double at = number(item, item == m ? "currentTime" : "startTime", 0);
    const int rc = player_play(&(struct pip_request){.url = url, .title = title, .subs = subs, .start = at > 0 ? at : 0});
    if (wait) player_pause(1);
    struct pip_status *p = malloc(sizeof *p);
    if (p) {
        player_status(p);
        pthread_mutex_lock(&C.lock);
        C.play = p->play;
        if (!C.app) { C.app = 1; C.session++; }
        pthread_mutex_unlock(&C.lock);
        free(p);
    }
    free(url);
    free(subs);
    return rc;
}

static void choose_track(const char *m) {
    pthread_mutex_lock(&C.lock);
    const int id = wanted_track(m);
    char *url = NULL;
    if (id > -2) {
        C.active = id;
        for (int i = 0; i < C.track_count; i++) if (C.track_id[i] == id) url = strdup(C.track_url[i]);
    }
    pthread_mutex_unlock(&C.lock);
    if (url) player_subs(url); else if (id == -1) player_track('s', -1);
    free(url);
}
static void set_volume(const char *m) {
    const char *v = json_find(m, "volume");
    char muted[8];
    if (!v) return;
    const double level = number(v, "level", -1);
    if (level >= 0) player_volume((int)(level * 100 + 0.5));
    if ((v = json_find(v, "muted")) && json_text(v, muted, sizeof muted)) player_mute(!strcmp(muted, "true"));
}
/* 1 when the video on the screen is the one that was cast. */
static int ours(void) {
    struct pip_status *p = malloc(sizeof *p);
    if (!p) return 0;
    player_status(p);
    pthread_mutex_lock(&C.lock);
    const int yes = C.play && p->play == C.play;
    pthread_mutex_unlock(&C.lock);
    free(p);
    return yes;
}

static int handle(struct sender *s, const char *from, const char *to, const char *ns, const char *m) {
    char type[48] = "", id[32];
    const char *v = json_find(m, "type");
    const unsigned request = (unsigned)number(m, "requestId", 0);
    if (v) json_text(v, type, sizeof type);
    snprintf(s->name, sizeof s->name, "%s", from);
    if (strcmp(ns, NS "tp.heartbeat") && strcmp(type, "GET_STATUS")) web_log("cast: %s %s: %.700s", s->peer, from, m);
#define IS(x) !strcmp(type, x)
    if (!strcmp(ns, NS "tp.heartbeat")) {
        struct text t = {0};
        if (!IS("PING")) return 0;
        text_add(&t, "{\"type\":\"PONG\"}");
        return say_json(s, to, from, ns, &t);
    }
    if (!strcmp(ns, NS "receiver")) {
        if (IS("LAUNCH")) {
            char app[64] = "";
            if ((v = json_find(m, "appId"))) json_text(v, app, sizeof app);
            if (strcmp(app, APP)) return refuse(s, "receiver-0", ns, "LAUNCH_ERROR", "NOT_FOUND", request);
            pthread_mutex_lock(&C.lock);
            if (!C.app) { C.app = 1; C.session++; C.play = 0; }
            pthread_mutex_unlock(&C.lock);
        } else if (IS("STOP")) {
            if (ours()) player_stop();
            pthread_mutex_lock(&C.lock);
            C.app = 0;
            C.play = 0;
            pthread_mutex_unlock(&C.lock);
        } else if (IS("SET_VOLUME")) set_volume(m);
        else if (IS("GET_APP_AVAILABILITY")) {
            struct text t = {0};
            int n = 0;
            text_add(&t, "{\"responseType\":\"GET_APP_AVAILABILITY\",\"requestId\":%u,\"availability\":{", request);
            if ((v = json_find(m, "appId")) && *v == '[')
                for (v = json_space(v + 1); *v == '"' && n < 32; n++) {
                    char app[64] = "";
                    json_text(v, app, sizeof app);
                    text_add(&t, n ? "," : "");
                    text_json(&t, app);
                    text_add(&t, ":\"%s\"", strcmp(app, APP) ? "APP_UNAVAILABLE" : "APP_AVAILABLE");
                    if (!(v = json_skip(v)) || *(v = json_space(v)) != ',') break;
                    v = json_space(v + 1);
                }
            text_add(&t, "}}");
            return say_json(s, "receiver-0", from, ns, &t);
        } else if (!IS("GET_STATUS")) return refuse(s, "receiver-0", ns, "INVALID_REQUEST", "INVALID_COMMAND", request);
        return receiver_status(s, from, request);
    }
    if (!strcmp(ns, NS "media")) {
        pthread_mutex_lock(&C.lock);
        transport_id(id, sizeof id);
        pthread_mutex_unlock(&C.lock);
        if (IS("LOAD") || IS("QUEUE_LOAD")) {
            if (load(s, m)) return refuse(s, id, ns, "LOAD_FAILED", "INVALID_PARAMS", request);
            s->load_request = request;
        } else if (!IS("GET_STATUS")) {
            if (!ours()) return refuse(s, id, ns, "INVALID_PLAYER_STATE", "NO_MEDIA", request);
            if (IS("PLAY")) player_pause(0);
            else if (IS("PAUSE")) player_pause(1);
            else if (IS("STOP")) player_stop();
            else if (IS("SEEK")) {
                char resume[32] = "";
                const double at = number(m, "currentTime", -1);
                if (at >= 0) player_seek(at);
                if ((v = json_find(m, "resumeState"))) json_text(v, resume, sizeof resume);
                if (!strcmp(resume, "PLAYBACK_START")) player_pause(0); else if (!strcmp(resume, "PLAYBACK_PAUSE")) player_pause(1);
            } else if (IS("EDIT_TRACKS_INFO")) choose_track(m);
            else if (IS("SET_VOLUME") || IS("VOLUME")) set_volume(m);
            else return refuse(s, id, ns, "INVALID_REQUEST", "INVALID_COMMAND", request);
        }
        return media_status(s, from, request);
    }
#undef IS
    return 0;                                /* connection messages need no answer */
}

/* Takes one message apart: -1 ends the connection. */
static int take(struct sender *s, const unsigned char *b, size_t n) {
    char part[3][256] = {"", "", ""}, *text = NULL;
    const unsigned char *e = b + n;
    int binary = 0, rc = 0;
    while (b < e) {
        uint64_t v[2] = {0, 0};
        for (int i = 0; i < 2; i++) {        /* the key, then a number or a length */
            int shift = 0;
            do { if (b >= e || shift > 56) goto bad; v[i] |= (uint64_t)(*b & 127) << shift; shift += 7; } while (*b++ & 128);
        }
        const unsigned field = (unsigned)(v[0] >> 3), wire = v[0] & 7;
        if (wire == 0) { if (field == 5) binary = v[1] == 1; continue; }
        if (wire != 2 || v[1] > (uint64_t)(e - b)) goto bad;
        if (field >= 2 && field <= 4) { if (v[1] > 255) goto bad; memcpy(part[field - 2], b, v[1]); part[field - 2][v[1]] = 0; }
        else if (field == 6) { free(text); if (!(text = malloc(v[1] + 1))) goto bad; memcpy(text, b, v[1]); text[v[1]] = 0; }
        b += v[1];
    }
    /* No certificate from Google: the answer has an empty signature and an empty certificate. An error would be
     * plainer, but VLC goes on only after an answer. */
    if (!strcmp(part[2], NS "tp.deviceauth")) { static const unsigned char none[] = {0x12, 4, 0x0a, 0, 0x12, 0}; rc = send_message(s, part[1], part[0], part[2], none, sizeof none, 1); }
    else if (!binary && text) rc = handle(s, part[0], part[1], part[2], text);
    free(text);
    return rc;
bad:
    free(text);
    return -1;
}

/* Tells the sender what changed by itself, or through the remote or another sender. */
static int news(struct sender *s) {
    struct pip_status *p = malloc(sizeof *p);
    int rc = 0;
    if (!p) return -1;
    player_status(p);
    pthread_mutex_lock(&C.lock);
    const int app = C.app, active = C.active, mine = C.play != 0, failed = C.play == p->play && p->state == PIP_FAILED;
    char id[32];
    transport_id(id, sizeof id);
    pthread_mutex_unlock(&C.lock);
    if (p->volume != s->volume || p->muted != s->muted || app != s->app) rc = receiver_status(s, "*", 0);
    if (!rc && s->load_request && failed) rc = refuse(s, id, NS "media", "LOAD_FAILED", "ERROR", s->load_request);
    if (failed || p->state == PIP_PLAYING) s->load_request = 0;
    if (!rc && mine && (p->state != s->state || p->play != s->play || active != s->active)) rc = media_status(s, "*", 0);
    free(p);
    return rc;
}

static void *serve(void *arg) {
    struct sender *s = arg;
    unsigned char *b = malloc(MESSAGE_MAX + 4);
    size_t n = 0;
    time_t heard = time(NULL), asked = heard;
    const struct timeval hello = {8, 0}, quick = {0, 300000};
    const int on = 1;
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &hello, sizeof hello);
    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &hello, sizeof hello);
    s->state = s->volume = s->muted = s->app = -1;
    s->active = -1;
    if (!b || !(s->ssl = SSL_new(ctx)) || !SSL_set_fd(s->ssl, s->fd) || SSL_accept(s->ssl) != 1) { web_log("cast: %s hung up during the TLS greeting", s->peer); goto out; }
    web_log("cast: %s connected", s->peer);
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &quick, sizeof quick);
    int talked = 0;                          /* nothing is told before the sender spoke */
    while (!web_quit) {
        const int k = SSL_read(s->ssl, b + n, (int)(MESSAGE_MAX + 4 - n));
        if (k > 0) {
            n += (size_t)k;
            heard = time(NULL);
            for (uint32_t l; n >= 4; ) {
                memcpy(&l, b, 4);
                l = ntohl(l);
                if (l > MESSAGE_MAX) goto out;
                if (n < 4 + (size_t)l) break;
                if (take(s, b + 4, l)) goto out;
                n -= 4 + (size_t)l;
                memmove(b, b + 4 + l, n);
                talked = 1;
            }
        } else if (SSL_get_error(s->ssl, k) != SSL_ERROR_WANT_READ) break;
        const time_t now = time(NULL);
        if (now - heard > 30) break;
        if (now - heard >= 5 && now - asked >= 5) {
            struct text t = {0};
            asked = now;
            text_add(&t, "{\"type\":\"PING\"}");
            if (say_json(s, "receiver-0", s->name[0] ? s->name : "*", NS "tp.heartbeat", &t)) break;
        }
        if (talked && news(s)) break;
    }
out:
    web_log("cast: %s gone", s->peer);
    if (s->ssl) SSL_free(s->ssl);
    close(s->fd);
    free(b);
    free(s);
    pthread_mutex_lock(&C.lock);
    C.clients--;
    pthread_mutex_unlock(&C.lock);
    return NULL;
}

/* ---- being found ---- */

static int mdns = -1;

static int own_address(struct in_addr *o) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(5353)};
    socklen_t l = sizeof a;
    inet_pton(AF_INET, "224.0.0.251", &a.sin_addr);
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    const int ok = fd >= 0 && !connect(fd, (struct sockaddr *)&a, sizeof a) && !getsockname(fd, (struct sockaddr *)&a, &l) && a.sin_addr.s_addr;
    if (fd >= 0) close(fd);
    *o = a.sin_addr;
    return ok ? 0 : -1;
}
/* "a.b.c" as a DNS name. */
static size_t put_name(unsigned char *o, const char *name) {
    size_t n = 0;
    while (*name) {
        const size_t l = strcspn(name, ".");
        o[n++] = (unsigned char)l;
        memcpy(o + n, name, l);
        n += l;
        name += l + (name[l] == '.');
    }
    o[n++] = 0;
    return n;
}
static size_t put_record(unsigned char *o, const char *name, int type, unsigned ttl, const unsigned char *data, size_t len) {
    size_t n = put_name(o, name);
    /* The top bit of the class: only we have this record. The list of all devices is shared. */
    const unsigned char h[10] = {0, (unsigned char)type, type == 12 ? 0 : 0x80, 1, (unsigned char)(ttl >> 24), (unsigned char)(ttl >> 16), (unsigned char)(ttl >> 8), (unsigned char)ttl, (unsigned char)(len >> 8), (unsigned char)len};
    memcpy(o + n, h, 10);
    memcpy(o + n + 10, data, len);
    return n + 10 + len;
}
#define SERVICE "_googlecast._tcp.local"
static void tell(const struct sockaddr_in *to, uint16_t id, unsigned ttl) {
    unsigned char b[1400] = {0}, d[600];
    char inst[128], host[64], txt[160];
    struct in_addr ip;
    if (mdns < 0 || own_address(&ip)) return;
    snprintf(inst, sizeof inst, "ps5-pip-%s." SERVICE, dev);
    snprintf(host, sizeof host, "ps5-pip-%.12s.local", dev);
    b[0] = (unsigned char)(id >> 8); b[1] = (unsigned char)id;
    b[2] = 0x84;                             /* an answer, and ours to give */
    b[7] = 1;                                /* one answer ... */
    b[11] = 3;                               /* ... and three more records that go with it */
    size_t n = 12, l = put_name(d, inst);
    n += put_record(b + n, SERVICE, 12, ttl, d, l);
    l = 0;
    char fn[136] = "fn=";
    pip_name(fn + 3, sizeof fn - 3);
    for (char *c = fn; *c; c++) if (*c == '%') *c = ' ';  /* these are formats */
    const char *const T[] = {"id=%s", "cd=%s", "rm=", "ve=05", "md=PS5 PiP", fn, "ca=5", "st=0", "bs=%.12s", "nf=1", "rs="};
    for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-extra-args"
        const int k = snprintf(txt, sizeof txt, T[i], dev);
#pragma clang diagnostic pop
        d[l++] = (unsigned char)k;
        memcpy(d + l, txt, (size_t)k);
        l += (size_t)k;
    }
    n += put_record(b + n, inst, 16, ttl, d, l);
    memset(d, 0, 4);
    d[4] = (unsigned char)(port >> 8); d[5] = (unsigned char)port;
    n += put_record(b + n, inst, 33, ttl, d, 6 + put_name(d + 6, host));
    n += put_record(b + n, host, 1, ttl, (const unsigned char *)&ip, 4);
    struct sockaddr_in g = {.sin_family = AF_INET, .sin_port = htons(5353)};
    inet_pton(AF_INET, "224.0.0.251", &g.sin_addr);
    setsockopt(mdns, IPPROTO_IP, IP_MULTICAST_IF, &ip, sizeof ip);
    sendto(mdns, b, n, 0, (const struct sockaddr *)(to ? to : &g), sizeof g);
}
static int mdns_open(void) {
    const int on = 1;
    const unsigned char ttl = 255;
    const struct timeval tv = {2, 0};
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct ip_mreq q;
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on);
#endif
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    inet_pton(AF_INET, "224.0.0.251", &q.imr_multiaddr);
    if (own_address(&q.imr_interface) || bind(fd, (struct sockaddr *)&a, sizeof a) || setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &q, sizeof q)) {
        printf("cast: mDNS is not available: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}
/* Reads a name at *at, follows pointers. */
static int get_name(const unsigned char *b, size_t n, size_t *at, char *o, size_t max) {
    size_t p = *at, w = 0;
    int jumps = 0;
    for (;;) {
        if (p >= n) return -1;
        const unsigned l = b[p];
        if ((l & 0xc0) == 0xc0) {
            if (p + 1 >= n || ++jumps > 8) return -1;
            if (jumps == 1) *at = p + 2;
            p = (l & 0x3f) << 8 | b[p + 1];
            continue;
        }
        if (l > 63 || p + 1 + l > n || w + l + 2 > max) return -1;
        if (!l) { if (!jumps) *at = p + 1; o[w ? w - 1 : 0] = 0; return 0; }
        memcpy(o + w, b + p + 1, l);
        w += l;
        o[w++] = '.';
        p += 1 + l;
    }
}
static void *mdns_thread(void *arg) {
    time_t last = 0;
    char mine[128], host[64];
    (void)arg;
    snprintf(mine, sizeof mine, "ps5-pip-%s." SERVICE, dev);
    snprintf(host, sizeof host, "ps5-pip-%.12s.local", dev);
    while (!web_quit) {
        if (mdns < 0) { if ((mdns = mdns_open()) < 0) { sleep(15); continue; } last = 0; }
        /* Often: some routers drop most questions, but listening apps hear this. */
        if (time(NULL) - last >= 6) { last = time(NULL); tell(NULL, 0, 120); }
        unsigned char b[2048];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        const ssize_t k = recvfrom(mdns, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
        if (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { close(mdns); mdns = -1; sleep(2); continue; } /* after rest mode */
        if (k < 12 || b[2] & 0x80) continue;
        size_t at = 12;
        for (int q = b[4] << 8 | b[5]; q > 0; q--) {
            char name[256];
            if (get_name(b, (size_t)k, &at, name, sizeof name) || at + 4 > (size_t)k) break;
            const int direct = b[at + 2] & 0x80;
            at += 4;
            if (strcasecmp(name, SERVICE) && strcasecmp(name, mine) && strcasecmp(name, host)) continue;
            const int simple = ntohs(from.sin_port) != 5353;   /* asks like plain DNS: wants its number back */
            tell(simple || direct ? &from : NULL, simple ? (uint16_t)(b[0] << 8 | b[1]) : 0, simple ? 10 : 120);
            break;
        }
    }
    return NULL;
}

/* ---- start ---- */

static int certificate(void) {
    EVP_PKEY *k = EVP_PKEY_Q_keygen(NULL, NULL, "RSA", (size_t)2048);
    X509 *x = X509_new();
    int ok = 0;
    if (k && x && (ctx = SSL_CTX_new(TLS_server_method()))) {
        X509_set_version(x, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(x), (long)time(NULL));
        X509_gmtime_adj(X509_getm_notBefore(x), -86400);
        X509_gmtime_adj(X509_getm_notAfter(x), 86400L * 365);
        X509_set_pubkey(x, k);
        X509_NAME_add_entry_by_txt(X509_get_subject_name(x), "CN", MBSTRING_ASC, (const unsigned char *)"ps5-pip", -1, -1, 0);
        X509_set_issuer_name(x, X509_get_subject_name(x));
        ok = X509_sign(x, k, EVP_sha256()) && SSL_CTX_use_certificate(ctx, x) == 1 && SSL_CTX_use_PrivateKey(ctx, k) == 1;
        SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
    }
    X509_free(x);
    EVP_PKEY_free(k);
    return ok ? 0 : -1;
}
static void *listen_thread(void *arg) {
    pthread_t t;
    int fd = -1;
    (void)arg;
    if (certificate()) { printf("cast: no certificate, not started\n"); return NULL; }
    for (int i = 0; i < 4 && fd < 0; i++) {
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)(8009 + i)), .sin_addr.s_addr = htonl(INADDR_ANY)};
        const int on = 1;
        fd = socket(AF_INET, SOCK_STREAM, 0);
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 8)) { close(fd); fd = -1; } else port = 8009 + i;
    }
    if (fd < 0) { printf("cast: ports 8009 to 8012 are taken, not started\n"); return NULL; }
    printf("cast: port %d\n", port);
    if (!pthread_create(&t, NULL, mdns_thread, NULL)) pthread_detach(t);
    while (!web_quit) {
        struct pollfd p = {fd, POLLIN, 0};
        struct sockaddr_in a;
        socklen_t l = sizeof a;
        if (poll(&p, 1, 500) <= 0) continue;
        const int c = accept(fd, (struct sockaddr *)&a, &l);
        if (c < 0) { usleep(100000); continue; }
        struct sender *s = web_private_peer(ntohl(a.sin_addr.s_addr)) ? calloc(1, sizeof *s) : NULL;
        pthread_mutex_lock(&C.lock);
        const int room = s && C.clients < CLIENTS;
        if (room) C.clients++;
        pthread_mutex_unlock(&C.lock);
        if (!room) { free(s); close(c); continue; }
        s->fd = c;
        inet_ntop(AF_INET, &a.sin_addr, s->peer, sizeof s->peer);
        if (!pthread_create(&t, NULL, serve, s)) { pthread_detach(t); continue; }
        close(c);
        free(s);
        pthread_mutex_lock(&C.lock);
        C.clients--;
        pthread_mutex_unlock(&C.lock);
    }
    close(fd);
    return NULL;
}

void cast_start(void) {
    char host[128] = "ps5";
    uint64_t h = 1099511628211ull;           /* always the same id for this console */
    pthread_t t;
    gethostname(host, sizeof host - 1);
    for (const char *s = host; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull;
    snprintf(dev, sizeof dev, "%016llx%016llx", (unsigned long long)h, (unsigned long long)(h * 0x9e3779b97f4a7c15ull));
    if (!pthread_create(&t, NULL, listen_thread, NULL)) pthread_detach(t);
}
void cast_stop(void) { if (mdns >= 0) tell(NULL, 0, 0); }
