/*
 * QNX-Sentinel - src/sentinel_cli.c
 *
 * Command-line front end for /dev/sentinel.
 *
 *   sentinel_cli [watch] [--refresh MS] [--no-color]
 *       Live ANSI dashboard. Subscribes to alerts with a pulse that is
 *       registered with MsgRegisterEvent() (mandatory in QNX 8.0) and armed
 *       with DCMD_SENTINEL_ARM_EVENT: the screen redraws the instant an alert
 *       is raised. --refresh 0 = purely event-driven (zero polling while the
 *       system is healthy); default 1000 ms keeps latency figures moving.
 *   sentinel_cli status [--json]        one-shot report (read() of the device)
 *   sentinel_cli alerts [--follow]      alert log; --follow waits on pulses
 *   sentinel_cli gen-secpol [-o FILE]   observed IPC topology -> .secpol
 *   sentinel_cli inject delay MS        DCMD_SENTINEL_INJECT_FAULT (root)
 *   sentinel_cli inject alert [PID]
 *   sentinel_cli selftest               end-to-end check of every path (root)
 *   sentinel_cli cmd WORDS...           send a text command, e.g.
 *                                       sentinel_cli cmd watch name=sensor_hub action=kill
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The QNX-Sentinel Authors
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/neutrino.h>
#include <sys/states.h>
#include <devctl.h>

#include "sentinel.h"

#define PULSE_CODE_KEY      (_PULSE_CODE_MINAVAIL + 8)
#define LOG_KEEP            64u
#define SECPOL_DEFAULT      "sentinel_generated.secpol"

/* ------------------------------------------------------------------------ */
/* Globals and small helpers                                                */
/* ------------------------------------------------------------------------ */

static volatile sig_atomic_t g_stop;
static bool g_color = true;

#define C(code) (g_color ? "\033[" code "m" : "")
#define RESET   C("0")
#define BOLD    C("1")
#define DIM     C("2")
#define RED     C("31")
#define GREEN   C("32")
#define YELLOW  C("33")
#define CYAN    C("36")

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;          /* no SA_RESTART: blocking calls -> EINTR */
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
}

static int open_dev(int flags)
{
    const int fd = open(SENTINEL_DEV_PATH, flags | O_CLOEXEC);
    if (fd == -1) {
        fprintf(stderr, "sentinel_cli: cannot open %s: %s\n", SENTINEL_DEV_PATH,
                strerror(errno));
        if (errno == ENOENT) {
            fprintf(stderr, "  is sentinel_resmgr running?\n");
        } else if (errno == EACCES || errno == EPERM) {
            fprintf(stderr, "  this command needs root (write access)\n");
        }
    }
    return fd;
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

static void sleep_ms(uint32_t ms)
{
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR && !g_stop) {
    }
}

/* Monotonic timestamp (as stored in alerts) -> local wall-clock text. */
static void fmt_wall(uint64_t mono_ns, char *out, size_t outsz)
{
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    const uint64_t now_mono = sentinel_monotonic_ns();
    const uint64_t rt_ns = (uint64_t)rt.tv_sec * 1000000000u + (uint64_t)rt.tv_nsec;
    const uint64_t age = (now_mono > mono_ns) ? now_mono - mono_ns : 0;
    const uint64_t wall = rt_ns - age;
    const time_t secs = (time_t)(wall / 1000000000u);
    struct tm tm;
    localtime_r(&secs, &tm);
    (void)snprintf(out, outsz, "%02d:%02d:%02d.%03u", tm.tm_hour, tm.tm_min,
                   tm.tm_sec, (unsigned)((wall / 1000000u) % 1000u));
}

static const char *sev_color(uint32_t sev)
{
    switch (sev) {
    case SENTINEL_SEV_CRITICAL: return RED;
    case SENTINEL_SEV_WARNING:  return YELLOW;
    default:                    return GREEN;
    }
}

static int alert_line(char *out, size_t outsz, const sentinel_alert_t *a)
{
    char when[16];
    fmt_wall(a->timestamp_ns, when, sizeof when);
    return snprintf(out, outsz,
                    "%s %s%-4s %-14s%s %s(%" PRId32 "/%" PRId32 ") -> %s(%" PRId32
                    ") %5" PRIu32 "ms %s",
                    when, sev_color(a->severity), sentinel_severity_str(a->severity),
                    sentinel_alert_type_str(a->type), RESET,
                    a->client_name, a->client_pid, a->client_tid,
                    a->server_name[0] != '\0' ? a->server_name : "-", a->server_pid,
                    a->blocked_ms, a->detail);
}

/* Fetch every alert with seq >= *next_seq, oldest first. */
typedef void (*alert_cb_t)(const sentinel_alert_t *a, void *ctx);

