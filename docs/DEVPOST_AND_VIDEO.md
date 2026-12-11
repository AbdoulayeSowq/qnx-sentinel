# QNX-Sentinel — Devpost Submission & Video Script

> Copy-paste source for the Devpost form. Numbers come from the QNX 8.0.0 QEMU x86_64 runs of 2026-12-10 (`make autotest`, KVM, 2 vCPUs, 1 GiB). They vary from run to run: in the video, say the value shown on screen. Logs are in `build/qemu-artifacts/`.
>
> | Measurement (QEMU, QNX 8.0.0) | Observed |
> |---|---|
> | Hang → control loops recovered (`--simulate-hang`, stall 800 ms) | 834–1019 ms outage (4 runs; 2–3 clients) |
> | Control loop round-trip latency at 200 Hz | p99 ≈ 120–150 µs, avg ≈ 50–60 µs |
> | Selftest: REPLY-blocked → STALL_REPLY (stall 300 ms, poll 100 ms) | 485 ms |
> | Priority inversion flagged after blocking | ≈ 600 ms |
> | Full-system scan (20 processes, 126 threads) | ≈ 10 ms per scan under KVM |

---

## Part 1: Devpost form

### Project name
QNX-Sentinel

### Tagline (≤ 200 chars)
A native QNX 8.0 resource manager that catches IPC stalls, deadlocks and priority inversions from kernel truth, kills the hung server in under a second, and drafts your secpol.

### Category
Developer Tooling & Host Tools. Also entering the bonus prize **Best use of QNX-specific Technologies**.

### Built with
`c17` · `qnx-sdp-8.0` · `qcc` · `qnx-neutrino` · `resource-manager` · `message-passing` · `procfs` · `qemu` · `mkqnximage` · `bash`

### Links
- Repository (MIT, public): https://github.com/AbdoulayeSowq/qnx-sentinel
- Video (YouTube, public, < 3 min): `<your YouTube URL>`

---

### Inspiration

On QNX, almost everything is a process talking to another process through synchronous message passing. That is the source of QNX's isolation and determinism. It also means that when one server forgets a `MsgReply()` on a rare error path, every client behind it freezes in `REPLY` state, and nothing tells you. In a robot arm, a vehicle or an infusion pump, a "frozen but not crashed" process is the worst kind of failure.

The kernel already knows exactly which thread waits on which server. We wanted a tool that *listens* to that knowledge continuously, acts on it in real time, and also uses it to help teams stop running everything as root.

### What it does

QNX-Sentinel mounts **`/dev/sentinel`**, a real QNX resource manager. Its SCHED_FIFO monitor thread samples every thread in the system 10 times per second through procfs (`DCMD_PROC_TIDSTATUS`). For each thread blocked in `SEND` or `REPLY`, it reads the server pid, channel and connection straight from the kernel (`blocked.connect`), then:

- **Detects stalls**: `STALL_SEND` (the server never calls `MsgReceive`) and `STALL_REPLY` (the server received but never replied). Each blocking episode is tracked across scans with an anti-false-positive rule: the thread's CPU time must not change. A blocked thread cannot run, so many short `MsgSend()` calls never look like one long stall.
- **Detects deadlocks**: cycles in the process wait-for graph, reported with the cycle path (`pidA->pidB->pidA`).
- **Detects priority inversion**: a high-priority client SEND-blocked on a server that has no thread in `RECEIVE` and runs below the client's priority. This is exactly what happens when priority inheritance is disabled with `_NTO_CHF_FIXED_PRIORITY`.
- **Recovers**: with `action=kill`, it sends SIGKILL to the hung server, once per incident. The kernel unblocks every client, the supervisor restarts the server, and the clients reconnect. In our QEMU runs the control loops were back after **834–1019 ms** (budget: 800 ms threshold + 100 ms sampling + restart).
- **Profiles latency**: instrumented clients time each `MsgSend()`→`MsgReply()` round trip with `ClockCycles()` and push samples via `devctl`. Sentinel serves min/avg/p50/p99/max per channel, in microseconds.
- **Drafts least-privilege security policy**: `sentinel_cli gen-secpol` turns the observed IPC topology into QNX 8.0 `type` declarations and `allow <client>_t <server>_t:channel connect;` rules, each annotated with its evidence.

