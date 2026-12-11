# QNX-Sentinel — Specifications, Prerequisites & Setup Guide

**Deterministic IPC Watchdog, Latency Profiler & Live Secpol Generator for QNX 8.0**

| Item | Value |
|---|---|
| Target OS | QNX Neutrino 8.0 (QNX SDP 8.0, *QNX Everywhere* non-commercial licence) |
| Reference target | QEMU x86_64 image produced by `mkqnximage` (no physical hardware needed) |
| Also builds for | `aarch64le` (e.g. Raspberry Pi 4/5 BSP), `make ARCH=aarch64le` |
| Toolchain | `qcc -Vgcc_ntox86_64` / `-Vgcc_ntoaarch64le`, C17 (`-std=gnu17`) |
| Devpost category | Developer Tooling & Host Tools |
| Bonus prize targeted | Best use of QNX-specific Technologies |
| Licence | MIT |

### Component status

| Component | File | Status |
|---|---|---|
| Shared ABI | `include/sentinel.h` | Written |
| Resource manager / watchdog | `src/sentinel_resmgr.c` | Written |
| Kernel-state sampler | `src/proc_inspector.c` | Written |
| ANSI dashboard + secpol export | `src/sentinel_cli.c` | Written |
| Multi-process test bench | `src/demo_workload.c` | Written |
| QEMU automation | `scripts/run_qemu_demo.sh` | Written |

**Build status (2026-12-10):** all modules build with the real QNX SDP 8.0 `qcc` for **x86_64 and aarch64le** with zero warnings under `make WERROR=1` (`-Wall -Wextra -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes -Wcast-qual -Wundef -Werror`). The `gen-secpol` output syntax (`type …;`, `allow <c>_t <s>_t:channel connect;`) is accepted by the SDP's `secpolcompile`, and an invalid permission is rejected. **On-target validation (QNX 8.0.0, QEMU x86_64/KVM):** `make autotest` passes: selftest 8/8, `--simulate-hang` detected and recovered in 834–1019 ms, `--simulate-prio-inv` raises PRIO_INVERSION, and the generated `.secpol` compiles with `secpolcompile`. The first target run found one bug, now fixed: `io_devctl()` returned `_RESMGR_DEFAULT` (seen by the client as ENOTTY) for commands that never assigned `status`.

---

## 1. Software Requirements Specification (SRS)

### 1.1 Problem statement

QNX Neutrino is a microkernel: drivers, file systems, the network stack and applications are all separate processes that talk through **synchronous message passing** (`MsgSend()` → `MsgReceive()` → `MsgReply()`). This design gives isolation and determinism, but it also brings three failure modes that are hard to see in the field:

1. **IPC stalls and deadlocks.**
   - A client stays **SEND-blocked** when the server never calls `MsgReceive()` (the server is busy, wedged, or all its threads are occupied).
   - A client stays **REPLY-blocked** when the server received the message but never called `MsgReply()` (for example, a forgotten reply on an error path).
   - Two servers that call each other synchronously form a **cycle**, and both sides wait forever.
   - The kernel reports all of this through `/proc` thread states, but nothing watches those states continuously and acts on them.
2. **Priority inversion across process boundaries.**
   - A high-priority client SEND-blocks on a server whose threads are all busy doing lower-priority work.
   - QNX's priority inheritance helps only once the message has been *received*. Until then the critical client waits behind work it cannot preempt.
   - In a control loop, this turns into missed deadlines that look like random jitter.
3. **Over-privileged deployments.**
   - QNX 8.0 security policies (`secpol`) can confine which types may attach paths and which may connect to which channels.
   - In practice many systems still run everything as `root`, because writing the policy by hand means knowing the real IPC graph, and nobody has a complete picture of it.

QNX-Sentinel tackles all three from **kernel truth**: the scheduler and IPC state that procnto exposes through procfs. It needs no changes to the observed programs, no instrumented kernel, and no tracelogger session.

### 1.2 Functional requirements