static int fetch_alerts(int fd, uint32_t *next_seq, alert_cb_t cb, void *ctx,
                        uint32_t *dropped)
{
    static sentinel_alert_query_t q;
    for (;;) {
        memset(&q, 0, sizeof q);
        q.since_seq = *next_seq;
        const int rc = devctl(fd, DCMD_SENTINEL_GET_ALERTS, &q, sizeof q, NULL);
        if (rc != EOK) {
            return rc;
        }
        if (dropped != NULL) {
            *dropped += q.dropped;
        }
        for (uint32_t i = 0; i < q.count && i < SENTINEL_ALERT_BATCH; i++) {
            cb(&q.alerts[i], ctx);
        }
        *next_seq = q.next_seq;
        if (q.count < SENTINEL_ALERT_BATCH) {
            return EOK;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Alert subscription: registered pulse (QNX 8.0 secure events)             */
/* ------------------------------------------------------------------------ */

typedef struct sub {
    int             fd;
    int             chid;
    int             coid;
    struct sigevent ev;
    bool            registered;
    bool            armed;
} sub_t;

static void sub_close(sub_t *s)
{
    if (s->armed) {
        (void)devctl(s->fd, DCMD_SENTINEL_DISARM_EVENT, NULL, 0, NULL);
        s->armed = false;
    }
    if (s->registered) {
        (void)MsgUnregisterEvent(&s->ev);
        s->registered = false;
    }
    if (s->coid != -1) {
        (void)ConnectDetach(s->coid);
        s->coid = -1;
    }
    if (s->chid != -1) {
        (void)ChannelDestroy(s->chid);
        s->chid = -1;
    }
}

/* Creates a private channel, builds a pulse event aimed at it, registers it
 * for delivery by the server behind `fd`, and arms it in the resmgr. The
 * channel is created even if arming fails, so key pulses still work. */
static int sub_open(sub_t *s, int fd)
{
    memset(s, 0, sizeof *s);
    s->fd = fd;
    s->chid = -1;
    s->coid = -1;

    s->chid = ChannelCreate(0);
    if (s->chid == -1) {
        return errno;
    }
    s->coid = ConnectAttach(0, 0, s->chid, _NTO_SIDE_CHANNEL, 0);
    if (s->coid == -1) {
        const int err = errno;
        sub_close(s);
        return err;
    }
    SIGEV_PULSE_INIT(&s->ev, s->coid, SIGEV_PULSE_PRIO_INHERIT,
                     SENTINEL_PULSE_CODE_ALERT, 0);

    /* QNX 8.0: a server may only MsgDeliverEvent() an event the client has
     * registered for that server connection (here: our /dev/sentinel fd). */
    if (MsgRegisterEvent(&s->ev, fd) == -1) {
        return errno;
    }
    s->registered = true;

    const int rc = devctl(fd, DCMD_SENTINEL_ARM_EVENT, &s->ev, sizeof s->ev, NULL);
    if (rc != EOK) {
        return rc;
    }
    s->armed = true;
    return EOK;
}

/* Waits for a pulse. timeout_ms == 0 waits forever. Returns EOK, ETIMEDOUT
 * or EINTR. */
static int sub_wait(const sub_t *s, uint32_t timeout_ms, struct _pulse *p)
{
    if (timeout_ms != 0) {
        const uint64_t ns = (uint64_t)timeout_ms * 1000000u;
        (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &ns, NULL);
    }
    if (MsgReceivePulse(s->chid, p, sizeof *p, NULL) == -1) {
        return errno;
    }
    return EOK;
}

/* ------------------------------------------------------------------------ */
/* Dashboard                                                                */
/* ------------------------------------------------------------------------ */

static char   g_scr[96 * 1024];
static size_t g_scr_len;

static void scr(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void scr(const char *fmt, ...)
{
    if (g_scr_len >= sizeof g_scr - 1u) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(g_scr + g_scr_len, sizeof g_scr - g_scr_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        g_scr_len += (size_t)n;
        if (g_scr_len >= sizeof g_scr) {
            g_scr_len = sizeof g_scr - 1u;
        }
    }
}

/* End a dashboard line: clear the rest of the terminal line first. */
static void scr_eol(void)
{
    scr("%s\n", g_color ? "\033[K" : "");
}

typedef struct tui {
    sentinel_stats_t         st;
    sentinel_topology_t      topo;
    sentinel_latency_table_t lat;
    sentinel_alert_t         log[LOG_KEEP];
    uint32_t                 log_n;      /* entries in log (<= LOG_KEEP) */
    uint32_t                 log_head;   /* next write index             */
    uint32_t                 next_seq;
    uint32_t                 dropped;
    uint64_t                 pulses;
    bool                     armed;
    uint32_t                 refresh_ms;
    struct termios           saved_tio;
    bool                     tio_saved;
} tui_t;

static tui_t g_tui;

static void tui_log_add(const sentinel_alert_t *a, void *ctx)
{
    tui_t *t = ctx;
    t->log[t->log_head] = *a;
    t->log_head = (t->log_head + 1u) % LOG_KEEP;
    if (t->log_n < LOG_KEEP) {
        t->log_n++;
    }
}

static void term_rows_cols(int *rows, int *cols)
{
    struct winsize ws;
    *rows = 40;
    *cols = 110;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        *rows = ws.ws_row;
        *cols = ws.ws_col;
    }
}

static void tui_restore(void)
{
    if (g_color) {
        const char *s = "\033[?7h\033[?25h\033[?1049l";  /* autowrap, cursor on, main screen */
        const ssize_t w = write(STDOUT_FILENO, s, strlen(s));
        (void)w;
    }
    if (g_tui.tio_saved) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &g_tui.saved_tio);
        g_tui.tio_saved = false;
    }
}

static int cmp_edge(const void *a, const void *b)
{
    const sentinel_edge_t *x = a, *y = b;
    const bool sx = (x->flags & SENTINEL_EDGE_F_STALLED) != 0;
    const bool sy = (y->flags & SENTINEL_EDGE_F_STALLED) != 0;
    if (sx != sy) {
        return sx ? -1 : 1;
    }
    return (x->samples < y->samples) - (x->samples > y->samples);
}

static void us_fmt(uint64_t ns, char *out, size_t outsz)
{
    (void)snprintf(out, outsz, "%" PRIu64 ".%01" PRIu64, ns / 1000u, (ns / 100u) % 10u);
}

static void tui_render(tui_t *t)
{
    int rows, cols;
    term_rows_cols(&rows, &cols);
    (void)cols;
    g_scr_len = 0;
    const sentinel_stats_t *st = &t->st;

    scr("%s", g_color ? "\033[H" : "\n");
    scr("%s QNX-Sentinel %s %s %s | up %" PRIu64 ".%01" PRIu64 "s | scans %" PRIu64
        " | scan %" PRIu64 "us (max %" PRIu64 "us) | %" PRIu32 " procs %" PRIu32 " thr",
        BOLD, SENTINEL_VERSION_STR, RESET, SENTINEL_DEV_PATH,
        st->uptime_ns / 1000000000u, (st->uptime_ns / 100000000u) % 10u, st->scans,
        st->last_scan_ns / 1000u, st->max_scan_ns / 1000u, st->procs_seen,
        st->threads_seen);
    scr_eol();

    const bool healthy = (st->active_stalls == 0);
    scr(" %s%s%s  poll %" PRIu32 "ms  stall %" PRIu32 "ms  watched %" PRIu32
        "  alerts %" PRIu32 "  stalls %" PRIu32 "  deadlocks %" PRIu32
        "  inversions %" PRIu32 "  actions %" PRIu32,
        healthy ? GREEN : RED, healthy ? "[ HEALTHY ]" : "[ IPC STALL ]", RESET,
        st->poll_ms, st->stall_ms, st->num_watched, st->total_alerts,
        st->active_stalls, st->deadlocks, st->inversions, st->actions_taken);
    scr_eol();
    scr_eol();

    /* Budget the remaining rows between the three panels. */
    int budget = rows - 8;
    if (budget < 9) {
        budget = 9;
    }
    const int edge_rows = budget / 3;
    const int lat_rows = budget / 4;
    const int log_rows = budget - edge_rows - lat_rows;

    /* --- topology --- */
    scr("%s IPC TOPOLOGY%s (%" PRIu32 " edges, sampled from kernel thread states)",
        CYAN, RESET, t->topo.count);
    scr_eol();
    scr("%s  %-16s %6s    %-16s %6s %4s %8s %6s %6s %7s %3s%s", DIM, "CLIENT", "PID",
        "SERVER", "PID", "CH", "SAMPLES", "SEND", "REPLY", "MAX_MS", "NOW", RESET);
    scr_eol();
    const uint32_t ne = (t->topo.count <= SENTINEL_MAX_EDGES) ? t->topo.count
                                                              : SENTINEL_MAX_EDGES;
    qsort(t->topo.edges, ne, sizeof t->topo.edges[0], cmp_edge);
    for (uint32_t i = 0; i < ne && (int)i < edge_rows; i++) {
        const sentinel_edge_t *e = &t->topo.edges[i];
        const bool stalled = (e->flags & SENTINEL_EDGE_F_STALLED) != 0;
        scr("  %s%-16.16s %6" PRId32 " -> %-16.16s %6" PRId32 " %4" PRId32 " %8" PRIu64
            " %6" PRIu64 " %6" PRIu64 " %7" PRIu64 " %3" PRIu32 " %s%s",
            stalled ? RED : "", e->client_name, e->client_pid, e->server_name,
            e->server_pid, e->chid, e->samples, e->send_samples, e->reply_samples,
            e->max_blocked_ns / 1000000u, e->blocked_now,
            stalled ? "STALLED" : "", RESET);
        scr_eol();
    }
    if (ne == 0) {
        scr("  %s(no blocked IPC observed yet - watch a process or: sentinel_cli cmd all on)%s",
            DIM, RESET);
        scr_eol();
    }
    scr_eol();

    /* --- latency --- */
    scr("%s LATENCY%s MsgSend->MsgReply round trip, us (client-measured with ClockCycles)",
        CYAN, RESET);
    scr_eol();
    scr("%s  %-16s    %-16s %9s %8s %8s %8s %8s %8s  p99%s", DIM, "CLIENT", "SERVER",
        "COUNT", "MIN", "AVG", "P50", "P99", "MAX", RESET);
    scr_eol();
    uint64_t worst = 1;
    for (uint32_t i = 0; i < t->lat.count && i < SENTINEL_MAX_CHANNELS; i++) {
        if (t->lat.ch[i].p99_ns > worst) {
            worst = t->lat.ch[i].p99_ns;
        }
    }
    for (uint32_t i = 0; i < t->lat.count && i < SENTINEL_MAX_CHANNELS &&
                         (int)i < lat_rows; i++) {
        const sentinel_channel_lat_t *c = &t->lat.ch[i];
        char mn[24], av[24], p50[24], p99[24], mx[24], bar[24];
        us_fmt(c->min_ns, mn, sizeof mn);
        us_fmt(c->avg_ns, av, sizeof av);
        us_fmt(c->p50_ns, p50, sizeof p50);
        us_fmt(c->p99_ns, p99, sizeof p99);
        us_fmt(c->max_ns, mx, sizeof mx);
        const unsigned len = (unsigned)((c->p99_ns * 20u) / worst);
        memset(bar, '#', len);
        bar[len] = '\0';
        scr("  %-16.16s -> %-16.16s %9" PRIu64 " %8s %8s %8s %8s %8s  %s%s%s",
            c->client_name, c->server_name, c->count, mn, av, p50, p99, mx,
            GREEN, bar, RESET);
        scr_eol();
    }
    if (t->lat.count == 0) {
        scr("  %s(no latency reports yet - run demo_workload)%s", DIM, RESET);
        scr_eol();
    }
    scr_eol();

    /* --- alert log, newest first --- */
    scr("%s ALERTS%s (live via MsgDeliverEvent pulses: %" PRIu64 " received%s)",
        CYAN, RESET, t->pulses, t->armed ? "" : ", NOT ARMED - polling");
    if (t->dropped != 0) {
        scr(" %s%" PRIu32 " dropped%s", YELLOW, t->dropped, RESET);
    }
    scr_eol();
    for (uint32_t i = 0; i < t->log_n && (int)i < log_rows; i++) {
        const uint32_t idx = (t->log_head + LOG_KEEP - 1u - i) % LOG_KEEP;
        char line[320];
        (void)alert_line(line, sizeof line, &t->log[idx]);
        scr("  %s", line);
        scr_eol();
    }
    if (t->log_n == 0) {
        scr("  %s(no alerts)%s", DIM, RESET);
        scr_eol();
    }
    scr_eol();
    scr("%s [q] quit  [c] clear log   refresh: %s%s", DIM,
        t->refresh_ms == 0 ? "event-driven only" : "events + periodic", RESET);
    scr("%s", g_color ? "\033[K\033[J" : "\n");

    const ssize_t w = write(STDOUT_FILENO, g_scr, g_scr_len);
    (void)w;
}

static int tui_fetch(int fd, tui_t *t)
{
    int rc = devctl(fd, DCMD_SENTINEL_GET_STATS, &t->st, sizeof t->st, NULL);
    if (rc == EOK) {
        rc = devctl(fd, DCMD_SENTINEL_GET_TOPOLOGY, &t->topo, sizeof t->topo, NULL);
    }
    if (rc == EOK) {
        rc = devctl(fd, DCMD_SENTINEL_GET_LATENCY, &t->lat, sizeof t->lat, NULL);
    }
    if (rc == EOK) {
        rc = fetch_alerts(fd, &t->next_seq, tui_log_add, t, &t->dropped);
    }
    return rc;
}

/* Keyboard thread: turns key presses into pulses on our own channel, so the
 * main loop has a single blocking point (MsgReceivePulse). */
static void *key_thread(void *arg)
{
    const int coid = *(const int *)arg;
    for (;;) {
        unsigned char c = 0;
        const ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n <= 0) {
            return NULL;
        }
        (void)MsgSendPulse(coid, SIGEV_PULSE_PRIO_INHERIT, PULSE_CODE_KEY, c);
    }
}

