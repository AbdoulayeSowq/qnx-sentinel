/*
 * QNX-Sentinel - src/proc_inspector.c
 *
 * Kernel-truth sampler: reads the scheduling and IPC-blocking state of
 * every thread on the local node through procfs devctl() commands served
 * by procnto. No instrumentation, no cooperation from the observed
 * processes, no tracelogger required.
 *
 *   /proc                     -> list of pids (readdir on a DIR opened once)
 *   /proc/<pid>/ctl           -> devctl target (QNX 7.1+); falls back to
 *   /proc/<pid>/as               the historical address-space file
 *   DCMD_PROC_INFO            -> procfs_info   (debug_process_t)
 *   DCMD_PROC_TIDSTATUS       -> procfs_status (debug_thread_t), per thread
 *   /proc/<pid>/exefile       -> executable path (cached per pid+start_time)
 *   SYSPAGE_ENTRY(qtime)      -> cycles_per_sec for ClockCycles() math
 *
 * Fields consumed from <sys/debug.h> (QNX SDP 8.0), see fill_thread():
 *
 *   debug_process_t (procfs_info)
 *     .pid, .parent, .num_threads, .start_time (ns since boot)
 *
 *   debug_thread_t (procfs_status)
 *     .tid             thread id; TIDSTATUS returns the first thread whose
 *                      tid >= the requested one, ESRCH when none is left
 *     .state           STATE_* from <sys/states.h>
 *     .priority        current priority (includes priority inheritance)
 *     .real_priority   base priority
 *     .sutime          system+user CPU time of the thread, in ns
 *     .blocked.connect valid when state is STATE_SEND or STATE_REPLY:
 *         .nd          node descriptor of the server (0/ND_LOCAL_NODE)
 *         .pid         pid of the server the thread is blocked on
 *         .coid        client connection id used for MsgSend()
 *         .chid        server channel id
 *         .scoid       server connection id
 *
 * If a future header revision renames one of these members, fill_thread()
 * is the only function to adjust.
 *
 * Memory: no heap allocation during a scan. The /proc DIR stream is opened
 * once (sentinel_inspector_init) and rewound; the per-process name cache is
 * a fixed array. Every open() is paired with close() on all paths.
 *
 * Concurrency: the scan functions use static state (DIR stream, name cache)
 * and must be called from a single thread per process (in sentinel_resmgr:
 * main() before the threads start, then the monitor thread only).
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The QNX-Sentinel Authors
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>     /* procfs_info, procfs_status, DCMD_PROC_*     */
#include <sys/states.h>
#include <sys/syspage.h>

#include "sentinel.h"

#define NAME_CACHE_SLOTS   512u
#define TIDSTATUS_GUARD    4096u   /* hard bound on devctl calls per process */

typedef struct name_slot {
    int32_t  pid;
    uint64_t start_time;           /* disambiguates recycled pids            */
    char     name[SENTINEL_NAME_MAX];
} name_slot_t;

static uint64_t    g_cycles_per_sec;
static DIR        *g_proc_dir;
static name_slot_t g_names[NAME_CACHE_SLOTS];

/* ------------------------------------------------------------------------ */
/* Time base                                                                */
/* ------------------------------------------------------------------------ */

int sentinel_inspector_init(void)
{
    if (g_cycles_per_sec == 0) {
        g_cycles_per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
        if (g_cycles_per_sec == 0) {
            errno = ENOTSUP;
            return -1;
        }
    }
    if (g_proc_dir == NULL) {
        g_proc_dir = opendir("/proc");
        if (g_proc_dir == NULL) {
            return -1;
        }
    }
    return 0;
}

uint64_t sentinel_cycles_per_sec(void)
{
    return g_cycles_per_sec;
}

/* Overflow-safe: (c / f) * 1e9 + ((c % f) * 1e9) / f. The second product is
 * < f * 1e9, which fits in 64 bits for any clock below ~18 GHz. */
uint64_t sentinel_cycles_to_ns(uint64_t cycles)
{
    if (g_cycles_per_sec == 0) {
        return 0;
    }
    const uint64_t f = g_cycles_per_sec;
    return (cycles / f) * 1000000000u + ((cycles % f) * 1000000000u) / f;
}

uint64_t sentinel_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

