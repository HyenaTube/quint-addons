// SPDX-License-Identifier: GPL-3.0-or-later
// The HTTP side: web remote and API. See README.md for the list of calls.
#include "web.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <netinet/tcp.h>

#include "player.h"

extern const char pip_page[], pip_page_end[];
volatile int web_quit;
int web_port = PIP_PORT;
static int listener = -1;

/* ---- text ---- */

static void grow(struct text *t, size_t more) {
    if (t->n + more + 1 <= t->cap) return;
    const size_t cap = (t->n + more + 1) * 2;
    char *s = realloc(t->s, cap);
    if (!s) abort();
    t->s = s;
    t->cap = cap;
}
void text_add(struct text *t, const char *fmt, ...) {
    va_list a, b;
    va_start(a, fmt);
    va_copy(b, a);
    const int n = vsnprintf(NULL, 0, fmt, a);
    va_end(a);
    if (n >= 0) {
        grow(t, (size_t)n);
        vsnprintf(t->s + t->n, (size_t)n + 1, fmt, b);
        t->n += (size_t)n;
    }
    va_end(b);
}
void text_xml(struct text *t, const char *s) {
    for (; *s; s++) {
        const char *e = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '"' ? "&quot;" : NULL;
        if (e) text_add(t, "%s", e);
        else if ((unsigned char)*s >= 32) text_add(t, "%c", *s);
    }
}
void text_json(struct text *t, const char *s) {
    text_add(t, "\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') text_add(t, "\\%c", *s);
        else if ((unsigned char)*s < 32) text_add(t, "\\u%04x", *s);
        else text_add(t, "%c", *s);
    }
    text_add(t, "\"");
}

void web_log(const char *fmt, ...) {
    char b[1200], at[16];
    const time_t now = time(NULL);
    struct tm t;
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    for (char *s = b; *s; s++) if ((unsigned char)*s < 32) *s = ' ';
    strftime(at, sizeof at, "%H:%M:%S", localtime_r(&now, &t));
    printf("%s %s\n", at, b);
}

/* ---- arguments: query string, form or JSON body ---- */

static int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }

void web_plain(char *s) {
    int coded = 0;
    for (const char *k = s; *k; k++) {
        if (*k == ' ') return;                /* a real name with a % in it */
        if (*k == '%') { if (hex(k[1]) < 0 || hex(k[2]) < 0) return; coded = 1; }
    }
    if (!coded) return;
    char *o = s;
    for (; *s; s++) if (*s == '%') { *o++ = (char)(hex(s[1]) << 4 | hex(s[2])); s += 2; } else *o++ = *s;
    *o = 0;
}

static int form_arg(const char *s, const char *key, char *out, size_t n) {
    const size_t kl = strlen(key);
    while (s && *s) {
        const char *end = strchr(s, '&');
        if (!end) end = s + strlen(s);
        if (!strncmp(s, key, kl) && s[kl] == '=') {
            size_t o = 0;
            for (s += kl + 1; s < end && o + 1 < n; s++) {
                if (*s == '%' && end - s > 2 && hex(s[1]) >= 0 && hex(s[2]) >= 0) { out[o++] = (char)(hex(s[1]) * 16 + hex(s[2])); s += 2; }
                else out[o++] = *s == '+' ? ' ' : *s;
            }
            out[o] = 0;
            return 1;
        }
        s = *end ? end + 1 : NULL;
    }
    return 0;
}

