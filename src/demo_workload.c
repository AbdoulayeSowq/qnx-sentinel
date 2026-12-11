/*
 * QNX-Sentinel - src/demo_workload.c
 *
 * Multi-process native-IPC test bench (robotics / ADAS flavoured) used to
 * demonstrate, live under QEMU, that QNX-Sentinel detects and recovers a
 * deterministic IPC failure in less than 3 seconds.
 *
 * One binary, several roles. The supervisor copies its own executable to
 * <workdir>/<role> and posix_spawn()s the copies, so every process carries
 * a real, distinct name in /proc/<pid>/exefile - which is what Sentinel's
 * "watch name=..." rules match on.
 *
 *   demo_workload (supervisor)
 *     ├── sensor_hub      ChannelCreate() server publishing synthetic
 *     │                   IMU + LiDAR frames (MsgReceive/MsgReply)
 *     ├── control_loop×N  SCHED_FIFO clients: ConnectAttach() + MsgSend()
 *     │                   at a fixed rate, round trip timed with
 *     │                   ClockCycles(), batched to /dev/sentinel through
 *     │                   DCMD_SENTINEL_REPORT_LATENCY
 *     ├── maintenance_task (prio-inv) low-priority heavy request
 *     └── cpu_hog          (prio-inv) medium-priority CPU load on every CPU
 *
 * Scenarios:
 *   --normal              nominal operation, latency min/avg/p99/max (us)
 *   --simulate-hang       after --hang-after ms, sensor_hub keeps calling
 *                         MsgReceive() but never MsgReply(): every client
 *                         becomes REPLY-blocked. Sentinel (action=kill)
 *                         kills the hub, the supervisor restarts it, the
 *                         clients reconnect and log the outage duration.
 *   --simulate-prio-inv   sensor_hub runs with _NTO_CHF_FIXED_PRIORITY at
 *                         prio 8 (no priority inheritance). A prio-8 heavy
 *                         request occupies it while a prio-9 CPU hog starves
 *                         it; the prio-20 control loop stays SEND-blocked
 *                         behind work it cannot preempt -> PRIO_INVERSION.
 *
 * The rendezvous between server and clients is explicit: sensor_hub
 * publishes "<pid> <chid>" in <workdir>/sensor_hub.addr (atomic rename);
 * clients ConnectAttach(0, pid, chid, _NTO_SIDE_CHANNEL, 0).
 *
 * Shutdown: SIGINT/SIGTERM -> SIGTERM to every child, SIGKILL after 1 s,
 * every child reaped with waitpid(); no zombie is left behind.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 The QNX-Sentinel Authors
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/syspage.h>
#include <sys/wait.h>
#include <devctl.h>

#include "sentinel.h"

extern char **environ;

/* ------------------------------------------------------------------------ */
/* Constants                                                                */
/* ------------------------------------------------------------------------ */

#define DEMO_WORKDIR_DEFAULT "/tmp/sentinel-demo"
#define ROLE_HUB             "sensor_hub"
#define ROLE_CONTROL         "control_loop"
#define ROLE_MAINT           "maintenance_task"
#define ROLE_HOG             "cpu_hog"

/* Private message types live above the range reserved for I/O messages. */
#define DEMO_MSG_GET_FRAME   ((uint16_t)(_IO_MAX + 0x101))
#define DEMO_MSG_HEAVY       ((uint16_t)(_IO_MAX + 0x102))

#define MAX_CHILDREN         16
#define MAX_CLIENTS          8
#define LIDAR_BEAMS          64
#define WINDOW_MAX           4096u
#define OUTAGE_LOG_NS        500000000ull   /* log gaps longer than 500 ms */

#define PRIO_CONTROL         20
#define PRIO_HUB_NORMAL      10
#define PRIO_HUB_FIXED       8
#define PRIO_HOG             9
#define PRIO_MAINT           8

typedef enum { MODE_NORMAL, MODE_HANG, MODE_PRIO_INV } demo_mode_t;

/* ------------------------------------------------------------------------ */
/* Wire format                                                              */
/* ------------------------------------------------------------------------ */

typedef struct demo_req {
    uint16_t type;
    uint16_t reserved;
    uint32_t seq;
    uint32_t param_ms;          /* DEMO_MSG_HEAVY: CPU work requested */
    uint32_t pad;
} demo_req_t;

typedef struct demo_imu {
    int32_t ax_mg, ay_mg, az_mg;        /* milli-g      */
    int32_t gx_mdps, gy_mdps, gz_mdps;  /* milli-deg/s  */
} demo_imu_t;

typedef struct demo_frame {
    uint32_t   seq;
    uint32_t   frame_id;
    uint64_t   hub_ns;                  /* CLOCK_MONOTONIC at reply time */
    demo_imu_t imu;
    uint16_t   lidar_mm[LIDAR_BEAMS];
} demo_frame_t;

typedef union demo_msg {
    uint16_t      type;
    demo_req_t    req;
    struct _pulse pulse;
} demo_msg_t;