static int cmd_watch(int argc, char *argv[])
{
    tui_t *t = &g_tui;
    t->refresh_ms = 1000;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--refresh") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], 0, 60000, &t->refresh_ms)) {
                fprintf(stderr, "invalid --refresh\n");
                return EXIT_FAILURE;
            }
        }
    }

    const int fd = open_dev(O_RDONLY);
    if (fd == -1) {
        return EXIT_FAILURE;
    }
    if (devctl(fd, DCMD_SENTINEL_GET_STATS, &t->st, sizeof t->st, NULL) != EOK ||
        t->st.abi_version != SENTINEL_ABI_VERSION) {
        fprintf(stderr, "sentinel_cli: ABI mismatch or devctl failure\n");
        close(fd);
        return EXIT_FAILURE;
    }
    /* Show the last few alerts that happened before we started. */
    t->next_seq = (t->st.last_alert_seq > 8u) ? t->st.last_alert_seq - 7u : 1u;

    sub_t sub;
    const int arc = sub_open(&sub, fd);
    t->armed = sub.armed;
    if (sub.chid == -1) {
        fprintf(stderr, "sentinel_cli: cannot create channel: %s\n", strerror(arc));
        close(fd);
        return EXIT_FAILURE;
    }
    if (!sub.armed) {
        fprintf(stderr, "sentinel_cli: alert pulses unavailable (%s), polling\n",
                strerror(arc));
        if (t->refresh_ms == 0) {
            t->refresh_ms = 1000;
        }
    }

    install_signals();
    const bool tty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    if (!isatty(STDOUT_FILENO)) {
        g_color = false;
    }
    if (tty) {
        struct termios raw;
        if (tcgetattr(STDIN_FILENO, &t->saved_tio) == 0) {
            t->tio_saved = true;
            raw = t->saved_tio;
            raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
            raw.c_cc[VMIN] = 1;
            raw.c_cc[VTIME] = 0;
            (void)tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        }
        static int key_coid;
        key_coid = sub.coid;
        pthread_t kt;
        if (pthread_create(&kt, NULL, key_thread, &key_coid) == EOK) {
            (void)pthread_detach(kt);
        }
    }
    atexit(tui_restore);
    if (g_color) {
        /* alt screen, hide cursor, no autowrap: lines wider than the pane
         * are clipped instead of wrapping and breaking the table layout */
        const char *s = "\033[?1049h\033[?25l\033[?7l\033[2J";
        const ssize_t w = write(STDOUT_FILENO, s, strlen(s));
        (void)w;
    }

    int exit_code = EXIT_SUCCESS;
    while (!g_stop) {
        const int rc = tui_fetch(fd, t);
        if (rc != EOK) {
            tui_restore();
            fprintf(stderr, "sentinel_cli: lost /dev/sentinel: %s\n", strerror(rc));
            exit_code = EXIT_FAILURE;
            break;
        }
        tui_render(t);

        struct _pulse p;
        const int wrc = sub_wait(&sub, t->refresh_ms, &p);
        if (wrc == EOK) {
            if (p.code == PULSE_CODE_KEY) {
                const int key = p.value.sival_int;
                if (key == 'q' || key == 'Q') {
                    break;
                }
                if (key == 'c' || key == 'C') {
                    t->log_n = 0;
                    t->log_head = 0;
                    t->dropped = 0;
                }
            } else if (p.code == SENTINEL_PULSE_CODE_ALERT) {
                t->pulses++;
            }
        } else if (wrc != ETIMEDOUT && wrc != EINTR) {
            tui_restore();
            fprintf(stderr, "sentinel_cli: MsgReceivePulse: %s\n", strerror(wrc));
            exit_code = EXIT_FAILURE;
            break;
        }
    }

    tui_restore();
    sub_close(&sub);
    close(fd);
    return exit_code;
}

