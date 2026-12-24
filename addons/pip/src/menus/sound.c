// SPDX-License-Identifier: GPL-3.0-or-later AND MIT
// Puts the sound thread (cave.c) into SceShellUI and feeds it. Two ways in:
//  1. Quint's worker, when Quint runs: it makes the calls for us and nothing is stopped.
//  2. Otherwise SceShellUI is stopped for a moment with ptrace (remote.h, from ps5-spotify-card, MIT)
//     and one of its threads is borrowed for three calls.
#include "sound.h"

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#include "cave.h"
#include "cave_embed.h"
#include "../pip.h"
/* From console/inject. */
#include "remote.h"
#include "shellui_coord.h"
#include "voice.h"

#define CODE_AT ((sizeof(struct pip_cave) + 0x3fffu) & ~0x3fffu)
#define MAP_LEN (CODE_AT + 0x4000u)
/* "<pid> <address>" of memory we already have there */
static const char *note(void) { static char f[300]; snprintf(f, sizeof f, "%s/menus.txt", pip_dir); return f; }
#define AT(f) (g.at + offsetof(struct pip_cave, f))

static struct {
    pid_t pid;
    uintptr_t at;
    uint64_t wr, rd, beat, base;
    char problem[200];
    const char *route;
    pthread_mutex_t lock;
} g = {.route = "none"};

/* The SDK reaches other processes through one channel for all threads: two calls at once hang or mix up
 * their data. So every function below that touches the menus holds this lock (recursive). */
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void make_lock(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g.lock, &a);
}
static void unlock_at_end(int *x) { (void)x; pthread_mutex_unlock(&g.lock); }
#define ALONE pthread_once(&once, make_lock); pthread_mutex_lock(&g.lock); __attribute__((cleanup(unlock_at_end), unused)) int alone_ = 0

static int fail(const char *what) { snprintf(g.problem, sizeof g.problem, "%s", what); return -1; }
const char *sound_problem(void) { return g.problem; }
const char *sound_route(void) { return g.route; }

static int rd(pid_t p, uintptr_t a, void *o, size_t n) { return mdbg_copyout(p, (intptr_t)a, o, n); }
static struct remote *stopped;                                 /* set while the menus are held by ptrace */
/* mdbg_copyin is refused in the menus. kernel_proc_copyin works on pages that are already backed. */
static int wr(pid_t p, uintptr_t a, const void *s, size_t n) {
    for (size_t k; n; a += k, s = (const char *)s + k, n -= k) {
        k = 0x4000 - (a & 0x3fff);
        if (k > n) k = n;
        if (stopped) {
            struct ptrace_io_desc io = {.piod_op = PIOD_WRITE_D, .piod_offs = (void *)a, .piod_addr = (void *)(uintptr_t)s, .piod_len = k};
            if (pt(PT_IO, p, &io, 0) || io.piod_len != k) return -1;
        } else if (kernel_proc_copyin(p, s, (intptr_t)a, k)) return -1;
    }
    return 0;
}
static int put(uintptr_t a, uint64_t v) { return wr(g.pid, a, &v, 8); }
static uint64_t get(uintptr_t a) { uint64_t v = 0; return rd(g.pid, a, &v, 8) ? 0 : v; }

static pid_t find_pid(const char *comm) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0, nl = strlen(comm) + 1;
    pid_t found = -1;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0)) return -1;
    sz += 0x4000;
    uint8_t *buf = malloc(sz);
    if (!buf) return -1;
    if (!sysctl(mib, 4, buf, &sz, NULL, 0))
        for (uint8_t *p = buf; p + 76 <= buf + sz;) {
            int ss = *(int *)p;
            if (ss < 76 || p + ss > buf + sz) break;
            for (int i = 0; i + (int)nl <= ss; i++)
                if (!memcmp(p + i, comm, nl)) { found = *(pid_t *)(p + 72); break; }
            p += ss;
        }
    free(buf);
    return found;
}

static uint64_t kernel_fn(pid_t pid, const char *name) {
    intptr_t a = kernel_dynlib_dlsym(pid, 0x1, name);
    if (!a) a = kernel_dynlib_dlsym(pid, 0x2001, name);
    return (uint64_t)a;
}

/* ---- way 1: Quint's worker ---- */

static uintptr_t voice_at;

static int voice_find(pid_t pid) {
    int p = 0; unsigned long at = 0, ev = 0;
    FILE *f = fopen(VOICE_FILE, "r");
    int ok = f && fscanf(f, "%d %lx %lx", &p, &at, &ev) == 3;
    if (f) fclose(f);
    if (!ok || p != pid) return -1;
    uint64_t a[4], b[4];
    if (rd(pid, at, a, sizeof a) || a[0] != VOICE_MAGIC) return -1;
    usleep(60000);
    if (rd(pid, at, b, sizeof b) || b[1] == a[1]) return -1;  /* the worker does not turn */
    voice_at = at;
    return 0;
}

