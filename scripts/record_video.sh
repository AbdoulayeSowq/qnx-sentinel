#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The QNX-Sentinel Authors
#
# record_video.sh - "director" for the demo video (docs/DEVPOST_AND_VIDEO.md).
#
# It prepares the QNX 8.0 QEMU target, then opens a tmux session
# "sentinel-video" with two panes (left: live dashboard, right: commands).
# This script runs in ANOTHER terminal (the prompter, not recorded): at each
# Enter it types the next command into the right pane and shows the
# voice-over line to read.
#
# Usage:
#   terminal 1 (prompter) : scripts/record_video.sh
#   terminal 2 (RECORDED) : tmux attach -t sentinel-video
#
# Requires: tmux on the host, QNX SDP env sourced, ssh key as for
# run_qemu_demo.sh. Environment: SSH_IDENT, QNX_VM_IP (optional).

set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SESSION="sentinel-video"
B=$'\033[1m'; Y=$'\033[33m'; C=$'\033[36m'; G=$'\033[32m'; O=$'\033[0m'

die() { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }

command -v tmux >/dev/null 2>&1 || die "tmux missing: sudo apt install tmux"
[[ -n "${QNX_HOST:-}" ]] || die "QNX SDP environment not set: source ~/qnx800/qnxsdp-env.sh"

# ---- 1. target up, binaries deployed (boots the VM if needed) ----------
printf '%s==> preparing target (build, boot VM, deploy)%s\n' "$C" "$O"
OUT="$("${REPO}/scripts/run_qemu_demo.sh" --deploy-only 2>&1 | tee /dev/stderr)"
IP="$(printf '%s\n' "$OUT" | grep -Eo 'root@([0-9]{1,3}\.){3}[0-9]{1,3}' | head -n1 | cut -d@ -f2)"
IP="${QNX_VM_IP:-$IP}"
[[ -n "$IP" ]] || die "could not determine the VM IP (set QNX_VM_IP)"