You can use it three ways:
- `cat` and `echo` on `/dev/sentinel`;
- a binary devctl API;
- `sentinel_cli`, an ANSI dashboard that redraws the instant an alert is raised, because alerts are pushed as **registered pulses** (`MsgRegisterEvent` + `MsgDeliverEvent`). It also has a one-command `selftest`.

### How we built it

- **C17**, built with **qcc** for `x86_64` and `aarch64le`. No external dependency: everything lives in QNX libc.
- **Resource manager**: `dispatch_create`, `resmgr_attach`, `iofunc_func_init`; custom `io_read` (text/JSON), `io_write` (command protocol), `io_devctl` (9 commands encoded with `__DIOF/__DIOT/__DIOTF/__DION`) and `io_close_ocb`.
- **Deferred replies**: the fault-injection devctl returns `_RESMGR_NOREPLY` and the reply is sent later with `MsgReply()` from the monitor thread. This creates a *genuine* REPLY-blocked client that Sentinel must detect *about itself*: an end-to-end self-test that needs no other process.
- **QNX 8.0 secure events**: clients call `MsgRegisterEvent(&ev, fd)` before arming. Sentinel stores the 64-bit `rcvid_t` and calls `MsgDeliverEvent()` on every alert.
- **Real-time discipline**:
  - the monitor runs at SCHED_FIFO 40 on absolute deadlines (`clock_nanosleep(TIMER_ABSTIME)`);
  - snapshots are double-buffered: the scan runs outside the lock, only the analysis runs under it;
  - memory is fixed (about 1.3 MiB of snapshots allocated once, plus about 380 KiB static), with no heap allocation in the scan/analysis/alert path;
  - scan cost is measured with `ClockCycles()` and exposed live.
- **Isolation**: the monitor only talks to procnto. It never sends to an observed server, so a frozen server cannot freeze the watchdog.
- **Test bench**:
  - `demo_workload` spawns named processes (`posix_spawn`) that talk with native `ChannelCreate`/`ConnectAttach`/`MsgSend`/`MsgReceive`/`MsgReply`;
  - it has two scenarios, a server that "forgets" `MsgReply()` and a real cross-process priority inversion (`_NTO_CHF_FIXED_PRIORITY` server, priority-9 CPU hog on every core, priority-20 control loop);
  - a supervisor restarts the server and reaps every child.
- **Automation**: `scripts/run_qemu_demo.sh` builds the `mkqnximage` QEMU x86_64 target, deploys over scp, and runs selftest → hang scenario → secpol export → clean shutdown over ssh (`make autotest`).

### Judging criteria, point by point

**Technological Implementation.** The project is not a wrapper around a Linux tool. It is a QNX resource manager in the pathname space, built on procfs debug structures, deferred replies, registered events, SCHED_FIFO scheduling and the system page. Each of these is a QNX-specific mechanism, and the repository's README maps each one to the function that uses it. It builds with `qcc` for two architectures with `-Wall -Wextra` and more, runs on QNX 8.0 under QEMU, and ships an automated end-to-end test.

**Design.** It is one device node with three interfaces for three audiences: shell users (`cat`/`echo`), programs (devctl ABI with static size checks), and operators (TUI, `selftest`, `gen-secpol`). Running the demo takes three commands, and `make autotest` reproduces everything with a single command.

**Potential Impact.** QNX serves markets where a frozen process is a safety event: industrial robotics (a control loop REPLY-blocked on a bus driver that hit an error path), software-defined vehicles and ADAS (a perception service waiting behind low-priority work), and medical devices (two services that call each other synchronously during an alarm flow). Sentinel turns these silent hangs into alerts within `stall + poll`, plus an optional automated recovery, using information only a real-time microkernel exposes this precisely. The same data also helps with security: it drafts the secpol that lets those services stop running as root.

**Innovation & AI Creativity.** The non-obvious idea is to treat the kernel's own IPC wait states as a **live wait-for graph** and use it for three things at once: fault detection, automated recovery, and least-privilege policy synthesis. Other details we are proud of:
- the CPU-time episode trick, which separates a long stall from many short calls;
- a watchdog that proves itself by creating a real REPLY-blocked thread with a deferred reply;
- a demo that deliberately turns *off* priority inheritance to show why QNX has it.