| ID | Requirement | Where |
|---|---|---|
| FR-1 | Sample the state of every thread on the node every `poll_ms` (default 100 ms, 10–10000 ms). | `proc_inspector.c`, monitor thread |
| FR-2 | For SEND/REPLY-blocked threads, identify the server pid, channel id and connection id. | `fill_thread()` |
| FR-3 | Track each blocking episode across scans. An episode is the same only if the state, server, chid **and the thread's CPU time** are unchanged, so a stream of short `MsgSend()` calls is never mistaken for one long block. | `analyze()` |
| FR-4 | Raise `STALL_SEND` or `STALL_REPLY` when an episode exceeds the threshold (global, or per watch entry). | `analyze()` |
| FR-5 | Detect cycles in the process wait-for graph and raise `DEADLOCK` with the cycle path. | `detect_deadlocks()` |
| FR-6 | Detect priority inversion: the client is SEND-blocked, no server thread is in `RECEIVE`, and every runnable server thread runs below the client's priority. | `server_inverted()` |
| FR-7 | Optionally recover by sending `SIGTERM` or `SIGKILL` to the server holding a client (`action=term\|kill`). Never signal pid 1 or itself. | `apply_action()` |
| FR-8 | Expose state through a resource manager at `/dev/sentinel`: `read()` for text/JSON reports, `write()` for commands, `devctl()` for a binary API. | `sentinel_resmgr.c` |
| FR-9 | Push alert notifications to subscribers with **registered** events (`MsgRegisterEvent()` on the client, `MsgDeliverEvent()` on the server). | `DCMD_SENTINEL_ARM_EVENT` |
| FR-10 | Collect client-measured `MsgSend()` round-trip latencies (`ClockCycles()`) and report min/avg/p50/p99/max per channel. | `DCMD_SENTINEL_REPORT_LATENCY` |
| FR-11 | Self-test: hold back a `devctl()` reply (`_RESMGR_NOREPLY` + deferred `MsgReply()`), so a real REPLY-blocked thread exists for the watchdog to find. | `DCMD_SENTINEL_INJECT_FAULT` |
| FR-12 | Record the observed IPC topology (client → server/chid edges) for the CLI's `.secpol` generator. | `edge_record()`, `DCMD_SENTINEL_GET_TOPOLOGY` |
| FR-13 | Raise `PROCESS_EXIT` when a pid on the watch list disappears. A process vanishing mid-scan (`ENOENT`/`ESRCH`) is skipped silently. | `analyze()`, `open_proc()` |

### 1.3 Architecture

```
            QNX 8.0 target (QEMU x86_64)
 ┌──────────────────────────────────────────────────────────────────────┐
 │                                                                      │
 │  demo_workload            sentinel_resmgr (root)                     │
 │  ┌─────────────┐          ┌───────────────────────────────────────┐  │
 │  │ sensor_srv  │◄─MsgSend─│                                       │  │
 │  │  (server)   │          │  dispatch thread ── /dev/sentinel     │  │
 │  └─────────────┘          │   read  : text / JSON report          │  │
 │  ┌─────────────┐          │   write : watch/unwatch/poll/stall…   │  │
 │  │ sensor_cli  │─devctl──►│   devctl: STATS ALERTS TOPOLOGY       │  │
 │  │ (clients,   │ REPORT_  │           LATENCY ARM_EVENT FAULT     │  │
 │  │  ClockCycles│ LATENCY  │                                       │  │
 │  └─────────────┘          │  monitor thread (SCHED_FIFO 40)       │  │
 │                           │   every poll_ms:                      │  │
 │  sentinel_cli ──devctl───►│    proc_inspector ──devctl──► procnto │  │
 │  (ANSI TUI,   ◄─pulse─────│     /proc/<pid>/ctl  PROC_INFO        │  │
 │   .secpol)   MsgDeliver-  │                      PROC_TIDSTATUS   │  │
 │              Event        │    analyze → alerts → kill(server)    │  │
 │                           │  signal thread (sigwait → detach)     │  │
 │                           └───────────────────────────────────────┘  │
 └──────────────────────────────────────────────────────────────────────┘
        ▲ scp binaries / ssh commands (scripts/run_qemu_demo.sh)
        │
   Linux / Windows host with QNX SDP 8.0 (qcc, mkqnximage, QEMU)
```

#### 1.3.1 `sentinel_resmgr` — the watchdog

