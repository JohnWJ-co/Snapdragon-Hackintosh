#!/bin/bash
# SPDX-License-Identifier: MIT
# Run on the test Yoga. No partition, firmware image, boot or launchd changes.
set -euo pipefail
PATH=/usr/bin:/bin:/usr/sbin:/sbin
cd "$(dirname "$0")/../.."
out=build/cdsp-npu
fail() { echo "$*" >&2; exit 1; }
root=
install_args=(-o root -g wheel -m 755)
if [[ ${DRY+x} ]]; then
    [[ $DRY = /* && -d $DRY ]] || fail 'DRY 需要绝对目录。'
    root=$(cd -P "$DRY" && pwd -P)
    [[ $root != / ]] || fail 'DRY 不能是根目录。'
    install_args=(-m 755)
    export TMPDIR="$root/private/var/db"
fi
backup=$root/private/var/db/x1e-npu-runtime.previous
if [[ ${X1E_NPU_PACKAGE:-} == 1 ]]; then
    backup=$root/private/var/db/x1e-npu1/runtime
fi
fw=/private/var/firmware/qcom/x1e80100/LENOVO/83ED
files=(/usr/local/lib/libcdsprpc.dylib /usr/local/bin/x1e-npud /usr/local/bin/x1e-ane-stat
       /usr/local/libexec/x1e-aned /usr/local/lib/dsp/libx1e_npu_skel.so "$fw/dsp/libx1e_npu_skel.so")
[[ $(uname -s) == Darwin && ( -n $root || $EUID == 0 ) ]] || fail 'Run with sudo on the macOS test Yoga.'
if [[ -e $root/Library/LaunchDaemons/com.x1e.aned.plist ]] ||
   { [[ -z $root ]] && { pgrep -x x1e-aned >/dev/null || pgrep -x x1e-npud >/dev/null; }; }; then
    fail 'Roll back x1e-aned and stop x1e-npud first.'
fi
for dst in "${files[@]}"; do
    [[ ! -L $root$dst && ( ! -e $root$dst || -f $root$dst ) ]] || fail "Unexpected destination $dst"
done
restore() {
    [[ -f $backup/complete ]] || fail 'No complete backup.'
    for dst in "${files[@]}"; do
        if [[ -f $backup$dst ]]; then
            cp -p "$backup$dst" "$root$dst"
            cmp "$backup$dst" "$root$dst"
        elif [[ -f $backup$dst.absent ]]; then
            rm -f "$root$dst"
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
if [[ -z $root ]]; then
    [[ $(sw_vers -buildVersion) == 26C60 ]] || fail 'Only tested with 26C60.'
    sysctl -n debug.x1e_cdsp_stats | grep -q 'activeNpu=0 ' || fail 'CDSP driver unavailable or in use.'
fi
for f in "$root$fw/qccdsp8380.mbn" "$root$fw/cdsp_dtbs.elf" "$out/libx1e_npu_skel.so"; do
    [[ -s $f ]] || fail "Missing $f"
done
[[ -s $root$fw/dsp/fastrpc_shell_unsigned_3 || -s $root/usr/local/lib/dsp/fastrpc_shell_unsigned_3 ]] || fail 'Missing fastrpc_shell_unsigned_3.'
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
    if [[ -f $root$dst ]]; then cp -p "$root$dst" "$backup$dst"; else touch "$backup$dst.absent"; fi
done
touch "$backup/complete"
trap 'trap - ERR; restore' ERR
mkdir -p "$root/usr/local/bin" "$root/usr/local/lib/dsp" "$root/usr/local/libexec"
for dst in "${files[@]}"; do
    src=$out/${dst##*/}
    install "${install_args[@]}" "$src" "$root$dst"
    cmp "$src" "$root$dst"
done
trap - ERR
echo "Runtime installed. Backup: $backup"