static int voice_call(pid_t pid, uint64_t *ret, uint64_t fn, const uint64_t arg[6]) {
    uint64_t q[2];
    for (int i = 0; i < 100; i++, usleep(5000)) {             /* Quint may be using it */
        if (rd(pid, voice_at + offsetof(struct voice, asked), q, 16)) return -1;
        if (q[0] == q[1]) break;
        if (i == 99) return -1;
    }
    uint64_t block[7] = {fn};
    memcpy(block + 1, arg, 48);
    uint64_t ask = q[0] + 1;
    if (wr(pid, voice_at + offsetof(struct voice, fn), block, sizeof block) ||
        wr(pid, voice_at + offsetof(struct voice, asked), &ask, 8)) return -1;
    for (int i = 0; i < 400; i++) {
        usleep(5000);
        if (rd(pid, voice_at + offsetof(struct voice, answered), q, 8)) return -1;
        if (q[0] == ask) return rd(pid, voice_at + offsetof(struct voice, ret), ret, 8);
    }
    return -1;
}

/* ---- way 2: ptrace ---- */

/* Calls a function on the borrowed thread. It returns to an int3 of ours, which stops it again. */
static int remote_call(struct remote *t, uint64_t trap, uint64_t *ret, uint64_t fn, const uint64_t a[6]) {
    struct reg bak, r;
    if (remote_step(t)) return -1;                            /* back in its own code */
    pt(PT_CLEARSTEP, t->tid, 0, 0);
    if (pt(PT_GETREGS, t->tid, &bak, 0)) return remote_fail(t, "read registers");
    struct fpreg fp;
    if (pt(PT_GETFPREGS, t->tid, &fp, 0)) return remote_fail(t, "read fp registers");
    r = bak;
    uint64_t sp = (((uint64_t)bak.r_rsp - 0x1000) & ~(uint64_t)15) - 8;
    struct ptrace_io_desc io = {.piod_op = PIOD_WRITE_D, .piod_offs = (void *)sp, .piod_addr = &trap, .piod_len = 8};
    if (pt(PT_IO, t->pid, &io, 0) || io.piod_len != 8) return remote_fail(t, "write to the stack");
    r.r_rdi = (int64_t)a[0]; r.r_rsi = (int64_t)a[1]; r.r_rdx = (int64_t)a[2];
    r.r_rcx = (int64_t)a[3]; r.r_r8 = (int64_t)a[4]; r.r_r9 = (int64_t)a[5];
    r.r_rax = 0; r.r_rip = (int64_t)fn; r.r_rsp = (int64_t)sp; r.r_rflags &= ~0x500;
    if (pt(PT_SETREGS, t->tid, &r, 0)) return remote_fail(t, "set registers");
    int rc = -1;
    int64_t end = remote_ms() + 3000;
    while (remote_ms() < end) {
        lwpid_t who = 0; int sig = 0;
        if (remote_go(t)) return -1;
        int w = remote_wait(t, 1000, &who, &sig);
        if (w < 0) return -1;
        if (w > 0) continue;
        if (who == t->tid && sig == SIGTRAP) {
            if (pt(PT_GETREGS, t->tid, &r, 0)) return remote_fail(t, "read registers");
            if ((uint64_t)r.r_rip == trap + 1 || (uint64_t)r.r_rip == trap) { *ret = (uint64_t)r.r_rax; rc = 0; break; }
        }
        if (sig != SIGSTOP && sig != SIGTRAP) t->sig = sig;
    }
    if (rc) {                                                  /* stop it before touching its registers */
        lwpid_t who = 0; int sig = 0;
        remote_fail(t, "the call did not come back");
        remote_nudge(t); remote_wait(t, 1000, &who, &sig);
    }
    bak.r_rflags &= ~0x100;
    pt(PT_SETFPREGS, t->tid, &fp, 0);
    if (pt(PT_SETREGS, t->tid, &bak, 0)) return remote_fail(t, "restore registers");
    return rc;
}

/* ---- placing ---- */

static int thread_args(pid_t pid, uintptr_t at, uint64_t *fn, uint64_t a[6]) {
    *fn = kernel_fn(pid, "scePthreadCreate");
    a[0] = at + offsetof(struct pip_cave, thread);
    a[1] = 0;
    a[2] = at + CODE_AT;
    a[3] = at;
    a[4] = at + CODE_AT + 0x3000;                             /* its name */
    a[5] = 0;
    return *fn ? 0 : -1;
}

