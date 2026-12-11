/*
 * QNX-Sentinel - Deterministic IPC Watchdog, Latency Profiler and
 *                Live Secpol Generator for QNX 8.0
 *
 * include/sentinel.h - public ABI shared by every component:
 *
 *   sentinel_resmgr  : resource manager on /dev/sentinel (the watchdog)
 *   proc_inspector   : procfs-based thread/IPC state sampler (library)
 *   sentinel_cli     : ANSI dashboard + .secpol generator (devctl client)
 *   demo_workload    : multi-process IPC test bench (latency reporter)
 *
 * All structures exchanged through devctl() use fixed-width types and
 * explicit padding so that the ABI is identical on x86_64 and aarch64le.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The QNX-Sentinel Authors
 */
#ifndef QNX_SENTINEL_H
#define QNX_SENTINEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>        /* struct sigevent */
#include <sys/types.h>
#include <sys/neutrino.h>  /* _PULSE_CODE_MINAVAIL, rcvid_t, ClockCycles() */
#include <devctl.h>        /* __DIOF/__DIOT/__DIOTF/__DION, _DCMD_MISC */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------ */
/* Versioning                                                               */
/* ------------------------------------------------------------------------ */

#define SENTINEL_VERSION_STR    "1.0.0"
#define SENTINEL_ABI_VERSION    1u

/* ------------------------------------------------------------------------ */
/* Paths and capacities                                                     */
/* ------------------------------------------------------------------------ */

#define SENTINEL_DEV_PATH       "/dev/sentinel"

#define SENTINEL_NAME_MAX       32u   /* process basename, NUL included       */
#define SENTINEL_DETAIL_MAX     64u   /* free-text alert detail               */
#define SENTINEL_MAX_WATCH      32u   /* watch-list entries                   */
#define SENTINEL_MAX_PROCS      256u  /* processes per system snapshot        */
#define SENTINEL_MAX_THREADS    64u   /* threads captured per process         */
#define SENTINEL_MAX_EDGES      64u   /* IPC topology edges kept              */
#define SENTINEL_MAX_CHANNELS   32u   /* latency channels (client -> server)  */
#define SENTINEL_LAT_RING       512u  /* samples kept per channel for p50/p99 */
#define SENTINEL_LAT_BATCH      32u   /* samples per REPORT_LATENCY devctl    */
#define SENTINEL_ALERT_RING     128u  /* alerts kept in the resmgr            */
#define SENTINEL_ALERT_BATCH    16u   /* alerts per GET_ALERTS devctl         */

/* ------------------------------------------------------------------------ */
/* Timing defaults                                                          */
/* ------------------------------------------------------------------------ */

#define SENTINEL_DEFAULT_POLL_MS    100u    /* sampling period               */
#define SENTINEL_DEFAULT_STALL_MS   1000u   /* SEND/REPLY block => stall     */
#define SENTINEL_MIN_POLL_MS        10u
#define SENTINEL_MAX_POLL_MS        10000u
#define SENTINEL_MIN_STALL_MS       10u
#define SENTINEL_MAX_STALL_MS       600000u
#define SENTINEL_DEFAULT_MON_PRIO   40      /* SCHED_FIFO prio of the monitor */

/* Pulse code delivered to subscribers (DCMD_SENTINEL_ARM_EVENT) on alert.  */
#define SENTINEL_PULSE_CODE_ALERT   (_PULSE_CODE_MINAVAIL + 7)

/* ------------------------------------------------------------------------ */
/* Enumerations                                                             */
/* ------------------------------------------------------------------------ */

/* What the watchdog does to a *server* that keeps a client blocked past the
 * stall threshold. Configured per watch-list entry of that server. */
typedef enum sentinel_action {
    SENTINEL_ACTION_ALERT = 0,    /* report only                             */
    SENTINEL_ACTION_TERM  = 1,    /* SIGTERM the server (let it clean up)    */
    SENTINEL_ACTION_KILL  = 2     /* SIGKILL the server (kernel unblocks all
                                     its clients with ESRCH immediately)     */
} sentinel_action_t;