The project does not embed an AI model. Its creativity is in the systems design.

### Why it fits *Best use of QNX-specific Technologies*

It uses the mechanisms the bonus lists:
- **native message passing** (`MsgSend`/`MsgReceive`/`MsgReply`, deferred `MsgReply`, `MsgDeliverEvent`, pulses, `MsgRegisterEvent`);
- **resource managers** (`/dev/sentinel` with read/write/devctl);
- the **microkernel architecture** itself (introspection of SEND/REPLY/RECEIVE states through procnto);
- **real-time services** (SCHED_FIFO monitor, `ClockCycles`, priority inheritance and `_NTO_CHF_FIXED_PRIORITY`);
- **security policies** (secpol generation from observed channels).

None of it would make sense on a monolithic kernel.

### Challenges we ran into
- **Telling a stall from traffic.** A 200 Hz client is caught in `REPLY` at almost every sample. We solved it with episode tracking keyed on the thread's CPU time.
- **Testing the watchdog without trusting the workload.** We solved it with a deferred reply that makes the test client genuinely REPLY-blocked on Sentinel itself.
- **Getting a real priority inversion on QNX.** Priority inheritance normally prevents it. The demo must disable it with `_NTO_CHF_FIXED_PRIORITY` and starve every CPU at an intermediate priority.
- **Keeping the observer out of the deadlock.** We solved it with the rule that the monitor never messages an observed server.

### Accomplishments that we're proud of
- **About one second** (834–1019 ms) from hang to a recovered control loop on QEMU, with no change to the hung program.
- A `selftest` that validates every path (pulses, deferred reply, detection, recovery) in about 3 seconds.
- Zero heap allocation in the real-time path, with the memory footprint measured and documented.

### What we learned
How much the QNX kernel exposes through procfs (`blocked.connect`, `sutime`, priorities), the QNX 8.0 secure-event model (`MsgRegisterEvent` before `MsgDeliverEvent`), and how deferred replies make resource managers far more expressive.

### What's next for QNX-Sentinel
- Integration with the QNX High Availability Manager (HAM), so recovery delegates to existing supervision policies.
- Optional tracelogger mode for kernel-side latency on demand.
- Qnet-wide topology across nodes.
- Turning `gen-secpol` into a closed loop: observe, generate, compile with `secpolcompile`, verify.
- A codelab: *"Your first QNX 8.0 resource manager with devctl and deferred replies"*.

---

## Part 2: Video script (target 2:30, hard limit 3:00)

**Setup before recording**

`scripts/record_video.sh` runs the whole demo for you. It boots the VM and deploys the binaries if needed, starts `sentinel_resmgr` off camera, and opens a tmux session `sentinel-video`: **left** pane for the dashboard, **right** pane for commands. Each Enter in the prompter types the next command from the table below and prints the voice-over line to read.

```bash
sudo apt install tmux obs-studio            # once
source ~/qnx800/qnxsdp-env.sh
scripts/record_video.sh                     # terminal 1: the prompter (not recorded)
tmux attach -t sentinel-video               # terminal 2: full screen, large font -> RECORD THIS
```

- **Recording:** OBS Studio → *Screen Capture (PipeWire)* + *Mic/Aux*, 1920×1080, MP4. On GNOME, `Ctrl+Shift+Alt+R` also works but records without sound: record the voice separately, then merge with
  `ffmpeg -i screen.webm -i voice.m4a -c:v libx264 -c:a aac -shortest qnx-sentinel.mp4`.
- **Title card, diagram and closing card** (0:00–0:25, 2:10–2:30): slides or the README's ASCII architecture, inserted at editing.
- **Audio:** English voice-over, no copyrighted music (silence or royalty-free).
- **Numbers:** the voice-over gives the values from our runs; if yours differ on camera, say what the screen shows.