- **Resource manager:** `dispatch_create()`, `resmgr_attach()` on `/dev/sentinel` (`S_IFCHR`, mode `0644`), `iofunc_func_init()`, and overridden `io_read`, `io_write`, `io_devctl` and `io_close_ocb`. Per-fd state (a frozen read snapshot and the alert subscription) lives in a side table keyed by the OCB. `RESMGR_OCB_T` is pinned to `iofunc_ocb_t`, and a `_Static_assert` breaks the build if the headers ever disagree.
- **devctl API** (defined in `include/sentinel.h`):

  | Command | Dir | Access | Purpose |
  |---|---|---|---|
  | `DCMD_SENTINEL_GET_STATS` | out | read | counters, scan time, aggregate latency |
  | `DCMD_SENTINEL_INJECT_FAULT` | in | **write** | `DELAY_REPLY` (deferred reply) / `SYNTHETIC_ALERT` |
  | `DCMD_SENTINEL_REPORT_LATENCY` | in | read | up to 32 round-trip samples per call |
  | `DCMD_SENTINEL_GET_ALERTS` | in/out | read | incremental fetch by sequence number |
  | `DCMD_SENTINEL_GET_TOPOLOGY` | out | read | up to 64 IPC edges |
  | `DCMD_SENTINEL_GET_LATENCY` | out | read | per-channel min/avg/p50/p99/max |
  | `DCMD_SENTINEL_ARM_EVENT` / `DISARM_EVENT` | in / none | read | pulse on every alert |
  | `DCMD_SENTINEL_RESET` | none | **write** | clear runtime state |

- **Text protocol on `write()`:**

  ```
  watch <pid|name|name=NAME> [action=alert|term|kill] [stall=MS]
  unwatch <pid|name>
  poll <ms>
  stall <ms>
  format text|json
  all on|off
  reset
  ```

- **Threads:** the dispatch thread, the monitor thread (`SCHED_FIFO`, priority 40 by default, set with `-P`), and a signal thread.

#### 1.3.2 `proc_inspector` — the sampler

- `/proc` is opened once and rewound with `rewinddir()` at every scan.
- For each pid:
  - `open("/proc/<pid>/ctl")`, falling back to `/proc/<pid>/as`;
  - `DCMD_PROC_INFO`, then a `DCMD_PROC_TIDSTATUS` walk (each call returns the next thread with tid ≥ the requested one; `ESRCH` ends the walk);
  - `close()` on every path.
- Process names come from `/proc/<pid>/exefile`. They are cached by pid + `start_time`, so a recycled pid is never shown under a stale name.
- `SYSPAGE_ENTRY(qtime)->cycles_per_sec` converts `ClockCycles()` deltas to ns without overflow.

#### 1.3.3 `sentinel_cli` — dashboard and secpol generator

- **Dashboard:** an ANSI terminal UI with no dependencies, refreshed every 500 ms and immediately when an alert pulse arrives (`ChannelCreate`, `ConnectAttach`, `SIGEV_PULSE_INIT`, `MsgRegisterEvent(&ev, fd)`, `DCMD_SENTINEL_ARM_EVENT`, then `MsgReceivePulse` with a timeout). It shows:
  - the header (stats);
  - the IPC topology, with stalled edges in red;
  - the latency table (µs);
  - a live alert feed.
- **`gen-secpol [-o FILE]`:** turns the observed topology into a QNX 8.0 security-policy *starting point*:
  - one `type <name>_t;` per process seen;
  - one channel-connect `allow` rule per observed client → server edge;
  - comments with the evidence for each rule (sample counts, first and last seen).
- **Honesty requirement:** the CLI must label the generated policy *"observed-behaviour baseline — review before `secpolcompile`"*. It only describes what was seen, not what is safe.
- **`status [--json]`, `alerts [--follow]`, `inject delay MS | alert [PID]`, `selftest`, `cmd WORDS...`:** one-shot output, fault injection, an end-to-end self-test, and raw commands.

#### 1.3.4 `demo_workload` — test bench

- **Process names:** the supervisor copies its own binary to `<workdir>/sensor_hub`, `control_loop`, `maintenance_task` and `cpu_hog`, then starts them with `posix_spawn()`. Each process therefore has a distinct name in `/proc/<pid>/exefile`, which `watch name=...` matches.
- **`--normal`:**
  - `sensor_hub` calls `ChannelCreate()` and publishes `<pid> <chid>` in `<workdir>/sensor_hub.addr`.
  - N `control_loop` processes (SCHED_FIFO 20) `ConnectAttach()` to it and `MsgSend()` at `--rate` Hz (default 200). They time each round trip with `ClockCycles()`, print min/avg/p99/max in µs every second, and batch samples to `/dev/sentinel` with `DCMD_SENTINEL_REPORT_LATENCY`.
  - The supervisor restarts `sensor_hub` whenever it dies. It registers its own watch rules with Sentinel (`--no-register` disables this).
- **`--simulate-hang`:** after `--hang-after` ms (default 2000), `sensor_hub` keeps calling `MsgReceive()` but never `MsgReply()`.
  - Sentinel is configured with `action=kill stall=800`. It raises `STALL_REPLY`, then sends SIGKILL.
  - The supervisor restarts the hub, the clients reconnect, and they log `RECOVERED ... after a N ms outage`.