static const char *space(const char *s) { while (isspace((unsigned char)*s)) s++; return s; }
/* Reads the string at s (after its first quote); returns the place after it, or NULL. */
static const char *json_string(const char *s, char *out, size_t n) {
    size_t o = 0;
    for (; *s && *s != '"'; s++) {
        unsigned c = (unsigned char)*s;
        if (c == '\\') {
            s++;
            if (*s == 'u' && hex(s[1]) >= 0 && hex(s[2]) >= 0 && hex(s[3]) >= 0 && hex(s[4]) >= 0) {
                c = (unsigned)(hex(s[1]) << 12 | hex(s[2]) << 8 | hex(s[3]) << 4 | hex(s[4]));
                s += 4;
                if (c >= 0xd800 && c < 0xdc00 && s[1] == '\\' && s[2] == 'u' && hex(s[3]) >= 0 && hex(s[4]) >= 0 && hex(s[5]) >= 0 && hex(s[6]) >= 0) {
                    c = 0x10000 + ((c - 0xd800) << 10) + ((unsigned)(hex(s[3]) << 12 | hex(s[4]) << 8 | hex(s[5]) << 4 | hex(s[6])) - 0xdc00);
                    s += 6;
                }
                char u[4];
                int k = 0;
                if (c < 0x80) u[k++] = (char)c;
                else if (c < 0x800) { u[k++] = (char)(0xc0 | c >> 6); u[k++] = (char)(0x80 | (c & 63)); }
                else if (c < 0x10000) { u[k++] = (char)(0xe0 | c >> 12); u[k++] = (char)(0x80 | (c >> 6 & 63)); u[k++] = (char)(0x80 | (c & 63)); }
                else { u[k++] = (char)(0xf0 | (c >> 18 & 7)); u[k++] = (char)(0x80 | (c >> 12 & 63)); u[k++] = (char)(0x80 | (c >> 6 & 63)); u[k++] = (char)(0x80 | (c & 63)); }
                for (int i = 0; i < k && o + 1 < n; i++) out[o++] = u[i];
                continue;
            }
            if (!*s) return NULL;
            c = *s == 'n' ? '\n' : *s == 't' ? '\t' : *s == 'r' ? '\r' : (unsigned char)*s;
        }
        if (o + 1 < n) out[o++] = (char)c;
    }
    out[o] = 0;
    return *s ? s + 1 : NULL;
}
const char *json_skip(const char *s) {
    char junk[2];
    int depth = 0;
    s = space(s);
    if (*s == '"') return json_string(s + 1, junk, sizeof junk);
    for (; *s; s++) {
        if (*s == '"') { s = json_string(s + 1, junk, sizeof junk); if (!s) return NULL; s--; }
        else if (*s == '{' || *s == '[') depth++;
        else if (*s == '}' || *s == ']') { if (!depth) return s; if (!--depth) return s + 1; }
        else if (*s == ',' && !depth) return s;
    }
    return s;
}
const char *json_space(const char *s) { return space(s); }
const char *json_find(const char *s, const char *key) {
    char name[64];
    if (!s || *(s = space(s)) != '{') return NULL;
    s = space(s + 1);
    while (*s == '"') {
        if (!(s = json_string(s + 1, name, sizeof name))) return NULL;
        s = space(s);
        if (*s++ != ':') return NULL;
        s = space(s);
        if (!strcmp(name, key)) return s;
        if (!(s = json_skip(s))) return NULL;
        s = space(s);
        if (*s == ',') s = space(s + 1);
    }
    return NULL;
}
int json_text(const char *s, char *out, size_t n) {
    size_t o = 0;
    out[0] = 0;
    if (*s == '"') return json_string(s + 1, out, n) != NULL;
    if (*s == '{') {
        char k[128], v[2048];
        s = space(s + 1);
        while (*s == '"' && (s = json_string(s + 1, k, sizeof k)) && *(s = space(s)) == ':' && *(s = space(s + 1)) == '"' && (s = json_string(s + 1, v, sizeof v))) {
            const int w = snprintf(out + o, n - o, "%s: %s\r\n", k, v);
            if (w < 0 || (size_t)w >= n - o) { out[o] = 0; break; }
            o += (size_t)w;
            s = space(s);
            if (*s == ',') s = space(s + 1);
        }
        return 1;
    }
    while (*s && !strchr(",}] \r\n\t", *s) && o + 1 < n) out[o++] = *s++;
    out[o] = 0;
    return strcmp(out, "null") != 0;
}
static int json_arg(const char *s, const char *key, char *out, size_t n) {
    const char *v = json_find(s, key);
    return v && json_text(v, out, n);
}
static int arg(const struct request *r, const char *key, char *out, size_t n) {
    out[0] = 0;
    return form_arg(r->query, key, out, n) || json_arg(r->body, key, out, n) || form_arg(r->body, key, out, n);
}
static double number(const struct request *r, const char *key, double none) {
    char b[64], *e;
    if (!arg(r, key, b, sizeof b)) return none;
    const double v = strtod(b, &e);
    return e == b || !(v > -1e9 && v < 1e9) ? none : v;
}