typedef enum sentinel_alert_type {
    SENTINEL_ALERT_STALL_SEND     = 1, /* client SEND-blocked: server never
                                          called MsgReceive()               */
    SENTINEL_ALERT_STALL_REPLY    = 2, /* client REPLY-blocked: server got the
                                          message but never called MsgReply()*/
    SENTINEL_ALERT_DEADLOCK       = 3, /* cycle in the IPC wait-for graph    */
    SENTINEL_ALERT_PRIO_INVERSION = 4, /* high-prio client waits on a server
                                          running below its priority         */
    SENTINEL_ALERT_ACTION         = 5, /* watchdog terminated a server       */
    SENTINEL_ALERT_RECOVERED      = 6, /* a previously stalled thread resumed*/
    SENTINEL_ALERT_PROCESS_EXIT   = 7, /* a watched pid disappeared          */
    SENTINEL_ALERT_INJECTED       = 8  /* synthetic alert (self-test)        */
} sentinel_alert_type_t;

typedef enum sentinel_severity {
    SENTINEL_SEV_INFO     = 0,
    SENTINEL_SEV_WARNING  = 1,
    SENTINEL_SEV_CRITICAL = 2
} sentinel_severity_t;

typedef enum sentinel_fault_type {
    /* The resmgr withholds its reply to this devctl for param_ms, using a
     * genuine deferred reply (_RESMGR_NOREPLY + MsgReply() later). The
     * calling thread is therefore truly REPLY-blocked on /dev/sentinel,
     * which the watchdog then detects about itself: an end-to-end self-test
     * that needs no other process. */
    SENTINEL_FAULT_DELAY_REPLY     = 1,
    /* Push a synthetic alert through the full alert path (ring buffer,
     * console log, pulse delivery to every armed subscriber). */
    SENTINEL_FAULT_SYNTHETIC_ALERT = 2
} sentinel_fault_type_t;

typedef enum sentinel_format {
    SENTINEL_FORMAT_TEXT = 0,
    SENTINEL_FORMAT_JSON = 1
} sentinel_format_t;

/* sentinel_edge_t.flags */
#define SENTINEL_EDGE_F_WATCHED   0x1u  /* client or server is watched       */
#define SENTINEL_EDGE_F_STALLED   0x2u  /* a stall is active on this edge    */

/* ------------------------------------------------------------------------ */
/* devctl() payloads                                                        */
/* ------------------------------------------------------------------------ */

typedef struct sentinel_stats {
    uint32_t abi_version;       /* SENTINEL_ABI_VERSION                      */
    uint32_t num_watched;
    uint64_t uptime_ns;
    uint64_t scans;             /* completed system snapshots                */
    uint64_t last_scan_ns;      /* duration of last snapshot (ClockCycles)   */
    uint64_t max_scan_ns;
    uint64_t cycles_per_sec;    /* SYSPAGE_ENTRY(qtime)->cycles_per_sec      */
    uint32_t procs_seen;
    uint32_t threads_seen;
    uint32_t active_stalls;
    uint32_t total_alerts;
    uint32_t deadlocks;
    uint32_t inversions;
    uint32_t actions_taken;
    uint32_t edges;
    uint32_t poll_ms;
    uint32_t stall_ms;
    uint64_t latency_samples;   /* aggregated over every channel             */
    uint64_t lat_min_ns;
    uint64_t lat_avg_ns;
    uint64_t lat_max_ns;
    uint64_t lat_p99_ns;
    uint32_t last_alert_seq;
    uint32_t scan_errors;
} sentinel_stats_t;

typedef struct sentinel_fault {
    uint32_t type;              /* sentinel_fault_type_t                     */
    uint32_t param_ms;          /* DELAY_REPLY: reply delay (<= 60000 ms)    */
    int32_t  target_pid;        /* SYNTHETIC_ALERT: pid named in the alert   */
    uint32_t reserved;
} sentinel_fault_t;