- **`--simulate-prio-inv`:** `sensor_hub` runs at priority 8 with `_NTO_CHF_FIXED_PRIORITY` (no priority inheritance).
  - At T+2 s, `maintenance_task` asks for 3 s of work, and at T+2.1 s `cpu_hog` loads every CPU at priority 9 for 4 s.
  - The priority-20 `control_loop` stays SEND-blocked behind work it cannot preempt, which raises `PRIO_INVERSION` and then `STALL_SEND`.
- **Shutdown:** SIGINT/SIGTERM sends SIGTERM to all children, then SIGKILL after 1 s. Every child is reaped, the address file is removed, and the watch rules are unregistered.
- **Deadlock detection** (`DEADLOCK`) is implemented in the resmgr but has no demo scenario. It can be exercised with two processes that `MsgSend()` to each other.

### 1.4 Non-functional requirements

#### Real-time budget

| Item | Budget / guarantee |
|---|---|
| Monitor scheduling | `SCHED_FIFO` priority 40 (above the default application priority of 10); falls back to an inherited priority, with a warning, if not allowed. |
| Period | Absolute-deadline `clock_nanosleep(TIMER_ABSTIME)`, so there is no cumulative drift. On overrun the schedule resynchronises instead of bursting. |
| Detection latency | ≤ `stall_ms + poll_ms` (default 1000 + 100 ms). The demo uses `stall=800`, so detection plus recovery takes ≈ 0.9 s of the 3 s budget. |
| Scan cost | Measured every scan with `ClockCycles()` and exposed as `last_scan_ns` / `max_scan_ns`. One `devctl` per thread plus one per process: on a QEMU image with ~30 processes this is a few hundred kernel calls per scan. |
| Lock hold time | The snapshot is taken **without** the lock into a back buffer, then swapped. Only the analysis runs under the mutex. |

#### Memory: fixed footprint

Measured with the x86_64 layout, which is the same on aarch64 (both LP64):

| Object | Size | Allocation |
|---|---|---|
| Two system snapshots (256 procs × 64 threads × 40 B) | 1 335 344 B (≈ 1.27 MiB) | `calloc` once at start-up |
| Resmgr global state (watch list, 512 stall tracks, 64 edges, 32 latency rings, 128-alert ring) | ≈ 224 KiB | static (.bss) |
| Percentile scratch | 128 KiB | static |
| devctl reply buffer | 8 KiB | static |
| Name cache (512 slots) | ≈ 24 KiB | static |

- **No heap allocation in the scan / analysis / alert path.** `opendir` happens once; after that the DIR stream is rewound.
- The only allocations at runtime are on the non-real-time dispatch side: the text/JSON report built for `read()`, and the per-fd side-table entry.

#### Safety and isolation

- **The monitor never sends a message to an observed server.** It talks only to procnto (procfs `devctl`, `kill`), so a frozen server cannot freeze the watchdog.
- The observer's own threads are excluded from analysis. This avoids self-reports caused by the monitor being REPLY-blocked on procnto while it scans itself.
- Recovery actions refuse pid ≤ 1 and the watchdog's own pid. Each blocking episode gets at most one action.
- Access control: `/dev/sentinel` is `0644`. Reconfiguration, fault injection, `RESET` and kill actions need a write-opened fd (root).
- Client identity for latency reports comes from the kernel (`ctp->info.pid`), never from the payload.
- Every devctl input is bounds-checked (`nbytes`, sample counts, `param_ms ≤ 60 s`). Write commands are capped at 4 KiB, and embedded NULs are rejected.

#### Portability

- C17 with GNU extensions (`-std=gnu17 -D_QNX_SOURCE`).
- Fixed-width, explicitly padded devctl structures, with `_Static_assert` checks on their sizes.
- Builds for x86_64 and aarch64le from the same sources.

### 1.5 Use cases

| Domain | Scenario | What Sentinel provides |
|---|---|---|
| **Industrial robotics** | A motion-control loop (1 kHz) sends set-points to an EtherCAT/CAN driver resmgr. After a bus error the driver takes an error path that forgets `MsgReply()`. The control thread is REPLY-blocked and the arm freezes mid-trajectory. | `STALL_REPLY` within `stall_ms`. With `action=kill` the driver is killed: the kernel unblocks the client with an error, the HAM/supervisor restarts the driver, and the controller can enter its safe-stop path instead of hanging. |
| **Software-defined vehicle / ADAS** | A perception service at priority 30 queries a map server that is crunching a low-priority tile update while a medium-priority logger hogs the CPU. The perception deadline is missed. | `PRIO_INVERSION` with both priorities in the alert detail. p99 latency per channel exposes the jitter before it becomes a field issue. |
| **Medical devices** | An infusion-pump UI and the pump-control process call each other synchronously during an alarm-acknowledge flow, and a rare interleaving makes both wait. | `DEADLOCK` alert with the exact cycle (`pidA->pidB->pidA`), plus a JSON report (`format json`) for audit or post-market surveillance logs. |
| **Security hardening (all domains)** | An integrator must replace "everything runs as root" with a least-privilege policy. | The observed topology turns into a reviewed `.secpol` baseline covering the channels the system actually uses. |