const char *sentinel_state_name(uint32_t state)
{
    switch (state) {
    case STATE_DEAD:        return "DEAD";
    case STATE_RUNNING:     return "RUNNING";
    case STATE_READY:       return "READY";
    case STATE_STOPPED:     return "STOPPED";
    case STATE_SEND:        return "SEND";
    case STATE_RECEIVE:     return "RECEIVE";
    case STATE_REPLY:       return "REPLY";
    /* QNX 8.0 <sys/states.h>: STATE_STACK and STATE_WAITTHREAD no longer
     * exist; message-queue, rwlock and barrier states were added. */
    case STATE_MQ_SEND:     return "MQ_SEND";
    case STATE_MQ_RECEIVE:  return "MQ_RECEIVE";
    case STATE_WAITPAGE:    return "WAITPAGE";
    case STATE_SIGSUSPEND:  return "SIGSUSPEND";
    case STATE_SIGWAITINFO: return "SIGWAITINFO";
    case STATE_NANOSLEEP:   return "NANOSLEEP";
    case STATE_MUTEX:       return "MUTEX";
    case STATE_CONDVAR:     return "CONDVAR";
    case STATE_JOIN:        return "JOIN";
    case STATE_INTR:        return "INTR";
    case STATE_SEM:         return "SEM";
    case STATE_WAITCTX:     return "WAITCTX";
    case STATE_RWLOCK_READ: return "RWLOCK_RD";
    case STATE_RWLOCK_WRITE:return "RWLOCK_WR";
    case STATE_BARRIER:     return "BARRIER";
    default:                return "OTHER";
    }
}

/* Strict decimal pid parser for /proc directory entries. */
static bool parse_pid(const char *s, pid_t *out)
{
    if (*s == '\0') {
        return false;
    }
    long v = 0;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10 + (*p - '0');
        if (v > INT32_MAX) {
            return false;
        }
    }
    if (v <= 0) {
        return false;
    }
    *out = (pid_t)v;
    return true;
}

static void copy_basename(char *dst, size_t dstsz, const char *path)
{
    const char *base = strrchr(path, '/');
    base = (base != NULL) ? base + 1 : path;
    const size_t n = strnlen(base, dstsz - 1u);
    memcpy(dst, base, n);
    dst[n] = '\0';
}

/* open() the devctl endpoint of a process. ENOENT is mapped to ESRCH so
 * callers see a single "process is gone" error. */
static int open_proc(pid_t pid)
{
    char path[64];
    int fd = -1;

    (void)snprintf(path, sizeof path, "/proc/%d/ctl", (int)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1 && errno == ENOENT) {
        (void)snprintf(path, sizeof path, "/proc/%d/as", (int)pid);
        fd = open(path, O_RDONLY | O_CLOEXEC);
    }
    if (fd == -1 && errno == ENOENT) {
        errno = ESRCH;
    }
    return fd;
}

/* Executable basename of `pid`, cached until the pid is recycled. */
static void proc_name(pid_t pid, uint64_t start_time, char *out, size_t outsz)
{
    name_slot_t *slot = &g_names[(uint32_t)pid % NAME_CACHE_SLOTS];
    if (slot->pid == (int32_t)pid && slot->start_time == start_time &&
        slot->name[0] != '\0') {
        copy_basename(out, outsz, slot->name);
        return;
    }

    char path[64];
    char exe[PATH_MAX];
    ssize_t n = -1;

    (void)snprintf(path, sizeof path, "/proc/%d/exefile", (int)pid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd != -1) {
        n = read(fd, exe, sizeof exe - 1u);
        close(fd);
    }
    if (n > 0) {
        exe[n] = '\0';
        char *nl = strchr(exe, '\n');
        if (nl != NULL) {
            *nl = '\0';
        }
    }
    if (n <= 0 || exe[0] == '\0') {
        if (pid == 1) {
            (void)snprintf(exe, sizeof exe, "procnto");
        } else {
            (void)snprintf(exe, sizeof exe, "pid%d", (int)pid);
        }
    }

    slot->pid = (int32_t)pid;
    slot->start_time = start_time;
    copy_basename(slot->name, sizeof slot->name, exe);
    copy_basename(out, outsz, slot->name);
}

/* The only place that touches debug_thread_t members (see file header). */
static void fill_thread(sentinel_thread_t *t, const procfs_status *st)
{
    memset(t, 0, sizeof *t);
    t->tid           = (int32_t)st->tid;
    t->state         = (uint32_t)st->state;
    t->priority      = (int32_t)st->priority;
    t->real_priority = (int32_t)st->real_priority;
    t->sutime_ns     = (uint64_t)st->sutime;

    if (st->state == STATE_SEND || st->state == STATE_REPLY) {
        t->blocked_nd   = (uint32_t)st->blocked.connect.nd;
        t->blocked_pid  = (int32_t)st->blocked.connect.pid;
        t->blocked_chid = (int32_t)st->blocked.connect.chid;
        t->blocked_coid = (int32_t)st->blocked.connect.coid;
    }
}