/* ------------------------------------------------------------------------ */
/* status / alerts / cmd / inject                                           */
/* ------------------------------------------------------------------------ */

static int dump_device(void)
{
    const int fd = open_dev(O_RDONLY);
    if (fd == -1) {
        return -1;
    }
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        const ssize_t w = write(STDOUT_FILENO, buf, (size_t)n);
        (void)w;
    }
    close(fd);
    return (n < 0) ? -1 : 0;
}

static bool send_command(const char *text)
{
    const int fd = open_dev(O_WRONLY);
    if (fd == -1) {
        return false;
    }
    const size_t len = strlen(text);
    const ssize_t w = write(fd, text, len);
    const int err = errno;
    close(fd);
    if (w != (ssize_t)len) {
        fprintf(stderr, "sentinel_cli: command rejected: %s\n", strerror(err));
        return false;
    }
    return true;
}

static int cmd_status(int argc, char *argv[])
{
    const bool json = (argc > 0 && strcmp(argv[0], "--json") == 0);
    if (json && !send_command("format json\n")) {
        return EXIT_FAILURE;
    }
    const int rc = dump_device();
    if (json) {
        (void)send_command("format text\n");
    }
    return (rc == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void print_alert(const sentinel_alert_t *a, void *ctx)
{
    (void)ctx;
    char line[320];
    (void)alert_line(line, sizeof line, a);
    printf("#%-5" PRIu32 " %s\n", a->seq, line);
}

static int cmd_alerts(int argc, char *argv[])
{
    const bool follow = (argc > 0 && strcmp(argv[0], "--follow") == 0);
    g_color = isatty(STDOUT_FILENO);
    const int fd = open_dev(O_RDONLY);
    if (fd == -1) {
        return EXIT_FAILURE;
    }
    uint32_t next = 1, dropped = 0;
    sub_t sub;
    bool have_sub = false;
    if (follow) {
        install_signals();
        const int rc = sub_open(&sub, fd);
        have_sub = (sub.chid != -1);
        if (!sub.armed) {
            fprintf(stderr, "sentinel_cli: pulses unavailable (%s), polling 1 s\n",
                    strerror(rc));
        }
    }
    int rc = fetch_alerts(fd, &next, print_alert, NULL, &dropped);
    fflush(stdout);
    while (follow && have_sub && rc == EOK && !g_stop) {
        struct _pulse p;
        const int wrc = sub_wait(&sub, sub.armed ? 0u : 1000u, &p);
        if (wrc != EOK && wrc != ETIMEDOUT) {
            break;
        }
        rc = fetch_alerts(fd, &next, print_alert, NULL, &dropped);
        fflush(stdout);
    }
    if (dropped != 0) {
        fprintf(stderr, "(%" PRIu32 " older alerts were overwritten in the ring)\n", dropped);
    }
    if (have_sub) {
        sub_close(&sub);
    }
    close(fd);
    return (rc == EOK) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int cmd_cmd(int argc, char *argv[])
{
    if (argc == 0) {
        fprintf(stderr, "usage: sentinel_cli cmd <watch|unwatch|poll|stall|format|all|reset> ...\n");
        return EXIT_FAILURE;
    }
    char text[512];
    size_t off = 0;
    for (int i = 0; i < argc; i++) {
        const int n = snprintf(text + off, sizeof text - off, "%s%s",
                               i == 0 ? "" : " ", argv[i]);
        if (n < 0 || (size_t)n >= sizeof text - off - 1u) {
            fprintf(stderr, "command too long\n");
            return EXIT_FAILURE;
        }
        off += (size_t)n;
    }
    text[off++] = '\n';
    text[off] = '\0';
    if (!send_command(text)) {
        return EXIT_FAILURE;
    }
    printf("ok: %s", text);
    return EXIT_SUCCESS;
}

static int cmd_inject(int argc, char *argv[])
{
    sentinel_fault_t f;
    memset(&f, 0, sizeof f);
    if (argc >= 2 && strcmp(argv[0], "delay") == 0 &&
        parse_u32(argv[1], 1, 60000, &f.param_ms)) {
        f.type = SENTINEL_FAULT_DELAY_REPLY;
    } else if (argc >= 1 && strcmp(argv[0], "alert") == 0) {
        f.type = SENTINEL_FAULT_SYNTHETIC_ALERT;
        uint32_t pid = 0;
        if (argc >= 2 && !parse_u32(argv[1], 1, INT32_MAX, &pid)) {
            fprintf(stderr, "invalid pid\n");
            return EXIT_FAILURE;
        }
        f.target_pid = (int32_t)pid;
    } else {
        fprintf(stderr, "usage: sentinel_cli inject delay <ms> | inject alert [pid]\n");
        return EXIT_FAILURE;
    }

    const int fd = open_dev(O_RDWR);
    if (fd == -1) {
        return EXIT_FAILURE;
    }
    if (f.type == SENTINEL_FAULT_DELAY_REPLY) {
        printf("pid %d: devctl(INJECT_FAULT, DELAY_REPLY %" PRIu32 " ms) - this thread "
               "is now REPLY-blocked on sentinel_resmgr...\n", (int)getpid(), f.param_ms);
        fflush(stdout);
    }
    const uint64_t t0 = sentinel_monotonic_ns();
    const int rc = devctl(fd, DCMD_SENTINEL_INJECT_FAULT, &f, sizeof f, NULL);
    const uint64_t dt = sentinel_monotonic_ns() - t0;
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "sentinel_cli: INJECT_FAULT failed: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }
    printf("devctl returned EOK after %" PRIu64 ".%03" PRIu64 " ms\n",
           dt / 1000000u, (dt / 1000u) % 1000u);
    return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* selftest                                                                 */
/* ------------------------------------------------------------------------ */

typedef struct selftest_ctx {
    pid_t    me;
    uint64_t block_start_ns;
    bool     stall;
    bool     recovered;
    bool     injected;
    uint64_t stall_after_ns;
} selftest_ctx_t;

static void selftest_cb(const sentinel_alert_t *a, void *p)
{
    selftest_ctx_t *c = p;
    if (a->type == SENTINEL_ALERT_INJECTED && a->client_pid == (int32_t)c->me) {
        c->injected = true;
    }
    if (a->client_pid != (int32_t)c->me) {
        return;
    }
    if (a->type == SENTINEL_ALERT_STALL_REPLY && !c->stall) {
        c->stall = true;
        c->stall_after_ns = (a->timestamp_ns > c->block_start_ns)
                          ? a->timestamp_ns - c->block_start_ns : 0;
    }
    if (a->type == SENTINEL_ALERT_RECOVERED) {
        c->recovered = true;
    }
}

static int check(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static int check(bool ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("  [%s%s%s] ", ok ? GREEN : RED, ok ? "PASS" : "FAIL", RESET);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int cmd_selftest(void)
{
    const uint32_t stall_ms = 300, delay_ms = 1500;
    g_color = isatty(STDOUT_FILENO);
    int failures = 0;
    selftest_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.me = getpid();

    printf("QNX-Sentinel self-test (pid %d)\n", (int)ctx.me);
    const int fd = open_dev(O_RDWR);
    if (fd == -1) {
        return EXIT_FAILURE;
    }

    /* 1. ABI */
    sentinel_stats_t st;
    int rc = devctl(fd, DCMD_SENTINEL_GET_STATS, &st, sizeof st, NULL);
    failures += check(rc == EOK && st.abi_version == SENTINEL_ABI_VERSION,
                      "GET_STATS: ABI %" PRIu32 ", %" PRIu64 " scans, poll %" PRIu32 " ms",
                      st.abi_version, st.scans, st.poll_ms);
    if (rc != EOK) {
        close(fd);
        return EXIT_FAILURE;
    }
    uint32_t next = st.last_alert_seq + 1u;

    /* 2. Registered pulse delivery */
    sub_t sub;
    const int arc = sub_open(&sub, fd);
    failures += check(arc == EOK, "MsgRegisterEvent + DCMD_SENTINEL_ARM_EVENT (%s)",
                      strerror(arc));
    sentinel_fault_t f;
    memset(&f, 0, sizeof f);
    f.type = SENTINEL_FAULT_SYNTHETIC_ALERT;
    rc = devctl(fd, DCMD_SENTINEL_INJECT_FAULT, &f, sizeof f, NULL);
    struct _pulse p;
    memset(&p, 0, sizeof p);
    const int prc = sub.armed ? sub_wait(&sub, 1000, &p) : ETIMEDOUT;
    failures += check(rc == EOK && prc == EOK && p.code == SENTINEL_PULSE_CODE_ALERT,
                      "synthetic alert delivered as a pulse via MsgDeliverEvent");

    /* 3. Real REPLY-blocked thread detected */
    char text[96];
    (void)snprintf(text, sizeof text, "watch %d stall=%" PRIu32 "\n", (int)ctx.me, stall_ms);
    const bool watched = send_command(text);
    failures += check(watched, "watch own pid %d with stall=%" PRIu32 " ms",
                      (int)ctx.me, stall_ms);

    memset(&f, 0, sizeof f);
    f.type = SENTINEL_FAULT_DELAY_REPLY;
    f.param_ms = delay_ms;
    printf("  ...  blocking in devctl(DELAY_REPLY %" PRIu32 " ms): genuine REPLY state\n",
           delay_ms);
    fflush(stdout);
    ctx.block_start_ns = sentinel_monotonic_ns();
    rc = devctl(fd, DCMD_SENTINEL_INJECT_FAULT, &f, sizeof f, NULL);
    const uint64_t held = sentinel_monotonic_ns() - ctx.block_start_ns;
    failures += check(rc == EOK && held >= (uint64_t)delay_ms * 1000000u,
                      "deferred MsgReply released after %" PRIu64 " ms (>= %" PRIu32 ")",
                      held / 1000000u, delay_ms);

    sleep_ms(st.poll_ms * 3u + 100u);
    rc = fetch_alerts(fd, &next, selftest_cb, &ctx, NULL);
    const uint64_t limit_ns = (uint64_t)(stall_ms + st.poll_ms * 2u) * 1000000u;
    failures += check(rc == EOK && ctx.stall && ctx.stall_after_ns <= limit_ns,
                      "STALL_REPLY raised %" PRIu64 " ms after blocking (bound: stall %"
                      PRIu32 " + 2 x poll %" PRIu32 ")",
                      ctx.stall_after_ns / 1000000u, stall_ms, st.poll_ms);
    failures += check(ctx.recovered, "RECOVERED raised once the reply was released");
    failures += check(ctx.injected, "synthetic alert recorded in the alert ring");

    if (watched) {
        (void)snprintf(text, sizeof text, "unwatch %d\n", (int)ctx.me);
        (void)send_command(text);
    }
    sub_close(&sub);
    close(fd);

    printf("%s%s: %d failure(s)%s\n", failures == 0 ? GREEN : RED,
           failures == 0 ? "SELFTEST PASSED" : "SELFTEST FAILED", failures, RESET);
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* ------------------------------------------------------------------------ */
/* gen-secpol                                                               */
/* ------------------------------------------------------------------------ */

typedef struct sp_rule {
    char     client[SENTINEL_NAME_MAX + 8];
    char     server[SENTINEL_NAME_MAX + 8];
    char     client_name[SENTINEL_NAME_MAX];
    char     server_name[SENTINEL_NAME_MAX];
    uint64_t samples, send, reply, max_ns;
    uint32_t edges;
} sp_rule_t;

/* Process basename -> secpol type identifier: [a-z0-9_], "_t" suffix. */
static void type_name(const char *proc, char *out, size_t outsz)
{
    size_t o = 0;
    if (!isalpha((unsigned char)proc[0]) && o + 2u < outsz) {
        out[o++] = 'p';
        out[o++] = '_';
    }
    for (const char *s = proc; *s != '\0' && o + 3u < outsz; s++) {
        const unsigned char c = (unsigned char)*s;
        out[o++] = isalnum(c) ? (char)tolower(c) : '_';
    }
    out[o++] = '_';
    out[o++] = 't';
    out[o] = '\0';
}

static bool is_kernel(const sentinel_edge_t *e)
{
    return e->server_pid == 1 || strncmp(e->server_name, "procnto", 7) == 0;
}

static int cmd_gen_secpol(int argc, char *argv[])
{
    const char *path = SECPOL_DEFAULT;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            path = argv[++i];
        }
    }

    const int fd = open_dev(O_RDONLY);
    if (fd == -1) {
        return EXIT_FAILURE;
    }
    static sentinel_topology_t topo;
    const int rc = devctl(fd, DCMD_SENTINEL_GET_TOPOLOGY, &topo, sizeof topo, NULL);
    close(fd);
    if (rc != EOK) {
        fprintf(stderr, "sentinel_cli: GET_TOPOLOGY failed: %s\n", strerror(rc));
        return EXIT_FAILURE;
    }
    if (topo.count == 0) {
        fprintf(stderr, "sentinel_cli: no IPC observed yet. Run the workload, enable\n"
                        "  'sentinel_cli cmd all on' or watch processes, then retry.\n");
        return EXIT_FAILURE;
    }

    /* Merge edges into unique (client type, server type) rules. */
    static sp_rule_t rules[SENTINEL_MAX_EDGES];
    uint32_t nrules = 0, kernel_edges = 0;
    for (uint32_t i = 0; i < topo.count && i < SENTINEL_MAX_EDGES; i++) {
        const sentinel_edge_t *e = &topo.edges[i];
        if (is_kernel(e)) {
            kernel_edges++;
            continue;
        }
        char ct[SENTINEL_NAME_MAX + 8], stt[SENTINEL_NAME_MAX + 8];
        type_name(e->client_name, ct, sizeof ct);
        type_name(e->server_name, stt, sizeof stt);
        sp_rule_t *r = NULL;
        for (uint32_t k = 0; k < nrules; k++) {
            if (strcmp(rules[k].client, ct) == 0 && strcmp(rules[k].server, stt) == 0) {
                r = &rules[k];
                break;
            }
        }
        if (r == NULL) {
            r = &rules[nrules++];
            memset(r, 0, sizeof *r);
            memcpy(r->client, ct, sizeof r->client);
            memcpy(r->server, stt, sizeof r->server);
            memcpy(r->client_name, e->client_name, sizeof r->client_name);
            memcpy(r->server_name, e->server_name, sizeof r->server_name);
        }
        r->samples += e->samples;
        r->send += e->send_samples;
        r->reply += e->reply_samples;
        if (e->max_blocked_ns > r->max_ns) {
            r->max_ns = e->max_blocked_ns;
        }
        r->edges++;
    }

    FILE *out = (strcmp(path, "-") == 0) ? stdout : fopen(path, "w");
    if (out == NULL) {
        fprintf(stderr, "sentinel_cli: cannot write %s: %s\n", path, strerror(errno));
        return EXIT_FAILURE;
    }

    char when[64];
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    (void)strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);

    fprintf(out,
        "# =====================================================================\n"
        "# QNX-Sentinel %s - generated QNX 8.0 security policy BASELINE\n"
        "# Generated : %s from %s\n"
        "# Evidence  : %" PRIu32 " observed IPC edges -> %" PRIu32 " channel rules"
        " (%" PRIu32 " edges to procnto omitted)\n"
        "#\n"
        "# This file describes the IPC that was OBSERVED while sampling. It is a\n"
        "# least-privilege starting point, not a proof of correctness: review every\n"
        "# rule, exercise all operating modes (start-up, fault paths, shutdown)\n"
        "# before freezing it, then compile and load it as described in the QNX\n"
        "# 8.0 'Security policies' guide (secpolcompile / secpolpush).\n"
        "# =====================================================================\n\n",
        SENTINEL_VERSION_STR, when, SENTINEL_DEV_PATH, topo.count, nrules, kernel_edges);

    /* Types: one per distinct process name. */
    fprintf(out, "# ---- types (one per observed service) ------------------------------\n");
    for (uint32_t i = 0; i < nrules; i++) {
        for (int side = 0; side < 2; side++) {
            const char *tn = side == 0 ? rules[i].client : rules[i].server;
            bool seen = false;
            for (uint32_t k = 0; k < i && !seen; k++) {
                seen = strcmp(rules[k].client, tn) == 0 || strcmp(rules[k].server, tn) == 0;
            }
            if (side == 1 && strcmp(rules[i].client, tn) == 0) {
                seen = true;
            }
            if (!seen) {
                fprintf(out, "type %s;\n", tn);
            }
        }
    }

    fprintf(out, "\n# ---- channel connections actually used ----------------------------\n");
    for (uint32_t i = 0; i < nrules; i++) {
        const sp_rule_t *r = &rules[i];
        fprintf(out,
            "# %s -> %s : %" PRIu64 " samples (SEND %" PRIu64 ", REPLY %" PRIu64
            "), max block %" PRIu64 " ms, %" PRIu32 " edge(s)\n"
            "allow %s %s:channel connect;\n",
            r->client_name, r->server_name, r->samples, r->send, r->reply,
            r->max_ns / 1000000u, r->edges, r->client, r->server);
    }

    fprintf(out,
        "\n# ---- dropping root: per-service checklist ---------------------------\n"
        "# Sentinel observes IPC, not the abilities a process exercises. For each\n"
        "# type above, list the abilities it really needs (e.g. channel/pathspace/\n"
        "# priority abilities) as found with the QNX ability-auditing tools, and\n"
        "# start the service in its type instead of as an unconfined root process:\n");
    for (uint32_t i = 0; i < nrules; i++) {
        for (int side = 0; side < 2; side++) {
            const char *tn = side == 0 ? rules[i].client : rules[i].server;
            const char *pn = side == 0 ? rules[i].client_name : rules[i].server_name;
            bool seen = false;
            for (uint32_t k = 0; k < i && !seen; k++) {
                seen = strcmp(rules[k].client, tn) == 0 || strcmp(rules[k].server, tn) == 0;
            }
            if (side == 1 && strcmp(rules[i].client, tn) == 0) {
                seen = true;
            }
            if (!seen) {
                fprintf(out, "#   %-20s -> launch with type %s (e.g. on -T %s %s)\n",
                        pn, tn, tn, pn);
            }
        }
    }

    if (out != stdout) {
        fclose(out);
        printf("wrote %s: %" PRIu32 " channel rule(s) from %" PRIu32 " observed edge(s)\n",
               path, nrules, topo.count);
    }
    return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* main                                                                     */
/* ------------------------------------------------------------------------ */

static void usage(void)
{
    fprintf(stderr,
        "QNX-Sentinel %s CLI\n"
        "usage: sentinel_cli [watch] [--refresh MS] [--no-color]  live dashboard\n"
        "       sentinel_cli status [--json]                       one-shot report\n"
        "       sentinel_cli alerts [--follow]                     alert log\n"
        "       sentinel_cli gen-secpol [-o FILE|-]                export .secpol baseline\n"
        "       sentinel_cli inject delay MS | inject alert [PID]  fault injection (root)\n"
        "       sentinel_cli selftest                              end-to-end test (root)\n"
        "       sentinel_cli cmd WORDS...                          raw command, e.g.\n"
        "            sentinel_cli cmd watch name=sensor_hub action=kill stall=800\n",
        SENTINEL_VERSION_STR);
}

int main(int argc, char *argv[])
{
    if (sentinel_inspector_init() != 0) {
        fprintf(stderr, "sentinel_cli: init failed: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }

    /* Strip global flags. */
    int n = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-color") == 0) {
            g_color = false;
        } else {
            argv[++n] = argv[i];
        }
    }
    argc = n + 1;
    if (!isatty(STDOUT_FILENO)) {
        g_color = false;
    }

    const char *verb = (argc > 1) ? argv[1] : "watch";
    char **rest = (argc > 1) ? &argv[2] : &argv[1];
    const int nrest = (argc > 1) ? argc - 2 : 0;

    if (verb[0] == '-') {                 /* "sentinel_cli --refresh 0" */
        if (strcmp(verb, "-h") == 0 || strcmp(verb, "--help") == 0) {
            usage();
            return EXIT_SUCCESS;
        }
        return cmd_watch(argc - 1, &argv[1]);
    }
    if (strcmp(verb, "watch") == 0)      return cmd_watch(nrest, rest);
    if (strcmp(verb, "status") == 0)     return cmd_status(nrest, rest);
    if (strcmp(verb, "alerts") == 0)     return cmd_alerts(nrest, rest);
    if (strcmp(verb, "gen-secpol") == 0) return cmd_gen_secpol(nrest, rest);
    if (strcmp(verb, "inject") == 0)     return cmd_inject(nrest, rest);
    if (strcmp(verb, "selftest") == 0)   return cmd_selftest();
    if (strcmp(verb, "cmd") == 0)        return cmd_cmd(nrest, rest);
    usage();
    return EXIT_FAILURE;
}
