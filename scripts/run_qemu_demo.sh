#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The QNX-Sentinel Authors
#
# run_qemu_demo.sh - build, boot a QNX 8.0 QEMU x86_64 target, deploy and
# (optionally) run the QNX-Sentinel end-to-end test on it.
#
# Usage:
#   scripts/run_qemu_demo.sh [--deploy-only | --auto-test | --demo]
#                            [--arch x86_64] [--ip ADDR] [--image-dir DIR]
#                            [--no-boot] [--rebuild-image]
#
# Modes:
#   (default)      build if needed, boot/reuse the VM, deploy, print next steps
#   --deploy-only  same, without the hints
#   --auto-test    deploy, then run remotely:
#                    1. sentinel_resmgr -d
#                    2. sentinel_cli selftest
#                    3. demo_workload --simulate-hang (8 s) + alerts
#                    4. sentinel_cli gen-secpol -> sentinel_generated.secpol
#                    5. stop sentinel_resmgr, fetch logs + policy locally
#   --demo         deploy, start resmgr + hang scenario in background on the
#                  target, and open the live dashboard over ssh -t
#
# Environment:
#   QNX_VM_IP     target IP (skips discovery)          SSH_USER  (default root)
#   SSH_IDENT     public key baked into the image for root login
#                 (default: first of ~/.ssh/id_ed25519.pub, ~/.ssh/id_rsa.pub,
#                 ~/.ssh/*.pub). The matching private key is used by ssh/scp.
#   SSH_PASS      password (only with sshpass, e.g. for SSH_USER=qnxuser)
#   MKQNXIMAGE_OPTS  extra options for the first mkqnximage image build
#
# Facts from mkqnximage (QNX SDP 8.0), verified against its --help/scripts:
#   * root can only log in over ssh with a key: the image is built with
#     --ssh-ident=<public key>.
#   * --run=-h boots QEMU headless in the background; --getip prints the IP;
#     --noprompt makes mkqnximage fail instead of asking questions.
#   * networking defaults to "nat": QEMU's bridge helper on virbr0 (libvirt)
#     or br0 + dnsmasq. One-time host setup needs root, see check_host_net().

set -euo pipefail

# --------------------------------------------------------------------------
# Defaults and argument parsing
# --------------------------------------------------------------------------
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MKQ_TOOLS="$(cd "$(dirname "$(command -v mkqnximage 2>/dev/null || echo /nonexistent/bin/x)")/../mkqnximage" 2>/dev/null && pwd || true)"
ARCH="x86_64"
MODE="default"
IMAGE_DIR="${REPO}/qemu-image"
VM_IP="${QNX_VM_IP:-}"
SSH_USER="${SSH_USER:-root}"
BOOT=1
REBUILD_IMAGE=0
REMOTE_DIR="/tmp"
BINS=(sentinel_resmgr sentinel_cli demo_workload)
ARTIFACTS="${REPO}/build/qemu-artifacts"
CTL_DIR="$(mktemp -d "${TMPDIR:-/tmp}/sentinel-ssh.XXXXXX")"

c_info=$'\033[36m'; c_ok=$'\033[32m'; c_err=$'\033[31m'; c_off=$'\033[0m'
[[ -t 1 ]] || { c_info=""; c_ok=""; c_err=""; c_off=""; }
info() { printf '%s==>%s %s\n' "$c_info" "$c_off" "$*"; }
ok()   { printf '%s ok%s %s\n' "$c_ok" "$c_off" "$*"; }
die()  { printf '%serror:%s %s\n' "$c_err" "$c_off" "$*" >&2; exit 1; }

usage() { sed -n '5,37p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --deploy-only)   MODE="deploy" ;;
        --auto-test)     MODE="autotest" ;;
        --demo)          MODE="demo" ;;
        --arch)          ARCH="${2:?--arch needs a value}"; shift ;;
        --ip)            VM_IP="${2:?--ip needs a value}"; shift ;;
        --image-dir)     IMAGE_DIR="${2:?--image-dir needs a value}"; shift ;;
        --no-boot)       BOOT=0 ;;
        --rebuild-image) REBUILD_IMAGE=1 ;;
        -h|--help)       usage 0 ;;
        *)               printf 'unknown option: %s\n\n' "$1" >&2; usage 1 ;;
    esac
    shift