static int fill(pid_t pid, uintptr_t at, int port_type) {
    static struct pip_cave c;
    static uint8_t code[0x3010];
    uint32_t h = 0;
    memset(&c, 0, sizeof c);
    if (kernel_dynlib_handle(pid, "libSceAudioOut.sprx", &h) || !h) return fail("the menus have no audio library");
    c.audio_open = (uint64_t)kernel_dynlib_dlsym(pid, h, "sceAudioOutOpen");
    c.audio_output = (uint64_t)kernel_dynlib_dlsym(pid, h, "sceAudioOutOutput");
    c.audio_close = (uint64_t)kernel_dynlib_dlsym(pid, h, "sceAudioOutClose");
    c.usleep_fn = kernel_fn(pid, "sceKernelUsleep");
    if (!c.audio_open || !c.audio_output || !c.audio_close || !c.usleep_fn) return fail("audio functions not found in the menus");
    c.magic = PIP_CAVE_MAGIC;
    c.port_type = (uint64_t)port_type;
    c.gain = 256;
    memset(code, 0xcc, sizeof code);                           /* int3, also the trap for remote_call */
    memcpy(code, pip_cave_bin, sizeof pip_cave_bin);
    memcpy(code + 0x3000, "PipSound", 9);
    if (wr(pid, at, &c, sizeof c) || wr(pid, at + CODE_AT, code, sizeof code)) return fail("cannot write into the menus");
    if (kernel_mprotect(pid, (intptr_t)(at + CODE_AT), 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC)) return fail("cannot make the code executable");
    return 0;
}

static uintptr_t known_memory(pid_t pid) {
    int p = 0; unsigned long at = 0; uint64_t m = 0;
    FILE *f = fopen(note(), "r");
    int ok = f && fscanf(f, "%d %lx", &p, &at) == 2;
    if (f) fclose(f);
    if (!ok || p != pid || rd(pid, at, &m, 8) || m != PIP_CAVE_MAGIC) return 0;
    g.pid = pid; g.at = at;
    if (get(AT(state)) != 2 && get(AT(thread))) {              /* one of ours still plays: ask it to end */
        put(AT(stop), 1);
        for (int i = 0; i < 100 && get(AT(state)) != 2; i++) usleep(10000);
        if (get(AT(state)) != 2) return 0;
        usleep(20000);
    }
    return at;
}
static void remember(pid_t pid, uintptr_t at) {
    FILE *f = fopen(note(), "w");
    if (f) { fprintf(f, "%d %lx\n", pid, (unsigned long)at); fclose(f); }
}

static int by_voice(pid_t pid, uintptr_t at, int port_type) {
    uint64_t ret = 0, fn, a[6] = {0, MAP_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, (uint64_t)-1, 0};
    if (!at) {
        int rc = (fn = kernel_fn(pid, "mmap")) ? voice_call(pid, &ret, fn, a) : -2;
        if (rc || ret < 0x10000 || ret >> 47) {
            snprintf(g.problem, sizeof g.problem, "Quint's worker could not reserve memory (%d, 0x%lx from 0x%lx)", rc, (unsigned long)ret, (unsigned long)fn);
            return -1;
        }
        at = ret;
        const uint64_t m[6] = {at, MAP_LEN};                   /* back every page and keep it in memory */
        if (!(fn = kernel_fn(pid, "mlock")) || voice_call(pid, &ret, fn, m) || (int)ret) {
            snprintf(g.problem, sizeof g.problem, "the memory in the menus could not be locked (0x%lx)", (unsigned long)ret);
            return -1;
        }
    }
    if (fill(pid, at, port_type)) return -1;
    remember(pid, at);
    g.at = at;
    if (thread_args(pid, at, &fn, a) || voice_call(pid, &ret, fn, a) || (int)ret) return fail("Quint's worker could not start the thread");
    g.route = "Quint's worker";
    return 0;
}

static int by_ptrace(pid_t pid, uintptr_t at, int port_type) {
    int lock = shellui_coord_attach_lock(5000), rc = -1;
    if (lock < 0) return fail("another payload is busy with the menus");
    uintptr_t gadget = remote_gadget(pid);
    for (int i = 0; gadget && i < 30; i++) {
        struct remote t;
        if (remote_attach(&t, pid)) {
            if (strcmp(t.why, "attach")) { fail(t.why); break; }
            fail("the menus cannot be stopped");
            usleep(150000);
            continue;
        }
        uint64_t fn, a[6], ret = 0;
        t.why = "";
        stopped = &t;
        if (!at) at = remote_mmap(&t, gadget, MAP_LEN);
        if (!at) fail("no memory in the menus");
        else if (!fill(pid, at, port_type)) {
            remember(pid, at);
            if (thread_args(pid, at, &fn, a)) fail("no thread function");
            else if (remote_call(&t, at + CODE_AT + 0x2f00, &ret, fn, a)) fail(t.why);
            else if ((int)ret) fail("the thread was refused");
            else rc = 0;
        }
        stopped = NULL;
        if (remote_detach(&t)) rc = fail("detach failed");
        break;
    }
    shellui_coord_attach_unlock(lock);
    if (!rc) { g.at = at; g.route = "injection"; }
    return rc;
}