---

## 2. Prerequisites (no external target hardware)

### 2.1 Host machine

| Resource | Minimum | Recommended |
|---|---|---|
| OS | Ubuntu 22.04 or 24.04 LTS x86_64 (reference host for this project) | Same |
| Alternative hosts | Windows 10/11 x64 with SDP 8.0 installed natively through the QNX Software Center. Check the SDP 8.0 release notes for host support before using macOS or WSL2. QEMU with KVM inside WSL2 needs nested virtualisation. | Native Linux |
| CPU | x86_64 with hardware virtualisation (Intel VT-x / AMD-V) enabled in firmware | 4+ cores |
| RAM | 8 GB | 16 GB (IDE/VS Code + SDP + QEMU VM) |
| Free disk | ~15 GB (SDP 8.0 + QEMU images + build) | 25 GB |
| Network | Internet for the QNX Software Center download | — |

Check virtualisation on Linux:

```bash
egrep -c '(vmx|svm)' /proc/cpuinfo        # > 0 means the CPU supports it
ls -l /dev/kvm                            # must exist; add yourself to group kvm
sudo usermod -aG kvm "$USER"              # then log out / log in
```

### 2.2 Software

| Tool | Where | Purpose |
|---|---|---|
| myQNX account + free **QNX Everywhere** licence | qnx.software → developers → QNX Everywhere | Non-commercial SDP 8.0 licence |
| **QNX Software Center** | Download after the licence is granted | Installs and updates the SDP |
| **QNX SDP 8.0** (e.g. `~/qnx800`) | Installed by the Software Center | `qcc`, target libraries and headers, `mkqnximage` |
| `qemu-system-x86_64` | `sudo apt install qemu-system-x86 qemu-utils` | Runs the QNX target |
| Bridge networking | `sudo apt install bridge-utils libvirt-daemon-system libvirt-clients`, then once: `TOOL_DIR=$QNX_HOST/../../common/mkqnximage $QNX_HOST/../../common/mkqnximage/qemu/check-net qemu-system-x86_64` (asks for sudo: makes `qemu-bridge-helper` setuid and allows `virbr0`/`br0` in `bridge.conf`) | mkqnximage's default `nat` network gives the VM a DHCP address reachable from the host |
| SSH key | `ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519` (or reuse any `~/.ssh/*.pub`) | **root can only log in with a key**, baked into the image via `--ssh-ident` |
| `ssh` / `scp` | `sudo apt install openssh-client` | Deploy and drive the target |
| `make`, `git` | `sudo apt install make git` | Build and publish |
| Optional: VS Code + QNX Toolkit extension | VS Code Marketplace | Edit, build and debug on target |

---

## 3. Step-by-step guide

### 3.1 Install and source the SDP

```bash
# After installing SDP 8.0 with the QNX Software Center:
source ~/qnx800/qnxsdp-env.sh
qcc -V                      # lists available variants: expect gcc_ntox86_64 and gcc_ntoaarch64le
echo "$QNX_HOST" "$QNX_TARGET"
```

Add the `source` line to `~/.bashrc` if you want it permanent.

### 3.2 Create and boot the QEMU target

```bash
# Easiest: scripts/run_qemu_demo.sh does all of this (make deploy / make autotest).
# Manually:
mkdir -p qemu-image && cd qemu-image
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --run=-h
#   builds the image, then boots it headless (in the background)
mkqnximage --getip                         # prints the VM's IP address
ssh root@<VM_IP>                           # key login (root has no password login)
mkqnximage --stop                          # stop the VM when done
```

Verified options of the SDP 8.0 `mkqnximage`: `--run=-h` (headless), `--getip`, `--stop`, `--noprompt`, `--ssh-ident`, `--cpu` (default 2), `--ram` (default 1G), `--secpol=no|develop|open|secure`, `--policy=<file>`.

On the target, check `uname -a` (it must report QNX 8.0.x) and `pidin info`.

### 3.3 Build, plus first-`qcc` troubleshooting

