/*
 * Stopping another process, reserving memory in it and letting it go again.
 *
 * The target is busy and has many threads, which needs three precautions:
 *  - Every register access names its thread. After a stop, "the process" means whichever
 *    thread stopped last, and that changes between two steps.
 *  - Signals that arrive meanwhile are passed on. The runtimes in SceShellUI suspend their
 *    threads with signals and wait forever for a lost one.
 *  - A thread can be stopped inside a system call. Its registers are only changed after it
 *    has come back to its own code, or the result of that call would overwrite ours.
 *  - The `ret` behind a borrowed system call needs a return address the processor accepts, or it
 *    faults and the process dies. What lies on the thread's stack is not always one, so ours is put
 *    below it.
 * Every wait has a limit.
 */
#ifndef REMOTE_H
#define REMOTE_H

#include <errno.h>
#include <machine/reg.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

struct remote {
    pid_t pid;
    lwpid_t tid;   /* the thread that does our system calls */
    int sig;       /* signal of the current stop that still has to be passed on */
    int nudged;    /* SIGSTOPs sent by us and not seen yet */
    int passed;    /* signals passed on, for the log */
    char last[160]; /* what the last of them was */
    const char *why;
    int err;
};

static int pt(int req, pid_t pid, void *addr, int data) {
    uint8_t all[16], caps[16];
    pid_t me = getpid();
    int ret = -1;
    memset(all, 0xff, sizeof(all));
    uint64_t authid = kernel_get_ucred_authid(me);
    if (!authid || kernel_get_ucred_caps(me, caps)) return -1;
    if (!kernel_set_ucred_authid(me, 0x4800000000010003l) && !kernel_set_ucred_caps(me, all))
        ret = (int)__syscall(SYS_ptrace, req, pid, addr, data);
    int e = errno;
    kernel_set_ucred_authid(me, authid);
    kernel_set_ucred_caps(me, caps);
    errno = e;
    return ret;
}

static int remote_fail(struct remote *r, const char *why) { r->why = why; r->err = errno; return -1; }

static int64_t remote_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* 0: stopped, *who and *sig are set. 1: time is up. -1: the process is gone or cannot be read. */
static int remote_wait(struct remote *r, int ms, lwpid_t *who, int *sig) {
    int64_t end = remote_ms() + ms;
    for (;;) {
        int st = 0;
        pid_t w = waitpid(r->pid, &st, WNOHANG);
        if (w == -1 && errno != EINTR) return remote_fail(r, "wait");
        if (w == r->pid) {
            if (!WIFSTOPPED(st)) return remote_fail(r, "the process ended");
            struct ptrace_lwpinfo li;
            memset(&li, 0, sizeof(li));
            if (pt(PT_LWPINFO, r->pid, &li, sizeof(li))) return remote_fail(r, "thread info");
            *who = li.pl_lwpid;
            *sig = WSTOPSIG(st);
            if (*sig != SIGSTOP && *sig != SIGTRAP) {
                struct reg g;
                memset(&g, 0, sizeof(g));
                pt(PT_GETREGS, li.pl_lwpid, &g, 0);
                snprintf(r->last, sizeof(r->last), "signal %d code %d address %p, thread %d (ours %d), rip %#lx rsp %#lx rax %#lx", *sig,
                         li.pl_siginfo.si_code, li.pl_siginfo.si_addr, (int)li.pl_lwpid, (int)r->tid, (unsigned long)g.r_rip, (unsigned long)g.r_rsp, (unsigned long)g.r_rax);
            }
            if (*sig == SIGSTOP && r->nudged) { r->nudged--; }
            return 0;
        }
        if (remote_ms() >= end) return 1;
        usleep(50);
    }
}

static int remote_go(struct remote *r) {
    int s = r->sig;
    r->sig = 0;
    if (s) r->passed++;
    return pt(PT_CONTINUE, r->pid, (void *)1, s) ? remote_fail(r, "continue") : 0;
}

/* Stops the process wherever it is. SIGSTOP never reaches the program itself. */
static int remote_nudge(struct remote *r) {
    r->nudged++;
    return kill(r->pid, SIGSTOP) ? remote_fail(r, "stop") : 0;
}

/* Runs the process until our thread has finished one instruction of its own code. */
static int remote_step(struct remote *r) {
    if (pt(PT_SETSTEP, r->tid, 0, 0)) return remote_fail(r, "set step");
    int64_t end = remote_ms() + 2000;
    while (remote_ms() < end) {
        lwpid_t who = 0;
        int sig = 0;
        if (remote_go(r)) return -1;
        int w = remote_wait(r, 100, &who, &sig);
        if (w < 0) return -1;
        if (w > 0) { /* our thread sleeps in a system call: the signal ends that call early, as attaching does */
            if (remote_nudge(r) || (w = remote_wait(r, 1000, &who, &sig)) < 0) return -1;
            if (w > 0) return remote_fail(r, "does not stop");
        }
        if (who == r->tid && sig == SIGTRAP) return 0;
        if (sig != SIGSTOP && sig != SIGTRAP) r->sig = sig;
    }
    return remote_fail(r, "step takes too long");
}