int sound_open(int port_type) { ALONE;
    pid_t pid = find_pid("SceShellUI");
    if (pid <= 0) return fail("the menus are not running");
    g.problem[0] = 0;
    g.wr = g.rd = g.beat = g.base = 0;
    uintptr_t at = known_memory(pid);
    g.pid = pid; g.at = 0;
    int rc = -1;
#ifndef PIP_ONLY_PTRACE
    if (!voice_find(pid)) rc = by_voice(pid, at, port_type);
    else
#endif
        rc = by_ptrace(pid, at, port_type);
    if (rc) { g.at = 0; return rc; }
    for (int i = 0; i < 100; i++) {                            /* until it has played something */
        put(AT(beat), ++g.beat);
        if (get(AT(state)) == 2) { snprintf(g.problem, sizeof g.problem, "the sound port was refused (0x%x)", (unsigned)get(AT(handle))); g.at = 0; return -1; }
        if (get(AT(dry)) > 2) return 0;
        usleep(10000);
    }
    g.at = 0;
    return fail("the sound thread does not run");
}

int sound_alive(void) { ALONE;
    uint64_t v[2] = {0};
    if (!g.at || rd(g.pid, g.at, v, 8) || v[0] != PIP_CAVE_MAGIC) return 0;
    return get(AT(state)) != 2;
}
static void refresh(void) {
    uint64_t v;
    if (g.at && !rd(g.pid, AT(rd), &v, 8)) g.rd = v;
}
int64_t sound_queued(void) { ALONE; refresh(); int64_t q = (int64_t)(g.wr - g.rd); return q; }
int64_t sound_played(void) { ALONE; refresh(); int64_t q = (int64_t)g.rd; return q; }
int64_t sound_dry(void) { ALONE; return g.at ? (int64_t)get(AT(dry)) : 0; }
int sound_room(void) { ALONE; return (int)PIP_RING - 1024 - (int)sound_queued(); }

int sound_write(const int16_t *pcm, int frames) { ALONE;
    int rc = -1;
    if (g.at && get(g.at) == PIP_CAVE_MAGIC) {
        refresh();
        int room = (int)PIP_RING - 1024 - (int)(g.wr - g.rd);
        if (frames > room) frames = room < 0 ? 0 : room;
        for (int done = 0; done < frames;) {
            unsigned pos = (unsigned)((g.wr + (unsigned)done) % PIP_RING);
            int n = frames - done;
            if (n > (int)(PIP_RING - pos)) n = (int)(PIP_RING - pos);
            if (wr(g.pid, AT(ring) + pos * 4u, pcm + done * 2, (size_t)n * 4)) { frames = -1; break; }
            done += n;
        }
        if (frames >= 0) {
            g.wr += (unsigned)frames;
            uint64_t both = g.wr;
            put(AT(wr), both);
            put(AT(beat), ++g.beat);
        }
        rc = frames;
    }
    return rc;
}
/* The thread owns rd, so the queue is emptied by taking wr back to a little after rd. */
void sound_drop(void) { ALONE;
    if (g.at) {
        refresh();
        uint64_t to = g.rd + 2 * PIP_GRAIN;
        if (g.wr > to) { g.wr = to; put(AT(wr), to); }
        put(AT(beat), ++g.beat);
    }
}
int64_t sound_written(void) { ALONE; int64_t q = (int64_t)g.wr; return q; }
void sound_hold(int on) { ALONE; if (g.at) put(AT(hold), on ? 1 : 0); }
/* Tells the thread that the player is still there; it ends by itself 3 s after the last sign. */
void sound_beat(void) { ALONE;
    if (g.at) put(AT(beat), ++g.beat);
}
void sound_gain(int percent) { ALONE;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (g.at) put(AT(gain), (uint64_t)percent * 256 / 100);
}
void sound_close(void) { ALONE;
    if (g.at && get(g.at) == PIP_CAVE_MAGIC) {
        put(AT(stop), 1);
        for (int i = 0; i < 50 && get(AT(state)) != 2; i++) usleep(10000);
    }
    g.at = 0;
}