```bash
cd qnx-sentinel
make                     # build/x86_64/{sentinel_resmgr,sentinel_cli,demo_workload}
make WERROR=1            # CI-grade
make ARCH=aarch64le      # cross-check the ARM build
```

`make` stops early with a clear message if `qcc` or `QNX_TARGET` is missing. The first real SDP 8.0 build needed exactly two fixes, now applied: `STATE_STACK`/`STATE_WAITTHREAD` no longer exist in QNX 8.0 `<sys/states.h>` (replaced by the new `MQ_*`, `WAITCTX`, `RWLOCK_*`, `BARRIER` states), and `_msg_info.msglen` is signed (`_Ssize64t`). If a future SDP update breaks the build, look here:

| Symptom | Location | Fix |
|---|---|---|
| `debug_thread_t has no member named 'connect'` or `'sutime'` | `src/proc_inspector.c`, `fill_thread()`, the **only** function touching `debug_thread_t` | `grep -n "connect\|sutime" $QNX_TARGET/usr/include/sys/debug.h` and use the member names shown there. |
| Unknown `STATE_*` constant | `sentinel_state_name()` | `grep STATE_ $QNX_TARGET/usr/include/sys/states.h` and remove the missing case (already done once for 8.0). |
| `_Static_assert ... RESMGR_OCB_T` fails | top of `sentinel_resmgr.c` | Means your headers resolve the OCB type differently. Keep the pinned `#define`s **above** every `#include`. |
| `implicit declaration of MsgRead`, `ClockCycles` | includes | Make sure `<sys/neutrino.h>` is included and `-D_QNX_SOURCE` is present (it is set in the Makefile). |
| `'O_CLOEXEC' undeclared` | `proc_inspector.c` | Should not happen on 8.0; if it does, drop the flag (the fds are short-lived). |
| devctl size `_Static_assert` | `sentinel.h` | Only if you raise `SENTINEL_MAX_EDGES` above ~127. |

### 3.4 Deploy to QEMU

Manual deployment:

```bash
VM=<VM_IP>
scp build/x86_64/sentinel_resmgr build/x86_64/sentinel_cli build/x86_64/demo_workload root@$VM:/tmp/
ssh root@$VM 'chmod +x /tmp/sentinel_* /tmp/demo_workload'
```

`scripts/run_qemu_demo.sh` automates the same flow (`make deploy`, `make autotest`, `make run`):

1. Check the SDP environment and run `make`.
2. Start the VM if needed (`mkqnximage --run` in the background) and wait for SSH (retry loop with timeout).
3. Find the IP (`mkqnximage --getip`, or `--ip` / `QNX_VM_IP`).
4. `scp` the three binaries to `/tmp`.
5. Over `ssh`: start `sentinel_resmgr &`, then `demo_workload --simulate-hang` (which registers `sensor_hub action=kill stall=800`), and launch `sentinel_cli` in the interactive session (`ssh -t`).
6. On exit, run a cleanup trap that kills the remote processes.
7. Flags: `--deploy-only`, `--arch`, `--ip`, `--no-boot`.

### 3.5 Test and validation protocol

Run everything on the target as `root`. Each test lists the command and its pass criterion.

**T1 — the resource manager comes up**

```sh
/tmp/sentinel_resmgr -v &
ls -l /dev/sentinel            # crw-r--r--  ... /dev/sentinel
cat /dev/sentinel              # text report, scans > 0, procs ~= `pidin -F "%a" | wc -l`
echo "format json" > /dev/sentinel && cat /dev/sentinel   # one valid JSON object
echo "format text" > /dev/sentinel
```

✅ Pass: the node exists with mode 0644, `scans` keeps increasing, and the JSON parses (for example after copying it to the host and running `python3 -m json.tool`).

**T2 — command validation**

```sh
echo "watch 1 action=kill" > /dev/sentinel   # accepted (the action is refused at run time for pid 1)
echo "poll 5" > /dev/sentinel                # must FAIL: EINVAL (below 10 ms)
echo "bogus" > /dev/sentinel                 # must FAIL: EINVAL
su qnxuser -c 'echo "reset" > /dev/sentinel' # must FAIL: permission denied
```

✅ Pass: invalid input is rejected with a non-zero exit code, and the resmgr log shows `rejected command`.

**T3 — self-test with `DCMD_SENTINEL_INJECT_FAULT`:** `/tmp/sentinel_cli selftest`

