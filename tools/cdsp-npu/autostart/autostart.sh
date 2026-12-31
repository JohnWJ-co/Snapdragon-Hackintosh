#!/bin/bash
# SPDX-License-Identifier: MIT
# Install the NPU autostart. Needs the files from runtime.sh. It only adds files
# of its own and never writes launchd's persistent enabled state.
set -euo pipefail
PATH=/usr/bin:/bin:/usr/sbin:/sbin
umask 022
cd "$(dirname "$0")"
root=${X1E_NPU_TEST_ROOT:-}
job=org.x1e.npu
dir=/usr/local/libexec/x1e-npu
plist=/Library/LaunchDaemons/$job.plist
files=(session.sh x1e-cdsp-npu-boot.sh com.x1e.npud.plist com.x1e.aned.plist)
fail() { echo "$*" >&2; exit 1; }
usage='Usage: autostart.sh install [--el2-only] | start | stop | status | restore'
loaded() { launchctl print "system/$1" >/dev/null 2>&1; }

remove() {
    local file
    rm -f "$root$plist"
    for file in "${files[@]}"; do rm -f "$root$dir/$file"; done
    if [[ -d $root$dir ]]; then rmdir "$root$dir"; fi
}

stop() {
    local n
    if loaded "$job"; then
        launchctl bootout "system/$job" || true
        for ((n = 0; n < 10; n++)); do loaded "$job" || break; sleep 1; done
        if loaded "$job"; then fail "$job did not unload."; fi
    fi
    /bin/bash "$dir/session.sh" down
}

install_files() {
    local file own=(-o root -g wheel) conflict
    if [[ -n $root ]]; then own=(); fi
    for conflict in "$plist" "$dir"; do
        [[ ! -e $root$conflict && ! -L $root$conflict ]] || fail "$conflict exists. Run restore first."
    done
    # The two older layouts own the same services.
    for file in com.x1e.aned com.x1e.npud org.x1e.cdsp-npu; do
        conflict=/Library/LaunchDaemons/$file.plist
        [[ ! -e $root$conflict && ! -L $root$conflict ]] || fail "$conflict exists. Remove that setup first."
    done
    for file in /usr/local/bin/x1e-npud /usr/local/bin/x1e-ane-stat /usr/local/libexec/x1e-aned; do
        [[ -x $root$file && ! -L $root$file ]] || fail "Missing $file. Run runtime.sh install first."
        if [[ -z $root ]]; then codesign --verify --strict "$file"; fi
    done
    if [[ -z $root ]] && launchctl print-disabled system |
        grep -Eq '"com[.]apple[.](aned|aneuserd)" *=> *(disabled|true)'; then
        fail 'The Apple ANE services are disabled. Run ane_system/rollback-aned.sh first.'
    fi
    trap remove ERR
    mkdir -p "$root$dir"
    install ${own[@]+"${own[@]}"} -m 755 session.sh "$root$dir/session.sh"
    install ${own[@]+"${own[@]}"} -m 755 ../boot.sh "$root$dir/x1e-cdsp-npu-boot.sh"
    install ${own[@]+"${own[@]}"} -m 644 com.x1e.npud.plist "$root$dir/com.x1e.npud.plist"
    install ${own[@]+"${own[@]}"} -m 644 ../ane_system/com.x1e.aned.plist "$root$dir/com.x1e.aned.plist"
    # The job itself goes last. Without it none of the files above are used.
    install ${own[@]+"${own[@]}"} -m 644 "$job.plist" "$root$plist"
    if [[ ${1:-} == --el2-only ]]; then
        plutil -insert ProgramArguments.3 -string el2 "$root$plist"
    fi
    plutil -lint "$root$plist" "$root$dir"/*.plist
    trap - ERR
    echo 'Installed. The NPU starts about a minute after the next login, or now with: autostart.sh start'
}

[[ $# -le 2 && ( ${2:-} == '' || ( $1 == install && $2 == --el2-only ) ) ]] || fail "$usage"
[[ $(uname -s) == Darwin && ( -n $root || $EUID == 0 ) ]] || fail 'Run with sudo on the Yoga.'
case ${1:-} in
    install) install_files "${2:-}" ;;
    start)
        [[ -f $plist ]] || fail 'Not installed.'
        if loaded "$job"; then launchctl kickstart "system/$job"; else launchctl bootstrap system "$plist"; fi
        echo 'Starting. Follow it in /var/log/x1e-npu.log.' ;;
    stop) stop ;;
    status)
        launchctl print "system/$job" 2>/dev/null | grep -E '^[[:space:]]*(state|last exit code) = ' || echo 'Job not loaded.'
        tail -n 3 /var/log/x1e-npu.log 2>/dev/null || true
        /usr/local/bin/x1e-ane-stat ;;
    restore)
        if [[ -z $root && -f $dir/session.sh ]]; then stop; fi
        remove
        echo 'Removed.' ;;
    *) fail "$usage" ;;
esac