/* Pushed by instrumented clients: round-trip MsgSend()->MsgReply() times
 * they measured with ClockCycles(). The client pid is taken from the
 * kernel-provided _msg_info, never trusted from the payload. */
typedef struct sentinel_latency_report {
    int32_t  server_pid;
    uint32_t count;             /* <= SENTINEL_LAT_BATCH                     */
    uint64_t ns[SENTINEL_LAT_BATCH];
} sentinel_latency_report_t;

typedef struct sentinel_alert {
    uint64_t timestamp_ns;      /* CLOCK_MONOTONIC                           */
    uint32_t seq;               /* monotonically increasing, starts at 1     */
    uint16_t type;              /* sentinel_alert_type_t                     */
    uint16_t severity;          /* sentinel_severity_t                       */
    int32_t  client_pid;
    int32_t  client_tid;
    int32_t  server_pid;
    int32_t  chid;
    uint32_t state;             /* STATE_SEND / STATE_REPLY (sys/states.h)   */
    uint32_t blocked_ms;
    int32_t  action;            /* sentinel_action_t taken                   */
    uint32_t reserved;
    char     client_name[SENTINEL_NAME_MAX];
    char     server_name[SENTINEL_NAME_MAX];
    char     detail[SENTINEL_DETAIL_MAX];
} sentinel_alert_t;

/* in: since_seq.  out: count alerts with seq >= since_seq (oldest first),
 * next_seq to pass on the following call, dropped = alerts overwritten
 * in the ring before the caller fetched them. */
typedef struct sentinel_alert_query {
    uint32_t since_seq;
    uint32_t count;
    uint32_t next_seq;
    uint32_t dropped;
    sentinel_alert_t alerts[SENTINEL_ALERT_BATCH];
} sentinel_alert_query_t;

/* One observed client->server IPC relationship (statistical sampling of
 * SEND/REPLY-blocked threads at every scan). */
typedef struct sentinel_edge {
    int32_t  client_pid;
    int32_t  server_pid;
    int32_t  chid;
    uint32_t flags;             /* SENTINEL_EDGE_F_*                         */
    uint64_t samples;
    uint64_t send_samples;
    uint64_t reply_samples;
    uint64_t max_blocked_ns;
    uint64_t last_seen_ns;
    uint32_t blocked_now;       /* threads blocked on this edge, last scan   */
    uint32_t reserved;
    char     client_name[SENTINEL_NAME_MAX];
    char     server_name[SENTINEL_NAME_MAX];
} sentinel_edge_t;

typedef struct sentinel_topology {
    uint32_t count;
    uint32_t reserved;
    sentinel_edge_t edges[SENTINEL_MAX_EDGES];
} sentinel_topology_t;

typedef struct sentinel_channel_lat {
    int32_t  client_pid;
    int32_t  server_pid;
    uint64_t count;
    uint64_t min_ns;
    uint64_t avg_ns;
    uint64_t max_ns;
    uint64_t p50_ns;
    uint64_t p99_ns;
    char     client_name[SENTINEL_NAME_MAX];
    char     server_name[SENTINEL_NAME_MAX];
} sentinel_channel_lat_t;

typedef struct sentinel_latency_table {
    uint32_t count;
    uint32_t reserved;
    sentinel_channel_lat_t ch[SENTINEL_MAX_CHANNELS];
} sentinel_latency_table_t;

/* devctl payload sizes are encoded on 14 bits inside the dcmd value. */
_Static_assert(sizeof(sentinel_topology_t)      < 0x3FFF, "topology too big");
_Static_assert(sizeof(sentinel_alert_query_t)   < 0x3FFF, "alerts too big");
_Static_assert(sizeof(sentinel_latency_table_t) < 0x3FFF, "latency too big");
_Static_assert(sizeof(sentinel_alert_t) % 8 == 0, "alert must stay 8-aligned");
_Static_assert(sizeof(sentinel_edge_t)  % 8 == 0, "edge must stay 8-aligned");

