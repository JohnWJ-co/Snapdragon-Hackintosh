#!/bin/bash
# SPDX-License-Identifier: MIT
# Run on the test Yoga. No partition, firmware image, boot or launchd changes.
set -euo pipefail
PATH=/usr/bin:/bin:/usr/sbin:/sbin
cd "$(dirname "$0")/../.."
out=build/cdsp-npu
backup=/private/var/db/x1e-npu-runtime.previous
fw=/private/var/firmware/qcom/x1e80100/LENOVO/83ED
files=(/usr/local/lib/libcdsprpc.dylib /usr/local/bin/x1e-npud /usr/local/bin/x1e-ane-stat
       /usr/local/libexec/x1e-aned /usr/local/lib/dsp/libx1e_npu_skel.so "$fw/dsp/libx1e_npu_skel.so")
fail() { echo "$*" >&2; exit 1; }
supported_build_version() {
    [[ ${1:-} == 26C[0-9]* ]]
}
[[ $(uname -s) == Darwin && $EUID == 0 ]] || fail 'Run with sudo on the macOS test Yoga.'
if pgrep -x x1e-aned >/dev/null || pgrep -x x1e-npud >/dev/null || [[ -e /Library/LaunchDaemons/com.x1e.aned.plist ]]; then
    fail 'Roll back x1e-aned and stop x1e-npud first.'
fi
for dst in "${files[@]}"; do
    [[ ! -L $dst && ( ! -e $dst || -f $dst ) ]] || fail "Unexpected destination $dst"
done
restore() {
    [[ -f $backup/complete ]] || fail 'No complete backup.'
    for dst in "${files[@]}"; do
        if [[ -f $backup$dst ]]; then
            cp -p "$backup$dst" "$dst"
            cmp "$backup$dst" "$dst"
        elif [[ -f $backup$dst.absent ]]; then
            rm -f "$dst"
        else
            fail "Missing backup for $dst"
        fi
    done
    mv "$backup" "$backup.restored.$(date +%s).$$"
}
case ${1:-} in
    restore) restore; exit 0 ;;
    install) ;;
    *) fail 'Usage: runtime.sh install | restore' ;;
esac
build_version=$(sw_vers -buildVersion)
supported_build_version "$build_version" || fail "Only tested with macOS 27.3 (26C*), got ${build_version:-unknown}."
sysctl -n debug.x1e_cdsp_stats | grep -q 'activeNpu=0 ' || fail 'CDSP driver unavailable or in use.'
for f in "$fw/qccdsp8380.mbn" "$fw/cdsp_dtbs.elf" "$out/libx1e_npu_skel.so"; do
    [[ -s $f ]] || fail "Missing $f"
done
[[ -s $fw/dsp/fastrpc_shell_unsigned_3 || -s /usr/local/lib/dsp/fastrpc_shell_unsigned_3 ]] || fail 'Missing fastrpc_shell_unsigned_3.'
for f in libcdsprpc.dylib x1e-npud x1e-ane-stat x1e-aned; do
    codesign --verify --strict "$out/$f"
done
ent=$(mktemp)
trap 'rm -f "$ent"' EXIT
codesign -d --entitlements - --xml "$out/x1e-aned" >"$ent"
[[ $(/usr/libexec/PlistBuddy -c 'Print :com.apple.ane.iokit-user-access' "$ent") == true ]] || fail 'Missing ANE entitlement.'
mkdir -m 700 "$backup" || fail 'Previous backup exists. Restore it first.'
for dst in "${files[@]}"; do
    mkdir -p "$backup$(dirname "$dst")"
    if [[ -f $dst ]]; then cp -p "$dst" "$backup$dst"; else touch "$backup$dst.absent"; fi
done
touch "$backup/complete"
trap 'trap - ERR; restore' ERR
mkdir -p /usr/local/bin /usr/local/lib/dsp /usr/local/libexec
for dst in "${files[@]}"; do
    src=$out/${dst##*/}
    install -o root -g wheel -m 755 "$src" "$dst"
    cmp "$src" "$dst"
done
trap - ERR
echo "Runtime installed. Backup: $backup"
