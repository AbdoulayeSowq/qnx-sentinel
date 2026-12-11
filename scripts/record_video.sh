#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The QNX-Sentinel Authors
#
# record_video.sh - "director" for the demo video (docs/DEVPOST_AND_VIDEO.md).
#
# It prepares the QNX 8.0 QEMU target, then opens a tmux session
# "sentinel-video" with two panes (left: live dashboard, right: commands).
# Default (automatic): after one Enter, it plays the whole demo by itself,
# each command sent only when the previous one has finished, with pauses
# sized for the voice-over. Nothing to touch while recording; the voice is
# laid over at editing (the prompter prints it with timestamps).
# --manual: one Enter per command instead.
#
# Usage:
#   terminal 1 (prompter) : scripts/record_video.sh [--manual]
#   terminal 2 (RECORDED) : tmux attach -t sentinel-video
#
# Requires: tmux on the host, QNX SDP env sourced, ssh key as for
# run_qemu_demo.sh. Environment: SSH_IDENT, QNX_VM_IP (optional).

set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SESSION="sentinel-video"
MANUAL=0
[[ "${1:-}" == "--manual" ]] && MANUAL=1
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

# ---- 2. clean target state (off camera); the resmgr is started ON camera --
"${SSH_Q[@]}" 'slay -f -Q sentinel_resmgr sentinel_cli demo_workload >/dev/null 2>&1; rm -rf /tmp/sentinel-demo; true' \
    || die "cannot reach the target over ssh"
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
  1. In the terminal you will RECORD: ${B}tmux attach -t ${SESSION}${O}
     then F11 (full screen) and Ctrl/+ 3-4 times (large font).
  2. Start the screen recorder (screen or that window only).
  3. Come back here and press Enter ONCE. $( ((MANUAL)) && echo "(manual mode: one Enter per command)" || echo "Then don't touch anything until 'Done'." )

EOF
read -r -p "Press Enter to start the demo... " _ </dev/tty || true
T0=$(date +%s)

# Wait until a pane is idle. Host pane: its foreground command is the shell.
# Target pane (inside ssh): the remote prompt '# ' is the last non-empty line.
wait_idle() {   # wait_idle <pane> <host|target> <max seconds>
    local p="$1" where="$2" max="$3" i
    for ((i = 0; i < max * 4; i++)); do
        sleep 0.25
        if [[ "$where" == host ]]; then
            [[ "$(tmux display -p -t "$p" '#{pane_current_command}')" == bash ]] && return 0
        else
            tmux capture-pane -p -t "$p" | grep -v '^[[:space:]]*$' | tail -n1 | grep -qE '# ?$' && return 0
        fi
    done
}

# step <time> <voice-over> <pane> <host|target|bg> <command> <hold seconds>
step() {
    local t="$1" vo="$2" p="$3" where="$4" cmd="$5" hold="$6"
    printf '\n%s[%s]%s  (+%ss)  %sVOICE-OVER:%s %s\n' "$Y$B" "$t" "$O" "$(( $(date +%s) - T0 ))" "$C" "$O" "$vo"
    if ((MANUAL)); then
        read -r -p "   Enter to type: ${cmd:0:70}... " _ </dev/tty || true
    fi
    if [[ -n "$cmd" ]]; then
        tmux send-keys -t "$p" "$cmd" Enter
        case "$where" in
            host)   sleep 1; wait_idle "$p" host 120 ;;
            target) sleep 1; wait_idle "$p" target 60 ;;
            bg)     : ;;
        esac
    fi
    ((MANUAL)) || sleep "$hold"
}

step "0:25" "It is plain C17, built with qcc from QNX SDP 8.0, for x86-64 and ARM64." \
     "$R" host "clear; make clean >/dev/null; make 2>&1 | grep -E '^qcc .* -o build/x86_64/[a-z_]+ '" 3
step "0:35" "Our target is a QNX 8.0 QEMU image built with mkqnximage. One script builds it, boots it and deploys the binaries." \
     "$R" host "clear; make deploy 2>&1 | grep -E 'reachable|deployed|rwx'" 2
step "0:40" "(log in to the QNX target)" \
     "$R" target "${SSH_SHOWN}" 1
step "0:43" "We start the watchdog: a real resource manager that registers /dev/sentinel." \
     "$R" target "clear; uname -a; /tmp/sentinel_resmgr -d >/tmp/sentinel.log 2>&1; ls -l /dev/sentinel" 3
step "0:47" "Its self-test creates a genuinely blocked thread with a deferred reply, and Sentinel catches it in under half a second. All checks pass." \
     "$R" target "/tmp/sentinel_cli selftest" 5
step "0:55" "This is the live dashboard. It does not poll for alerts: Sentinel pushes them as registered QNX pulses." \
     "$L" bg "clear; ${SSH_SHOWN_TTY} /tmp/sentinel_cli watch" 7
step "1:05" "A small robotics stack: a sensor hub serving three 200 hertz control loops, each timing its round trip with ClockCycles - about 150 microseconds at p99. At two seconds the hub stops replying: every loop freezes in REPLY state. Sentinel sees it from the kernel's own thread states, kills the hung server once, the supervisor restarts it, and the loops are back in about one second." \
     "$R" target "clear; /tmp/demo_workload --simulate-hang --clients 3 --duration 25 2>&1 | grep -v 'msg/200Hz'" 4
step "1:40" "Second failure: priority inversion. QNX normally prevents it with priority inheritance, so we turn that off with FIXED_PRIORITY. A priority-20 control loop now waits behind priority-8 work starved by a priority-9 hog. Sentinel flags it." \
     "$R" target "clear; /tmp/demo_workload --simulate-prio-inv --duration 12 2>&1 | grep -v 'msg/200Hz'" 4
step "1:55" "Everything Sentinel observed becomes a security policy baseline: one type per service, one channel rule per real connection, each with its evidence." \
     "$R" target "clear; /tmp/sentinel_cli gen-secpol -o /tmp/sentinel.secpol && grep -E '^(type|allow|# [a-z_]+ ->)' /tmp/sentinel.secpol" 12
step "2:10" "Under the hood: a QNX resource manager, procfs thread introspection, deferred replies, registered events and a SCHED_FIFO monitor with fixed memory that never messages the servers it watches. QNX-Sentinel: open source, built for QNX 8.0. Thanks for watching. (architecture diagram / closing card: insert at editing)" \
     "$R" bg "" 0

printf '\n%sDone.%s Stop the recorder. Then clean up with:\n  tmux kill-session -t %s\n' "$G$B" "$O" "$SESSION"
printf 'Title card + intro voice-over (0:00-0:25): "On QNX, everything is a process talking to another\n'
printf 'process with synchronous messages. That is its superpower, and its blind spot. If a server forgets\n'
printf 'one MsgReply, every client behind it freezes. No crash, no log. QNX-Sentinel makes it visible, and fixes it."\n'
