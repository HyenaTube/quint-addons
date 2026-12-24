/*
 * shellui_coord.h — Cooperative SceShellUI restart & PT_ATTACH coordinator for PS5 payloads
 *
 * Header-only C99/C11 library (MIT License).
 * Allows multiple PS5 payloads that hook SceShellUI to:
 *   1. Coalesce multiple fresh-install SceShellUI restart requests into one single reload
 *      using a configurable sliding debounce window + hard max-wait cap.
 *   2. Emit a single PS5 toast notification 1 second before killing SceShellUI.
 *   3. Distinguish intentional peer restarts from unexpected crashes (preventing false
 *      crash-loop trips across cooperating payloads).
 *   4. Serialize PT_ATTACH / patch / PT_DETACH across payloads via flock() so hooks
 *      chain cleanly without EBUSY/EINVAL races and SceShellUI is never killed mid-patch.
 */

#ifndef PS5_SHELLUI_COORD_H
#define PS5_SHELLUI_COORD_H

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Configurable defaults (override before #include "shellui_coord.h") ---- */

#ifndef SHELLUI_COORD_DIR
#define SHELLUI_COORD_DIR "/data/shellui-coord"
#endif

#ifndef SHELLUI_COORD_DEFAULT_DEBOUNCE_MS
#define SHELLUI_COORD_DEFAULT_DEBOUNCE_MS 3500u
#endif

#ifndef SHELLUI_COORD_DEFAULT_MAX_WAIT_MS
#define SHELLUI_COORD_DEFAULT_MAX_WAIT_MS 10000u
#endif

#ifndef SHELLUI_COORD_TOAST_LEAD_MS
#define SHELLUI_COORD_TOAST_LEAD_MS 1000u
#endif

#ifndef SHELLUI_COORD_INTENTIONAL_WINDOW_MS
#define SHELLUI_COORD_INTENTIONAL_WINDOW_MS 15000u
#endif

/* Pass as debounce_ms (and max_wait_ms) for manual "Reload PS5 UI" triggers:
 * sends the 1s warning toast immediately and restarts 1s later. */
#define SHELLUI_COORD_IMMEDIATE 1u

#define SHELLUI_COORD_MAGIC   0x3144524349554853ULL /* "SHUICRD1" */
#define SHELLUI_COORD_VERSION 1u

/* Overridable clock & kill hooks (used by host unit tests). */
#ifndef SHELLUI_COORD_NOW_MS
static inline uint64_t shellui_coord__default_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}
#define SHELLUI_COORD_NOW_MS() shellui_coord__default_now_ms()
#endif

#ifndef SHELLUI_COORD_KILL_FN
#define SHELLUI_COORD_KILL_FN(pid) kill((pid), SIGKILL)
#endif

/* ---- On-disk shared state (protected by state.lock) ---- */

struct shellui_coord_state {
    uint64_t magic;
    uint32_t version;
    uint32_t epoch;
    int32_t  target_pid;
    int32_t  last_killed_pid;
    uint64_t last_killed_ms;
    uint64_t first_req_ms;
    uint64_t deadline_ms;
    uint64_t updated_ms;
    uint8_t  pending;
    uint8_t  toast_sent;
    uint8_t  _pad[6];
    char     requesters[192];
};

/* ---- Internal helpers ---- */

static inline void shellui_coord__ensure_dir(void) {
    mkdir(SHELLUI_COORD_DIR, 0777);
}

static inline int shellui_coord__lock_file(const char *name, uint32_t timeout_ms) {
    char path[256];
    shellui_coord__ensure_dir();
    snprintf(path, sizeof(path), "%s/%s", SHELLUI_COORD_DIR, name);

    int fd = open(path, O_CREAT | O_RDWR, 0666);
    if (fd < 0) return -1;

    if (timeout_ms == 0) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        close(fd);
        return -1;
    }

    uint64_t start = SHELLUI_COORD_NOW_MS();
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        if (errno != EWOULDBLOCK && errno != EINTR) {
            close(fd);
            return -1;
        }
        uint64_t elapsed = SHELLUI_COORD_NOW_MS() - start;
        if (elapsed >= (uint64_t)timeout_ms) {
            close(fd);
            return -1;
        }
        usleep(10000); /* 10 ms */
    }
}

static inline void shellui_coord__unlock_file(int fd) {
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}

static inline void shellui_coord__init_state(struct shellui_coord_state *st, uint64_t now_ms) {
    memset(st, 0, sizeof(*st));
    st->magic      = SHELLUI_COORD_MAGIC;
    st->version    = SHELLUI_COORD_VERSION;
    st->updated_ms = now_ms;
}