if [[ -z "${SSH_IDENT:-}" ]]; then
    for k in "${HOME}/.ssh/id_ed25519.pub" "${HOME}/.ssh/id_rsa.pub" "${HOME}"/.ssh/*.pub; do
        [[ -f "$k" ]] && { SSH_IDENT="$k"; break; }
    done
fi
KEY="${SSH_IDENT%.pub}"
# What is typed on screen: short and readable.
SSH_SHOWN="ssh -i ${KEY/#$HOME/\~} -o LogLevel=ERROR root@${IP}"
SSH_SHOWN_TTY="ssh -t -i ${KEY/#$HOME/\~} -o LogLevel=ERROR root@${IP}"
SSH_Q=(ssh -i "$KEY" -o IdentitiesOnly=yes -o StrictHostKeyChecking=no
       -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=10 "root@${IP}")

# ---- 2. resource manager running, clean state (off camera) -------------
"${SSH_Q[@]}" 'slay -f sentinel_resmgr >/dev/null 2>&1; rm -rf /tmp/sentinel-demo;
               /tmp/sentinel_resmgr -d >/tmp/sentinel_resmgr.log 2>&1 </dev/null; sleep 0.5; ls /dev/sentinel' \
    || die "could not start sentinel_resmgr on the target"
# Accept the host key once so the on-screen ssh shows no prompt.
ssh-keygen -R "$IP" >/dev/null 2>&1 || true
ssh -i "$KEY" -o IdentitiesOnly=yes -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR \
    "root@${IP}" true

# ---- 3. tmux layout ---------------------------------------------------
tmux kill-session -t "$SESSION" 2>/dev/null || true
tmux new-session -d -s "$SESSION" -x 220 -y 55 -c "$REPO"
tmux set -t "$SESSION" status off
tmux split-window -h -t "$SESSION:0" -c "$REPO" -l 45%
L="$SESSION:0.0"; R="$SESSION:0.1"
for p in "$L" "$R"; do
    tmux send-keys -t "$p" "export PS1='\\[\\e[1;32m\\]host\\[\\e[0m\\]:\\w\\$ '; clear" Enter
done
tmux send-keys -t "$L" "clear; echo; echo '   QNX-Sentinel  -  dashboard pane'" Enter
tmux send-keys -t "$R" "clear" Enter

cat <<EOF

${G}${B}Ready.${O}
  1. In the terminal you will RECORD (full screen, large font):
         ${B}tmux attach -t ${SESSION}${O}
  2. Start the screen recorder, then come back here.
  Each Enter below types the next command in the recorded panes.

EOF

step() {   # step "<time>" "<voice-over>" <pane> "<command>" [<pane> "<command>"]...
    local t="$1" vo="$2"; shift 2
    printf '\n%s[%s]%s %s\n' "$Y$B" "$t" "$O" "${C}VOICE-OVER:${O} $vo"
    if [[ $# -gt 0 ]]; then
        printf '   next: %s\n' "$2"
        read -r -p "   press Enter to type it... " _ </dev/tty
        while [[ $# -ge 2 ]]; do
            tmux send-keys -t "$1" "$2" Enter
            shift 2
        done
    else
        read -r -p "   (no command) press Enter when done... " _ </dev/tty
    fi
}

step "0:00-0:25" "On QNX, everything is a process talking to another process with synchronous messages. That is its superpower, and its blind spot. If a server forgets one MsgReply, every client behind it freezes. No crash, no log. QNX-Sentinel makes it visible, and fixes it. (title card / diagram: insert at editing)"
step "0:25-0:35" "It is plain C17, built with qcc from QNX SDP 8.0, for x86-64 and ARM64." \
     "$R" "clear; make clean >/dev/null; make 2>&1 | grep -E '^qcc .* -o build/x86_64/[a-z_]+ '"
step "0:35-0:45" "Our target is a QNX 8.0 QEMU image built with mkqnximage. One script builds it, boots it and deploys the binaries." \
     "$R" "clear; make deploy 2>&1 | tail -6" \
     "$R" "${SSH_SHOWN}"
step "0:45-0:55" "The watchdog is a real resource manager at /dev/sentinel. Its self-test creates a genuinely blocked thread with a deferred reply, and Sentinel catches it in under half a second. All checks pass." \
     "$R" "clear; uname -a; ls -l /dev/sentinel; /tmp/sentinel_cli selftest"
step "0:55-1:05" "This is the live dashboard. It does not poll for alerts: Sentinel pushes them as registered QNX pulses." \
     "$L" "clear; ${SSH_SHOWN_TTY} /tmp/sentinel_cli watch"
step "1:05-1:40" "A small robotics stack: a sensor hub serving three 200 hertz control loops, each timing its round trip with ClockCycles - about 150 microseconds at p99. At two seconds the hub stops replying: every loop freezes in REPLY state. Sentinel sees it from the kernel's own thread states, kills the hung server once, the supervisor restarts it, and the loops are back in under a second." \
     "$R" "clear; /tmp/demo_workload --simulate-hang --clients 3 --duration 12 2>&1 | grep -v 'msg/200Hz'"
step "1:40-1:55" "Second failure: priority inversion. QNX normally prevents it with priority inheritance, so we turn that off with FIXED_PRIORITY. A priority-20 control loop now waits behind priority-8 work starved by a priority-9 hog. Sentinel flags it." \
     "$R" "clear; /tmp/demo_workload --simulate-prio-inv --duration 9 2>&1 | grep -v 'msg/200Hz'"
step "1:55-2:10" "Everything Sentinel observed becomes a security policy baseline: one type per service, one channel rule per real connection, each with its evidence." \
     "$R" "clear; /tmp/sentinel_cli gen-secpol -o /tmp/sentinel.secpol && grep -E '^(type|allow|# [a-z_]+ ->)' /tmp/sentinel.secpol"
step "2:10-2:30" "Under the hood: a QNX resource manager, procfs thread introspection, deferred replies, registered events and a SCHED_FIFO monitor with fixed memory that never messages the servers it watches. QNX-Sentinel: open source, built for QNX 8.0. Thanks for watching. (architecture diagram / closing card: insert at editing)"

printf '\n%sDone.%s Stop the recorder. Clean up with:\n  tmux kill-session -t %s\n' "$G$B" "$O" "$SESSION"
printf '  (the dashboard keeps running in the left pane until you press q in it)\n'