/* ------------------------------------------------------------------------ */
/* Common helpers                                                           */
/* ------------------------------------------------------------------------ */

static uint64_t     g_t0_ns;                         /* shared timeline origin */
static const char  *g_role = "demo_workload";
static uint32_t     g_id;
static char         g_workdir[PATH_MAX] = DEMO_WORKDIR_DEFAULT;
static volatile sig_atomic_t g_stop;

static void dlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* One write() per line so that lines from concurrent processes never mix. */
static void dlog(const char *fmt, ...)
{
    char msg[256];
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    const uint64_t now = sentinel_monotonic_ns();
    const uint64_t t = (now > g_t0_ns) ? now - g_t0_ns : 0;
    char tag[32];
    if (g_id != 0) {
        (void)snprintf(tag, sizeof tag, "%s#%" PRIu32, g_role, g_id);
    } else {
        (void)snprintf(tag, sizeof tag, "%s", g_role);
    }
    const int n = snprintf(line, sizeof line, "[T+%4" PRIu64 ".%03" PRIu64 "] %-16s %s\n",
                           t / 1000000000u, (t / 1000000u) % 1000u, tag, msg);
    if (n > 0) {
        const size_t len = ((size_t)n < sizeof line) ? (size_t)n : sizeof line - 1u;
        const ssize_t w = write(STDOUT_FILENO, line, len);
        (void)w;                         /* best effort: stdout may be closed */
    }
}

static void fmt_into(char *dst, size_t dstsz, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void fmt_into(char *dst, size_t dstsz, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(dst, dstsz, fmt, ap);
    va_end(ap);
}

static void sleep_ms(uint32_t ms)
{
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR && !g_stop) {
    }
}

static void busy_for_ms(uint32_t ms)
{
    const uint64_t end = sentinel_monotonic_ns() + (uint64_t)ms * 1000000u;
    volatile uint64_t sink = 0;
    while (sentinel_monotonic_ns() < end) {
        for (uint32_t i = 0; i < 20000u; i++) {
            sink += i;
        }
    }
    (void)sink;
}

static int set_fifo(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != EOK) {
        dlog("warning: cannot set SCHED_FIFO %d: %s", prio, strerror(rc));
    }
    return rc;
}

static int current_prio(void)
{
    struct sched_param sp;
    int policy = 0;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) != EOK) {
        return -1;
    }
    return sp.sched_priority;
}

static void on_stop_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* SA_RESTART deliberately not set: blocking calls return EINTR. */
static void install_stop_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
}

/* --- tiny "--key value" argument helpers -------------------------------- */

static const char *arg_str(int argc, char *argv[], const char *key)
{
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], key) == 0) {
            return argv[i + 1];
        }
    }
    return NULL;
}

static bool arg_flag(int argc, char *argv[], const char *key)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], key) == 0) {
            return true;
        }
    }
    return false;
}

static bool parse_u64(const char *s, uint64_t *out)
{
    if (s == NULL || s[0] < '0' || s[0] > '9') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    const unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0') {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

/* Returns `def` when absent; exits with a message when present but invalid. */
static uint32_t arg_u32(int argc, char *argv[], const char *key, uint32_t def,
                        uint32_t lo, uint32_t hi)
{
    const char *s = arg_str(argc, argv, key);
    if (s == NULL) {
        return def;
    }
    uint64_t v = 0;
    if (!parse_u64(s, &v) || v < lo || v > hi) {
        fprintf(stderr, "%s: invalid value '%s' for %s (expected %" PRIu32
                        "..%" PRIu32 ")\n", g_role, s, key, lo, hi);
        exit(EXIT_FAILURE);
    }
    return (uint32_t)v;
}

/* --- server address rendezvous ------------------------------------------ */

static void addr_path(char *out, size_t outsz)
{
    fmt_into(out, outsz, "%s/%s.addr", g_workdir, ROLE_HUB);
}

static int addr_publish(pid_t pid, int chid)
{
    char path[PATH_MAX];
    char tmp[PATH_MAX];
    char text[64];
    addr_path(path, sizeof path);
    fmt_into(tmp, sizeof tmp, "%s.tmp", path);
    const int len = snprintf(text, sizeof text, "%d %d\n", (int)pid, chid);

    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd == -1) {
        return -1;
    }
    const bool ok = (len > 0) && write(fd, text, (size_t)len) == (ssize_t)len;
    close(fd);
    if (!ok || rename(tmp, path) == -1) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}

static bool addr_read(pid_t *pid, int *chid)
{
    char path[PATH_MAX];
    char text[64];
    addr_path(path, sizeof path);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        return false;
    }
    const ssize_t n = read(fd, text, sizeof text - 1u);
    close(fd);
    if (n <= 0) {
        return false;
    }
    text[n] = '\0';
    int p = 0, c = 0;
    if (sscanf(text, "%d %d", &p, &c) != 2 || p <= 0 || c < 0) {
        return false;
    }
    *pid = (pid_t)p;
    *chid = c;
    return true;
}