void web_fix_url(const char *in, const char *peer, char *out, size_t n) {
    static const char *const own[] = {"http://127.0.0.1", "http://localhost", "http://0.0.0.0"};
    while (isspace((unsigned char)*in)) in++;
    for (int i = 0; i < 3; i++) {
        const size_t l = strlen(own[i]);
        if (!strncasecmp(in, own[i], l) && (in[l] == ':' || in[l] == '/' || !in[l]) && strcmp(peer, "127.0.0.1")) {
            snprintf(out, n, "http://%s%s", peer, in + l);
            return;
        }
    }
    snprintf(out, n, "%s", in);
    for (size_t l = strlen(out); l && isspace((unsigned char)out[l - 1]);) out[--l] = 0;
}

/* Web addresses, and files on drives or in our own folder. Nothing else of the console. */
static int allowed(const char *u) {
    if (!strncasecmp(u, "http://", 7) || !strncasecmp(u, "https://", 8)) return 1;
    return !strstr(u, "..") && (!strncmp(u, "/mnt/usb", 8) || !strncmp(u, "/mnt/ext", 8) || !strncmp(u, "/data/pip/", 10));
}

/* ---- replies ---- */

static void send_all(int fd, const void *p, size_t n) {
    for (const char *s = p; n;) {
        const ssize_t k = send(fd, s, n, 0);
        if (k <= 0) return;
        s += k;
        n -= (size_t)k;
    }
}
void reply(const struct request *r, int code, const char *type, const char *extra, const void *body, size_t n) {
    struct text t = {0};
    text_add(&t, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\nServer: FreeBSD/11 UPnP/1.0 ps5-pip/" PIP_VERSION "\r\n%s\r\n",
             code, code == 200 ? "OK" : code == 206 ? "Partial Content" : code == 416 ? "Range Not Satisfiable" : code == 404 ? "Not Found" : code == 403 ? "Forbidden" : code == 500 ? "Internal Server Error" : "Bad Request", type, n, extra ? extra : "");
    send_all(r->fd, t.s, t.n);
    if (strcmp(r->method, "HEAD")) send_all(r->fd, body, n);
    free(t.s);
}
static void reply_error(const struct request *r, int code, const char *what) {
    struct text t = {0};
    text_add(&t, "{\"ok\":false,\"error\":");
    text_json(&t, what);
    text_add(&t, "}\n");
    reply(r, code, "application/json", NULL, t.s, t.n);
    free(t.s);
}
static void reply_status(const struct request *r) {
    static const char *const corner[] = {"top-left", "top-right", "bottom-left", "bottom-right", "centre", "free"};
    struct pip_status *s = malloc(sizeof *s);
    struct text t = {0};
    if (!s) return;
    player_status(s);
    text_add(&t, "{\"ok\":true,\"version\":\"" PIP_VERSION "\",\"state\":\"%s\",\"play\":%u,\"title\":", player_state_name(s->state), s->play);
    text_json(&t, s->title);
    text_add(&t, ",\"url\":");
    text_json(&t, s->url);
    text_add(&t, ",\"position\":%.3f,\"duration\":%.3f,\"buffered\":%.1f,\"volume\":%d,\"muted\":%s,\"corner\":\"%s\",\"x\":%d,\"y\":%d,\"size\":%d,\"opacity\":%d,\"sync\":%d,\"subs_size\":%d,\"subs_delay\":%d,\"problem\":",
             s->position, s->duration, s->buffered, s->volume, s->muted ? "true" : "false", corner[s->corner], s->x, s->y, s->size, s->opacity, s->sync_ms, s->subs_size, s->subs_delay);
    text_json(&t, s->problem);
    text_add(&t, ",\"video\":");
    text_json(&t, s->video);
    text_add(&t, ",\"audio\":");
    text_json(&t, s->audio);
    text_add(&t, ",\"sound\":");
    text_json(&t, s->sound);
    text_add(&t, ",\"window\":[%d,%d],\"health\":{\"av_ms\":%.1f,\"av_worst_ms\":%.1f,\"shown\":%ld,\"dropped\":%ld,\"dry\":%ld},\"tracks\":[",
             s->width, s->height, s->av_ms, s->av_worst_ms, s->shown, s->dropped, s->dry);
    for (int i = 0; i < s->tracks; i++) {
        text_add(&t, "%s{\"id\":%d,\"kind\":\"%s\",\"on\":%s,\"name\":", i ? "," : "", s->track[i].id, s->track[i].kind == 'a' ? "audio" : "subtitles", s->track[i].on ? "true" : "false");
        text_json(&t, s->track[i].name);
        text_add(&t, "}");
    }
    text_add(&t, "]}\n");
    reply(r, 200, "application/json", NULL, t.s, t.n);
    free(t.s);
    free(s);
}

