/*
 * QNX-Sentinel - src/sentinel_resmgr.c
 *
 * The /dev/sentinel resource manager: a deterministic IPC watchdog.
 *
 * Threads (one mutex, g.lock, protects all shared state):
 *
 *   dispatch thread  services open/read/write/devctl/close on /dev/sentinel
 *                    (classic resmgr: dispatch_create + resmgr_attach +
 *                    iofunc_func_init, single-threaded dispatch loop).
 *
 *   monitor thread   SCHED_FIFO, every poll_ms (absolute-deadline timer):
 *                      1. snapshots every thread of every process through
 *                         procfs devctl (proc_inspector.c),
 *                      2. tracks each SEND/REPLY-blocked thread across scans.
 *                         A blocking episode is "the same" only if state,
 *                         server pid, chid AND the thread's CPU time (sutime)
 *                         are unchanged - a blocked thread cannot consume
 *                         CPU, so this separates one long block from many
 *                         short MsgSend() calls,
 *                      3. raises STALL alerts past the threshold, detects
 *                         cycles in the wait-for graph (deadlocks) and
 *                         priority inversions,
 *                      4. applies the configured action (SIGTERM/SIGKILL)
 *                         to the server holding a client hostage,
 *                      5. delivers registered pulses to subscribers
 *                         (MsgDeliverEvent) and completes deferred replies.
 *
 *   signal thread    sigwait(SIGINT/SIGTERM/SIGHUP) -> resmgr_detach + exit.
 *
 * Design invariant: the monitor thread only ever talks to procnto (procfs
 * devctl and kill()). It never sends a message to a monitored server, so
 * it cannot itself be dragged into the deadlock it is diagnosing.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The QNX-Sentinel Authors
 */

/*
 * Pin the types used by the resmgr/iofunc layers BEFORE <sys/iofunc.h>.
 * These are exactly the defaults of <sys/iofunc.h> (standard, non-extended
 * OCB and attribute); stating them explicitly guarantees that every
 * handler below receives an iofunc_ocb_t, whatever the include order.
 * Per-open state that a custom OCB would normally carry lives in the
 * ocb_ext_t side table instead (see "Per-OCB side table").
 */
struct _iofunc_ocb;
struct _iofunc_attr;
#define IOFUNC_OCB_T     struct _iofunc_ocb
#define IOFUNC_ATTR_T    struct _iofunc_attr
#define RESMGR_OCB_T     struct _iofunc_ocb
#define RESMGR_HANDLE_T  struct _iofunc_attr

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/states.h>
#include <devctl.h>

#include "sentinel.h"

/* Fails the build (instead of silently mis-typing handlers) if the SDP
 * headers ever resolve RESMGR_OCB_T to something other than iofunc_ocb_t. */
_Static_assert(__builtin_types_compatible_p(RESMGR_OCB_T, iofunc_ocb_t),
               "RESMGR_OCB_T must be iofunc_ocb_t");
_Static_assert(__builtin_types_compatible_p(RESMGR_HANDLE_T, iofunc_attr_t),
               "RESMGR_HANDLE_T must be iofunc_attr_t");

/* ------------------------------------------------------------------------ */
/* Limits local to the resource manager                                    */
/* ------------------------------------------------------------------------ */

#define MAX_TRACK          512u     /* blocked threads tracked at once       */
#define MAX_DEFERRED       8u       /* pending DELAY_REPLY faults            */
#define MAX_DEFER_MS       60000u
#define MAX_CMD_BYTES      4096u    /* largest accepted write()              */
#define RESMGR_MSG_MAX     4096u    /* receive buffer of the dispatch layer  */
#define REPORT_ALERTS      10u      /* alerts shown in read() reports        */
#define DL_MAX_DEPTH       16u      /* deadlock search depth                 */

/* ------------------------------------------------------------------------ */
/* Internal types                                                           */
/* ------------------------------------------------------------------------ */

typedef struct watch_entry {
    bool              used;
    int32_t           pid;                      /* > 0: match this pid      */
    char              name[SENTINEL_NAME_MAX];  /* else: match basename     */
    sentinel_action_t action;
    uint32_t          stall_ms;                 /* 0: use global threshold  */
} watch_entry_t;

/* One SEND/REPLY-blocked thread followed across scans. */
typedef struct stall_track {
    bool     used;
    bool     seen;              /* observed during the current scan          */
    bool     alerted;           /* STALL alert raised for this episode       */
    bool     acted;             /* action applied for this episode           */
    bool     inv_alerted;       /* PRIO_INVERSION raised for this episode    */
    bool     dl_alerted;        /* part of a reported deadlock cycle         */
    int32_t  pid;
    int32_t  tid;
    uint32_t state;
    int32_t  server_pid;
    int32_t  chid;
    int32_t  priority;
    uint64_t sutime_ns;
    uint64_t first_ns;          /* start of the current blocking episode     */
    uint64_t last_blocked_ns;
    char     client_name[SENTINEL_NAME_MAX];
    char     server_name[SENTINEL_NAME_MAX];
} stall_track_t;

typedef struct lat_channel {
    bool     used;
    int32_t  client_pid;
    int32_t  server_pid;
    uint64_t count;
    uint64_t sum_ns;
    uint64_t min_ns;
    uint64_t max_ns;
    uint64_t last_ns;           /* monotonic time of last report (eviction)  */
    uint32_t head;
    uint32_t fill;
    uint64_t ring[SENTINEL_LAT_RING];
    char     client_name[SENTINEL_NAME_MAX];
    char     server_name[SENTINEL_NAME_MAX];
} lat_channel_t;

/* Per-open-file state kept beside the standard iofunc OCB (keyed by the OCB
 * address, released in io_close_ocb): a stable read() snapshot and the
 * optional alert subscription of that file descriptor. */
typedef struct ocb_ext {
    struct ocb_ext *next;
    const void     *key;
    char           *snap;
    size_t          snap_len;
    bool            armed;
    rcvid_t         rcvid;      /* identifies the client connection          */
    struct sigevent ev;         /* registered by the client (MsgRegisterEvent)*/
} ocb_ext_t;

typedef struct deferred_reply {
    bool     used;
    rcvid_t  rcvid;
    uint64_t due_ns;
} deferred_reply_t;

typedef struct sbuf {
    char  *buf;
    size_t len;
    size_t cap;
    bool   oom;
} sbuf_t;

typedef struct dl_edge {
    int32_t  from;
    int32_t  to;
    uint32_t track_idx;
} dl_edge_t;

/* ------------------------------------------------------------------------ */
/* Global state                                                             */
/* ------------------------------------------------------------------------ */

static struct {
    pthread_mutex_t     lock;
    atomic_bool         running;
    int                 verbose;
    pid_t               self_pid;
    const char         *path;
    dispatch_t         *dpp;
    int                 resmgr_id;
    uint64_t            start_ns;

    /* configuration */
    uint32_t            poll_ms;
    uint32_t            stall_ms;
    bool                all_mode;
    sentinel_format_t   format;
    int                 mon_prio;
    watch_entry_t       watch[SENTINEL_MAX_WATCH];

    /* double-buffered snapshots: monitor fills `back` without the lock,
     * then swaps under the lock; readers only ever see `front`. */
    sentinel_snapshot_t *front;
    sentinel_snapshot_t *back;

    /* analysis state */
    stall_track_t       track[MAX_TRACK];
    sentinel_edge_t     edges[SENTINEL_MAX_EDGES];
    uint32_t            nedges;
    lat_channel_t       lat[SENTINEL_MAX_CHANNELS];
    sentinel_alert_t    alerts[SENTINEL_ALERT_RING];
    uint32_t            next_seq;

    /* counters */
    uint64_t            scans;
    uint64_t            last_scan_ns;
    uint64_t            max_scan_ns;
    uint32_t            scan_errors;
    uint32_t            total_alerts;
    uint32_t            deadlocks;
    uint32_t            inversions;
    uint32_t            actions_taken;
    uint32_t            active_stalls;
    int32_t             last_action_pid;   /* one action per hung server */
    uint64_t            last_action_ns;

    deferred_reply_t    deferred[MAX_DEFERRED];
    ocb_ext_t          *ocbs;
} g;

/* Scratch buffer for percentile computation (used under g.lock only). */
static uint64_t g_scratch[SENTINEL_MAX_CHANNELS * SENTINEL_LAT_RING];

/* devctl replies are sent from here (dispatch thread only), so payloads
 * larger than the receive buffer never need to fit in ctp->msg. */
static union {
    sentinel_stats_t         stats;
    sentinel_alert_query_t   alerts;
    sentinel_topology_t      topo;
    sentinel_latency_table_t lat;
} g_reply;

static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t      g_io_funcs;
static iofunc_attr_t          g_attr;

/* ------------------------------------------------------------------------ */
/* Small utilities                                                          */
/* ------------------------------------------------------------------------ */