/* Connects to the current sensor_hub; retries until it is up or we stop. */
static int hub_connect(pid_t *pid_out)
{
    while (!g_stop) {
        pid_t pid = 0;
        int chid = -1;
        if (addr_read(&pid, &chid)) {
            const int coid = ConnectAttach(0, pid, chid, _NTO_SIDE_CHANNEL, 0);
            if (coid != -1) {
                *pid_out = pid;
                return coid;
            }
        }
        sleep_ms(10);
    }
    return -1;
}

/* ------------------------------------------------------------------------ */
/* Role: sensor_hub                                                         */
/* ------------------------------------------------------------------------ */

static void make_frame(demo_frame_t *f, uint32_t seq, uint32_t frame_id)
{
    memset(f, 0, sizeof *f);
    f->seq = seq;
    f->frame_id = frame_id;
    f->hub_ns = sentinel_monotonic_ns();

    /* Deterministic synthetic motion: integer triangle waves, no libm. */
    const int32_t phase = (int32_t)(frame_id % 200u);
    const int32_t tri = (phase < 100) ? phase : 200 - phase;     /* 0..100 */
    f->imu.ax_mg = tri * 4 - 200;
    f->imu.ay_mg = 50 - tri;
    f->imu.az_mg = 1000 + (tri % 7) - 3;
    f->imu.gx_mdps = (tri - 50) * 30;
    f->imu.gy_mdps = (50 - tri) * 12;
    f->imu.gz_mdps = tri * 5;
    for (uint32_t i = 0; i < LIDAR_BEAMS; i++) {
        f->lidar_mm[i] = (uint16_t)(1500u + ((frame_id * 7u + i * 37u) % 400u));
    }
}