/* ---- the API ---- */

static int corner_of(const char *s) {
    static const char *const n[] = {"top-left", "top-right", "bottom-left", "bottom-right", "centre"};
    for (int i = 0; i < 5; i++) if (!strcasecmp(s, n[i])) return i;
    return !strcasecmp(s, "center") ? 4 : -1;
}

static void cast(struct request *r) {
    static const size_t U = 2048, H = 4096;
    char *b = calloc(1, U * 4 + H + 256);
    if (!b) return;
    char *raw = b, *url = b + U, *subs_raw = b + 2 * U, *subs = b + 3 * U, *headers = b + 4 * U, *title = headers + H;
    if (!arg(r, "url", raw, U)) reply_error(r, 400, "url is missing");
    else {
        web_fix_url(raw, r->peer, url, U);
        if (arg(r, "subs", subs_raw, U)) web_fix_url(subs_raw, r->peer, subs, U);
        arg(r, "headers", headers, H);
        arg(r, "title", title, 256);
        /* One "Key: value" to a line, whatever kind of line end the sender used. */
        char *clean = malloc(H * 2);
        size_t o = 0;
        for (const char *s = headers; clean && *s; s++) {
            if (*s == '\r') continue;
            if (*s == '\n') { if (o && clean[o - 1] != '\n') { clean[o++] = '\r'; clean[o++] = '\n'; } }
            else clean[o++] = *s;
        }
        if (clean && o && clean[o - 1] != '\n') { clean[o++] = '\r'; clean[o++] = '\n'; }
        if (clean) clean[o] = 0;
        if (!allowed(url) || (subs[0] && !allowed(subs))) reply_error(r, 400, "only http and https addresses, or files on a drive");
        else {
            const struct pip_request q = {url, title, clean, subs, number(r, "position", 0)};
            if (player_play(&q)) reply_error(r, 500, "could not start"); else reply_status(r);
        }
        free(clean);
    }
    free(b);
}

