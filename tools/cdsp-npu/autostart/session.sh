#!/bin/bash
# SPDX-License-Identifier: MIT
# Bring the NPU services up (or down) for the current boot only. launchd forgets
# all of it at the next boot, so a boot entry without the NPU keeps the stock
# Apple services and nothing is left behind after a crash or a hard reset.
set -uo pipefail
PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH
dir=$(cd -P "$(dirname "$0")" && pwd)
stock=/System/Library/LaunchDaemons
apple=(com.apple.aneuserd com.apple.aned)

say() { echo "$(date '+%F %T') x1e-npu: $*"; }
skip() { say "$* NPU left off."; exit 0; }
fail() { say "$*"; exit 1; }
loaded() { launchctl print "system/$1" >/dev/null 2>&1; }
gone() { ! loaded "$1"; }
running() { launchctl print "system/$1" 2>/dev/null | grep -q 'state = running'; }
# launchd refuses (error 5, no log) to bootstrap a plist from under /usr/local/libexec.
# It keeps the job in memory, so a private copy under /var/run is enough.
load() {
    local tmp rc=0
    tmp=$(mktemp -d /private/var/run/x1e-npu.XXXXXX) || return 1
    cp "$dir/$1.plist" "$tmp/" && launchctl bootstrap system "$tmp/$1.plist" || rc=1
    rm -f "$tmp/$1.plist"
    rmdir "$tmp"
    return "$rc"
}
npud_online() { /usr/local/bin/x1e-ane-stat 2>/dev/null | grep -Eq '^npud +: online .*hmx=1 '; }

wait_for() {
    local left=$1
    shift
    until "$@"; do
        ((left > 0)) || return 1
        left=$((left - 1))
        sleep 1
    done
}

down() {
    local label rc=0
    if loaded com.x1e.aned; then
        launchctl bootout system/com.x1e.aned
        # Both own the same Mach service names, so never load the two side by side.
        wait_for 10 gone com.x1e.aned || { say 'x1e-aned did not unload.'; return 1; }
    fi
    for label in "${apple[@]}"; do
        loaded "$label" || launchctl bootstrap system "$stock/$label.plist"
        wait_for 5 loaded "$label" || { say "$label did not load."; rc=1; }
    done
    if loaded com.x1e.npud; then
        launchctl bootout system/com.x1e.npud
        wait_for 15 gone com.x1e.npud || { say 'x1e-npud did not unload.'; rc=1; }
    fi
    return "$rc"
}

undo() {
    say "$* Restoring the Apple services."
    down || say 'The Apple services could not all be restored. Restart to get them back.'
    exit 1
}

up() {
    local label uid
    [[ $(sw_vers -buildVersion) == 26C[0-9]* ]] || skip 'Only tested on macOS 27.3 (26C*).'
    [[ -n $(sysctl -n debug.x1e_cdsp_pas 2>/dev/null) ]] || skip 'This kernel has no CDSP driver.'
    if [[ ${1:-} == el2 && $(sysctl -n kern.hv_support 2>/dev/null) != 1 ]]; then
        skip 'Installed for EL2 only.'
    fi
    [[ ! -e /private/var/db/x1e-ane-disabled ]] || skip 'x1e-ane-disabled is set.'
    for label in com.x1e.aned com.x1e.npud; do
        gone "$label" || fail "$label is already loaded."
    done
    for label in "${apple[@]}"; do
        loaded "$label" || fail "$label is not loaded. Run ane_system/rollback-aned.sh first."
    done
    # boot.sh starts its settling time from here, so keep it clear of the login itself.
    until pgrep -x Dock >/dev/null; do sleep 5; done
    /bin/sh "$dir/x1e-cdsp-npu-boot.sh" || fail 'The CDSP did not start. Nothing was switched.'

    load com.x1e.npud || undo 'x1e-npud did not load.'
    wait_for 30 npud_online || undo 'x1e-npud did not come online.'
    for label in "${apple[@]}"; do
        # bootout may report 36 (in progress) and finish later.
        launchctl bootout "system/$label"
        wait_for 10 gone "$label" || undo "$label did not unload."
    done
    load com.x1e.aned || undo 'x1e-aned did not load.'
    wait_for 10 running com.x1e.aned || undo 'x1e-aned did not start.'
    sleep 3
    running com.x1e.aned || undo 'x1e-aned did not stay up.'
    # A mediaanalysisd that already talked to the Apple service finds no text until it restarts.
    uid=$(stat -f %u /dev/console)
    if [[ $uid -ge 500 ]] && pgrep -x -u "$uid" mediaanalysisd >/dev/null; then
        launchctl kickstart -k "gui/$uid/com.apple.mediaanalysisd"
    fi
    say 'NPU ready.'
}

case ${1:-} in
    up) up "${2:-}" ;;
    down) down ;;
    *) fail 'Usage: session.sh up [el2] | down' ;;
esac