1. The CLI arms a registered pulse, injects a synthetic alert, and checks that the pulse arrives.
2. It sends `watch <own pid> stall=300`, then `DELAY_REPLY` with `param_ms=1500`, and blocks.
3. Expected log: `ALERT … WARN STALL_REPLY client=sentinel_cli(...) server=sentinel_resmgr(...) blocked≈300ms`.
4. After 1.5 s: the reply is released, then `ALERT … INFO RECOVERED`.

✅ Pass: the CLI prints `SELFTEST PASSED`. Every check must pass: pulse delivered, reply held for at least 1500 ms, STALL_REPLY raised within stall + 2 × poll, RECOVERED raised, synthetic alert recorded.

**T4 — hung server with automatic recovery**

```sh
/tmp/sentinel_resmgr &                                  # watch rules are registered by the demo
/tmp/demo_workload --simulate-hang --clients 3 &
/tmp/sentinel_cli                                       # dashboard (q to quit)
```

✅ Pass, all within 3 s of the hang:
- `STALL_REPLY` for each client;
- `ACTION … SIGKILL sent to hung server`;
- `RECOVERED` for each client;
- the supervisor restarts `sensor_hub` under a new pid (the name-based watch follows it automatically);
- latency samples resume.

**T5 — priority inversion and deadlock**

```sh
/tmp/demo_workload --simulate-prio-inv --duration 10   # expect PRIO_INVERSION (detail shows 20 vs 8), then STALL_SEND, then RECOVERED
```

**T6 — latency profiling**

```sh
/tmp/demo_workload --clients 4 --rate 1000 &
/tmp/sentinel_cli status        # latency table: count increasing, p99 >= p50 >= min, values in µs
```

Optional jitter comparison: rerun under CPU load (for example a busy-loop at priority 9), then at priority 11. The p99 shift shows the effect of priority.

**T7 — secpol export**

```sh
/tmp/sentinel_cli gen-secpol -o /tmp/observed.secpol
cat /tmp/observed.secpol
```

✅ Pass: one `type` per observed process, one connect rule per observed edge, and a header comment stating that this is an observed baseline to review before compiling with `secpolcompile`.

**T8 — robustness**

- Kill a watched pid with `kill -9`: you get `PROCESS_EXIT` and the entry is removed.
- `slay sentinel_resmgr` (SIGTERM): clean detach, and `/dev/sentinel` disappears.
- Run `cat /dev/sentinel` in a loop for 10 minutes and check that memory is stable (`pidin -p sentinel_resmgr mem`).
- Check the fd count (`ls /proc/<pid>/fd` or `pidin -p sentinel_resmgr fds`): it must stay constant while processes are created and destroyed.

### 3.6 Evidence collection for the submission

During T3–T7, capture:
- terminal recordings for the video;
- `cat /dev/sentinel` output, text and JSON;
- the generated `.secpol` (commit it as `examples/observed.secpol`);
- `pidin` output showing clients in the REPLY state during the hang, as independent confirmation from QNX's own tool.

---

## 4. Final documentation plan

### 4.1 `README.md` (English) structure

1. Title, one-sentence pitch, badges (licence MIT, QNX 8.0, category).
2. **The problem**, in three bullets (stalls/deadlocks, inversion, root-everywhere).
3. **Demo GIF / YouTube link**.
4. **Architecture**: the ASCII diagram from §1.3.
5. **Quick start**: SDP env, `mkqnximage`, `make`, `scripts/run_qemu_demo.sh`.
6. **Build and run instructions**, as required by the rules: *QNX SDP 8.0, target QEMU x86_64 (`mkqnximage --type=qemu --arch=x86_64`), toolchain `qcc -Vgcc_ntox86_64`*, plus the aarch64le variant.
7. **Using `/dev/sentinel`**: the command protocol and devctl table.
8. **Evidence of QNX 8.0 usage** (mandatory per the rules; list file → API → why):

   | File | QNX-specific mechanism |
   |---|---|
   | `src/sentinel_resmgr.c` | `dispatch_create`, `resmgr_attach`, `iofunc_func_init`, `iofunc_attr_init`, `iofunc_read_verify`, `iofunc_write_verify`, `iofunc_devctl_default`, `iofunc_close_ocb_default`, `_RESMGR_NOREPLY` deferred reply + `MsgReply`, `MsgRead`, `MsgDeliverEvent` with a 64-bit `rcvid_t`, `procmgr_daemon`, `ClockCycles` |
   | `src/proc_inspector.c` | procfs `devctl`: `DCMD_PROC_INFO` (`procfs_info`), `DCMD_PROC_TIDSTATUS` (`procfs_status` → `blocked.connect.{pid,chid,coid,nd}`, `sutime`, `priority`, `real_priority`), `/proc/<pid>/exefile`, `SYSPAGE_ENTRY(qtime)->cycles_per_sec`, `<sys/states.h>` |
   | `include/sentinel.h` | `__DIOF`/`__DIOT`/`__DIOTF`/`__DION` devctl encoding (`_DCMD_MISC`), `_PULSE_CODE_MINAVAIL` |
   | `src/sentinel_cli.c` | `ChannelCreate`, `ConnectAttach`, `SIGEV_PULSE_INIT`, **`MsgRegisterEvent`** (QNX 8.0 secure events), `MsgReceivePulse`, `devctl`, secpol generation |
   | `src/demo_workload.c` | `name_attach`/`name_open`, `MsgSend`/`MsgReceive`/`MsgReply`, `ClockCycles`, `SchedSet`/`pthread_setschedparam` priorities |
   | `Makefile` | `qcc -Vgcc_ntox86_64` / `-Vgcc_ntoaarch64le` |