static void api(struct request *r, const char *what) {
    char b[64];
    if (!strcmp(what, "status")) { reply_status(r); return; }
    if (!strcmp(what, "cast") || !strcmp(what, "play")) {
        if (arg(r, "url", b, sizeof b) || !strcmp(what, "cast")) { cast(r); return; }
        player_pause(0);
    }
    else if (!strcmp(what, "pause")) player_pause(1);
    else if (!strcmp(what, "resume")) player_pause(0);
    else if (!strcmp(what, "toggle")) player_pause(-1);
    else if (!strcmp(what, "stop")) player_stop();
    else if (!strcmp(what, "seek")) {
        const double to = number(r, "to", -1e8), by = number(r, "by", -1e8);
        struct pip_status *s = malloc(sizeof *s);
        if (!s) return;
        player_status(s);
        const double now = s->position;
        free(s);
        if (to > -1e8) player_seek(to);
        else if (by > -1e8) player_seek(now + by);
        else { reply_error(r, 400, "to or by is missing"); return; }
    }
    else if (!strcmp(what, "volume")) {
        const double v = number(r, "value", -1);
        if (v >= 0) player_volume((int)v);
        if (arg(r, "muted", b, sizeof b)) player_mute(!strcmp(b, "toggle") ? -1 : !strcmp(b, "true") || !strcmp(b, "1"));
    }
    else if (!strcmp(what, "place")) {
        const int c = arg(r, "corner", b, sizeof b) ? corner_of(b) : -1;
        if (b[0] && c < 0) { reply_error(r, 400, "corner is top-left, top-right, bottom-left, bottom-right or centre"); return; }
        player_place(c, (int)number(r, "size", -1), (int)number(r, "opacity", -1));
        player_move((int)number(r, "x", -1), (int)number(r, "y", -1));
    }
    else if (!strcmp(what, "sync")) player_sync((int)number(r, "ms", 0));
    else if (!strcmp(what, "subs")) {
        char *raw = malloc(4096), *u = raw + 2048;
        struct pip_status *s = malloc(sizeof *s);
        if (!raw || !s) { free(raw); free(s); return; }
        const int given = arg(r, "url", raw, 2048) && raw[0];
        if (given) web_fix_url(raw, r->peer, u, 2048);
        const int bad = given && !allowed(u);
        if (given && !bad) player_subs(u);
        player_status(s);
        player_subs_look(-1, (int)number(r, "size", -1), (int)number(r, "delay", s->subs_delay));
        free(raw);
        free(s);
        if (bad) { reply_error(r, 400, "only http and https addresses, or files on a drive"); return; }
    }
    else if (!strcmp(what, "track")) {
        if (!arg(r, "kind", b, sizeof b)) { reply_error(r, 400, "kind is audio or subtitles"); return; }
        player_track(b[0] == 'a' ? 'a' : 's', (int)number(r, "id", -1));
    }
    else if (!strcmp(what, "front")) {
        /* No text of a video in here: it may be cut in the middle of a character. */
        char n[160], j[256];
        struct pip_status *s = malloc(sizeof *s);
        if (!s) return;
        arg(r, "name", n, sizeof n);
        dlna_front(n);
        player_status(s);
        const int k = snprintf(j, sizeof j, "{\"front\":true,\"transport\":\"%s\",\"failed\":%s,\"positionMs\":%lld,\"durationMs\":%lld,\"volume\":%d}\n",
                               dlna_state(s->state), s->state == PIP_FAILED ? "true" : "false", (long long)(s->position * 1000), (long long)(s->duration * 1000), s->volume);
        free(s);
        reply(r, 200, "application/json", NULL, j, (size_t)k);
        return;
    }
    else if (!strcmp(what, "quit")) { web_quit = 1; }
    else { reply_error(r, 404, "no such call"); return; }
    if (web_quit) { shutdown(listener, SHUT_RDWR); reply(r, 200, "application/json", NULL, "{\"ok\":true}\n", 12); return; }
    reply_status(r);
}

/* ---- the server ---- */

int web_private_peer(uint32_t a) {
    return a >> 24 == 127 || a >> 24 == 10 || a >> 20 == 0xac1 || a >> 16 == 0xc0a8 || a >> 16 == 0xa9fe || (a >> 22) == (100u << 2 | 1);
}

static void header(struct request *r, const char *line) {
    static const struct { const char *name; size_t at, n; } H[] = {
#define F(name, f) {name, offsetof(struct request, f), sizeof ((struct request *)0)->f}
        F("host:", host), F("origin:", origin), F("soapaction:", action), F("callback:", callback), F("sid:", sid), F("nt:", nt), F("range:", range), F("user-agent:", agent), F("x-quint-peer:", via),
#undef F
    };
    for (size_t i = 0; i < sizeof H / sizeof *H; i++) {
        const size_t l = strlen(H[i].name);
        if (!strncasecmp(line, H[i].name, l)) snprintf((char *)r + H[i].at, H[i].n, "%s", space(line + l));
    }
}

/* A web page from elsewhere must not control the console: its origin differs, or its name is not an address. */
static int foreign(const struct request *r) {
    for (const char *s = r->host; *s && *s != ':'; s++) if (!isdigit((unsigned char)*s) && *s != '.') return strncasecmp(r->host, "localhost", 9) != 0;
    if (!r->origin[0] || !strcmp(r->origin, "null")) return r->origin[0] != 0;
    return strncmp(r->origin, "http://", 7) || strcmp(r->origin + 7, r->host);
}