static int run_hub(int argc, char *argv[])
{
    const uint32_t hang_after = arg_u32(argc, argv, "--hang-after", 0, 0, 3600000u);
    const bool fixed = arg_flag(argc, argv, "--fixed-prio");
    const uint32_t prio = arg_u32(argc, argv, "--prio",
                                  fixed ? PRIO_HUB_FIXED : PRIO_HUB_NORMAL, 1, 63);
    (void)set_fifo((int)prio);

    /* _NTO_CHF_FIXED_PRIORITY: the receiving thread keeps its own priority
     * instead of inheriting the sender's (used for the inversion scenario). */
    const int chid = ChannelCreate(fixed ? _NTO_CHF_FIXED_PRIORITY : 0);
    if (chid == -1) {
        dlog("ChannelCreate failed: %s", strerror(errno));
        return EXIT_FAILURE;
    }
    if (addr_publish(getpid(), chid) != 0) {
        dlog("cannot publish address in %s: %s", g_workdir, strerror(errno));
        return EXIT_FAILURE;
    }
    if (hang_after != 0) {
        dlog("online pid %d chid %d prio %" PRIu32 "%s - fault armed: will stop "
             "replying after %" PRIu32 " ms", (int)getpid(), chid, prio,
             fixed ? " FIXED_PRIORITY" : "", hang_after);
    } else {
        dlog("online pid %d chid %d prio %" PRIu32 "%s", (int)getpid(), chid,
             prio, fixed ? " FIXED_PRIORITY (no priority inheritance)" : "");
    }

    const uint64_t start = sentinel_monotonic_ns();
    bool hanging = false;
    uint32_t frame_id = 0;
    demo_msg_t msg;
    struct _msg_info info;

    for (;;) {
        const rcvid_t rcvid = MsgReceive(chid, &msg, sizeof msg, &info);
        if (rcvid == -1) {
            if (errno == EINTR) {
                continue;
            }
            dlog("MsgReceive failed: %s", strerror(errno));
            return EXIT_FAILURE;
        }
        if (rcvid == 0) {
            continue;                    /* pulse: nothing to do */
        }
        if (info.msglen < (ssize_t)sizeof(demo_req_t)) {   /* msglen is signed in QNX 8.0 */
            (void)MsgError(rcvid, EBADMSG);
            continue;
        }

        switch (msg.type) {
        case DEMO_MSG_GET_FRAME: {
            if (hang_after != 0 && !hanging &&
                sentinel_monotonic_ns() - start >= (uint64_t)hang_after * 1000000u) {
                hanging = true;
                dlog("FAULT INJECTED: request from pid %d received, MsgReply() is "
                     "now deliberately skipped (clients will stay REPLY-blocked)",
                     (int)info.pid);
            }
            if (hanging) {
                break;                   /* the bug: never reply */
            }
            demo_frame_t frame;
            make_frame(&frame, msg.req.seq, ++frame_id);
            if (MsgReply(rcvid, EOK, &frame, sizeof frame) == -1) {
                dlog("MsgReply failed: %s", strerror(errno));
            }
            break;
        }
        case DEMO_MSG_HEAVY: {
            const uint32_t ms = (msg.req.param_ms <= 60000u) ? msg.req.param_ms : 60000u;
            dlog("heavy request from pid %d: %" PRIu32 " ms of work at prio %d, "
                 "no thread left in MsgReceive()", (int)info.pid, ms, current_prio());
            const uint64_t t0 = sentinel_monotonic_ns();
            busy_for_ms(ms);
            dlog("heavy request done after %" PRIu64 " ms (wall clock)",
                 (sentinel_monotonic_ns() - t0) / 1000000u);
            (void)MsgReply(rcvid, EOK, NULL, 0);
            break;
        }
        default:
            (void)MsgError(rcvid, ENOSYS);
            break;
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Role: control_loop                                                       */
/* ------------------------------------------------------------------------ */

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a;
    const uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void report_flush(int sfd, sentinel_latency_report_t *rep)
{
    if (sfd != -1 && rep->count != 0) {
        const int rc = devctl(sfd, DCMD_SENTINEL_REPORT_LATENCY, rep, sizeof *rep, NULL);
        if (rc != EOK) {
            dlog("latency report rejected: %s", strerror(rc));
        }
    }
    rep->count = 0;
}

typedef struct lat_window {
    uint64_t v[WINDOW_MAX];
    uint32_t n;
    uint64_t sum;
    uint64_t total;
} lat_window_t;

static void window_print(lat_window_t *w, uint32_t rate)
{
    if (w->n == 0) {
        return;
    }
    qsort(w->v, w->n, sizeof w->v[0], cmp_u64);
    size_t rank = ((size_t)w->n * 99u + 99u) / 100u;
    if (rank == 0) {
        rank = 1;
    }
    const uint64_t mn = w->v[0], mx = w->v[w->n - 1u];
    const uint64_t avg = w->sum / w->n, p99 = w->v[rank - 1u];
    dlog("%4" PRIu32 " msg/%" PRIu32 "Hz  latency us: min %" PRIu64 ".%01" PRIu64
         "  avg %" PRIu64 ".%01" PRIu64 "  p99 %" PRIu64 ".%01" PRIu64
         "  max %" PRIu64 ".%01" PRIu64,
         w->n, rate,
         mn / 1000u, (mn / 100u) % 10u, avg / 1000u, (avg / 100u) % 10u,
         p99 / 1000u, (p99 / 100u) % 10u, mx / 1000u, (mx / 100u) % 10u);
    w->n = 0;
    w->sum = 0;
}

static int run_control(int argc, char *argv[])
{
    static lat_window_t win;
    const uint32_t rate = arg_u32(argc, argv, "--rate", 200, 1, 2000);
    const uint32_t prio = arg_u32(argc, argv, "--prio", PRIO_CONTROL, 1, 63);
    install_stop_handlers();
    (void)set_fifo((int)prio);

    const int sfd = open(SENTINEL_DEV_PATH, O_RDONLY | O_CLOEXEC);
    if (sfd == -1) {
        dlog("%s unavailable (%s): local statistics only", SENTINEL_DEV_PATH,
             strerror(errno));
    }

    pid_t hub_pid = 0;
    int coid = hub_connect(&hub_pid);
    if (coid == -1) {
        return EXIT_SUCCESS;
    }
    dlog("connected to sensor_hub pid %d, %" PRIu32 " Hz at SCHED_FIFO %" PRIu32,
         (int)hub_pid, rate, prio);

    sentinel_latency_report_t rep;
    memset(&rep, 0, sizeof rep);
    rep.server_pid = (int32_t)hub_pid;

    const uint64_t period_ns = 1000000000ull / rate;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    uint64_t last_ok = sentinel_monotonic_ns();
    uint64_t win_start = last_ok;
    uint32_t seq = 0;

    while (!g_stop) {
        demo_req_t req;
        demo_frame_t frame;
        memset(&req, 0, sizeof req);
        req.type = DEMO_MSG_GET_FRAME;
        req.seq = ++seq;

        const uint64_t c0 = ClockCycles();
        const long rc = MsgSend(coid, &req, sizeof req, &frame, sizeof frame);
        const uint64_t c1 = ClockCycles();
        const uint64_t now = sentinel_monotonic_ns();

        if (rc == -1) {
            const int err = errno;
            if (g_stop) {
                break;
            }
            dlog("MsgSend to sensor_hub(%d) failed: %s, %" PRIu64
                 " ms since last frame -> reconnecting",
                 (int)hub_pid, strerror(err), (now - last_ok) / 1000000u);
            report_flush(sfd, &rep);
            (void)ConnectDetach(coid);
            coid = hub_connect(&hub_pid);
            if (coid == -1) {
                break;
            }
            rep.server_pid = (int32_t)hub_pid;
            dlog("reconnected to sensor_hub pid %d", (int)hub_pid);
            clock_gettime(CLOCK_MONOTONIC, &next);
            continue;
        }

        if (now - last_ok > OUTAGE_LOG_NS) {
            dlog("RECOVERED: sensor data flowing again after a %" PRIu64
                 " ms outage", (now - last_ok) / 1000000u);
        }
        last_ok = now;

        const uint64_t ns = sentinel_cycles_to_ns(c1 - c0);
        if (win.n < WINDOW_MAX) {
            win.v[win.n++] = ns;
            win.sum += ns;
        }
        win.total++;
        rep.ns[rep.count++] = ns;
        if (rep.count == SENTINEL_LAT_BATCH) {
            report_flush(sfd, &rep);
        }
        if (now - win_start >= 1000000000ull) {
            window_print(&win, rate);
            win_start = now;
        }

        /* Fixed-rate loop on absolute deadlines; skip missed periods. */
        next.tv_nsec += (long)period_ns;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        struct timespec cur;
        clock_gettime(CLOCK_MONOTONIC, &cur);
        if (cur.tv_sec > next.tv_sec ||
            (cur.tv_sec == next.tv_sec && cur.tv_nsec > next.tv_nsec)) {
            next = cur;
        }
        (void)clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }

    report_flush(sfd, &rep);
    window_print(&win, rate);
    dlog("stopping after %" PRIu64 " round trips", win.total);
    (void)ConnectDetach(coid);
    if (sfd != -1) {
        close(sfd);
    }
    return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Role: maintenance_task (low-priority heavy request)                      */
/* ------------------------------------------------------------------------ */

static int run_maint(int argc, char *argv[])
{
    const uint32_t prio = arg_u32(argc, argv, "--prio", PRIO_MAINT, 1, 63);
    const uint32_t ms = arg_u32(argc, argv, "--work-ms", 3000, 1, 60000);
    install_stop_handlers();
    (void)set_fifo((int)prio);

    pid_t hub_pid = 0;
    const int coid = hub_connect(&hub_pid);
    if (coid == -1) {
        return EXIT_SUCCESS;
    }
    demo_req_t req;
    memset(&req, 0, sizeof req);
    req.type = DEMO_MSG_HEAVY;
    req.param_ms = ms;
    dlog("prio %" PRIu32 ": asking sensor_hub(%d) for %" PRIu32 " ms of recalibration",
         prio, (int)hub_pid, ms);
    const uint64_t t0 = sentinel_monotonic_ns();
    if (MsgSend(coid, &req, sizeof req, NULL, 0) == -1) {
        dlog("MsgSend failed: %s", strerror(errno));
    } else {
        dlog("recalibration done after %" PRIu64 " ms",
             (sentinel_monotonic_ns() - t0) / 1000000u);
    }
    (void)ConnectDetach(coid);
    return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Role: cpu_hog (medium-priority load on every CPU)                        */
/* ------------------------------------------------------------------------ */

typedef struct hog_arg {
    int      prio;
    uint32_t ms;
} hog_arg_t;

static void *hog_thread(void *p)
{
    const hog_arg_t *a = p;
    (void)set_fifo(a->prio);
    busy_for_ms(a->ms);
    return NULL;
}

static int run_hog(int argc, char *argv[])
{
    static hog_arg_t arg;
    arg.prio = (int)arg_u32(argc, argv, "--prio", PRIO_HOG, 1, 63);
    arg.ms = arg_u32(argc, argv, "--ms", 4000, 1, 30000);
    install_stop_handlers();

    uint32_t ncpu = _syspage_ptr->num_cpu;
    if (ncpu == 0 || ncpu > 64) {
        ncpu = 1;
    }
    dlog("burning %" PRIu32 " CPU(s) at SCHED_FIFO %d for %" PRIu32 " ms",
         ncpu, arg.prio, arg.ms);

    pthread_t tids[64];
    uint32_t started = 0;
    for (uint32_t i = 1; i < ncpu; i++) {
        if (pthread_create(&tids[started], NULL, hog_thread, &arg) == EOK) {
            started++;
        }
    }
    (void)hog_thread(&arg);
    for (uint32_t i = 0; i < started; i++) {
        (void)pthread_join(tids[i], NULL);
    }
    dlog("CPU load released");
    return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Supervisor                                                               */
/* ------------------------------------------------------------------------ */

typedef struct child {
    pid_t       pid;
    const char *role;
    uint32_t    id;
    bool        alive;
} child_t;

static child_t     g_children[MAX_CHILDREN];
static demo_mode_t g_mode = MODE_NORMAL;
static bool        g_stopping;
static uint32_t    g_hub_restarts;
static uint32_t    g_rate = 200;
static uint32_t    g_hang_after = 2000;
static char        g_t0_str[32];

static child_t *child_slot(void)
{
    for (int i = 0; i < MAX_CHILDREN; i++) {
        if (!g_children[i].alive) {
            return &g_children[i];
        }
    }
    return NULL;
}

static child_t *child_find(pid_t pid)
{
    for (int i = 0; i < MAX_CHILDREN; i++) {
        if (g_children[i].alive && g_children[i].pid == pid) {
            return &g_children[i];
        }
    }
    return NULL;
}

static uint32_t children_alive(void)
{
    uint32_t n = 0;
    for (int i = 0; i < MAX_CHILDREN; i++) {
        n += g_children[i].alive ? 1u : 0u;
    }
    return n;
}

/* Copies this executable to <workdir>/<role> (atomic rename). */
static int install_role_binary(const char *self, const char *role)
{
    static char buf[65536];
    char dst[PATH_MAX];
    char tmp[PATH_MAX];
    fmt_into(dst, sizeof dst, "%s/%s", g_workdir, role);
    fmt_into(tmp, sizeof tmp, "%s.tmp", dst);

    const int in = open(self, O_RDONLY | O_CLOEXEC);
    if (in == -1) {
        return -1;
    }
    const int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    if (out == -1) {
        close(in);
        return -1;
    }
    int rc = 0;
    for (;;) {
        const ssize_t n = read(in, buf, sizeof buf);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -1;
            break;
        }
        for (ssize_t off = 0; off < n;) {
            const ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc != 0) {
            break;
        }
    }
    close(in);
    if (close(out) == -1) {
        rc = -1;
    }
    if (rc == 0 && (chmod(tmp, 0755) == -1 || rename(tmp, dst) == -1)) {
        rc = -1;
    }
    if (rc != 0) {
        (void)unlink(tmp);
    }
    return rc;
}

static int self_path(char *out, size_t outsz, const char *argv0)
{
    const int fd = open("/proc/self/exefile", O_RDONLY | O_CLOEXEC);
    if (fd != -1) {
        const ssize_t n = read(fd, out, outsz - 1u);
        close(fd);
        if (n > 0) {
            out[n] = '\0';
            char *nl = strchr(out, '\n');
            if (nl != NULL) {
                *nl = '\0';
            }
            return 0;
        }
    }
    if (argv0 != NULL && strchr(argv0, '/') != NULL) {
        fmt_into(out, outsz, "%s", argv0);
        return 0;
    }
    return -1;
}

/* posix_spawn() <workdir>/<role> in its own process group (so a terminal
 * Ctrl-C reaches only the supervisor, which then shuts down in order). */
static pid_t spawn_role(const char *role, uint32_t id, char *extra[])
{
    char path[PATH_MAX];
    char idstr[16];
    fmt_into(path, sizeof path, "%s/%s", g_workdir, role);
    fmt_into(idstr, sizeof idstr, "%" PRIu32, id);

    char *argv[24];
    int argc = 0;
    argv[argc++] = (char *)(uintptr_t)role;
    argv[argc++] = "--t0";
    argv[argc++] = g_t0_str;
    argv[argc++] = "--workdir";
    argv[argc++] = g_workdir;
    argv[argc++] = "--id";
    argv[argc++] = idstr;
    for (int i = 0; extra != NULL && extra[i] != NULL && argc < 23; i++) {
        argv[argc++] = extra[i];
    }
    argv[argc] = NULL;

    posix_spawnattr_t attr;
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP);

    pid_t pid = -1;
    const int rc = posix_spawn(&pid, path, NULL, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    if (rc != EOK) {
        dlog("posix_spawn(%s) failed: %s", path, strerror(rc));
        return -1;
    }
    child_t *c = child_slot();
    if (c != NULL) {
        c->pid = pid;
        c->role = role;
        c->id = id;
        c->alive = true;
    }
    return pid;
}

static pid_t spawn_hub(bool first)
{
    char hang[16];
    fmt_into(hang, sizeof hang, "%" PRIu32, g_hang_after);
    char *extra[6];
    int n = 0;
    if (g_mode == MODE_HANG && first) {
        extra[n++] = "--hang-after";
        extra[n++] = hang;
    }
    if (g_mode == MODE_PRIO_INV) {
        extra[n++] = "--fixed-prio";
    }
    extra[n] = NULL;
    return spawn_role(ROLE_HUB, 0, extra);
}

static pid_t spawn_control(uint32_t id)
{
    char rate[16];
    fmt_into(rate, sizeof rate, "%" PRIu32, g_rate);
    char *extra[] = { "--rate", rate, NULL };
    return spawn_role(ROLE_CONTROL, id, extra);
}

/* Sends newline-separated commands to /dev/sentinel (needs root). */
static bool sentinel_command(const char *cmds)
{
    const int fd = open(SENTINEL_DEV_PATH, O_WRONLY | O_CLOEXEC);
    if (fd == -1) {
        return false;
    }
    const size_t len = strlen(cmds);
    const bool ok = write(fd, cmds, len) == (ssize_t)len;
    const int err = errno;
    close(fd);
    if (!ok) {
        dlog("QNX-Sentinel rejected commands: %s", strerror(err));
    }
    return ok;
}

static void describe_status(int status, char *out, size_t outsz)
{
    if (WIFSIGNALED(status)) {
        const int sig = WTERMSIG(status);
        fmt_into(out, outsz, "terminated by %s",
                 sig == SIGKILL ? "SIGKILL" : sig == SIGTERM ? "SIGTERM" :
                 sig == SIGINT ? "SIGINT" : "a signal");
    } else if (WIFEXITED(status)) {
        fmt_into(out, outsz, "exited with status %d", WEXITSTATUS(status));
    } else {
        fmt_into(out, outsz, "changed state (0x%x)", (unsigned)status);
    }
}

static void reap_children(void)
{
    int status = 0;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        child_t *c = child_find(pid);
        if (c == NULL) {
            continue;
        }
        c->alive = false;
        char how[64];
        describe_status(status, how, sizeof how);
        const bool is_hub = strcmp(c->role, ROLE_HUB) == 0;
        dlog("%s(%d) %s%s", c->role, (int)pid, how,
             (is_hub && g_mode == MODE_HANG && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGKILL && !g_stopping)
                 ? "  <- QNX-Sentinel recovery action" : "");

        if (is_hub && !g_stopping) {
            char path[PATH_MAX];
            addr_path(path, sizeof path);
            (void)unlink(path);
            g_hub_restarts++;
            const pid_t np = spawn_hub(false);
            if (np > 0) {
                dlog("restarted sensor_hub as pid %d (restart #%" PRIu32 ")",
                     (int)np, g_hub_restarts);
            }
        }
    }
}

static void shutdown_children(void)
{
    g_stopping = true;
    for (int i = 0; i < MAX_CHILDREN; i++) {
        if (g_children[i].alive) {
            (void)kill(g_children[i].pid, SIGTERM);
        }
    }
    for (int waited = 0; waited < 1000 && children_alive() != 0; waited += 20) {
        reap_children();
        if (children_alive() != 0) {
            sleep_ms(20);
        }
    }
    for (int i = 0; i < MAX_CHILDREN; i++) {
        child_t *c = &g_children[i];
        if (c->alive) {
            dlog("%s(%d) ignored SIGTERM, sending SIGKILL", c->role, (int)c->pid);
            (void)kill(c->pid, SIGKILL);
            int status = 0;
            (void)waitpid(c->pid, &status, 0);
            c->alive = false;
        }
    }
}

static void supervisor_usage(const char *prog)
{
    fprintf(stderr,
        "QNX-Sentinel demo workload\n"
        "usage: %s [--normal | --simulate-hang | --simulate-prio-inv]\n"
        "          [--clients N] [--rate HZ] [--hang-after MS] [--duration S]\n"
        "          [--workdir DIR] [--no-register]\n"
        "  --normal             nominal operation (default)\n"
        "  --simulate-hang      sensor_hub stops calling MsgReply() after --hang-after\n"
        "  --simulate-prio-inv  low-prio work + medium-prio hog block a prio-20 client\n"
        "  --clients N          control_loop processes (1..%d, default 1)\n"
        "  --rate HZ            request rate per client (1..2000, default 200)\n"
        "  --hang-after MS      default 2000\n"
        "  --duration S         stop after S seconds (default: until Ctrl-C)\n"
        "  --no-register        do not write watch rules to " SENTINEL_DEV_PATH "\n",
        prog, MAX_CLIENTS);
}

static int run_supervisor(int argc, char *argv[])
{
    uint32_t clients = 1;
    uint32_t duration_s = 0;
    bool do_register = true;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--normal") == 0) {
            g_mode = MODE_NORMAL;
        } else if (strcmp(a, "--simulate-hang") == 0) {
            g_mode = MODE_HANG;
        } else if (strcmp(a, "--simulate-prio-inv") == 0) {
            g_mode = MODE_PRIO_INV;
        } else if (strcmp(a, "--no-register") == 0) {
            do_register = false;
        } else if (strcmp(a, "--clients") == 0 || strcmp(a, "--rate") == 0 ||
                   strcmp(a, "--hang-after") == 0 || strcmp(a, "--duration") == 0 ||
                   strcmp(a, "--workdir") == 0 || strcmp(a, "--t0") == 0) {
            i++;                         /* value parsed below */
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            supervisor_usage(argv[0]);
            return EXIT_SUCCESS;
        } else {
            supervisor_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }
    clients      = arg_u32(argc, argv, "--clients", 1, 1, MAX_CLIENTS);
    g_rate       = arg_u32(argc, argv, "--rate", 200, 1, 2000);
    g_hang_after = arg_u32(argc, argv, "--hang-after", 2000, 100, 600000);
    duration_s   = arg_u32(argc, argv, "--duration", 0, 0, 86400);

    static const char *mode_names[] = { "normal", "simulate-hang", "simulate-prio-inv" };
    dlog("QNX-Sentinel demo workload, scenario '%s', %" PRIu32 " client(s) at %"
         PRIu32 " Hz, workdir %s", mode_names[g_mode], clients, g_rate, g_workdir);

    /* 1. Install one named copy of this binary per role. */
    char self[PATH_MAX];
    if (self_path(self, sizeof self, argv[0]) != 0) {
        dlog("cannot locate own executable");
        return EXIT_FAILURE;
    }
    if (mkdir(g_workdir, 0755) == -1 && errno != EEXIST) {
        dlog("mkdir %s: %s", g_workdir, strerror(errno));
        return EXIT_FAILURE;
    }
    const char *roles[] = { ROLE_HUB, ROLE_CONTROL, ROLE_MAINT, ROLE_HOG };
    for (size_t i = 0; i < sizeof roles / sizeof roles[0]; i++) {
        if (install_role_binary(self, roles[i]) != 0) {
            dlog("cannot install %s/%s: %s", g_workdir, roles[i], strerror(errno));
            return EXIT_FAILURE;
        }
    }

    /* 2. Tell QNX-Sentinel what to supervise. */
    bool registered = false;
    if (do_register) {
        const char *cmds =
            (g_mode == MODE_HANG)
                ? "watch name=" ROLE_HUB " action=kill stall=800\n"
                  "watch name=" ROLE_CONTROL " stall=800\n"
                : "watch name=" ROLE_HUB " stall=1000\n"
                  "watch name=" ROLE_CONTROL " stall=1000\n";
        registered = sentinel_command(cmds);
        dlog(registered ? "watch rules registered with QNX-Sentinel%s"
                        : "QNX-Sentinel not reachable (not running, or not root)%s",
             (registered && g_mode == MODE_HANG)
                 ? ": sensor_hub action=kill stall=800ms" : "");
    }

    /* 3. Collect SIGINT/SIGTERM/SIGCHLD synchronously. */
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGCHLD);
    sigprocmask(SIG_BLOCK, &sigs, NULL);

    /* 4. Start the workload. */
    if (spawn_hub(true) <= 0) {
        return EXIT_FAILURE;
    }
    for (uint32_t i = 1; i <= clients; i++) {
        (void)spawn_control(i);
    }

    /* 5. Event loop. */
    bool maint_started = false, hog_started = false;
    for (;;) {
        const uint64_t el_ms = (sentinel_monotonic_ns() - g_t0_ns) / 1000000u;
        if (duration_s != 0 && el_ms >= (uint64_t)duration_s * 1000u) {
            dlog("duration reached");
            break;
        }
        if (g_mode == MODE_PRIO_INV) {
            if (!maint_started && el_ms >= 2000u) {
                char *extra[] = { "--work-ms", "3000", NULL };
                (void)spawn_role(ROLE_MAINT, 0, extra);
                maint_started = true;
            }
            if (!hog_started && el_ms >= 2100u) {
                char *extra[] = { "--ms", "4000", NULL };
                (void)spawn_role(ROLE_HOG, 0, extra);
                hog_started = true;
            }
        }

        struct timespec ts = { 0, 100000000L };   /* 100 ms tick */
        const int sig = sigtimedwait(&sigs, NULL, &ts);
        if (sig == SIGINT || sig == SIGTERM) {
            dlog("signal %d received: shutting down", sig);
            break;
        }
        reap_children();
    }

    /* 6. Orderly shutdown. */
    shutdown_children();
    char path[PATH_MAX];
    addr_path(path, sizeof path);
    (void)unlink(path);
    if (registered) {
        (void)sentinel_command("unwatch name=" ROLE_HUB "\n"
                               "unwatch name=" ROLE_CONTROL "\n");
    }
    dlog("done: %" PRIu32 " sensor_hub restart(s), all children reaped",
         g_hub_restarts);
    return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------------ */
/* Entry point: dispatch on the executable name (or --role)                 */
/* ------------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    if (sentinel_inspector_init() != 0) {
        fprintf(stderr, "demo_workload: cannot read the system page: %s\n",
                strerror(errno));
        return EXIT_FAILURE;
    }

    uint64_t t0 = 0;
    if (parse_u64(arg_str(argc, argv, "--t0"), &t0)) {
        g_t0_ns = t0;
    } else {
        g_t0_ns = sentinel_monotonic_ns();
    }
    fmt_into(g_t0_str, sizeof g_t0_str, "%" PRIu64, g_t0_ns);

    const char *wd = arg_str(argc, argv, "--workdir");
    if (wd != NULL) {
        fmt_into(g_workdir, sizeof g_workdir, "%s", wd);
    }

    const char *role = arg_str(argc, argv, "--role");
    if (role == NULL) {
        const char *slash = strrchr(argv[0], '/');
        role = (slash != NULL) ? slash + 1 : argv[0];
    }
    g_id = arg_u32(argc, argv, "--id", 0, 0, 1000);

    if (strcmp(role, ROLE_HUB) == 0) {
        g_role = ROLE_HUB;
        return run_hub(argc, argv);
    }
    if (strcmp(role, ROLE_CONTROL) == 0) {
        g_role = ROLE_CONTROL;
        return run_control(argc, argv);
    }
    if (strcmp(role, ROLE_MAINT) == 0) {
        g_role = ROLE_MAINT;
        return run_maint(argc, argv);
    }
    if (strcmp(role, ROLE_HOG) == 0) {
        g_role = ROLE_HOG;
        return run_hog(argc, argv);
    }
    g_role = "supervisor";
    g_id = 0;
    return run_supervisor(argc, argv);
}