static inline int shellui_coord__load_state(struct shellui_coord_state *st, uint64_t now_ms) {
    char path[256];
    snprintf(path, sizeof(path), "%s/state.bin", SHELLUI_COORD_DIR);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        shellui_coord__init_state(st, now_ms);
        return 0;
    }
    ssize_t n = read(fd, st, sizeof(*st));
    close(fd);

    /* Reset cleanly if corrupted, version-mismatched, or from a previous boot
     * (CLOCK_MONOTONIC resets to 0 on PS5 reboot, so now_ms < updated_ms). */
    if (n != (ssize_t)sizeof(*st) ||
        st->magic != SHELLUI_COORD_MAGIC ||
        st->version != SHELLUI_COORD_VERSION ||
        now_ms < st->updated_ms) {
        shellui_coord__init_state(st, now_ms);
        return 0;
    }
    st->requesters[sizeof(st->requesters) - 1] = '\0';
    return 1;
}

static inline int shellui_coord__save_state(const struct shellui_coord_state *st) {
    char tmp[256], dst[256];
    snprintf(tmp, sizeof(tmp), "%s/state.tmp.%d", SHELLUI_COORD_DIR, (int)getpid());
    snprintf(dst, sizeof(dst), "%s/state.bin", SHELLUI_COORD_DIR);

    int fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0666);
    if (fd < 0) return -1;
    ssize_t w = write(fd, st, sizeof(*st));
    close(fd);
    if (w != (ssize_t)sizeof(*st)) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static inline void shellui_coord__append_requester(char *buf, size_t cap, const char *name) {
    if (!name || !name[0] || cap < 2) return;
    /* Deduplicate exact token matches separated by ", ". */
    size_t nlen = strlen(name);
    const char *p = buf;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        const char *q = p;
        while (*q && *q != ',') q++;
        if ((size_t)(q - p) == nlen && memcmp(p, name, nlen) == 0) return;
        p = q;
    }
    size_t cur = strlen(buf);
    if (cur == 0) {
        size_t take = (nlen < cap - 1) ? nlen : (cap - 1);
        memcpy(buf, name, take);
        buf[take] = '\0';
    } else if (cur + 2 + nlen < cap) {
        buf[cur]     = ',';
        buf[cur + 1] = ' ';
        memcpy(buf + cur + 2, name, nlen);
        buf[cur + 2 + nlen] = '\0';
    }
}

/* ---- Public API ---- */

/* Serialize PT_ATTACH -> patch -> PT_DETACH across cooperating payloads.
 * Returns lock fd >= 0 on success, -1 on timeout/error. */
static inline int shellui_coord_attach_lock(uint32_t timeout_ms) {
    return shellui_coord__lock_file("attach.lock", timeout_ms);
}

static inline void shellui_coord_attach_unlock(int lock_fd) {
    shellui_coord__unlock_file(lock_fd);
}

/* Queue (or extend) a coalesced SceShellUI restart for shell_pid.
 *   requester:   short payload name shown in the toast (e.g. "ps5-discord-ng")
 *   shell_pid:   current SceShellUI PID
 *   debounce_ms: sliding wait window (0 = default 3500 ms; SHELLUI_COORD_IMMEDIATE = 1s toast then kill)
 *   max_wait_ms: hard cap from first request in batch (0 = default 10000 ms)
 * Returns 0 on success, -1 on error. */