| Time | On screen | Exact commands typed | Voice-over (English) |
|---|---|---|---|
| **0:00–0:10** | Title card: *QNX-Sentinel — Deterministic IPC Watchdog for QNX 8.0* | — | "On QNX, everything is a process talking to another process with synchronous messages. That is its superpower, and its blind spot." |
| **0:10–0:25** | Simple diagram: client → server, server never replies, client frozen in REPLY | — | "If a server forgets one MsgReply, every client behind it freezes. No crash, no log. In a robot, a car or a medical device, that is the worst failure there is. QNX-Sentinel makes it visible, and fixes it." |
| **0:25–0:35** | Host terminal | `source ~/qnx800/qnxsdp-env.sh`<br>`make` | "It is plain C17, built with qcc from QNX SDP 8.0, for x86-64 and ARM64." |
| **0:35–0:45** | QEMU console booting QNX 8.0, then ssh prompt | `make deploy`<br>`ssh root@<vm-ip>` | "Our target is a QNX 8.0 QEMU image from mkqnximage. One script builds it, boots it and deploys the binaries." |
| **0:45–0:55** | Target terminal: SELFTEST output, green PASS lines | `/tmp/sentinel_cli selftest` | "The watchdog is a real resource manager at /dev/sentinel. Its self-test creates a genuinely blocked thread using a deferred reply, and Sentinel catches it in under half a second. All checks pass." |
| **0:55–1:05** | Left pane: `sentinel_cli` dashboard, HEALTHY banner, empty topology | `/tmp/sentinel_cli` (left pane) | "This is the live dashboard. It does not poll for alerts: Sentinel pushes them as registered QNX pulses." |
| **1:05–1:15** | Right pane: demo logs, control_loop latency lines; left: latency table filling | `/tmp/demo_workload --simulate-hang --clients 3` (right pane) | "Here is a small robotics stack: a sensor hub serving three control loops at 200 hertz, each measuring its round-trip latency with ClockCycles. About 150 microseconds at p99." |
| **1:15–1:30** | Right: `FAULT INJECTED … MsgReply() deliberately skipped`. Left: banner turns red **IPC STALL**, edges in red, STALL_REPLY alerts | — | "At two seconds the sensor hub keeps receiving but stops replying. Every control loop is now frozen in REPLY state. Sentinel sees it from the kernel's own thread states: stall reply, on all three clients." |
| **1:30–1:40** | Left: `ACTION … SIGKILL sent to hung server`, then RECOVERED. Right: `restarted sensor_hub as pid …`, `RECOVERED: … after a ~900 ms outage` | — | "It kills the hung server once. The kernel releases every client, the supervisor restarts the hub, and the control loops are back in about one second, with zero changes to the buggy code." |
| **1:40–1:55** | Right: inversion scenario log. Left (dashboard still running): PRIO_INVERSION alert, "client prio 20 waits on server running at 8" | `/tmp/demo_workload --simulate-prio-inv --duration 9` | "Second failure: priority inversion. QNX normally prevents it with priority inheritance, so we turn that off on purpose with FIXED_PRIORITY. A priority-20 control loop now waits behind priority-8 work starved by a priority-9 hog. Sentinel flags it." |
| **1:55–2:10** | Right: generated policy scrolling: `type control_loop_t; … allow control_loop_t sensor_hub_t:channel connect;` | `/tmp/sentinel_cli gen-secpol -o /tmp/sentinel.secpol` and show the `type`/`allow` lines | "Finally, everything Sentinel observed becomes a security policy baseline: one type per service and one channel rule per real connection, each with its evidence. A first step towards services that no longer run as root." |
| **2:10–2:25** | Architecture diagram from the README: resmgr, monitor thread, procfs, pulses | — | "Under the hood: a QNX resource manager, procfs thread introspection, deferred replies, registered events, a SCHED_FIFO monitor with fixed memory that never messages the servers it watches, so it cannot be caught in their deadlock." |
| **2:25–2:30** | Closing card: repo URL, MIT, "QNX SDP 8.0 · QEMU x86_64 · aarch64le" | — | "QNX-Sentinel. Open source, built for QNX 8.0. Thanks for watching." |

**Recording checklist**
- [ ] Every number spoken matches what the screen shows.
- [ ] The QEMU / QNX 8.0 target is clearly visible (`uname -a` in a corner, or the boot banner).
- [ ] Total length ≤ 2:45, uploaded to YouTube as **Public**, link pasted in the form.
- [ ] No third-party logos, trademarks or music without permission.