/* ------------------------------------------------------------------------ */
/* Public API                                                               */
/* ------------------------------------------------------------------------ */

int sentinel_inspect_pid(pid_t pid, sentinel_proc_t *out)
{
    memset(out, 0, offsetof(sentinel_proc_t, threads));

    const int fd = open_proc(pid);
    if (fd == -1) {
        return -1;
    }

    procfs_info info;
    memset(&info, 0, sizeof info);
    int rc = devctl(fd, DCMD_PROC_INFO, &info, sizeof info, NULL);
    if (rc != EOK) {
        close(fd);
        errno = (rc == ENOENT) ? ESRCH : rc;
        return -1;
    }

    out->pid         = (int32_t)info.pid;
    out->parent      = (int32_t)info.parent;
    out->num_threads = (uint32_t)info.num_threads;
    proc_name(pid, (uint64_t)info.start_time, out->name, sizeof out->name);

    /* Walk threads in tid order. TIDSTATUS returns the first thread with
     * tid >= the requested one, so holes left by exited threads are
     * skipped in one call; ESRCH marks the end of the list. */
    procfs_status st;
    int next_tid = 1;
    for (uint32_t guard = 0;
         out->captured < SENTINEL_MAX_THREADS && guard < TIDSTATUS_GUARD;
         guard++) {
        memset(&st, 0, sizeof st);
        st.tid = next_tid;
        rc = devctl(fd, DCMD_PROC_TIDSTATUS, &st, sizeof st, NULL);
        if (rc != EOK) {
            break;
        }
        if ((int)st.tid < next_tid) {
            break;      /* defensive: never loop backwards */
        }
        fill_thread(&out->threads[out->captured++], &st);
        next_tid = (int)st.tid + 1;
    }
    close(fd);

    /* The process died between INFO and the first TIDSTATUS. */
    if (out->captured == 0 && rc != EOK) {
        errno = (rc == ENOENT) ? ESRCH : rc;
        return -1;
    }
    return 0;
}

static int cmp_proc_pid(const void *a, const void *b)
{
    const int32_t x = ((const sentinel_proc_t *)a)->pid;
    const int32_t y = ((const sentinel_proc_t *)b)->pid;
    return (x > y) - (x < y);
}

int sentinel_snapshot_take(sentinel_snapshot_t *snap)
{
    if (g_proc_dir == NULL && sentinel_inspector_init() != 0) {
        return -1;
    }
    const uint64_t c0 = ClockCycles();

    snap->count = 0;
    snap->total_threads = 0;
    bool sorted = true;
    int32_t prev_pid = 0;

    rewinddir(g_proc_dir);
    for (;;) {
        errno = 0;
        const struct dirent *de = readdir(g_proc_dir);
        if (de == NULL) {
            break;      /* end of directory (or read error: keep what we have) */
        }
        pid_t pid;
        if (!parse_pid(de->d_name, &pid)) {
            continue;   /* "self", "dumper", ... */
        }
        if (snap->count >= SENTINEL_MAX_PROCS) {
            break;
        }
        sentinel_proc_t *p = &snap->procs[snap->count];
        if (sentinel_inspect_pid(pid, p) != 0) {
            continue;   /* exited mid-scan (ESRCH) or not accessible */
        }
        if (p->pid < prev_pid) {
            sorted = false;
        }
        prev_pid = p->pid;
        snap->total_threads += p->captured;
        snap->count++;
    }

    /* procfs normally lists pids in ascending order; sort only if not. */
    if (!sorted) {
        qsort(snap->procs, snap->count, sizeof snap->procs[0], cmp_proc_pid);
    }

    snap->scan_cycles = ClockCycles() - c0;
    snap->taken_ns = sentinel_monotonic_ns();
    return (int)snap->count;
}

const sentinel_proc_t *sentinel_snapshot_find(const sentinel_snapshot_t *snap,
                                              pid_t pid)
{
    size_t lo = 0;
    size_t hi = snap->count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        const int32_t v = snap->procs[mid].pid;
        if (v == (int32_t)pid) {
            return &snap->procs[mid];
        }
        if (v < (int32_t)pid) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return NULL;
}