static inline int shellui_coord_request(const char *requester, pid_t shell_pid,
                                        uint32_t debounce_ms, uint32_t max_wait_ms) {
    if (shell_pid <= 0) return -1;

    int lfd = shellui_coord__lock_file("state.lock", 2000);
    if (lfd < 0) return -1;

    uint64_t now = SHELLUI_COORD_NOW_MS();
    struct shellui_coord_state st;
    shellui_coord__load_state(&st, now);

    int immediate = (debounce_ms == SHELLUI_COORD_IMMEDIATE);
    uint64_t deb = immediate ? (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS
                             : (uint64_t)(debounce_ms ? debounce_ms : SHELLUI_COORD_DEFAULT_DEBOUNCE_MS);
    uint64_t cap = immediate ? (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS
                             : (uint64_t)(max_wait_ms ? max_wait_ms : SHELLUI_COORD_DEFAULT_MAX_WAIT_MS);
    if (deb < (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS) deb = (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS;
    if (cap < deb) cap = deb;

    if (!st.pending || st.target_pid != (int32_t)shell_pid) {
        st.pending       = 1;
        st.toast_sent    = 0;
        st.target_pid    = (int32_t)shell_pid;
        st.first_req_ms  = now;
        st.deadline_ms   = now + deb;
        st.requesters[0] = '\0';
        shellui_coord__append_requester(st.requesters, sizeof(st.requesters), requester);
    } else {
        shellui_coord__append_requester(st.requesters, sizeof(st.requesters), requester);
        if (immediate) {
            /* Pull deadline forward to 1s from now (or keep earlier if already sooner). */
            uint64_t soon = now + (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS;
            if (soon < st.deadline_ms) st.deadline_ms = soon;
        } else if (!st.toast_sent) {
            /* Slide deadline forward while staying within max_wait_ms of first_req_ms. */
            uint64_t desired = now + deb;
            uint64_t hard_cap = st.first_req_ms + cap;
            if (desired > hard_cap) desired = hard_cap;
            if (desired > st.deadline_ms) st.deadline_ms = desired;
        }
    }

    st.updated_ms = now;
    int rc = shellui_coord__save_state(&st);
    shellui_coord__unlock_file(lfd);
    return rc;
}

/* Poll periodically (~100-250 ms) from any resident payload's watcher loop.
 *   current_shell_pid: current SceShellUI PID (<= 0 if not running)
 *   notify_fn:         optional toast callback (called once 1s before SIGKILL)
 * Returns:
 *   0 = idle / still waiting
 *   1 = sent the 1s-before-kill warning toast
 *   2 = executed the single SIGKILL on SceShellUI
 *  -1 = lock/IO error */
static inline int shellui_coord_tick(pid_t current_shell_pid,
                                     void (*notify_fn)(const char *msg)) {
    int lfd = shellui_coord__lock_file("state.lock", 100);
    if (lfd < 0) return -1;

    uint64_t now = SHELLUI_COORD_NOW_MS();
    struct shellui_coord_state st;
    shellui_coord__load_state(&st, now);

    if (!st.pending) {
        shellui_coord__unlock_file(lfd);
        return 0;
    }

    /* Stale PID guard: if SceShellUI already restarted on its own, cancel pending kill. */
    if (current_shell_pid <= 0 || current_shell_pid != (pid_t)st.target_pid) {
        st.pending    = 0;
        st.toast_sent = 0;
        st.updated_ms = now;
        shellui_coord__save_state(&st);
        shellui_coord__unlock_file(lfd);
        return 0;
    }

    /* Step 1: 1s before deadline, send one coalesced toast. */
    if (!st.toast_sent && now + (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS >= st.deadline_ms) {
        char msg[256];
        if (st.requesters[0]) {
            snprintf(msg, sizeof(msg), "Reloading PS5 UI (%s)...", st.requesters);
        } else {
            snprintf(msg, sizeof(msg), "Reloading PS5 UI...");
        }
        st.toast_sent = 1;
        st.updated_ms = now;
        /* Ensure at least ~1s between toast and kill even if tick() ran slightly late. */
        if (st.deadline_ms < now + (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS) {
            st.deadline_ms = now + (uint64_t)SHELLUI_COORD_TOAST_LEAD_MS;
        }
        shellui_coord__save_state(&st);
        shellui_coord__unlock_file(lfd);
        if (notify_fn) notify_fn(msg);
        return 1;
    }

    /* Step 2: deadline reached -> acquire attach.lock (non-blocking) and kill once. */
    if (now >= st.deadline_ms) {
        int afd = shellui_coord_attach_lock(0);
        if (afd < 0) {
            /* Another payload is mid-PT_ATTACH; retry on next tick. */
            shellui_coord__unlock_file(lfd);
            return 0;
        }
        pid_t kill_pid = (pid_t)st.target_pid;
        st.pending         = 0;
        st.toast_sent      = 0;
        st.last_killed_pid = st.target_pid;
        st.last_killed_ms  = now;
        st.epoch++;
        st.updated_ms      = now;
        shellui_coord__save_state(&st);
        shellui_coord__unlock_file(lfd);

        SHELLUI_COORD_KILL_FN(kill_pid);
        shellui_coord_attach_unlock(afd);
        return 2;
    }

    shellui_coord__unlock_file(lfd);
    return 0;
}

/* Returns 1 if old_shell_pid was intentionally killed by any cooperating payload
 * within SHELLUI_COORD_INTENTIONAL_WINDOW_MS, else 0. */
static inline int shellui_coord_was_intentional(pid_t old_shell_pid) {
    if (old_shell_pid <= 0) return 0;
    int lfd = shellui_coord__lock_file("state.lock", 500);
    if (lfd < 0) return 0;

    uint64_t now = SHELLUI_COORD_NOW_MS();
    struct shellui_coord_state st;
    shellui_coord__load_state(&st, now);
    shellui_coord__unlock_file(lfd);

    if (st.last_killed_pid == (int32_t)old_shell_pid &&
        now >= st.last_killed_ms &&
        (now - st.last_killed_ms) <= (uint64_t)SHELLUI_COORD_INTENTIONAL_WINDOW_MS) {
        return 1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* PS5_SHELLUI_COORD_H */
