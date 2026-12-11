# QNX-Sentinel

**Deterministic IPC Watchdog, Latency Profiler & Live Secpol Generator for QNX 8.0**

![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)
![QNX 8.0](https://img.shields.io/badge/QNX-SDP%208.0-red.svg)
![Target](https://img.shields.io/badge/target-QEMU%20x86__64%20%7C%20aarch64le-lightgrey.svg)
![Category](https://img.shields.io/badge/QNX%20Hackathon-Developer%20Tooling%20%26%20Host%20Tools-green.svg)

QNX-Sentinel is a native QNX 8.0 resource manager (`/dev/sentinel`) that watches the microkernel's message-passing fabric in real time. It answers three questions that every QNX integrator eventually asks at 3 a.m.:

1. **"Which thread is stuck, and on whom?"** It detects SEND/REPLY stalls and IPC deadlock cycles from the kernel's own thread states, and can kill the hung server so its supervisor restarts it.
2. **"Why did my priority-20 control loop miss its deadline?"** It flags cross-process **priority inversion**: a high-priority client waiting on a server that runs below it, for example a server built with `_NTO_CHF_FIXED_PRIORITY`. It also profiles `MsgSend()`→`MsgReply()` round trips in microseconds (min / avg / p50 / p99 / max).
3. **"Can these services stop running as root?"** It turns the IPC topology it observed into a reviewed-baseline **QNX security policy** (`.secpol`).

No instrumented kernel, no tracelogger session, and no change to the observed programs: everything comes from procnto through procfs `devctl()`.

> Hackathon category: **Developer Tooling & Host Tools**. Bonus targeted: **Best use of QNX-specific Technologies** (resource manager, native message passing, deferred replies, registered events, procfs, microkernel scheduling).

---

## Table of contents

- [Architecture](#architecture)
- [Quick start (QEMU x86_64)](#quick-start-qemu-x86_64)
- [Using QNX-Sentinel](#using-qnx-sentinel)
- [Demo scenarios](#demo-scenarios)
- [Evidence of QNX 8.0 usage](#evidence-of-qnx-80-usage)
- [Architectural transparency](#architectural-transparency)
- [Repository layout](#repository-layout)
- [License](#license)

---

## Architecture

```
                         QNX Neutrino 8.0 target (QEMU x86_64 / aarch64le)
 ┌─────────────────────────────────────────────────────────────────────────────┐
 │                                                                             │
 │   demo_workload (supervisor, posix_spawn)        sentinel_resmgr  [root]    │
 │   ┌──────────────┐   MsgSend/MsgReply   ┌──────────────────────────────────┐│
 │   │ control_loop │ ───────────────────► │ dispatch thread  /dev/sentinel   ││
 │   │ SCHED_FIFO 20│ ◄─────────────────── │  read()   text / JSON report     ││
 │   │ ClockCycles()│      sensor_hub      │  write()  watch/unwatch/poll/... ││
 │   └──────┬───────┘   (ChannelCreate)    │  devctl() STATS ALERTS TOPOLOGY  ││
 │          │ devctl REPORT_LATENCY        │           LATENCY ARM_EVENT      ││
 │          └────────────────────────────► │           INJECT_FAULT RESET     ││
 │                                         │                                  ││
 │   sentinel_cli ── devctl ─────────────► │ monitor thread  SCHED_FIFO 40    ││
 │   (ANSI TUI,  ◄── registered pulse ──── │  every poll_ms:                  ││
 │    selftest,      MsgDeliverEvent       │   proc_inspector ─devctl─► procnto│
 │    gen-secpol)                          │     /proc/<pid>/ctl              ││
 │                                         │     DCMD_PROC_INFO               ││
 │                                         │     DCMD_PROC_TIDSTATUS          ││
 │                                         │   track episodes → alerts        ││
 │                                         │   wait-for graph → DEADLOCK      ││
 │                                         │   prio check → PRIO_INVERSION    ││
 │                                         │   action=kill → kill(server)     ││
 │                                         │ signal thread   sigwait → detach ││
 │                                         └──────────────────────────────────┘│
 └─────────────────────────────────────────────────────────────────────────────┘
        ▲  scp / ssh  (scripts/run_qemu_demo.sh)
   Host: Linux + QNX SDP 8.0 (qcc, mkqnximage, qemu-system-x86_64)
```

### How detection works

- **Sampling kernel truth.** Every `poll_ms` (default 100 ms), `proc_inspector.c` walks every thread of every process with `DCMD_PROC_TIDSTATUS`. For threads in `STATE_SEND` or `STATE_REPLY`, `blocked.connect` gives the **server pid, channel id and connection id**.
- **Episode tracking.** A blocking episode is considered continuous only if the state, server, chid **and the thread's CPU time (`sutime`)** are unchanged. A blocked thread cannot consume CPU, so a stream of short `MsgSend()` calls is never mistaken for one long stall.
- **Alerts:**
  - `STALL_SEND`: the server never calls `MsgReceive()`.
  - `STALL_REPLY`: the server received the message but never calls `MsgReply()`.
  - `DEADLOCK`: a cycle in the process wait-for graph.
  - `PRIO_INVERSION`: the client is SEND-blocked, no server thread is in `RECEIVE`, and every runnable server thread runs below the client's priority.
  - `ACTION`, `RECOVERED`, `PROCESS_EXIT`.
- **Recovery.** `watch name=X action=term|kill` makes Sentinel signal the server that holds a client hostage, once per incident. When the server dies, the kernel unblocks its clients and a supervisor can restart it. Sentinel never signals pid 1 or itself.
- **Isolation by design.** The monitor thread only talks to procnto (procfs `devctl` and `kill`). It never sends a message to an observed server, so a frozen server cannot freeze the watchdog.
- **Fixed memory, real-time loop:**
  - SCHED_FIFO 40, absolute-deadline `clock_nanosleep`;
  - double-buffered snapshots (about 1.3 MiB, allocated once) and about 380 KiB of static state;
  - no heap allocation in the scan, analysis or alert path.

---

## Quick start (QEMU x86_64)

**Requirements.**
- Host: Ubuntu 22.04/24.04 x86_64 with VT-x/AMD-V (KVM), 8 GB RAM (16 GB recommended) and about 15 GB of disk.
- A free **QNX Everywhere** licence and **QNX SDP 8.0** (installed with the QNX Software Center).
- `qemu-system-x86_64` and `ssh`/`scp`.

Full prerequisites and troubleshooting are in [docs/SPECIFICATIONS_AND_SETUP.md](docs/SPECIFICATIONS_AND_SETUP.md).

| Build/run fact (required by the rules) | Value |
|---|---|
| QNX version | **QNX SDP 8.0** (QNX Neutrino 8.0, QNX Everywhere licence) |
| Target | **QEMU x86_64** image built by `mkqnximage --type=qemu --arch=x86_64`; also builds for `aarch64le` |
| Toolchain | **`qcc -Vgcc_ntox86_64`** (`-Vgcc_ntoaarch64le`), C17 (`-std=gnu17 -D_QNX_SOURCE`), GNU make |

```bash
# 1. Toolchain
source ~/qnx800/qnxsdp-env.sh

# 2. Build
git clone <this-repo> qnx-sentinel && cd qnx-sentinel
make                      # -> build/x86_64/{sentinel_resmgr,sentinel_cli,demo_workload}
make ARCH=aarch64le       # optional ARM build (Raspberry Pi 4/5 BSPs)
make WERROR=1             # CI-grade: warnings are errors

# 3. QEMU target + deployment + end-to-end test, fully automated
make autotest             # = scripts/run_qemu_demo.sh --auto-test
#   builds the QEMU image on first use (mkqnximage --type=qemu --arch=x86_64),
#   boots it, scp's the binaries to /tmp and runs over ssh:
#   sentinel_resmgr -d -> sentinel_cli selftest -> demo_workload --simulate-hang
#   -> sentinel_cli gen-secpol -> stop. Artifacts: build/qemu-artifacts/

# Already have a running target?
QNX_VM_IP=192.168.122.50 make autotest
```

### Manual run, on the target (`ssh root@<vm-ip>`)

```sh
/tmp/sentinel_resmgr -d >/tmp/sentinel_resmgr.log 2>&1 </dev/null   # mounts /dev/sentinel
/tmp/sentinel_cli selftest                     # end-to-end check, prints SELFTEST PASSED
/tmp/demo_workload --simulate-hang --clients 3 &
/tmp/sentinel_cli                              # live dashboard, q to quit
/tmp/sentinel_cli gen-secpol -o /tmp/sentinel_generated.secpol
slay sentinel_resmgr                           # clean detach of /dev/sentinel
```

You can also boot the VM yourself:

```bash
mkdir -p qemu-image && cd qemu-image
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --run=-h   # build + boot headless
mkqnximage --getip && ssh root@<vm-ip>                                                 # root logs in with that key only
```

One-time host setup for QEMU networking (mkqnximage's default `nat` mode needs root once):

```bash
sudo apt install qemu-system-x86 qemu-utils bridge-utils libvirt-daemon-system libvirt-clients
TOOL_DIR=$QNX_HOST/../../common/mkqnximage $QNX_HOST/../../common/mkqnximage/qemu/check-net qemu-system-x86_64
```

The script detects a missing QEMU, bridge or key and prints the exact command to run.

---

## Using QNX-Sentinel

### `sentinel_resmgr`: the watchdog

```
sentinel_resmgr [-p POLL_MS] [-s STALL_MS] [-w SPEC]... [-a] [-P PRIO] [-n PATH] [-d] [-v]
  -w pid|name[,action=alert|term|kill][,stall=MS]   e.g. -w sensor_hub,action=kill,stall=800
  -a   sample the IPC topology of every process (topology only, alerts stay opt-in)
```

`/dev/sentinel` is mode `0644`: anyone can read reports and push latency samples, but only root can reconfigure, inject faults or arm kill actions.

| Interface | Usage |
|---|---|
| `cat /dev/sentinel` | Text report: watch list, active stalls, topology, latency table, recent alerts. `echo "format json" > /dev/sentinel` switches to JSON. |
| `echo CMD > /dev/sentinel` | `watch <pid\|name\|name=N> [action=alert\|term\|kill] [stall=MS]`, `unwatch`, `poll MS`, `stall MS`, `format text\|json`, `all on\|off`, `reset` |
| `devctl()` | `DCMD_SENTINEL_GET_STATS`, `GET_ALERTS`, `GET_TOPOLOGY`, `GET_LATENCY`, `REPORT_LATENCY`, `ARM_EVENT`/`DISARM_EVENT`, `INJECT_FAULT`, `RESET` (ABI in [`include/sentinel.h`](include/sentinel.h)) |

### `sentinel_cli`

| Command | What it does |
|---|---|
| `sentinel_cli` / `sentinel_cli watch [--refresh MS]` | Live ANSI dashboard: health banner, IPC topology (stalled edges in red), latency table with p99 bars, timestamped alert log. Alerts arrive as **registered pulses**: `MsgRegisterEvent()`, then `DCMD_SENTINEL_ARM_EVENT`, then `MsgDeliverEvent()`. `--refresh 0` makes it purely event-driven (no polling while healthy). Keys: `q` quit, `c` clear log. |
| `sentinel_cli selftest` | Root. End-to-end PASS/FAIL checks: ABI, registered pulse delivery, a **real REPLY-blocked thread** created by a deferred reply (`INJECT_FAULT DELAY_REPLY`), STALL_REPLY within `stall + 2×poll`, RECOVERED, alert ring. |
| `sentinel_cli gen-secpol [-o FILE\|-]` | Exports `sentinel_generated.secpol` from the observed topology (see [transparency](#architectural-transparency)). |
| `sentinel_cli status [--json]` | One-shot report. |
| `sentinel_cli alerts [--follow]` | Alert log. `--follow` blocks on pulses. |
| `sentinel_cli inject delay MS` / `inject alert [PID]` | Root. Fault injection. |
| `sentinel_cli cmd WORDS...` | Raw command, e.g. `sentinel_cli cmd watch name=sensor_hub action=kill stall=800`. |

---

## Demo scenarios

`demo_workload` is a robotics/ADAS-style bench made of native QNX processes. The supervisor copies its binary to `/tmp/sentinel-demo/<role>` and starts each role with `posix_spawn()`, so every process has its own name for `watch name=...`. It also registers its watch rules with Sentinel automatically (`--no-register` disables this).

| Process | Role |
|---|---|
| `sensor_hub` | `ChannelCreate()` server that replies with synthetic IMU + 64-beam LiDAR frames |
| `control_loop` ×N | SCHED_FIFO 20 clients: `ConnectAttach()` + `MsgSend()` at `--rate` Hz (default 200), round trip timed with `ClockCycles()`, per-second min/avg/p99/max, samples batched to Sentinel |
| `maintenance_task`, `cpu_hog` | Used only by the inversion scenario |

| Scenario | What happens | Expected alerts |
|---|---|---|
| `--normal` | Nominal 200 Hz loop with latency statistics. | none |
| `--simulate-hang` | At T+2 s `sensor_hub` keeps receiving but **never replies**. Sentinel (`action=kill stall=800`) kills it, the supervisor restarts it, and the clients reconnect and print the measured outage. Expected outage: stall threshold (800 ms) + at most one poll (100 ms) + restart. | `STALL_REPLY` → `ACTION` → `RECOVERED` |
| `--simulate-prio-inv` | `sensor_hub` uses `_NTO_CHF_FIXED_PRIORITY` (no priority inheritance) at priority 8. At T+2 s, a heavy priority-8 request occupies it, and a priority-9 `cpu_hog` starves it on every CPU. The priority-20 `control_loop` waits behind work it cannot preempt. | `PRIO_INVERSION` → `STALL_SEND` → `RECOVERED` |

Common options: `--clients N`, `--rate HZ`, `--hang-after MS`, `--duration S`, `--workdir DIR`. On Ctrl-C the supervisor sends SIGTERM to every child, then SIGKILL after 1 s, and reaps every child (no zombies).

---

## Evidence of QNX 8.0 usage

Every row below points to QNX-specific code in this repository. Function names are given rather than line numbers so they stay valid as the code evolves (`grep -n` finds them).

### Resource manager and message passing: `src/sentinel_resmgr.c`

| QNX mechanism | Where | Why |
|---|---|---|
| `dispatch_create()`, `resmgr_attach()` on `/dev/sentinel`, `iofunc_func_init()`, `iofunc_attr_init()`, `dispatch_context_alloc()` / `dispatch_block()` / `dispatch_handler()` | `main()` | A genuine QNX resource manager in the pathname space. |
| `RESMGR_OCB_T` / `IOFUNC_OCB_T` pinned to `iofunc_ocb_t`, checked with `_Static_assert` | file header | Type-safe handlers. |
| `iofunc_read_verify()`, `_IO_SET_READ_NBYTES`, `SETIOV`, `_RESMGR_NPARTS` | `io_read()` | Report served from a frozen per-OCB snapshot. |
| `iofunc_write_verify()`, `_IO_WRITE_GET_NBYTES`, `MsgRead()` | `io_write()`, `msg_get()` | Text command protocol. |
| `iofunc_devctl_default()`, custom `__DIOF`/`__DIOT`/`__DIOTF`/`__DION` commands, 2-part iov reply | `io_devctl()`; command codes in `include/sentinel.h` | Binary API. |
| **Deferred reply**: `_RESMGR_NOREPLY`, then `MsgReply()` later from another thread | `do_inject()`, `service_deferred()` | Creates a real REPLY-blocked client for the self-test. |
| **`MsgDeliverEvent()` with a stored 64-bit `rcvid_t`** | `deliver_events()`, `DCMD_SENTINEL_ARM_EVENT` in `io_devctl()` | Pushes alerts to subscribers that registered their event. |
| `iofunc_close_ocb_default()` | `io_close_ocb()` | Per-fd cleanup. |
| `ClockCycles()` | `monitor_main()` | Measures scan cost. |
| SCHED_FIFO monitor (`pthread_attr_setschedpolicy`, `PTHREAD_EXPLICIT_SCHED`) | `start_monitor()` | Deterministic sampling. |
| `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME)` | `monitor_main()` | Drift-free period. |
| `kill(server, SIGTERM/SIGKILL)` | `apply_action()` | Recovery. |
| `procmgr_daemon()` | `main()` (`-d`) | Runs as a QNX daemon. |
| Wait-for-graph cycle search over `STATE_SEND`/`STATE_REPLY` | `detect_deadlocks()` | `DEADLOCK` alerts. |
| `STATE_RECEIVE`/`STATE_READY`/`STATE_RUNNING` vs. client priority | `server_inverted()` | `PRIO_INVERSION` alerts. |

### Kernel state sampling: `src/proc_inspector.c`

| QNX mechanism | Where |
|---|---|
| `open("/proc/<pid>/ctl")`, with `/proc/<pid>/as` as fallback | `open_proc()` |
| `devctl(DCMD_PROC_INFO)` → `procfs_info` (`pid`, `parent`, `num_threads`, `start_time`) | `sentinel_inspect_pid()` |
| `devctl(DCMD_PROC_TIDSTATUS)` → `procfs_status` / `debug_thread_t`: `state`, `priority`, `real_priority`, `sutime`, **`blocked.connect.{pid,chid,coid,nd}`** | `sentinel_inspect_pid()`, `fill_thread()` |
| `/proc/<pid>/exefile` (cached by pid + `start_time`) | `proc_name()` |
| `SYSPAGE_ENTRY(qtime)->cycles_per_sec` | `sentinel_inspector_init()`, `sentinel_cycles_to_ns()` |
| `<sys/states.h>` thread states | `sentinel_state_name()` |

### Client side: `src/sentinel_cli.c`

| QNX mechanism | Where |
|---|---|
| `ChannelCreate()`, `ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0)`, `SIGEV_PULSE_INIT` | `sub_open()` |
| **`MsgRegisterEvent(&ev, fd)`** (QNX 8.0 secure events), then `DCMD_SENTINEL_ARM_EVENT` | `sub_open()` |
| `MsgUnregisterEvent()`, `ConnectDetach()`, `ChannelDestroy()` | `sub_close()` |
| `TimerTimeout(_NTO_TIMEOUT_RECEIVE)` + `MsgReceivePulse()` | `sub_wait()` |
| `MsgSendPulse()` from a keyboard thread to the same channel (one blocking point) | `key_thread()` |
| `devctl()` on every `DCMD_SENTINEL_*` command | `tui_fetch()`, `cmd_selftest()`, `cmd_inject()`, `cmd_gen_secpol()` |
| Security policy output: `type …;` and `allow <c>_t <s>_t:channel connect;` | `cmd_gen_secpol()` |

### Workload: `src/demo_workload.c`

| QNX mechanism | Where |
|---|---|
| `ChannelCreate()` (with **`_NTO_CHF_FIXED_PRIORITY`** for the inversion scenario), `MsgReceive()` returning `rcvid_t`, `MsgReply()`, `MsgError()` | `run_hub()` |
| `ConnectAttach(..., _NTO_SIDE_CHANNEL, ...)`, `MsgSend()`, `ConnectDetach()` | `hub_connect()`, `run_control()`, `run_maint()` |
| `ClockCycles()` + `sentinel_cycles_to_ns()`, `devctl(DCMD_SENTINEL_REPORT_LATENCY)` | `run_control()`, `report_flush()` |
| `pthread_setschedparam(SCHED_FIFO)` priorities 8 / 9 / 20 | `set_fifo()` |
| `_syspage_ptr->num_cpu` | `run_hog()` |
| `posix_spawn()` with `POSIX_SPAWN_SETPGROUP`, `sigtimedwait()`, `waitpid()` | `spawn_role()`, `run_supervisor()`, `reap_children()`, `shutdown_children()` |

### Build: `Makefile`

`qcc -Vgcc_ntox86_64` / `-Vgcc_ntoaarch64le`, `-D_QNX_SOURCE`, no external libraries (everything used lives in QNX libc).

---

## Architectural transparency

- **Latency is measured by the client, by design.** Sentinel learns *that* a thread is blocked, and on whom, from the kernel. *How long a `MsgSend()` round trip takes* cannot be measured from outside without the instrumented kernel and a tracelogger session. These add overhead and change the timing being measured. Instead, instrumented clients time each round trip with `ClockCycles()` (cycle-accurate, no system call) and push batches of 32 samples with `DCMD_SENTINEL_REPORT_LATENCY`. The resmgr takes the client pid from the kernel-provided `_msg_info`, never from the payload. Uninstrumented processes still get stall, deadlock and inversion detection.
- **Stall detection is sampled.** Its resolution is `poll_ms` (default 100 ms). Blocks shorter than one period may not appear in the topology; stalls (≥ `stall_ms`) are never missed.
- **`gen-secpol` emits active rules only for what it observed.** The syntax is checked against the SDP 8.0 `secpolcompile`, which accepts it and rejects an invalid permission:
  - one `type <name>_t;` per process seen in a client → server IPC edge;
  - one `allow <client>_t <server>_t:channel connect;` per observed relationship, each preceded by its evidence (sample counts, max block time).
- **Everything else in the policy is comments.** Sentinel observes IPC, not the abilities a process uses, so abilities and launch-type transitions (`on -T <type> …`) appear only as a commented, per-service checklist. A wrong ability rule could break a safety-critical service or grant too much. The file says clearly that it is an observed baseline to review, exercise in every operating mode, and only then compile with `secpolcompile`.
- **Single node.** Servers reached over Qnet (`nd != 0`) are reported but not inspected.
- **Privileges.** `sentinel_resmgr` must run as root (or with the procfs and pathname abilities) to inspect other processes and attach `/dev/sentinel`.

---

## Repository layout

```
include/sentinel.h          shared devctl ABI, alert/edge/latency structures, inspector API
src/sentinel_resmgr.c       /dev/sentinel resource manager + real-time monitor
src/proc_inspector.c        procfs sampler (DCMD_PROC_INFO / DCMD_PROC_TIDSTATUS)
src/sentinel_cli.c          dashboard, selftest, gen-secpol, inject, status, alerts
src/demo_workload.c         native-IPC robotics/ADAS bench (hang / priority inversion)
scripts/run_qemu_demo.sh    mkqnximage + scp/ssh deployment + automated end-to-end test
scripts/record_video.sh     tmux "director" for the demo video (types each command, prompts the voice-over)
examples/                   real output of `make autotest` on QNX 8.0.0 / QEMU x86_64 (alerts, status, generated .secpol)
docs/SPECIFICATIONS_AND_SETUP.md   SRS, prerequisites, test protocol T1-T8
docs/DEVPOST_AND_VIDEO.md          submission text and video script
Makefile                    qcc build for x86_64 / aarch64le, deploy/autotest/run targets
```

## License

MIT, see [LICENSE](LICENSE). QNX and Neutrino are trademarks of BlackBerry Limited; this project is an independent hackathon entry.