9. **Design notes**: the sutime episode heuristic, observer isolation, fixed memory, the real-time budget.
10. **Limitations and honesty notes:**
    - stall detection is by sampling, so its resolution is `poll_ms`;
    - latency is self-reported by instrumented clients, because measuring other processes' IPC latency without the instrumented kernel's tracelogger is not possible;
    - the secpol file is a baseline, not a proof;
    - only the local node is covered (Qnet-remote servers are reported but not inspected).
11. Licence and credits.

### 4.2 Devpost text, mapped to the judging criteria

- **Technological Implementation:** a real resmgr, procfs devctl, deferred replies, registered events, a fixed-memory real-time monitor, and builds for two architectures.
- **Design:** one device node, three interfaces (`cat`/`echo`, devctl API, TUI), and a 3-command demo.
- **Potential Impact:** the robotics, SDV and medical scenarios from §1.5, and why only a microkernel with synchronous IPC makes these faults both possible *and* observable at the kernel level.
- **Innovation:** turning the kernel's own IPC wait states into a live wait-for graph that drives detection, recovery *and* least-privilege policy generation.

### 4.3 Video plan (≤ 2:45, uploaded to YouTube as Public)

| Time | Screen | Voice-over (summary) |
|---|---|---|
| 0:00–0:15 | Title card, then QEMU booting QNX 8.0 | "Synchronous message passing is QNX's superpower — and its blind spot." |
| 0:15–0:35 | Architecture diagram | The three failure modes; Sentinel reads kernel truth from procnto. |
| 0:35–0:55 | `make`, `scp`, start the resmgr, `cat /dev/sentinel` | "A real resource manager: cat it, echo to it, devctl it." |
| 0:55–1:35 | `sentinel_cli` dashboard, then `demo_workload --simulate-hang` | Clients go REPLY-blocked → STALL alert → SIGKILL → supervisor restart → RECOVERED, all in under 3 s, with on-screen timer. |
| 1:35–1:55 | `pidin` showing REPLY state; code of `fill_thread()` | "Not a simulation: this is `blocked.connect` straight from the kernel." |
| 1:55–2:10 | `--simulate-prio-inv` | PRIO_INVERSION: priority-20 client behind priority-8 work starved by a priority-9 hog. |
| 2:10–2:25 | `sentinel_cli gen-secpol`, then the file | From observed topology to least-privilege policy. |
| 2:25–2:45 | Use-case slide + repo URL | Robotics, SDV, medical; MIT, builds for x86_64 + aarch64. |

Rules reminder: under 3 minutes, show the project running on its target (QEMU), no copyrighted music, English voice-over or subtitles.

### 4.4 Submission checklist (deadline: 15 Dec 2026, 14:00 ET / 19:00 UTC)

- [ ] Public GitHub repo with `LICENSE` (MIT) detected in the *About* panel
- [ ] Repo shows a genuine QNX build: the `qcc` Makefile, QNX APIs in the source, and target logs in `examples/`
- [ ] README build/run section states the QNX version, target (QEMU x86_64) and toolchain
- [ ] "Evidence of QNX 8.0 usage" table with file and function names
- [ ] YouTube video, public, under 3 min, shows it running on QNX
- [ ] Category: **Developer Tooling & Host Tools**
- [ ] Project explicitly mentions native message passing, resource managers and microkernel architecture (bonus *Best use of QNX-specific Technologies*)
- [ ] Optional: publish a short tutorial ("Writing your first QNX 8.0 resource manager with devctl") for the *Best Codelab/Tutorial* bonus, and put its URL in the dedicated field