done

[[ "$ARCH" == "x86_64" || "$ARCH" == "aarch64le" ]] || die "unsupported --arch $ARCH"
BUILD_DIR="${REPO}/build/${ARCH}"

cleanup() {
    # Close the multiplexed SSH master connection, if any.
    if [[ -n "${VM_IP}" && -S "${CTL_DIR}/ctl" ]]; then
        ssh -o ControlPath="${CTL_DIR}/ctl" -O exit "${SSH_USER}@${VM_IP}" >/dev/null 2>&1 || true
    fi
    rm -rf "${CTL_DIR}"
}
trap cleanup EXIT

# --------------------------------------------------------------------------
# 1. QNX SDP environment
# --------------------------------------------------------------------------
if [[ -z "${QNX_TARGET:-}" || -z "${QNX_HOST:-}" ]]; then
    die "QNX SDP environment not set. Run first:
       source ~/qnx800/qnxsdp-env.sh"
fi
command -v qcc >/dev/null 2>&1 || die "qcc not in PATH (re-source qnxsdp-env.sh)"
command -v ssh >/dev/null 2>&1 || die "ssh not found (sudo apt install openssh-client)"
command -v scp >/dev/null 2>&1 || die "scp not found (sudo apt install openssh-client)"
ok "QNX SDP: QNX_HOST=${QNX_HOST}"

# --------------------------------------------------------------------------
# 2. Binaries
# --------------------------------------------------------------------------
missing=0
for b in "${BINS[@]}"; do [[ -x "${BUILD_DIR}/${b}" ]] || missing=1; done
if [[ $missing -eq 1 ]]; then
    info "building QNX-Sentinel for ${ARCH}"
    make -C "${REPO}" ARCH="${ARCH}"
fi
for b in "${BINS[@]}"; do
    [[ -x "${BUILD_DIR}/${b}" ]] || die "missing ${BUILD_DIR}/${b} after make"
done
ok "binaries in ${BUILD_DIR}: ${BINS[*]}"

# --------------------------------------------------------------------------
# SSH helpers (one multiplexed connection => at most one password prompt)
# --------------------------------------------------------------------------
SSH_OPTS=(
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o LogLevel=ERROR
    -o ConnectTimeout=5
    -o ServerAliveInterval=5
    -o ServerAliveCountMax=3
    -o ControlMaster=auto
    -o ControlPath="${CTL_DIR}/ctl"
    -o ControlPersist=120
)
SSH_PREFIX=()
if [[ -n "${SSH_PASS:-}" ]]; then
    if command -v sshpass >/dev/null 2>&1; then
        SSH_PREFIX=(sshpass -p "${SSH_PASS}")
    else
        info "SSH_PASS set but sshpass not installed: you will be prompted once"
    fi
fi

