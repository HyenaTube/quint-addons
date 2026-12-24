// SPDX-License-Identifier: GPL-3.0-or-later
// Starts and ends the player with everything phones can reach, and keeps its settings.
#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#ifdef __PROSPERO__
#include <sys/sysctl.h>
#endif
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "pip.h"
#include "player.h"
#include "web.h"

char pip_dir[256];
static char name[128] = "PS5 Picture-in-Picture", file[300];
static pthread_mutex_t name_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t server;

void pip_name(char *out, size_t n) {
    pthread_mutex_lock(&name_lock);
    snprintf(out, n, "%s", name);
    pthread_mutex_unlock(&name_lock);
}
void pip_rename(const char *to) {
    pthread_mutex_lock(&name_lock);
    snprintf(name, sizeof name, "%s", to);
    pthread_mutex_unlock(&name_lock);
}

#ifdef __PROSPERO__
/* For a copy that hangs: ends processes with exactly our name, never ourselves. Also ps5-pip, the same
 * player without Quint: only one can have the layer over the game. */
static void kill_old_copy(void) {
    static const char own[] = "ps5-pip.elf";
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0)) return;
    unsigned char *b = malloc(sz += 0x4000);
    if (b && !sysctl(mib, 4, b, &sz, NULL, 0))
        for (unsigned char *p = b; p + 76 <= b + sz;) {
            const int ss = *(int *)p;
            if (ss < 0x1d0 || p + ss > b + sz) break;
            const pid_t pid = *(pid_t *)(p + 72);
            if (pid != getpid() && !memcmp(p + 0x1bf, own, sizeof own)) kill(pid, SIGKILL);
            p += ss;
        }
    free(b);
}
#endif

/* A copy that already runs is asked to end, so that starting again means updating. */
static void end_copy_on(int port) {
    static const char ask[] = "POST /api/quit HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n";
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    const struct timeval tv = {3, 0};
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    char b[256];
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (!connect(fd, (struct sockaddr *)&a, sizeof a) && send(fd, ask, sizeof ask - 1, 0) > 0) {
        while (recv(fd, b, sizeof b, 0) > 0) ;
        sleep(1);
    }
    close(fd);
}

static void load(void) {
    int v = 100, c = 1, s = 33, o = 100, y = 0, px = -1, py = -1, on = 1, big = 100, late = 0;
    FILE *f = fopen(file, "r");
    if (!f) return;
    if (fscanf(f, "volume %d corner %d size %d opacity %d sync %d x %d y %d subs %d %d %d", &v, &c, &s, &o, &y, &px, &py, &on, &big, &late) >= 5) {
        player_volume(v);
        player_place(c, s, o);
        player_move(px, py);
        player_subs_look(on, big, late);
        player_sync(y);
    }
    fclose(f);
}

/* Saves settings that changed, and takes the window away some time after the end. */
static void *caretaker(void *arg) {
    char old[256] = "", now[256];
    int first = 1;
    time_t ended = 0;
    struct pip_status *s = malloc(sizeof *s);
    (void)arg;
    while (s && !web_quit) {
        sleep(1);
        player_status(s);
        snprintf(now, sizeof now, "volume %d corner %d size %d opacity %d sync %d x %d y %d subs %d %d %d\n", s->volume, s->corner, s->size, s->opacity, s->sync_ms, s->x, s->y, s->subs_on, s->subs_size, s->subs_delay);
        if (strcmp(now, old)) {
            FILE *f = first ? NULL : fopen(file, "w");
            if (f) { fputs(now, f); fclose(f); }
            strcpy(old, now);
            first = 0;
        }
        const int over = s->state == PIP_ENDED;
        if (!over) ended = 0; else if (!ended) ended = time(NULL); else if (time(NULL) - ended > 20) { ended = 0; player_stop(); }
    }
    free(s);
    return NULL;
}
static void *serve_all(void *arg) { web_run(); return arg; }
static void *hard_end(void *arg) { sleep(8); _exit(2); return arg; }

int pip_start(const char *dir) {
    pthread_t t;
    snprintf(pip_dir, sizeof pip_dir, "%s", dir);
    snprintf(file, sizeof file, "%s/settings.txt", dir);
#ifdef __PROSPERO__
    syscall(0x1d0, -1, "ps5-pip.elf");
#endif
    for (int i = 0; i < PIP_PORTS; i++) end_copy_on(PIP_PORT + i);
#ifdef __PROSPERO__
    kill_old_copy();
#endif
    player_init();
    load();
    if (web_start()) { printf("ports %d to %d are taken\n", PIP_PORT, PIP_PORT + PIP_PORTS - 1); return -1; }
    dlna_start();
    cast_start();
    if (!pthread_create(&t, NULL, caretaker, NULL)) pthread_detach(t);
    return pthread_create(&server, NULL, serve_all, NULL);
}

void pip_address(char *out, size_t n) { snprintf(out, n, "http://127.0.0.1:%d/", web_port); }

int pip_asked_to_end(void) { return web_quit; }

void pip_end(void) {
    pthread_t t;
    if (!pthread_create(&t, NULL, hard_end, NULL)) pthread_detach(t);  /* whatever hangs, we go */
    if (!web_quit) end_copy_on(web_port);                              /* ourselves: wakes the server */
    web_quit = 1;
    player_stop();
    dlna_stop();
    cast_stop();
}