/* ------------------------------------------------------------------------ */
/* devctl() commands on /dev/sentinel                                       */
/* ------------------------------------------------------------------------ */
/* R = any opener, W = requires the fd to be open for writing (root only,
 * since /dev/sentinel is created 0644).                                    */

/* R: global counters + aggregated latency */
#define DCMD_SENTINEL_GET_STATS       __DIOF (_DCMD_MISC, 0x40, sentinel_stats_t)
/* W: fault injection / self-test */
#define DCMD_SENTINEL_INJECT_FAULT    __DIOT (_DCMD_MISC, 0x41, sentinel_fault_t)
/* R: push measured MsgSend() round-trip latencies */
#define DCMD_SENTINEL_REPORT_LATENCY  __DIOT (_DCMD_MISC, 0x42, sentinel_latency_report_t)
/* R: incremental alert fetch */
#define DCMD_SENTINEL_GET_ALERTS      __DIOTF(_DCMD_MISC, 0x43, sentinel_alert_query_t)
/* R: IPC topology (edges) */
#define DCMD_SENTINEL_GET_TOPOLOGY    __DIOF (_DCMD_MISC, 0x44, sentinel_topology_t)
/* R: per-channel latency min/avg/max/p50/p99 */
#define DCMD_SENTINEL_GET_LATENCY     __DIOF (_DCMD_MISC, 0x45, sentinel_latency_table_t)
/* R: subscribe this fd to alert notifications. The payload is a sigevent
 *    that the client has ALREADY passed through MsgRegisterEvent(&ev, fd)
 *    (mandatory in QNX 8.0 before a server may MsgDeliverEvent() it). */
#define DCMD_SENTINEL_ARM_EVENT       __DIOT (_DCMD_MISC, 0x46, struct sigevent)
/* R: unsubscribe this fd */
#define DCMD_SENTINEL_DISARM_EVENT    __DION (_DCMD_MISC, 0x47)
/* W: clear alerts, stalls, topology and latency (keeps the watch list) */
#define DCMD_SENTINEL_RESET           __DION (_DCMD_MISC, 0x48)

/* ------------------------------------------------------------------------ */
/* Text command protocol accepted by write() on /dev/sentinel               */
/* ------------------------------------------------------------------------ */
/*
 *   watch <pid|name|name=NAME> [action=alert|term|kill] [stall=MS]
 *   unwatch <pid|name|name=NAME>
 *   poll <ms>                 sampling period   [10 .. 10000]
 *   stall <ms>                global threshold  [10 .. 600000]
 *   format text|json          format of read()
 *   all on|off                sample topology for every process
 *   reset                     same as DCMD_SENTINEL_RESET
 *
 * One command per line; empty lines and lines starting with '#' ignored.
 * Example:  echo "watch name=sensor_server action=kill stall=800" > /dev/sentinel
 */

/* ------------------------------------------------------------------------ */
/* proc_inspector API (src/proc_inspector.c)                                */
/* ------------------------------------------------------------------------ */
/* Scan functions keep static state (the /proc DIR stream and a name cache)
 * so that a scan performs no heap allocation: call them from ONE thread per
 * process. Requires root (or the procfs read abilities) to inspect other
 * users' processes.                                                        */

typedef struct sentinel_thread {
    int32_t  tid;
    uint32_t state;             /* STATE_* from <sys/states.h>               */
    int32_t  priority;          /* current (possibly inherited) priority     */
    int32_t  real_priority;     /* base priority                             */
    int32_t  blocked_pid;       /* SEND/REPLY: server pid, else 0            */
    int32_t  blocked_chid;      /* SEND/REPLY: server channel id             */
    int32_t  blocked_coid;      /* SEND/REPLY: client connection id          */
    uint32_t blocked_nd;        /* SEND/REPLY: node descriptor (0 = local)   */
    uint64_t sutime_ns;         /* thread CPU time: unchanged => still in the
                                   same blocking episode                     */
} sentinel_thread_t;

