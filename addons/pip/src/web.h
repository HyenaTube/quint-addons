// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>

#define PIP_PORT 8766                        /* or one of the next three when it is taken */
#define PIP_PORTS 4
extern int web_port;
#define PIP_VERSION "1.0"

struct request {
    int fd;
    char method[16], path[512], query[4096], host[128], origin[256], action[256], callback[512], sid[96], nt[64], range[64], agent[160], via[INET_ADDRSTRLEN];
    char peer[INET_ADDRSTRLEN], self[INET_ADDRSTRLEN]; /* the sender, and our address as it sees it */
    char *body;
    size_t len;
};

int web_start(void);                         /* 0 when the server listens */
void web_run(void);                          /* serves until web_quit */
extern volatile int web_quit;

/* "http://127.0.0.1:11470/..." means the phone itself: put its address there. */
void web_fix_url(const char *in, const char *peer, char *out, size_t n);

/* "Episode%2001" -> "Episode 01", for apps that send names as in an address. */
void web_plain(char *title);

struct text { char *s; size_t n, cap; };     /* grows as needed */
void text_add(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void text_xml(struct text *t, const char *s);
void text_json(struct text *t, const char *s);

void reply(const struct request *r, int code, const char *type, const char *extra, const void *body, size_t n);

/* JSON, just enough: the value of a key of an object, a value as text (an object of strings becomes
 * "Key: value" lines), the place after a value. */
const char *json_space(const char *s);
const char *json_find(const char *object, const char *key);
int json_text(const char *value, char *out, size_t n);
const char *json_skip(const char *s);

/* A line in the log, with the time. */
void web_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

int web_private_peer(uint32_t address);     /* in the home network; host order */

/* cast.c */
void cast_start(void);
void cast_stop(void);

/* dlna.c */
void dlna_start(void);
void dlna_stop(void);
int dlna_request(struct request *r);         /* 1 when the path was one of its own */
void dlna_front(const char *name);           /* the addon Cast is there and shows itself for both of us */
const char *dlna_state(int state);