# Key used for root login (baked into the image with --ssh-ident).
if [[ -z "${SSH_IDENT:-}" ]]; then
    for k in "${HOME}/.ssh/id_ed25519.pub" "${HOME}/.ssh/id_rsa.pub" "${HOME}"/.ssh/*.pub; do
        [[ -f "$k" ]] && { SSH_IDENT="$k"; break; }
    done
fi
if [[ -n "${SSH_IDENT:-}" && -f "${SSH_IDENT%.pub}" ]]; then
    SSH_OPTS+=(-i "${SSH_IDENT%.pub}" -o IdentitiesOnly=yes)
fi

rssh() { "${SSH_PREFIX[@]}" ssh "${SSH_OPTS[@]}" "${SSH_USER}@${VM_IP}" "$@"; }
rssh_tty() { "${SSH_PREFIX[@]}" ssh -t "${SSH_OPTS[@]}" "${SSH_USER}@${VM_IP}" "$@"; }
rscp() { "${SSH_PREFIX[@]}" scp "${SSH_OPTS[@]}" "$@"; }

ssh_ready() {
    [[ -n "${VM_IP}" ]] || return 1
    "${SSH_PREFIX[@]}" ssh "${SSH_OPTS[@]}" -o BatchMode="$([[ ${#SSH_PREFIX[@]} -gt 0 ]] && echo no || echo yes)" \
        "${SSH_USER}@${VM_IP}" true >/dev/null 2>&1
}

# --------------------------------------------------------------------------
# 3. QEMU image and VM
# --------------------------------------------------------------------------
discover_ip() {
    [[ -n "${VM_IP}" ]] && return 0
    VM_IP="$(cd "${IMAGE_DIR}" 2>/dev/null && mkqnximage --getip 2>/dev/null \
             | grep -Eo '([0-9]{1,3}\.){3}[0-9]{1,3}' | head -n1 || true)"
    # Fallback (mkqnximage --getip needs the 'arp' tool from net-tools):
    # take the VM's MAC from its QEMU command line and look it up in the
    # libvirt DHCP leases, then in the kernel neighbour table.
    if [[ -z "${VM_IP}" ]]; then
        local mac
        mac="$(pgrep -a qemu-system 2>/dev/null | grep -o 'mac=[0-9a-fA-F:]*' | head -n1 | cut -d= -f2 || true)"
        if [[ -n "$mac" ]]; then
            VM_IP="$( { grep -h -B2 -i "\"${mac}\"" /var/lib/libvirt/dnsmasq/*.status 2>/dev/null || true; } \
                     | grep -Eo '([0-9]{1,3}\.){3}[0-9]{1,3}' | tail -n1)"
            [[ -z "${VM_IP}" ]] && VM_IP="$(ip neigh 2>/dev/null | grep -i "$mac" \
                     | grep -Eo '^([0-9]{1,3}\.){3}[0-9]{1,3}' | head -n1 || true)"
        fi
    fi
    [[ -n "${VM_IP}" ]]
}

# mkqnximage's own network check (qemu/check-net). With MKQNXIMAGE_NOPROMPT
# it only reports; the fix needs root, so we print the exact command.
check_host_net() {
    command -v qemu-system-x86_64 >/dev/null 2>&1 || die "QEMU is not installed. Run once:
       sudo apt install qemu-system-x86 qemu-utils bridge-utils libvirt-daemon-system libvirt-clients"
    command -v brctl >/dev/null 2>&1 || [[ -x /sbin/brctl ]] || die "brctl missing. Run once:
       sudo apt install bridge-utils"
    if ! TOOL_DIR="${MKQ_TOOLS}" MKQNXIMAGE_NOPROMPT=1 "${MKQ_TOOLS}/qemu/check-net" qemu-system-x86_64 >/dev/null 2>&1; then
        die "QEMU networking is not configured yet. Run once (asks for your sudo password):
       sudo virsh net-start default; sudo virsh net-autostart default
       TOOL_DIR=${MKQ_TOOLS} ${MKQ_TOOLS}/qemu/check-net qemu-system-x86_64
   (sets qemu-bridge-helper setuid and allows virbr0/br0 in bridge.conf; with
    libvirt installed it reuses virbr0, otherwise it creates br0 + dnsmasq)"
    fi
}

# Builds the image (first time) and boots it headless in one step.
build_and_boot_image() {
    command -v mkqnximage >/dev/null 2>&1 || die "mkqnximage not found (part of QNX SDP 8.0)"
    [[ -n "${SSH_IDENT:-}" && -f "${SSH_IDENT}" ]] || die "no ssh public key found; create one with:
       ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519"
    check_host_net
    mkdir -p "${IMAGE_DIR}"
    local opts=(--type=qemu --arch="${ARCH}" --ssh-ident="${SSH_IDENT}" --noprompt --run=-h)
    # shellcheck disable=SC2206  # intentional word splitting of user options
    [[ -n "${MKQNXIMAGE_OPTS:-}" ]] && opts+=(${MKQNXIMAGE_OPTS})
    [[ $REBUILD_IMAGE -eq 1 ]] && opts+=(--force --build)
    info "building + booting QEMU image in ${IMAGE_DIR} (a few minutes): mkqnximage ${opts[*]}"
    # Output goes to a log: the QEMU process started by mkqnximage inherits
    # its stdout and would otherwise keep any pipe on this script open.
    if ! (cd "${IMAGE_DIR}" && mkqnximage "${opts[@]}" >"${IMAGE_DIR}/mkqnximage.log" 2>&1 </dev/null); then
        tail -n 20 "${IMAGE_DIR}/mkqnximage.log" >&2
        die "mkqnximage failed (full log: ${IMAGE_DIR}/mkqnximage.log)"
    fi
    touch "${IMAGE_DIR}/.sentinel-image-built"
    ok "image built and VM started (headless)"
}

boot_vm() {
    check_host_net
    info "booting the existing image headless: mkqnximage --run=-h"
    if ! (cd "${IMAGE_DIR}" && mkqnximage --noprompt --run=-h >"${IMAGE_DIR}/mkqnximage.log" 2>&1 </dev/null); then
        tail -n 20 "${IMAGE_DIR}/mkqnximage.log" >&2
        die "mkqnximage --run failed (full log: ${IMAGE_DIR}/mkqnximage.log)"
    fi
}

wait_for_ssh() {
    info "waiting for the target to answer on ssh (up to 180 s)"
    for _ in $(seq 1 60); do
        if discover_ip && ssh_ready; then return 0; fi
        sleep 3
    done
    return 1
}

if ! ssh_ready; then
    if [[ -z "${QNX_VM_IP:-}" ]] && discover_ip && ssh_ready; then
        :                                           # VM already running
    elif [[ -n "${QNX_VM_IP:-}" ]]; then
        :                                           # explicit target, no local image
    elif [[ $BOOT -eq 1 ]]; then
        if [[ $REBUILD_IMAGE -eq 1 || ! -f "${IMAGE_DIR}/.sentinel-image-built" ]]; then
            build_and_boot_image
        else
            boot_vm
        fi
        VM_IP=""
        wait_for_ssh || true
    fi
fi

if [[ -z "${VM_IP}" ]]; then
    die "cannot determine the VM IP. Try: (cd ${IMAGE_DIR} && mkqnximage --getip), then rerun with --ip ADDR"
fi
if ! ssh_ready; then
    info "key login failed (image built with another key? rebuild with --rebuild-image); trying interactive login"
    rssh true || die "cannot ssh to ${SSH_USER}@${VM_IP}"
fi
ok "target reachable: ${SSH_USER}@${VM_IP} ($(rssh uname -sr 2>/dev/null || echo '?'))"

# --------------------------------------------------------------------------
# 4. Deploy
# --------------------------------------------------------------------------
info "deploying to ${VM_IP}:${REMOTE_DIR}"
# QNX refuses to overwrite a running executable ("dest open ... Failure"):
# stop any previous instance (resmgr, dashboard, demo roles) first.
rssh "slay -f -Q sentinel_resmgr sentinel_cli demo_workload sensor_hub control_loop maintenance_task cpu_hog >/dev/null 2>&1; sleep 1; cd ${REMOTE_DIR} && rm -f ${BINS[*]}" || true
srcs=()
for b in "${BINS[@]}"; do srcs+=("${BUILD_DIR}/${b}"); done
rscp "${srcs[@]}" "${SSH_USER}@${VM_IP}:${REMOTE_DIR}/"
rssh "cd ${REMOTE_DIR} && chmod 755 ${BINS[*]} && ls -l ${BINS[*]}"
ok "deployed"

# --------------------------------------------------------------------------
# 5. Modes
# --------------------------------------------------------------------------
R="${REMOTE_DIR}"
stop_remote_resmgr() {
    rssh "slay -f sentinel_resmgr >/dev/null 2>&1; sleep 1; ls /dev/sentinel >/dev/null 2>&1 && echo 'warning: /dev/sentinel still present' || echo '/dev/sentinel removed'" || true
}

case "${MODE}" in
deploy)
    ;;

default)
    cat <<EOF

Next steps (on the target: ssh ${SSH_USER}@${VM_IP}):
  ${R}/sentinel_resmgr -d >/tmp/sentinel_resmgr.log 2>&1 </dev/null
  ${R}/sentinel_cli selftest
  ${R}/demo_workload --simulate-hang --clients 3 &      # in one ssh session
  ${R}/sentinel_cli                                     # dashboard in another (q to quit)
  ${R}/sentinel_cli gen-secpol -o /tmp/sentinel_generated.secpol

Or run everything automatically:  scripts/run_qemu_demo.sh --auto-test
EOF
    ;;

autotest)
    mkdir -p "${ARTIFACTS}"
    status=0

    info "[1/5] starting sentinel_resmgr -d"
    stop_remote_resmgr >/dev/null
    rssh "${R}/sentinel_resmgr -d -v >/tmp/sentinel_resmgr.log 2>&1 </dev/null; sleep 1; ls -l /dev/sentinel" \
        || die "sentinel_resmgr did not come up (see /tmp/sentinel_resmgr.log on target)"
    ok "/dev/sentinel is up"

    info "[2/5] sentinel_cli selftest"
    if rssh "${R}/sentinel_cli --no-color selftest"; then ok "selftest passed"; else status=1; printf '%sselftest FAILED%s\n' "$c_err" "$c_off"; fi

    info "[3/5] demo_workload --simulate-hang (8 s, 2 clients)"
    rssh "${R}/demo_workload --simulate-hang --clients 2 --duration 8" || status=1
    info "alerts raised during the scenario:"
    alerts="$(rssh "${R}/sentinel_cli --no-color alerts" || true)"
    printf '%s\n' "${alerts}" | tail -n 20
    printf '%s\n' "${alerts}" >"${ARTIFACTS}/sentinel_alerts.txt"
    if grep -q "ACTION" <<<"${alerts}"; then
        ok "hung sensor_hub was killed by QNX-Sentinel"
    else
        status=1; printf '%sno ACTION alert found%s\n' "$c_err" "$c_off"
    fi

    info "[4/5] gen-secpol"
    rssh "${R}/sentinel_cli gen-secpol -o /tmp/sentinel_generated.secpol && cat /tmp/sentinel_generated.secpol" || status=1
    rscp "${SSH_USER}@${VM_IP}:/tmp/sentinel_generated.secpol" "${ARTIFACTS}/" || status=1
    rssh "${R}/sentinel_cli --no-color status" >"${ARTIFACTS}/sentinel_status.txt" || true

    info "[5/5] stopping sentinel_resmgr"
    stop_remote_resmgr
    rscp "${SSH_USER}@${VM_IP}:/tmp/sentinel_resmgr.log" "${ARTIFACTS}/" || true

    echo
    if [[ $status -eq 0 ]]; then
        ok "AUTO-TEST PASSED - artifacts in ${ARTIFACTS}"
    else
        printf '%sAUTO-TEST FAILED%s - see output above and %s\n' "$c_err" "$c_off" "${ARTIFACTS}"
    fi
    exit "${status}"
    ;;

demo)
    stop_remote_resmgr >/dev/null
    rssh "${R}/sentinel_resmgr -d >/tmp/sentinel_resmgr.log 2>&1 </dev/null; sleep 1; ls -l /dev/sentinel"
    rssh "nohup ${R}/demo_workload --simulate-hang --clients 3 --duration 60 >/tmp/demo_workload.log 2>&1 </dev/null &"
    info "dashboard (press q to quit); workload log on target: /tmp/demo_workload.log"
    rssh_tty "${R}/sentinel_cli" || true
    rssh "cat /tmp/demo_workload.log" || true
    stop_remote_resmgr
    ;;
esac