typedef struct sentinel_proc {
    int32_t  pid;
    int32_t  parent;
    uint32_t num_threads;       /* as reported by the kernel                 */
    uint32_t captured;          /* <= SENTINEL_MAX_THREADS stored below      */
    char     name[SENTINEL_NAME_MAX];
    sentinel_thread_t threads[SENTINEL_MAX_THREADS];
} sentinel_proc_t;

typedef struct sentinel_snapshot {
    uint64_t taken_ns;          /* CLOCK_MONOTONIC at end of scan            */
    uint64_t scan_cycles;       /* ClockCycles() spent scanning              */
    uint32_t count;             /* procs[] used, sorted by pid               */
    uint32_t total_threads;
    sentinel_proc_t procs[SENTINEL_MAX_PROCS];
} sentinel_snapshot_t;

/* Caches SYSPAGE_ENTRY(qtime)->cycles_per_sec. Returns 0, or -1 + errno. */
int         sentinel_inspector_init(void);
uint64_t    sentinel_cycles_per_sec(void);
uint64_t    sentinel_cycles_to_ns(uint64_t cycles);
uint64_t    sentinel_monotonic_ns(void);

/* Inspect one process through /proc/<pid>/ctl (falls back to /as):
 * DCMD_PROC_INFO + DCMD_PROC_TIDSTATUS for every thread.
 * Returns 0, or -1 + errno (ESRCH if the process vanished). */
int         sentinel_inspect_pid(pid_t pid, sentinel_proc_t *out);

/* Snapshot every process on the local node. Returns number of processes
 * captured, or -1 + errno. Processes that exit mid-scan are skipped. */
int         sentinel_snapshot_take(sentinel_snapshot_t *snap);

/* Binary search in a snapshot (procs[] are sorted by pid). */
const sentinel_proc_t *sentinel_snapshot_find(const sentinel_snapshot_t *snap,
                                              pid_t pid);

/* Human-readable name of a kernel thread state ("SEND", "REPLY", ...). */
const char *sentinel_state_name(uint32_t state);

/* ------------------------------------------------------------------------ */
/* Small shared helpers                                                     */
/* ------------------------------------------------------------------------ */

static inline const char *sentinel_alert_type_str(uint32_t t)
{
    switch (t) {
    case SENTINEL_ALERT_STALL_SEND:     return "STALL_SEND";
    case SENTINEL_ALERT_STALL_REPLY:    return "STALL_REPLY";
    case SENTINEL_ALERT_DEADLOCK:       return "DEADLOCK";
    case SENTINEL_ALERT_PRIO_INVERSION: return "PRIO_INVERSION";
    case SENTINEL_ALERT_ACTION:         return "ACTION";
    case SENTINEL_ALERT_RECOVERED:      return "RECOVERED";
    case SENTINEL_ALERT_PROCESS_EXIT:   return "PROCESS_EXIT";
    case SENTINEL_ALERT_INJECTED:       return "INJECTED";
    default:                            return "UNKNOWN";
    }
}

static inline const char *sentinel_severity_str(uint32_t s)
{
    switch (s) {
    case SENTINEL_SEV_INFO:     return "INFO";
    case SENTINEL_SEV_WARNING:  return "WARN";
    case SENTINEL_SEV_CRITICAL: return "CRIT";
    default:                    return "????";
    }
}

static inline const char *sentinel_action_str(int32_t a)
{
    switch (a) {
    case SENTINEL_ACTION_ALERT: return "alert";
    case SENTINEL_ACTION_TERM:  return "term";
    case SENTINEL_ACTION_KILL:  return "kill";
    default:                    return "?";
    }
}

/* Returns true and stores the action if `s` is "alert", "term" or "kill". */
static inline bool sentinel_action_parse(const char *s, sentinel_action_t *out)
{
    if (strcmp(s, "alert") == 0) { *out = SENTINEL_ACTION_ALERT; return true; }
    if (strcmp(s, "term")  == 0) { *out = SENTINEL_ACTION_TERM;  return true; }
    if (strcmp(s, "kill")  == 0) { *out = SENTINEL_ACTION_KILL;  return true; }
    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* QNX_SENTINEL_H */