static void logmsg(int level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void logmsg(int level, const char *fmt, ...)
{
    if (level > g.verbose) {
        return;
    }
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    const uint64_t t = sentinel_monotonic_ns() - g.start_ns;
    fprintf(stderr, "[sentinel %5" PRIu64 ".%03" PRIu64 "] %s\n",
            t / 1000000000u, (t / 1000000u) % 1000u, line);
}

/* snprintf into a fixed buffer; truncation is intended and harmless. */
static void fmt_into(char *dst, size_t dstsz, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void fmt_into(char *dst, size_t dstsz, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(dst, dstsz, fmt, ap);
    va_end(ap);
}

static void str_copy(char *dst, size_t dstsz, const char *src)
{
    if (dstsz == 0) {
        return;
    }
    const size_t n = strnlen(src, dstsz - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool parse_u32(const char *s, uint32_t lo, uint32_t hi, uint32_t *out)
{
    if (s == NULL || !isdigit((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    const unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < lo || v > hi) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static void timespec_add_ms(struct timespec *ts, uint32_t ms)
{
    ts->tv_sec  += (time_t)(ms / 1000u);
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec  += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static bool timespec_before(const struct timespec *a, const struct timespec *b)
{
    return (a->tv_sec < b->tv_sec) ||
           (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}

/* Read `size` bytes of client payload located `offset` bytes after the
 * start of the current (possibly combined) message. */
static int msg_get(resmgr_context_t *ctp, void *dst, size_t size, size_t offset)
{
    const ssize_t n = MsgRead(ctp->rcvid, dst, size, (size_t)ctp->offset + offset);
    if (n < 0) {
        return errno;
    }
    if ((size_t)n != size) {
        return EBADMSG;
    }
    return EOK;
}

/* Name of `pid` in the latest snapshot, or "pid<N>" when unknown. */
static void name_of(int32_t pid, char *out, size_t outsz)
{
    const sentinel_proc_t *p = NULL;
    if (g.front != NULL && g.front->count > 0) {
        p = sentinel_snapshot_find(g.front, pid);
    }
    if (p != NULL && p->name[0] != '\0') {
        str_copy(out, outsz, p->name);
    } else {
        fmt_into(out, outsz, "pid%" PRId32, pid);
    }
}

/* ------------------------------------------------------------------------ */
/* Growable string buffer for read() reports                                */
/* ------------------------------------------------------------------------ */

static void sb_printf(sbuf_t *sb, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void sb_printf(sbuf_t *sb, const char *fmt, ...)
{
    if (sb->oom) {
        return;
    }
    for (;;) {
        const size_t room = sb->cap - sb->len;
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(sb->buf != NULL ? sb->buf + sb->len : NULL,
                                room, fmt, ap);
        va_end(ap);
        if (n < 0) {
            sb->oom = true;
            return;
        }
        if ((size_t)n < room) {
            sb->len += (size_t)n;
            return;
        }
        size_t ncap = (sb->cap != 0) ? sb->cap * 2u : 4096u;
        while (ncap - sb->len <= (size_t)n) {
            ncap *= 2u;
        }
        char *nb = realloc(sb->buf, ncap);
        if (nb == NULL) {
            sb->oom = true;
            return;
        }
        sb->buf = nb;
        sb->cap = ncap;
    }
}

static void sb_json_str(sbuf_t *sb, const char *s)
{
    sb_printf(sb, "\"");
    for (; *s != '\0'; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            sb_printf(sb, "\\%c", c);
        } else if (c < 0x20u) {
            sb_printf(sb, "\\u%04x", c);
        } else {
            sb_printf(sb, "%c", c);
        }
    }
    sb_printf(sb, "\"");
}

/* ------------------------------------------------------------------------ */
/* Watch list                                                               */
/* ------------------------------------------------------------------------ */

static watch_entry_t *watch_match(const sentinel_proc_t *p)
{
    for (uint32_t i = 0; i < SENTINEL_MAX_WATCH; i++) {
        watch_entry_t *w = &g.watch[i];
        if (!w->used) {
            continue;
        }
        if (w->pid > 0) {
            if (w->pid == p->pid) {
                return w;
            }
        } else if (strcmp(w->name, p->name) == 0) {
            return w;
        }
    }
    return NULL;
}

static uint32_t watch_count(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < SENTINEL_MAX_WATCH; i++) {
        n += g.watch[i].used ? 1u : 0u;
    }
    return n;
}

static uint64_t stall_limit_ns(const watch_entry_t *cw, const watch_entry_t *sw)
{
    uint32_t ms = g.stall_ms;
    if (cw != NULL && cw->stall_ms != 0 && cw->stall_ms < ms) {
        ms = cw->stall_ms;
    }
    if (sw != NULL && sw->stall_ms != 0 && sw->stall_ms < ms) {
        ms = sw->stall_ms;
    }
    return (uint64_t)ms * 1000000u;
}

/* ------------------------------------------------------------------------ */
/* Alerts                                                                   */
/* ------------------------------------------------------------------------ */

static void deliver_events(void)
{
    for (ocb_ext_t *x = g.ocbs; x != NULL; x = x->next) {
        if (!x->armed) {
            continue;
        }
        if (MsgDeliverEvent(x->rcvid, &x->ev) == -1) {
            /* Client gone or event not registered (QNX 8.0 requires
             * MsgRegisterEvent() on the client side): stop notifying. */
            logmsg(1, "MsgDeliverEvent failed (%s): subscription dropped",
                   strerror(errno));
            x->armed = false;
        }
    }
}

static sentinel_alert_t alert_new(uint16_t type, uint16_t severity)
{
    sentinel_alert_t a;
    memset(&a, 0, sizeof a);
    a.type     = type;
    a.severity = severity;
    a.action   = SENTINEL_ACTION_ALERT;
    return a;
}

static void alert_from_track(sentinel_alert_t *a, const stall_track_t *tr,
                             uint64_t blocked_ns)
{
    a->client_pid = tr->pid;
    a->client_tid = tr->tid;
    a->server_pid = tr->server_pid;
    a->chid       = tr->chid;
    a->state      = tr->state;
    a->blocked_ms = (uint32_t)(blocked_ns / 1000000u);
    str_copy(a->client_name, sizeof a->client_name, tr->client_name);
    str_copy(a->server_name, sizeof a->server_name, tr->server_name);
}

/* Must be called with g.lock held. */
static void alert_commit(sentinel_alert_t *a)
{
    a->seq          = g.next_seq++;
    a->timestamp_ns = sentinel_monotonic_ns();
    g.alerts[a->seq % SENTINEL_ALERT_RING] = *a;
    g.total_alerts++;

    logmsg(0, "ALERT #%" PRIu32 " %s %s client=%s(%" PRId32 "/%" PRId32
              ") server=%s(%" PRId32 ") chid=%" PRId32 " blocked=%" PRIu32
              "ms action=%s %s",
           a->seq, sentinel_severity_str(a->severity),
           sentinel_alert_type_str(a->type),
           a->client_name, a->client_pid, a->client_tid,
           a->server_name, a->server_pid, a->chid, a->blocked_ms,
           sentinel_action_str(a->action), a->detail);

    deliver_events();
}

/* ------------------------------------------------------------------------ */
/* Stall tracking                                                           */
/* ------------------------------------------------------------------------ */

static stall_track_t *track_get(int32_t pid, int32_t tid, bool *created)
{
    stall_track_t *free_slot = NULL;
    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        stall_track_t *t = &g.track[i];
        if (t->used) {
            if (t->pid == pid && t->tid == tid) {
                *created = false;
                return t;
            }
        } else if (free_slot == NULL) {
            free_slot = t;
        }
    }
    if (free_slot != NULL) {
        memset(free_slot, 0, sizeof *free_slot);
        free_slot->used = true;
        free_slot->pid  = pid;
        free_slot->tid  = tid;
        *created = true;
    }
    return free_slot;
}

static void track_recovered(const stall_track_t *tr)
{
    sentinel_alert_t a = alert_new(SENTINEL_ALERT_RECOVERED, SENTINEL_SEV_INFO);
    alert_from_track(&a, tr, tr->last_blocked_ns);
    fmt_into(a.detail, sizeof a.detail, "thread resumed after %" PRIu64 " ms",
             tr->last_blocked_ns / 1000000u);
    alert_commit(&a);
}

/* ------------------------------------------------------------------------ */
/* Topology edges                                                           */
/* ------------------------------------------------------------------------ */

static sentinel_edge_t *edge_record(const sentinel_proc_t *c,
                                    const sentinel_thread_t *t,
                                    const sentinel_proc_t *s,
                                    bool watched, uint64_t blocked_ns,
                                    uint64_t now)
{
    sentinel_edge_t *e = NULL;
    sentinel_edge_t *victim = NULL;

    for (uint32_t i = 0; i < g.nedges; i++) {
        sentinel_edge_t *x = &g.edges[i];
        if (x->client_pid == c->pid && x->server_pid == t->blocked_pid &&
            x->chid == t->blocked_chid) {
            e = x;
            break;
        }
        if (victim == NULL || x->last_seen_ns < victim->last_seen_ns) {
            victim = x;
        }
    }
    if (e == NULL) {
        if (g.nedges < SENTINEL_MAX_EDGES) {
            e = &g.edges[g.nedges++];
        } else {
            e = victim;     /* evict the least recently observed edge */
        }
        memset(e, 0, sizeof *e);
        e->client_pid = c->pid;
        e->server_pid = t->blocked_pid;
        e->chid       = t->blocked_chid;
        str_copy(e->client_name, sizeof e->client_name, c->name);
        if (s != NULL) {
            str_copy(e->server_name, sizeof e->server_name, s->name);
        } else {
            fmt_into(e->server_name, sizeof e->server_name,
                     "pid%" PRId32, t->blocked_pid);
        }
    }

    e->samples++;
    if (t->state == STATE_SEND) {
        e->send_samples++;
    } else {
        e->reply_samples++;
    }
    e->blocked_now++;
    e->last_seen_ns = now;
    if (blocked_ns > e->max_blocked_ns) {
        e->max_blocked_ns = blocked_ns;
    }
    if (watched) {
        e->flags |= SENTINEL_EDGE_F_WATCHED;
    }
    return e;
}

/* ------------------------------------------------------------------------ */
/* Actions                                                                  */
/* ------------------------------------------------------------------------ */

static void apply_action(const watch_entry_t *sw, stall_track_t *tr,
                         uint64_t blocked_ns)
{
    /* Several clients stalled on the same server raise several alerts,
     * but the server is signalled once per incident. */
    const uint64_t now = sentinel_monotonic_ns();
    if (tr->server_pid == g.last_action_pid &&
        now - g.last_action_ns < 5000000000ull) {
        return;
    }

    sentinel_alert_t a = alert_new(SENTINEL_ALERT_ACTION, SENTINEL_SEV_CRITICAL);
    alert_from_track(&a, tr, blocked_ns);

    const int32_t victim = tr->server_pid;
    if (victim <= 1 || victim == g.self_pid) {
        /* Never signal procnto (pid 1) or ourselves. */
        fmt_into(a.detail, sizeof a.detail,
                 "refused to signal protected pid %" PRId32, victim);
        alert_commit(&a);
        return;
    }

    const int sig = (sw->action == SENTINEL_ACTION_TERM) ? SIGTERM : SIGKILL;
    if (kill(victim, sig) == -1) {
        fmt_into(a.detail, sizeof a.detail, "kill(%" PRId32 ", %s) failed: %s",
                 victim, sig == SIGTERM ? "SIGTERM" : "SIGKILL", strerror(errno));
    } else {
        a.action = (int32_t)sw->action;
        g.actions_taken++;
        g.last_action_pid = victim;
        g.last_action_ns = now;
        fmt_into(a.detail, sizeof a.detail, "%s sent to hung server",
                 sig == SIGTERM ? "SIGTERM" : "SIGKILL");
    }
    alert_commit(&a);
}

/* ------------------------------------------------------------------------ */
/* Priority inversion                                                       */
/* ------------------------------------------------------------------------ */

/* A client is SEND-blocked (its message is not even received yet), the
 * server has no thread waiting in MsgReceive(), and every runnable server
 * thread runs below the client's priority: the high-priority client is
 * held back by low-priority work it cannot preempt. */
static bool server_inverted(const sentinel_proc_t *s, int32_t client_prio,
                            int32_t *server_prio)
{
    bool receiving = false;
    int32_t maxp = -1;
    for (uint32_t i = 0; i < s->captured; i++) {
        const sentinel_thread_t *t = &s->threads[i];
        if (t->state == STATE_RECEIVE) {
            receiving = true;
        }
        if ((t->state == STATE_RUNNING || t->state == STATE_READY) &&
            t->priority > maxp) {
            maxp = t->priority;
        }
    }
    *server_prio = maxp;
    return !receiving && maxp >= 0 && maxp < client_prio;
}

/* ------------------------------------------------------------------------ */
/* Deadlock detection (cycles in the process wait-for graph)                */
/* ------------------------------------------------------------------------ */

static bool dl_dfs(const dl_edge_t *e, uint32_t n, int32_t target, int32_t node,
                   uint32_t *chain, uint32_t *len, uint32_t depth)
{
    if (node == target) {
        return true;
    }
    if (depth >= DL_MAX_DEPTH) {
        return false;
    }
    for (uint32_t j = 0; j < n; j++) {
        if (e[j].from != node) {
            continue;
        }
        if (e[j].to == target) {
            chain[(*len)++] = j;
            return true;
        }
        bool visited = false;
        for (uint32_t q = 0; q < *len; q++) {
            if (e[chain[q]].from == e[j].to) {
                visited = true;
                break;
            }
        }
        if (visited) {
            continue;
        }
        chain[(*len)++] = j;
        if (dl_dfs(e, n, target, e[j].to, chain, len, depth + 1u)) {
            return true;
        }
        (*len)--;
    }
    return false;
}

static void detect_deadlocks(void)
{
    static dl_edge_t e[MAX_TRACK];
    uint32_t n = 0;

    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        const stall_track_t *t = &g.track[i];
        if (t->used && t->alerted) {
            e[n].from = t->pid;
            e[n].to = t->server_pid;
            e[n].track_idx = i;
            n++;
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        if (g.track[e[i].track_idx].dl_alerted) {
            continue;
        }
        uint32_t chain[DL_MAX_DEPTH + 2u];
        uint32_t len = 0;
        chain[len++] = i;
        if (!dl_dfs(e, n, e[i].from, e[i].to, chain, &len, 1u)) {
            continue;
        }

        sentinel_alert_t a = alert_new(SENTINEL_ALERT_DEADLOCK,
                                       SENTINEL_SEV_CRITICAL);
        const stall_track_t *first = &g.track[e[i].track_idx];
        alert_from_track(&a, first, first->last_blocked_ns);

        size_t off = 0;
        for (uint32_t k = 0; k < len && off < sizeof a.detail; k++) {
            stall_track_t *t = &g.track[e[chain[k]].track_idx];
            t->dl_alerted = true;
            const int w = snprintf(a.detail + off, sizeof a.detail - off,
                                   "%s%" PRId32, k == 0 ? "" : "->", t->pid);
            if (w < 0) {
                break;
            }
            off += (size_t)w;
        }
        if (off < sizeof a.detail) {
            (void)snprintf(a.detail + off, sizeof a.detail - off,
                           "->%" PRId32 " (cycle)", first->pid);
        }
        g.deadlocks++;
        alert_commit(&a);
    }
}

/* ------------------------------------------------------------------------ */
/* Analysis of one snapshot (g.lock held, snap == g.front)                  */
/* ------------------------------------------------------------------------ */

static void analyze(const sentinel_snapshot_t *snap, uint64_t now)
{
    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        g.track[i].seen = false;
    }
    for (uint32_t i = 0; i < g.nedges; i++) {
        g.edges[i].blocked_now = 0;
        g.edges[i].flags &= ~SENTINEL_EDGE_F_STALLED;
    }

    /* Watched pids that disappeared. */
    for (uint32_t i = 0; i < SENTINEL_MAX_WATCH; i++) {
        watch_entry_t *w = &g.watch[i];
        if (w->used && w->pid > 0 && sentinel_snapshot_find(snap, w->pid) == NULL) {
            sentinel_alert_t a = alert_new(SENTINEL_ALERT_PROCESS_EXIT,
                                           SENTINEL_SEV_WARNING);
            a.client_pid = w->pid;
            str_copy(a.client_name, sizeof a.client_name, w->name);
            fmt_into(a.detail, sizeof a.detail,
                     "watched pid %" PRId32 " exited; entry removed", w->pid);
            w->used = false;
            alert_commit(&a);
        }
    }

    for (uint32_t i = 0; i < snap->count; i++) {
        const sentinel_proc_t *c = &snap->procs[i];
        if (c->pid == g.self_pid) {
            /* Our monitor thread is REPLY-blocked on procnto while it
             * scans itself: never report the observer. */
            continue;
        }
        const watch_entry_t *cw = watch_match(c);

        for (uint32_t k = 0; k < c->captured; k++) {
            const sentinel_thread_t *t = &c->threads[k];
            if (t->state != STATE_SEND && t->state != STATE_REPLY) {
                continue;
            }

            const sentinel_proc_t *s = (t->blocked_nd == 0)
                ? sentinel_snapshot_find(snap, t->blocked_pid) : NULL;
            const watch_entry_t *sw = (s != NULL) ? watch_match(s) : NULL;
            const bool supervised = (cw != NULL || sw != NULL);
            if (!supervised && !g.all_mode) {
                continue;
            }

            /* --- follow this blocking episode across scans ----------- */
            bool created = false;
            stall_track_t *tr = track_get(c->pid, t->tid, &created);
            uint64_t blocked_ns = 0;
            if (tr != NULL) {
                const bool same_episode = !created &&
                    tr->state      == t->state &&
                    tr->server_pid == t->blocked_pid &&
                    tr->chid       == t->blocked_chid &&
                    tr->sutime_ns  == t->sutime_ns;
                if (!same_episode) {
                    if (!created && tr->alerted) {
                        track_recovered(tr);
                    }
                    tr->state       = t->state;
                    tr->server_pid  = t->blocked_pid;
                    tr->chid        = t->blocked_chid;
                    tr->sutime_ns   = t->sutime_ns;
                    tr->first_ns    = now;
                    tr->alerted     = false;
                    tr->acted       = false;
                    tr->inv_alerted = false;
                    tr->dl_alerted  = false;
                    str_copy(tr->client_name, sizeof tr->client_name, c->name);
                    if (s != NULL) {
                        str_copy(tr->server_name, sizeof tr->server_name, s->name);
                    } else {
                        fmt_into(tr->server_name, sizeof tr->server_name,
                                 "pid%" PRId32, t->blocked_pid);
                    }
                }
                tr->seen     = true;
                tr->priority = t->priority;
                blocked_ns   = now - tr->first_ns;
                tr->last_blocked_ns = blocked_ns;
            }

            sentinel_edge_t *edge = edge_record(c, t, s, supervised,
                                                blocked_ns, now);
            if (!supervised || tr == NULL) {
                continue;   /* topology-only observation (all mode) */
            }

            /* --- stall ------------------------------------------------ */
            const uint64_t limit = stall_limit_ns(cw, sw);
            if (!tr->alerted && blocked_ns >= limit) {
                const bool send = (t->state == STATE_SEND);
                sentinel_alert_t a = alert_new(
                    send ? SENTINEL_ALERT_STALL_SEND : SENTINEL_ALERT_STALL_REPLY,
                    send ? SENTINEL_SEV_CRITICAL : SENTINEL_SEV_WARNING);
                alert_from_track(&a, tr, blocked_ns);
                fmt_into(a.detail, sizeof a.detail, "%s",
                         send ? "server is not calling MsgReceive()"
                              : "server received but never replied");
                alert_commit(&a);
                tr->alerted = true;
            }
            if (tr->alerted) {
                edge->flags |= SENTINEL_EDGE_F_STALLED;
                if (!tr->acted && sw != NULL && sw->action != SENTINEL_ACTION_ALERT) {
                    apply_action(sw, tr, blocked_ns);
                    tr->acted = true;
                }
            }

            /* --- priority inversion ----------------------------------- */
            int32_t sprio = -1;
            if (t->state == STATE_SEND && s != NULL && !tr->inv_alerted &&
                blocked_ns >= limit / 2u &&
                server_inverted(s, t->priority, &sprio)) {
                sentinel_alert_t a = alert_new(SENTINEL_ALERT_PRIO_INVERSION,
                                               SENTINEL_SEV_CRITICAL);
                alert_from_track(&a, tr, blocked_ns);
                fmt_into(a.detail, sizeof a.detail,
                         "client prio %" PRId32 " waits on server running at %" PRId32,
                         t->priority, sprio);
                g.inversions++;
                tr->inv_alerted = true;
                alert_commit(&a);
            }
        }
    }

    /* Threads that are no longer blocked: close their episode. */
    uint32_t active = 0;
    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        stall_track_t *tr = &g.track[i];
        if (!tr->used) {
            continue;
        }
        if (!tr->seen) {
            if (tr->alerted) {
                track_recovered(tr);
            }
            tr->used = false;
        } else if (tr->alerted) {
            active++;
        }
    }
    g.active_stalls = active;

    detect_deadlocks();
}

/* ------------------------------------------------------------------------ */
/* Deferred replies (DELAY_REPLY fault)                                     */
/* ------------------------------------------------------------------------ */

static void service_deferred(uint64_t now)
{
    for (uint32_t i = 0; i < MAX_DEFERRED; i++) {
        deferred_reply_t *d = &g.deferred[i];
        if (!d->used || now < d->due_ns) {
            continue;
        }
        struct _io_devctl_reply r;
        memset(&r, 0, sizeof r);
        r.ret_val = EOK;
        if (MsgReply(d->rcvid, EOK, &r, sizeof r) == -1) {
            logmsg(1, "deferred MsgReply failed: %s", strerror(errno));
        } else {
            logmsg(1, "deferred reply released");
        }
        d->used = false;
    }
}

/* ------------------------------------------------------------------------ */
/* Monitor thread                                                           */
/* ------------------------------------------------------------------------ */

static void *monitor_main(void *arg)
{
    (void)arg;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    while (atomic_load(&g.running)) {
        const uint64_t c0 = ClockCycles();
        const int rc = sentinel_snapshot_take(g.back);
        const uint64_t c1 = ClockCycles();
        const uint64_t now = sentinel_monotonic_ns();

        pthread_mutex_lock(&g.lock);
        if (rc >= 0) {
            sentinel_snapshot_t *tmp = g.front;
            g.front = g.back;
            g.back = tmp;
            g.scans++;
            g.last_scan_ns = sentinel_cycles_to_ns(c1 - c0);
            if (g.last_scan_ns > g.max_scan_ns) {
                g.max_scan_ns = g.last_scan_ns;
            }
            analyze(g.front, now);
        } else {
            g.scan_errors++;
            logmsg(1, "snapshot failed: %s", strerror(errno));
        }
        service_deferred(now);
        const uint32_t poll = g.poll_ms;
        pthread_mutex_unlock(&g.lock);

        /* Absolute deadlines: no drift; resynchronise if we overran. */
        timespec_add_ms(&next, poll);
        struct timespec cur;
        clock_gettime(CLOCK_MONOTONIC, &cur);
        if (timespec_before(&next, &cur)) {
            next = cur;
        }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* Latency channels                                                         */
/* ------------------------------------------------------------------------ */

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a;
    const uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Nearest-rank percentile on an array that is sorted in place. */
static uint64_t percentile_sorted(const uint64_t *v, size_t n, unsigned pct)
{
    if (n == 0) {
        return 0;
    }
    size_t rank = (n * pct + 99u) / 100u;
    if (rank == 0) {
        rank = 1;
    }
    return v[rank - 1u];
}

static lat_channel_t *lat_get(int32_t cpid, int32_t spid, uint64_t now)
{
    lat_channel_t *victim = NULL;
    for (uint32_t i = 0; i < SENTINEL_MAX_CHANNELS; i++) {
        lat_channel_t *ch = &g.lat[i];
        if (ch->used && ch->client_pid == cpid && ch->server_pid == spid) {
            return ch;
        }
        if (!ch->used) {
            if (victim == NULL || victim->used) {
                victim = ch;
            }
        } else if (victim == NULL || (victim->used && ch->last_ns < victim->last_ns)) {
            victim = ch;
        }
    }
    memset(victim, 0, sizeof *victim);
    victim->used = true;
    victim->client_pid = cpid;
    victim->server_pid = spid;
    victim->last_ns = now;
    name_of(cpid, victim->client_name, sizeof victim->client_name);
    name_of(spid, victim->server_name, sizeof victim->server_name);
    return victim;
}

static void lat_add(lat_channel_t *ch, uint64_t ns)
{
    if (ch->count == 0 || ns < ch->min_ns) {
        ch->min_ns = ns;
    }
    if (ns > ch->max_ns) {
        ch->max_ns = ns;
    }
    ch->count++;
    ch->sum_ns += ns;
    ch->ring[ch->head] = ns;
    ch->head = (ch->head + 1u) % SENTINEL_LAT_RING;
    if (ch->fill < SENTINEL_LAT_RING) {
        ch->fill++;
    }
}

static void lat_summarize(const lat_channel_t *ch, sentinel_channel_lat_t *o)
{
    memset(o, 0, sizeof *o);
    o->client_pid = ch->client_pid;
    o->server_pid = ch->server_pid;
    o->count  = ch->count;
    o->min_ns = ch->min_ns;
    o->max_ns = ch->max_ns;
    o->avg_ns = (ch->count != 0) ? ch->sum_ns / ch->count : 0;
    memcpy(g_scratch, ch->ring, ch->fill * sizeof(uint64_t));
    qsort(g_scratch, ch->fill, sizeof(uint64_t), cmp_u64);
    o->p50_ns = percentile_sorted(g_scratch, ch->fill, 50u);
    o->p99_ns = percentile_sorted(g_scratch, ch->fill, 99u);
    str_copy(o->client_name, sizeof o->client_name, ch->client_name);
    str_copy(o->server_name, sizeof o->server_name, ch->server_name);
}

/* ------------------------------------------------------------------------ */
/* Stats / reset                                                            */
/* ------------------------------------------------------------------------ */

static void stats_fill(sentinel_stats_t *st)
{
    memset(st, 0, sizeof *st);
    st->abi_version    = SENTINEL_ABI_VERSION;
    st->num_watched    = watch_count();
    st->uptime_ns      = sentinel_monotonic_ns() - g.start_ns;
    st->scans          = g.scans;
    st->last_scan_ns   = g.last_scan_ns;
    st->max_scan_ns    = g.max_scan_ns;
    st->cycles_per_sec = sentinel_cycles_per_sec();
    st->procs_seen     = g.front->count;
    st->threads_seen   = g.front->total_threads;
    st->active_stalls  = g.active_stalls;
    st->total_alerts   = g.total_alerts;
    st->deadlocks      = g.deadlocks;
    st->inversions     = g.inversions;
    st->actions_taken  = g.actions_taken;
    st->edges          = g.nedges;
    st->poll_ms        = g.poll_ms;
    st->stall_ms       = g.stall_ms;
    st->last_alert_seq = g.next_seq - 1u;
    st->scan_errors    = g.scan_errors;

    uint64_t count = 0, sum = 0, mn = UINT64_MAX, mx = 0;
    size_t n = 0;
    for (uint32_t i = 0; i < SENTINEL_MAX_CHANNELS; i++) {
        const lat_channel_t *ch = &g.lat[i];
        if (!ch->used || ch->count == 0) {
            continue;
        }
        count += ch->count;
        sum   += ch->sum_ns;
        if (ch->min_ns < mn) {
            mn = ch->min_ns;
        }
        if (ch->max_ns > mx) {
            mx = ch->max_ns;
        }
        memcpy(&g_scratch[n], ch->ring, ch->fill * sizeof(uint64_t));
        n += ch->fill;
    }
    if (count != 0) {
        qsort(g_scratch, n, sizeof(uint64_t), cmp_u64);
        st->latency_samples = count;
        st->lat_min_ns = mn;
        st->lat_max_ns = mx;
        st->lat_avg_ns = sum / count;
        st->lat_p99_ns = percentile_sorted(g_scratch, n, 99u);
    }
}

static void state_reset(void)
{
    memset(g.track, 0, sizeof g.track);
    memset(g.edges, 0, sizeof g.edges);
    memset(g.lat, 0, sizeof g.lat);
    memset(g.alerts, 0, sizeof g.alerts);
    g.nedges = 0;
    g.next_seq = 1;
    g.total_alerts = 0;
    g.deadlocks = 0;
    g.inversions = 0;
    g.actions_taken = 0;
    g.active_stalls = 0;
    g.last_action_pid = 0;
    g.last_action_ns = 0;
    g.max_scan_ns = 0;
    g.scan_errors = 0;
}

/* ------------------------------------------------------------------------ */
/* read() report                                                            */
/* ------------------------------------------------------------------------ */

static void report_text(sbuf_t *sb)
{
    sentinel_stats_t st;
    stats_fill(&st);

    sb_printf(sb, "QNX-Sentinel %s  %s  (pid %d)\n",
              SENTINEL_VERSION_STR, g.path, (int)g.self_pid);
    sb_printf(sb, "uptime %" PRIu64 ".%03" PRIu64 " s | scans %" PRIu64
                  " | scan %" PRIu64 " us (max %" PRIu64 " us) | procs %" PRIu32
                  " threads %" PRIu32 "\n",
              st.uptime_ns / 1000000000u, (st.uptime_ns / 1000000u) % 1000u,
              st.scans, st.last_scan_ns / 1000u, st.max_scan_ns / 1000u,
              st.procs_seen, st.threads_seen);
    sb_printf(sb, "poll %" PRIu32 " ms | stall %" PRIu32 " ms | mode %s | "
                  "cycles/s %" PRIu64 " | alerts %" PRIu32 " | actions %" PRIu32 "\n\n",
              g.poll_ms, g.stall_ms, g.all_mode ? "all" : "watched",
              st.cycles_per_sec, st.total_alerts, st.actions_taken);

    sb_printf(sb, "WATCHLIST (%" PRIu32 ")\n", st.num_watched);
    for (uint32_t i = 0; i < SENTINEL_MAX_WATCH; i++) {
        const watch_entry_t *w = &g.watch[i];
        if (!w->used) {
            continue;
        }
        if (w->pid > 0) {
            char nm[SENTINEL_NAME_MAX];
            name_of(w->pid, nm, sizeof nm);
            sb_printf(sb, "  pid  %-8" PRId32 " %-20s", w->pid, nm);
        } else {
            sb_printf(sb, "  name %-29s", w->name);
        }
        sb_printf(sb, " action=%-5s stall=%" PRIu32 "ms\n",
                  sentinel_action_str(w->action),
                  w->stall_ms != 0 ? w->stall_ms : g.stall_ms);
    }

    sb_printf(sb, "\nACTIVE STALLS (%" PRIu32 ")\n", st.active_stalls);
    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        const stall_track_t *t = &g.track[i];
        if (!t->used || !t->alerted) {
            continue;
        }
        sb_printf(sb, "  %s(%" PRId32 "/%" PRId32 ") -> %s(%" PRId32 ") chid %"
                      PRId32 " %-5s %" PRIu64 " ms%s\n",
                  t->client_name, t->pid, t->tid, t->server_name, t->server_pid,
                  t->chid, sentinel_state_name(t->state),
                  t->last_blocked_ns / 1000000u, t->acted ? " [ACTED]" : "");
    }

    sb_printf(sb, "\nIPC TOPOLOGY (%" PRIu32 " edges)\n", g.nedges);
    sb_printf(sb, "  %-18s    %-18s %5s %8s %6s %6s %9s %3s\n",
              "client", "server", "chid", "samples", "send", "reply",
              "max_ms", "now");
    for (uint32_t i = 0; i < g.nedges; i++) {
        const sentinel_edge_t *e = &g.edges[i];
        sb_printf(sb, "  %-18s -> %-18s %5" PRId32 " %8" PRIu64 " %6" PRIu64
                      " %6" PRIu64 " %9" PRIu64 " %3" PRIu32 "%s\n",
                  e->client_name, e->server_name, e->chid, e->samples,
                  e->send_samples, e->reply_samples,
                  e->max_blocked_ns / 1000000u, e->blocked_now,
                  (e->flags & SENTINEL_EDGE_F_STALLED) ? " STALLED" : "");
    }

    sb_printf(sb, "\nLATENCY MsgSend->MsgReply (us)\n");
    sb_printf(sb, "  %-18s    %-18s %9s %8s %8s %8s %8s %8s\n",
              "client", "server", "count", "min", "avg", "p50", "p99", "max");
    for (uint32_t i = 0; i < SENTINEL_MAX_CHANNELS; i++) {
        if (!g.lat[i].used) {
            continue;
        }
        sentinel_channel_lat_t o;
        lat_summarize(&g.lat[i], &o);
        sb_printf(sb, "  %-18s -> %-18s %9" PRIu64 " %8" PRIu64 " %8" PRIu64
                      " %8" PRIu64 " %8" PRIu64 " %8" PRIu64 "\n",
                  o.client_name, o.server_name, o.count, o.min_ns / 1000u,
                  o.avg_ns / 1000u, o.p50_ns / 1000u, o.p99_ns / 1000u,
                  o.max_ns / 1000u);
    }

    sb_printf(sb, "\nRECENT ALERTS\n");
    const uint32_t last = g.next_seq - 1u;
    const uint32_t shown = (last < REPORT_ALERTS) ? last : REPORT_ALERTS;
    for (uint32_t seq = last - shown + 1u; seq <= last && shown != 0; seq++) {
        const sentinel_alert_t *a = &g.alerts[seq % SENTINEL_ALERT_RING];
        const uint64_t rel = a->timestamp_ns - g.start_ns;
        sb_printf(sb, "  #%-4" PRIu32 " %5" PRIu64 ".%03" PRIu64 "s %s %-14s "
                      "%s(%" PRId32 ") -> %s(%" PRId32 ") %" PRIu32 "ms %s\n",
                  a->seq, rel / 1000000000u, (rel / 1000000u) % 1000u,
                  sentinel_severity_str(a->severity),
                  sentinel_alert_type_str(a->type),
                  a->client_name, a->client_pid, a->server_name, a->server_pid,
                  a->blocked_ms, a->detail);
    }
}

static void report_json(sbuf_t *sb)
{
    sentinel_stats_t st;
    stats_fill(&st);

    sb_printf(sb, "{\"version\":\"%s\",\"pid\":%d,\"uptime_ns\":%" PRIu64
                  ",\"scans\":%" PRIu64 ",\"last_scan_ns\":%" PRIu64
                  ",\"max_scan_ns\":%" PRIu64 ",\"procs\":%" PRIu32
                  ",\"threads\":%" PRIu32 ",\"poll_ms\":%" PRIu32
                  ",\"stall_ms\":%" PRIu32 ",\"mode\":\"%s\",\"cycles_per_sec\":%"
                  PRIu64 ",\"alerts_total\":%" PRIu32 ",\"deadlocks\":%" PRIu32
                  ",\"inversions\":%" PRIu32 ",\"actions\":%" PRIu32
                  ",\"active_stalls\":%" PRIu32,
              SENTINEL_VERSION_STR, (int)g.self_pid, st.uptime_ns, st.scans,
              st.last_scan_ns, st.max_scan_ns, st.procs_seen, st.threads_seen,
              g.poll_ms, g.stall_ms, g.all_mode ? "all" : "watched",
              st.cycles_per_sec, st.total_alerts, st.deadlocks, st.inversions,
              st.actions_taken, st.active_stalls);

    sb_printf(sb, ",\"latency\":{\"samples\":%" PRIu64 ",\"min_ns\":%" PRIu64
                  ",\"avg_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 ",\"p99_ns\":%"
                  PRIu64 "}",
              st.latency_samples, st.lat_min_ns, st.lat_avg_ns, st.lat_max_ns,
              st.lat_p99_ns);

    sb_printf(sb, ",\"watch\":[");
    bool first = true;
    for (uint32_t i = 0; i < SENTINEL_MAX_WATCH; i++) {
        const watch_entry_t *w = &g.watch[i];
        if (!w->used) {
            continue;
        }
        sb_printf(sb, "%s{\"pid\":%" PRId32 ",\"name\":", first ? "" : ",", w->pid);
        sb_json_str(sb, w->name);
        sb_printf(sb, ",\"action\":\"%s\",\"stall_ms\":%" PRIu32 "}",
                  sentinel_action_str(w->action),
                  w->stall_ms != 0 ? w->stall_ms : g.stall_ms);
        first = false;
    }

    sb_printf(sb, "],\"stalls\":[");
    first = true;
    for (uint32_t i = 0; i < MAX_TRACK; i++) {
        const stall_track_t *t = &g.track[i];
        if (!t->used || !t->alerted) {
            continue;
        }
        sb_printf(sb, "%s{\"client_pid\":%" PRId32 ",\"tid\":%" PRId32
                      ",\"client\":", first ? "" : ",", t->pid, t->tid);
        sb_json_str(sb, t->client_name);
        sb_printf(sb, ",\"server_pid\":%" PRId32 ",\"server\":", t->server_pid);
        sb_json_str(sb, t->server_name);
        sb_printf(sb, ",\"chid\":%" PRId32 ",\"state\":\"%s\",\"blocked_ms\":%"
                      PRIu64 ",\"acted\":%s}",
                  t->chid, sentinel_state_name(t->state),
                  t->last_blocked_ns / 1000000u, t->acted ? "true" : "false");
        first = false;
    }

    sb_printf(sb, "],\"edges\":[");
    for (uint32_t i = 0; i < g.nedges; i++) {
        const sentinel_edge_t *e = &g.edges[i];
        sb_printf(sb, "%s{\"client_pid\":%" PRId32 ",\"client\":",
                  i == 0 ? "" : ",", e->client_pid);
        sb_json_str(sb, e->client_name);
        sb_printf(sb, ",\"server_pid\":%" PRId32 ",\"server\":", e->server_pid);
        sb_json_str(sb, e->server_name);
        sb_printf(sb, ",\"chid\":%" PRId32 ",\"samples\":%" PRIu64
                      ",\"send\":%" PRIu64 ",\"reply\":%" PRIu64
                      ",\"max_blocked_ns\":%" PRIu64 ",\"blocked_now\":%" PRIu32
                      ",\"stalled\":%s}",
                  e->chid, e->samples, e->send_samples, e->reply_samples,
                  e->max_blocked_ns, e->blocked_now,
                  (e->flags & SENTINEL_EDGE_F_STALLED) ? "true" : "false");
    }

    sb_printf(sb, "],\"channels\":[");
    first = true;
    for (uint32_t i = 0; i < SENTINEL_MAX_CHANNELS; i++) {
        if (!g.lat[i].used) {
            continue;
        }
        sentinel_channel_lat_t o;
        lat_summarize(&g.lat[i], &o);
        sb_printf(sb, "%s{\"client_pid\":%" PRId32 ",\"client\":",
                  first ? "" : ",", o.client_pid);
        sb_json_str(sb, o.client_name);
        sb_printf(sb, ",\"server_pid\":%" PRId32 ",\"server\":", o.server_pid);
        sb_json_str(sb, o.server_name);
        sb_printf(sb, ",\"count\":%" PRIu64 ",\"min_ns\":%" PRIu64
                      ",\"avg_ns\":%" PRIu64 ",\"p50_ns\":%" PRIu64
                      ",\"p99_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 "}",
                  o.count, o.min_ns, o.avg_ns, o.p50_ns, o.p99_ns, o.max_ns);
        first = false;
    }

    sb_printf(sb, "],\"alerts\":[");
    const uint32_t last = g.next_seq - 1u;
    const uint32_t shown = (last < REPORT_ALERTS) ? last : REPORT_ALERTS;
    first = true;
    for (uint32_t seq = last - shown + 1u; seq <= last && shown != 0; seq++) {
        const sentinel_alert_t *a = &g.alerts[seq % SENTINEL_ALERT_RING];
        sb_printf(sb, "%s{\"seq\":%" PRIu32 ",\"t_ns\":%" PRIu64
                      ",\"severity\":\"%s\",\"type\":\"%s\",\"client_pid\":%" PRId32
                      ",\"client\":",
                  first ? "" : ",", a->seq, a->timestamp_ns - g.start_ns,
                  sentinel_severity_str(a->severity),
                  sentinel_alert_type_str(a->type), a->client_pid);
        sb_json_str(sb, a->client_name);
        sb_printf(sb, ",\"server_pid\":%" PRId32 ",\"server\":", a->server_pid);
        sb_json_str(sb, a->server_name);
        sb_printf(sb, ",\"blocked_ms\":%" PRIu32 ",\"action\":\"%s\",\"detail\":",
                  a->blocked_ms, sentinel_action_str(a->action));
        sb_json_str(sb, a->detail);
        sb_printf(sb, "}");
        first = false;
    }
    sb_printf(sb, "]}\n");
}

/* ------------------------------------------------------------------------ */
/* Per-OCB side table                                                       */
/* ------------------------------------------------------------------------ */

static ocb_ext_t *ocb_ext_get(const void *key, bool create)
{
    for (ocb_ext_t *x = g.ocbs; x != NULL; x = x->next) {
        if (x->key == key) {
            return x;
        }
    }
    if (!create) {
        return NULL;
    }
    ocb_ext_t *x = calloc(1, sizeof *x);
    if (x == NULL) {
        return NULL;
    }
    x->key = key;
    x->next = g.ocbs;
    g.ocbs = x;
    return x;
}

static void ocb_ext_drop(const void *key)
{
    for (ocb_ext_t **pp = &g.ocbs; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->key == key) {
            ocb_ext_t *x = *pp;
            *pp = x->next;
            free(x->snap);
            free(x);
            return;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* write() command protocol                                                 */
/* ------------------------------------------------------------------------ */

#define TOK_SEP " \t\r"

/* Parses "<pid>", "name=<name>" or "<name>". */
static int parse_target(const char *tok, int32_t *pid, char *name, size_t namesz)
{
    uint32_t v = 0;
    *pid = 0;
    name[0] = '\0';
    if (strncmp(tok, "name=", 5) == 0) {
        tok += 5;
    } else if (parse_u32(tok, 1u, (uint32_t)INT32_MAX, &v)) {
        *pid = (int32_t)v;
        return EOK;
    }
    const size_t len = strlen(tok);
    if (len == 0 || len >= namesz) {
        return EINVAL;
    }
    memcpy(name, tok, len + 1u);
    return EOK;
}

static watch_entry_t *watch_lookup(int32_t pid, const char *name)
{
    for (uint32_t i = 0; i < SENTINEL_MAX_WATCH; i++) {
        watch_entry_t *w = &g.watch[i];
        if (!w->used) {
            continue;
        }
        if ((pid > 0 && w->pid == pid) ||
            (pid == 0 && w->pid == 0 && strcmp(w->name, name) == 0)) {
            return w;
        }
    }
    return NULL;
}

static int cmd_watch(char **save)
{
    const char *target = strtok_r(NULL, TOK_SEP, save);
    if (target == NULL) {
        return EINVAL;
    }
    watch_entry_t w;
    memset(&w, 0, sizeof w);
    w.used = true;
    w.action = SENTINEL_ACTION_ALERT;
    int rc = parse_target(target, &w.pid, w.name, sizeof w.name);
    if (rc != EOK) {
        return rc;
    }

    for (const char *opt = strtok_r(NULL, TOK_SEP, save); opt != NULL;
         opt = strtok_r(NULL, TOK_SEP, save)) {
        if (strncmp(opt, "action=", 7) == 0) {
            if (!sentinel_action_parse(opt + 7, &w.action)) {
                return EINVAL;
            }
        } else if (strncmp(opt, "stall=", 6) == 0) {
            if (!parse_u32(opt + 6, SENTINEL_MIN_STALL_MS, SENTINEL_MAX_STALL_MS,
                           &w.stall_ms)) {
                return EINVAL;
            }
        } else {
            return EINVAL;
        }
    }

    watch_entry_t *slot = watch_lookup(w.pid, w.name);
    if (slot == NULL) {
        for (uint32_t i = 0; i < SENTINEL_MAX_WATCH && slot == NULL; i++) {
            if (!g.watch[i].used) {
                slot = &g.watch[i];
            }
        }
    }
    if (slot == NULL) {
        return ENOSPC;
    }
    if (w.pid > 0) {
        name_of(w.pid, w.name, sizeof w.name);
    }
    *slot = w;
    logmsg(0, "watch %s%s pid=%" PRId32 " action=%s stall=%" PRIu32 "ms",
           w.pid > 0 ? "" : "name=", w.name, w.pid,
           sentinel_action_str(w.action),
           w.stall_ms != 0 ? w.stall_ms : g.stall_ms);
    return EOK;
}

static int cmd_unwatch(char **save)
{
    const char *target = strtok_r(NULL, TOK_SEP, save);
    if (target == NULL || strtok_r(NULL, TOK_SEP, save) != NULL) {
        return EINVAL;
    }
    int32_t pid = 0;
    char name[SENTINEL_NAME_MAX];
    int rc = parse_target(target, &pid, name, sizeof name);
    if (rc != EOK) {
        return rc;
    }
    watch_entry_t *w = watch_lookup(pid, name);
    if (w == NULL) {
        return ESRCH;
    }
    w->used = false;
    logmsg(0, "unwatch %s", target);
    return EOK;
}

/* Applies one command line. g.lock must be held. */
static int cmd_apply_line(char *line)
{
    char *save = NULL;
    const char *verb = strtok_r(line, TOK_SEP, &save);
    if (verb == NULL || verb[0] == '#') {
        return EOK;
    }
    if (strcmp(verb, "watch") == 0) {
        return cmd_watch(&save);
    }
    if (strcmp(verb, "unwatch") == 0) {
        return cmd_unwatch(&save);
    }

    const char *arg = strtok_r(NULL, TOK_SEP, &save);
    if (strtok_r(NULL, TOK_SEP, &save) != NULL) {
        return EINVAL;
    }
    if (strcmp(verb, "reset") == 0 && arg == NULL) {
        state_reset();
        logmsg(0, "state reset");
        return EOK;
    }
    if (arg == NULL) {
        return EINVAL;
    }
    if (strcmp(verb, "poll") == 0) {
        return parse_u32(arg, SENTINEL_MIN_POLL_MS, SENTINEL_MAX_POLL_MS, &g.poll_ms)
               ? EOK : EINVAL;
    }
    if (strcmp(verb, "stall") == 0) {
        return parse_u32(arg, SENTINEL_MIN_STALL_MS, SENTINEL_MAX_STALL_MS,
                         &g.stall_ms) ? EOK : EINVAL;
    }
    if (strcmp(verb, "format") == 0) {
        if (strcmp(arg, "text") == 0) {
            g.format = SENTINEL_FORMAT_TEXT;
        } else if (strcmp(arg, "json") == 0) {
            g.format = SENTINEL_FORMAT_JSON;
        } else {
            return EINVAL;
        }
        return EOK;
    }
    if (strcmp(verb, "all") == 0) {
        if (strcmp(arg, "on") == 0) {
            g.all_mode = true;
        } else if (strcmp(arg, "off") == 0) {
            g.all_mode = false;
        } else {
            return EINVAL;
        }
        return EOK;
    }
    return EINVAL;
}

/* Applies a buffer of newline-separated commands, all-or-nothing is not
 * required: commands are applied in order and the first error stops. */
static int cmd_apply(char *buf)
{
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line != NULL;
         line = strtok_r(NULL, "\n", &save)) {
        const int rc = cmd_apply_line(line);
        if (rc != EOK) {
            logmsg(0, "rejected command '%s': %s", line, strerror(rc));
            return rc;
        }
    }
    return EOK;
}

/* ------------------------------------------------------------------------ */
/* Resource manager I/O handlers                                            */
/* ------------------------------------------------------------------------ */

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    iofunc_ocb_t *o = ocb;

    pthread_mutex_lock(&g.lock);
    ocb_ext_t *x = ocb_ext_get(o, true);
    if (x == NULL) {
        pthread_mutex_unlock(&g.lock);
        return ENOMEM;
    }
    /* A read at offset 0 takes a fresh, self-consistent snapshot; further
     * reads on the same fd continue from that frozen snapshot. */
    if (o->offset == 0 || x->snap == NULL) {
        sbuf_t sb = { NULL, 0, 0, false };
        if (g.format == SENTINEL_FORMAT_JSON) {
            report_json(&sb);
        } else {
            report_text(&sb);
        }
        if (sb.oom) {
            free(sb.buf);
            pthread_mutex_unlock(&g.lock);
            return ENOMEM;
        }
        free(x->snap);
        x->snap = sb.buf;
        x->snap_len = sb.len;
    }
    pthread_mutex_unlock(&g.lock);

    /* x->snap is only touched by this (dispatch) thread, so it remains
     * valid until the resmgr layer has replied with the iov below. */
    const size_t off = (o->offset >= 0) ? (size_t)o->offset : 0;
    const size_t avail = (off < x->snap_len) ? x->snap_len - off : 0;
    const size_t nbytes = (avail < (size_t)msg->i.nbytes) ? avail
                                                          : (size_t)msg->i.nbytes;
    _IO_SET_READ_NBYTES(ctp, nbytes);
    if (nbytes == 0) {
        return _RESMGR_NPARTS(0);
    }
    SETIOV(ctp->iov, x->snap + off, nbytes);
    o->offset += (off_t)nbytes;
    o->attr->flags |= IOFUNC_ATTR_ATIME;
    return _RESMGR_NPARTS(1);
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    iofunc_ocb_t *o = ocb;

    const size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0) {
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    if (nbytes > MAX_CMD_BYTES) {
        return EFBIG;
    }

    char buf[MAX_CMD_BYTES + 1u];
    status = msg_get(ctp, buf, nbytes, sizeof msg->i);
    if (status != EOK) {
        return status;
    }
    buf[nbytes] = '\0';
    if (strlen(buf) != nbytes) {
        return EINVAL;      /* embedded NUL: not a text command */
    }

    pthread_mutex_lock(&g.lock);
    status = cmd_apply(buf);
    pthread_mutex_unlock(&g.lock);
    if (status != EOK) {
        return status;
    }

    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    o->attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    return _RESMGR_NPARTS(0);
}

/* Fault injection. Returns EOK or an errno; sets *noreply when the reply
 * has been deferred. */
static int do_inject(resmgr_context_t *ctp, const sentinel_fault_t *f,
                     bool *noreply)
{
    *noreply = false;
    if (f->type == SENTINEL_FAULT_DELAY_REPLY) {
        if (f->param_ms == 0 || f->param_ms > MAX_DEFER_MS) {
            return EINVAL;
        }
        for (uint32_t i = 0; i < MAX_DEFERRED; i++) {
            deferred_reply_t *d = &g.deferred[i];
            if (!d->used) {
                d->used = true;
                d->rcvid = ctp->rcvid;
                d->due_ns = sentinel_monotonic_ns() +
                            (uint64_t)f->param_ms * 1000000u;
                *noreply = true;
                logmsg(0, "fault: withholding reply to pid %d for %" PRIu32 " ms",
                       (int)ctp->info.pid, f->param_ms);
                return EOK;
            }
        }
        return EAGAIN;
    }
    if (f->type == SENTINEL_FAULT_SYNTHETIC_ALERT) {
        sentinel_alert_t a = alert_new(SENTINEL_ALERT_INJECTED, SENTINEL_SEV_INFO);
        a.client_pid = (int32_t)ctp->info.pid;
        name_of(a.client_pid, a.client_name, sizeof a.client_name);
        a.server_pid = f->target_pid;
        if (f->target_pid > 0) {
            name_of(f->target_pid, a.server_name, sizeof a.server_name);
        }
        fmt_into(a.detail, sizeof a.detail, "synthetic alert (self-test)");
        alert_commit(&a);
        return EOK;
    }
    return EINVAL;
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }
    /* Not a generic devctl: it is ours. Reset status, otherwise every
     * command that does not assign it would return _RESMGR_DEFAULT and the
     * client would get ENOTTY (found on the first QNX 8.0 target run). */
    status = EOK;
    iofunc_ocb_t *o = ocb;

    const uint32_t dcmd = (uint32_t)msg->i.dcmd;
    const size_t in_bytes = (size_t)msg->i.nbytes;
    const bool writer = (o->ioflag & _IO_FLAG_WR) != 0;
    size_t out_bytes = 0;
    bool noreply = false;

    pthread_mutex_lock(&g.lock);
    switch (dcmd) {
    case DCMD_SENTINEL_GET_STATS:
        stats_fill(&g_reply.stats);
        out_bytes = sizeof g_reply.stats;
        break;

    case DCMD_SENTINEL_INJECT_FAULT: {
        sentinel_fault_t f;
        if (!writer) {
            status = EPERM;
        } else if (in_bytes < sizeof f) {
            status = EINVAL;
        } else if ((status = msg_get(ctp, &f, sizeof f, sizeof msg->i)) == EOK) {
            status = do_inject(ctp, &f, &noreply);
        }
        break;
    }

    case DCMD_SENTINEL_REPORT_LATENCY: {
        sentinel_latency_report_t r;
        if (in_bytes < sizeof r) {
            status = EINVAL;
        } else if ((status = msg_get(ctp, &r, sizeof r, sizeof msg->i)) == EOK) {
            if (r.count == 0 || r.count > SENTINEL_LAT_BATCH || r.server_pid <= 0) {
                status = EINVAL;
            } else {
                const uint64_t now = sentinel_monotonic_ns();
                lat_channel_t *ch = lat_get((int32_t)ctp->info.pid, r.server_pid, now);
                for (uint32_t i = 0; i < r.count; i++) {
                    lat_add(ch, r.ns[i]);
                }
                ch->last_ns = now;
            }
        }
        break;
    }

    case DCMD_SENTINEL_GET_ALERTS: {
        uint32_t since = 0;
        if (in_bytes < sizeof since) {
            status = EINVAL;
            break;
        }
        if ((status = msg_get(ctp, &since, sizeof since, sizeof msg->i)) != EOK) {
            break;
        }
        sentinel_alert_query_t *q = &g_reply.alerts;
        memset(q, 0, sizeof *q);
        const uint32_t oldest = (g.next_seq > SENTINEL_ALERT_RING)
                              ? g.next_seq - SENTINEL_ALERT_RING : 1u;
        uint32_t start = (since == 0) ? 1u : since;
        if (start < oldest) {
            q->dropped = oldest - start;
            start = oldest;
        }
        while (start < g.next_seq && q->count < SENTINEL_ALERT_BATCH) {
            q->alerts[q->count++] = g.alerts[start % SENTINEL_ALERT_RING];
            start++;
        }
        q->since_seq = since;
        q->next_seq = start;
        out_bytes = sizeof *q;
        break;
    }

    case DCMD_SENTINEL_GET_TOPOLOGY:
        memset(&g_reply.topo, 0, sizeof g_reply.topo);
        g_reply.topo.count = g.nedges;
        memcpy(g_reply.topo.edges, g.edges, g.nedges * sizeof(sentinel_edge_t));
        out_bytes = sizeof g_reply.topo;
        break;

    case DCMD_SENTINEL_GET_LATENCY: {
        sentinel_latency_table_t *t = &g_reply.lat;
        memset(t, 0, sizeof *t);
        for (uint32_t i = 0; i < SENTINEL_MAX_CHANNELS; i++) {
            if (g.lat[i].used) {
                lat_summarize(&g.lat[i], &t->ch[t->count++]);
            }
        }
        out_bytes = sizeof *t;
        break;
    }

    case DCMD_SENTINEL_ARM_EVENT: {
        struct sigevent ev;
        if (in_bytes < sizeof ev) {
            status = EINVAL;
        } else if ((status = msg_get(ctp, &ev, sizeof ev, sizeof msg->i)) == EOK) {
            ocb_ext_t *x = ocb_ext_get(o, true);
            if (x == NULL) {
                status = ENOMEM;
            } else {
                /* Keep the rcvid: it names this client connection and stays
                 * usable with MsgDeliverEvent() after we reply. */
                x->armed = true;
                x->rcvid = ctp->rcvid;
                x->ev = ev;
                logmsg(1, "pid %d subscribed to alert events", (int)ctp->info.pid);
            }
        }
        break;
    }

    case DCMD_SENTINEL_DISARM_EVENT: {
        ocb_ext_t *x = ocb_ext_get(o, false);
        if (x != NULL) {
            x->armed = false;
        }
        break;
    }

    case DCMD_SENTINEL_RESET:
        if (!writer) {
            status = EPERM;
        } else {
            state_reset();
            logmsg(0, "state reset (devctl)");
        }
        break;

    default:
        status = ENOTTY;
        break;
    }
    pthread_mutex_unlock(&g.lock);

    if (status != EOK) {
        return status;
    }
    if (noreply) {
        return _RESMGR_NOREPLY;
    }

    memset(&msg->o, 0, sizeof msg->o);
    msg->o.ret_val = EOK;
    msg->o.nbytes = (uint32_t)out_bytes;
    if (out_bytes == 0) {
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o);
    }
    SETIOV(&ctp->iov[0], &msg->o, sizeof msg->o);
    SETIOV(&ctp->iov[1], &g_reply, out_bytes);
    return _RESMGR_NPARTS(2);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    pthread_mutex_lock(&g.lock);
    ocb_ext_drop(ocb);
    pthread_mutex_unlock(&g.lock);
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

/* ------------------------------------------------------------------------ */
/* Signal thread                                                            */
/* ------------------------------------------------------------------------ */

static void *signal_main(void *arg)
{
    const sigset_t *set = arg;
    int sig = 0;
    if (sigwait(set, &sig) == 0) {
        logmsg(0, "signal %d: detaching %s and exiting", sig, g.path);
        atomic_store(&g.running, false);
        (void)resmgr_detach(g.dpp, g.resmgr_id, _RESMGR_DETACH_ALL);
        _exit(EXIT_SUCCESS);
    }
    return NULL;
}

/* ------------------------------------------------------------------------ */
/* main                                                                     */
/* ------------------------------------------------------------------------ */

static void usage(const char *prog)
{
    fprintf(stderr,
        "QNX-Sentinel %s - deterministic IPC watchdog for QNX 8.0\n"
        "usage: %s [options]\n"
        "  -p MS      sampling period            (default %u, %u..%u)\n"
        "  -s MS      stall threshold            (default %u, %u..%u)\n"
        "  -w SPEC    watch: pid|name[,action=alert|term|kill][,stall=MS]\n"
        "             (repeatable)\n"
        "  -a         sample IPC topology of every process\n"
        "  -P PRIO    SCHED_FIFO priority of the monitor thread (default %d)\n"
        "  -n PATH    mount point (default %s)\n"
        "  -d         run as a daemon (procmgr_daemon)\n"
        "  -v         verbose (repeat for more)\n",
        SENTINEL_VERSION_STR, prog,
        SENTINEL_DEFAULT_POLL_MS, SENTINEL_MIN_POLL_MS, SENTINEL_MAX_POLL_MS,
        SENTINEL_DEFAULT_STALL_MS, SENTINEL_MIN_STALL_MS, SENTINEL_MAX_STALL_MS,
        SENTINEL_DEFAULT_MON_PRIO, SENTINEL_DEV_PATH);
}

/* "-w 1234,action=kill,stall=500" -> "watch 1234 action=kill stall=500" */
static int apply_watch_option(const char *spec)
{
    char line[160];
    const int n = snprintf(line, sizeof line, "watch %s", spec);
    if (n < 0 || (size_t)n >= sizeof line) {
        return EINVAL;
    }
    for (char *p = line; *p != '\0'; p++) {
        if (*p == ',') {
            *p = ' ';
        }
    }
    return cmd_apply_line(line);
}

static int start_monitor(pthread_t *tid)
{
    pthread_attr_t attr;
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = g.mon_prio;

    pthread_attr_init(&attr);
    pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
    pthread_attr_setschedparam(&attr, &sp);
    int rc = pthread_create(tid, &attr, monitor_main, NULL);
    pthread_attr_destroy(&attr);
    if (rc == EPERM || rc == EINVAL) {
        logmsg(0, "cannot run monitor at FIFO prio %d (%s), inheriting priority",
               g.mon_prio, strerror(rc));
        rc = pthread_create(tid, NULL, monitor_main, NULL);
    }
    return rc;
}

int main(int argc, char *argv[])
{
    g.start_ns  = sentinel_monotonic_ns();
    g.self_pid  = getpid();
    g.path      = SENTINEL_DEV_PATH;
    g.poll_ms   = SENTINEL_DEFAULT_POLL_MS;
    g.stall_ms  = SENTINEL_DEFAULT_STALL_MS;
    g.mon_prio  = SENTINEL_DEFAULT_MON_PRIO;
    g.format    = SENTINEL_FORMAT_TEXT;
    g.next_seq  = 1;
    atomic_init(&g.running, true);
    pthread_mutex_init(&g.lock, NULL);

    if (sentinel_inspector_init() != 0) {
        fprintf(stderr, "sentinel: inspector init failed: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    g.front = calloc(1, sizeof *g.front);
    g.back  = calloc(1, sizeof *g.back);
    if (g.front == NULL || g.back == NULL) {
        fprintf(stderr, "sentinel: out of memory\n");
        return EXIT_FAILURE;
    }

    /* Prime the first snapshot so name lookups (-w <pid>) work at once. */
    if (sentinel_snapshot_take(g.front) < 0) {
        fprintf(stderr, "sentinel: cannot read /proc: %s (run as root)\n",
                strerror(errno));
        return EXIT_FAILURE;
    }

    bool daemonize = false;
    int opt;
    uint32_t v;
    while ((opt = getopt(argc, argv, "p:s:w:aP:n:dvh")) != -1) {
        switch (opt) {
        case 'p':
            if (!parse_u32(optarg, SENTINEL_MIN_POLL_MS, SENTINEL_MAX_POLL_MS, &g.poll_ms)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            break;
        case 's':
            if (!parse_u32(optarg, SENTINEL_MIN_STALL_MS, SENTINEL_MAX_STALL_MS, &g.stall_ms)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            break;
        case 'w':
            if (apply_watch_option(optarg) != EOK) {
                fprintf(stderr, "sentinel: invalid watch spec '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            break;
        case 'a':
            g.all_mode = true;
            break;
        case 'P':
            if (!parse_u32(optarg, 1u, 255u, &v)) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            g.mon_prio = (int)v;
            break;
        case 'n':
            g.path = optarg;
            break;
        case 'd':
            daemonize = true;
            break;
        case 'v':
            g.verbose++;
            break;
        default:
            usage(argv[0]);
            return (opt == 'h') ? EXIT_SUCCESS : EXIT_FAILURE;
        }
    }

    /* Block termination signals in every thread; the signal thread
     * collects them synchronously with sigwait(). */
    static sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &sigs, NULL);

    /* --- resource manager setup -------------------------------------- */
    g.dpp = dispatch_create();
    if (g.dpp == NULL) {
        fprintf(stderr, "sentinel: dispatch_create: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max   = 2;               /* devctl reply = header + payload */
    rattr.msg_max_size = RESMGR_MSG_MAX;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs,
                     _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.read      = io_read;
    g_io_funcs.write     = io_write;
    g_io_funcs.devctl    = io_devctl;
    g_io_funcs.close_ocb = io_close_ocb;

    /* 0644: anyone may read reports, query stats and report latency;
     * only root may reconfigure, inject faults or arm kill actions. */
    iofunc_attr_init(&g_attr, S_IFCHR | 0644, NULL, NULL);

    g.resmgr_id = resmgr_attach(g.dpp, &rattr, g.path, _FTYPE_ANY, 0,
                                &g_connect_funcs, &g_io_funcs, &g_attr);
    if (g.resmgr_id == -1) {
        fprintf(stderr, "sentinel: resmgr_attach(%s): %s "
                        "(needs root / PROCMGR_AID_PATHSPACE)\n",
                g.path, strerror(errno));
        return EXIT_FAILURE;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(g.dpp);
    if (ctp == NULL) {
        fprintf(stderr, "sentinel: dispatch_context_alloc: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }

    if (daemonize &&
        procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCLOSE | PROCMGR_DAEMON_NODEVNULL) == -1) {
        fprintf(stderr, "sentinel: procmgr_daemon: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    g.self_pid = getpid();

    pthread_t sig_tid, mon_tid;
    int rc = pthread_create(&sig_tid, NULL, signal_main, &sigs);
    if (rc != EOK) {
        fprintf(stderr, "sentinel: signal thread: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }
    rc = start_monitor(&mon_tid);
    if (rc != EOK) {
        fprintf(stderr, "sentinel: monitor thread: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }

    logmsg(0, "QNX-Sentinel %s on %s: poll=%" PRIu32 "ms stall=%" PRIu32
              "ms watched=%" PRIu32 " mode=%s cycles/s=%" PRIu64,
           SENTINEL_VERSION_STR, g.path, g.poll_ms, g.stall_ms, watch_count(),
           g.all_mode ? "all" : "watched", sentinel_cycles_per_sec());

    /* --- dispatch loop ------------------------------------------------ */
    for (;;) {
        dispatch_context_t *next = dispatch_block(ctp);
        if (next == NULL) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "sentinel: dispatch_block: %s\n", strerror(errno));
            break;
        }
        ctp = next;
        (void)dispatch_handler(ctp);
    }
    return EXIT_FAILURE;
}