static int remote_attach(struct remote *r, pid_t pid) {
    memset(r, 0, sizeof(*r));
    r->pid = pid;
    r->why = "";
    if (pt(PT_ATTACH, pid, 0, 0)) return remote_fail(r, "attach");
    for (int i = 0; i < 64; i++) {
        lwpid_t who = 0;
        int sig = 0, w = remote_wait(r, 3000, &who, &sig);
        if (w < 0) return -1;
        if (w > 0) { errno = ETIMEDOUT; remote_fail(r, "does not stop after attach"); pt(PT_DETACH, pid, (void *)1, 0); return -1; }
        r->tid = who;
        if (sig == SIGSTOP) return 0;
        r->sig = sig; /* something else came first; ours is still on its way */
        if (remote_go(r)) return -1;
    }
    return remote_fail(r, "too many signals");
}

static int remote_detach(struct remote *r) {
    /* A stop request of ours that is still on its way would freeze the process after we let go. */
    for (int i = 0; i < 64 && r->nudged; i++) {
        lwpid_t who = 0;
        int sig = 0;
        if (remote_go(r)) break;
        int w = remote_wait(r, 1000, &who, &sig);
        if (w < 0) break;
        if (w > 0) { r->nudged = 0; if (remote_nudge(r) || remote_wait(r, 1000, &who, &sig)) break; }
        if (sig != SIGSTOP && sig != SIGTRAP) r->sig = sig;
    }
    int left = r->nudged, rc = pt(PT_DETACH, r->pid, (void *)1, r->sig);
    if (rc) remote_fail(r, "detach");
    if (left) kill(r->pid, SIGCONT);
    return rc;
}

/* One system call made by the stopped process. `gadget` is a syscall instruction followed by ret. */
static int remote_syscall(struct remote *r, uintptr_t gadget, int nr, const uint64_t a[6], uint64_t *ret) {
    struct reg bak, g;
    if (remote_step(r)) return -1;
    if (pt(PT_GETREGS, r->tid, &bak, 0)) return remote_fail(r, "read registers");
    g = bak;
    g.r_rax = nr;
    g.r_rdi = (int64_t)a[0]; g.r_rsi = (int64_t)a[1]; g.r_rdx = (int64_t)a[2];
    g.r_r10 = (int64_t)a[3]; g.r_r8 = (int64_t)a[4]; g.r_r9 = (int64_t)a[5];
    g.r_rip = (int64_t)gadget;
    /* Well below the 128 bytes a function may use under its stack pointer. */
    const uint64_t stack = ((uint64_t)bak.r_rsp - 0x200) & ~(uint64_t)15, back = gadget;
    struct ptrace_io_desc io = {.piod_op = PIOD_WRITE_D, .piod_offs = (void *)stack, .piod_addr = (void *)&back, .piod_len = sizeof(back)};
    if (pt(PT_IO, r->pid, &io, 0) || io.piod_len != sizeof(back)) { pt(PT_CLEARSTEP, r->tid, 0, 0); return remote_fail(r, "write to the stack"); }
    g.r_rsp = (int64_t)stack;
    if (pt(PT_SETREGS, r->tid, &g, 0)) return remote_fail(r, "set registers");
    int rc = -1;
    for (int i = 0; i < 1000; i++) {
        if (remote_step(r)) break;
        if (pt(PT_GETREGS, r->tid, &g, 0)) { remote_fail(r, "read registers"); break; }
        /* The ret has taken its address from the stack: the call is over. */
        if ((uint64_t)g.r_rsp > stack) { *ret = (uint64_t)g.r_rax; rc = 0; break; }
    }
    pt(PT_CLEARSTEP, r->tid, 0, 0);
    bak.r_rflags &= ~0x100;
    /* When the call itself failed, that first reason is the one worth logging. */
    if (pt(PT_SETREGS, r->tid, &bak, 0)) return rc ? -1 : remote_fail(r, "restore registers");
    return rc;
}

static uintptr_t remote_mmap(struct remote *r, uintptr_t gadget, size_t len) {
    const uint64_t a[6] = {0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, (uint64_t)-1, 0};
    uint64_t ret = 0;
    if (remote_syscall(r, gadget, SYS_mmap, a, &ret)) return 0;
    if (ret < 0x10000 || ret >= 0x800000000000ull) { errno = (int)ret; remote_fail(r, "mmap"); return 0; }
    return (uintptr_t)ret;
}

static uintptr_t remote_gadget(pid_t pid) {
    intptr_t g = kernel_dynlib_resolve(pid, 0x1, "HoLVWNanBBc");
    if (!g) g = kernel_dynlib_resolve(pid, 0x2001, "HoLVWNanBBc");
    return g ? (uintptr_t)g + 0xa : 0;
}
#endif