static void *serve(void *arg_) {
    const int fd = (int)(intptr_t)arg_;
    struct request *r = calloc(1, sizeof *r);
    char *head = calloc(1, 16385);
    size_t n = 0;
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    const struct timeval tv = {10, 0};
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    if (!r || !head || getpeername(fd, (struct sockaddr *)&a, &al) || !web_private_peer(ntohl(a.sin_addr.s_addr))) goto out;
    r->fd = fd;
    inet_ntop(AF_INET, &a.sin_addr, r->peer, sizeof r->peer);
    al = sizeof a;
    getsockname(fd, (struct sockaddr *)&a, &al);
    inet_ntop(AF_INET, &a.sin_addr, r->self, sizeof r->self);
    char *end = NULL;
    while (n < 16384 && !end) {
        const ssize_t k = recv(fd, head + n, 16384 - n, 0);
        if (k <= 0) goto out;
        n += (size_t)k;
        head[n] = 0;
        end = strstr(head, "\r\n\r\n");
    }
    if (!end) goto out;
    *end = 0;
    const char *have = end + 4;
    size_t want = 0, got = n - (size_t)(have - head);
    char target[4608] = "";
    if (sscanf(head, "%15s %4607s", r->method, target) != 2) goto out;
    for (char *l = strstr(head, "\r\n"); l; l = strstr(l, "\r\n")) {
        l += 2;
        char *e = strstr(l, "\r\n");
        if (e) *e = 0;
        header(r, l);
        if (!strncasecmp(l, "content-length:", 15)) want = strtoul(l + 15, NULL, 10);
        if (!strncasecmp(l, "expect: 100", 11)) send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        if (e) *e = '\r';
    }
    /* The addon Cast passes on what a phone asked: "127.0.0.1" in it means the phone. */
    const int here = !strcmp(r->peer, "127.0.0.1");
    struct in_addr real;
    if (here && r->via[0] && inet_pton(AF_INET, r->via, &real) == 1) snprintf(r->peer, sizeof r->peer, "%s", r->via);
    if (want > 65536) { reply_error(r, 400, "too long"); goto out; }
    if (!(r->body = calloc(1, want + 1))) goto out;
    if (got > want) got = want;
    memcpy(r->body, have, got);
    while (got < want) {
        const ssize_t k = recv(fd, r->body + got, want - got, 0);
        if (k <= 0) goto out;
        got += (size_t)k;
    }
    r->len = want;
    char *q = strchr(target, '?');
    if (q) { *q = 0; snprintf(r->query, sizeof r->query, "%s", q + 1); }
    snprintf(r->path, sizeof r->path, "%s", target);
    if (foreign(r)) reply_error(r, 403, "not from another web page");
    else if (dlna_request(r)) ;
    /* Phones only need what casting takes. The page and its calls are for the console itself. */
    else if (!here) reply_error(r, 403, "only on the console");
    else if (!strncmp(r->path, "/api/", 5)) api(r, r->path + 5);
    else if (!strcmp(r->path, "/")) reply(r, 200, "text/html; charset=utf-8", "Content-Security-Policy: frame-ancestors http://127.0.0.1:*\r\n", pip_page, (size_t)(pip_page_end - pip_page));
    else reply_error(r, 404, "no such page");
out:
    if (r) free(r->body);
    free(r);
    free(head);
    shutdown(fd, SHUT_WR);
    close(fd);
    return NULL;
}

static int listen_on(int port) {
    const int on = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return -1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    if (!bind(listener, (struct sockaddr *)&a, sizeof a) && !listen(listener, 16)) return 0;
    close(listener);
    return -1;
}
int web_start(void) {
    for (int i = 0; i < 8; i++, usleep(250000)) if (!listen_on(web_port)) return 0;
    for (int i = 0; i < PIP_PORTS; i++) if (!listen_on(PIP_PORT + i)) { web_port = PIP_PORT + i; return 0; }
    return -1;
}

void web_run(void) {
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 << 10);
    while (!web_quit) {
        const int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (web_quit) break;
            /* After rest mode the network comes back with new sockets. */
            printf("web: accept failed (%d), listening again\n", errno);
            close(listener);
            sleep(1);
            while (web_start() && !web_quit) sleep(2);
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, &at, serve, (void *)(intptr_t)fd)) close(fd);
    }
    close(listener);
}
