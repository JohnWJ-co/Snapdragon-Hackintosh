#!/bin/bash
# SPDX-License-Identifier: MIT
# Upgrade only an existing pair of launchd wrappers. Do not load jobs, change
# launchd's enabled state or write PAS while installing or rolling back.
set -Eeuo pipefail
PATH=/usr/bin:/bin:/usr/sbin:/sbin
umask 077
cd "$(dirname "$0")"
dir=/usr/local/libexec
backup=/private/var/db/x1e-cdsp-boot.previous
files=(x1e-cdsp-npu-boot.sh x1e-npud-launch.sh)
labels=(org.x1e.cdsp-npu com.x1e.npud)
fail() { echo "$*" >&2; exit 1; }
supported_build_version() {
    [[ ${1:-} == 26C[0-9]* ]]
}
[[ $EUID == 0 && $(uname -s) == Darwin ]] || fail 'Run on the Yoga with sudo.'
[[ -d $dir && ! -L $dir ]] || fail 'Unexpected libexec directory.'
for file in "${files[@]}"; do
    [[ -f $dir/$file && ! -L $dir/$file ]] || fail "Missing or unsafe wrapper $file"
done

replace() {
    local file=$1 source=$2
    install -o root -g wheel -m 755 "$source" "$backup/new-$file"
    mv "$backup/new-$file" "$dir/$file"
    cmp "$source" "$dir/$file"
}
restore() {
    (cd "$backup" && shasum -a 256 -c original.sha256)
    for file in "${files[@]}"; do
        replace "$file" "$backup/$file"
    done
    mv "$backup" "$backup.restored.$(date +%s).$$"
}
case ${1:-} in
    restore)
        [[ -f $backup/original.sha256 && ! -L $backup ]] || fail 'Missing originals.'
        for file in "${files[@]}"; do
            cmp -s "$dir/$file" "$backup/installed" || cmp -s "$dir/$file" "$backup/$file" ||
                fail "Wrapper changed independently: $file"
        done
        restore
        exit ;;
    install) ;;
    *) fail 'Usage: manage-boot.sh install | restore' ;;
esac
build_version=$(sw_vers -buildVersion)
supported_build_version "$build_version" || fail "Only tested on macOS 27.3 (26C*), got ${build_version:-unknown}."
for key in cdsp_pas cdsp_stats cdsp_irq cdsp_coherent vpu_status; do
    sysctl -n "debug.x1e_$key" >/dev/null || fail "Missing $key"
done
for i in 0 1; do
    plist=/Library/LaunchDaemons/${labels[i]}.plist
    [[ $(plutil -extract Label raw "$plist") == "${labels[i]}" &&
       $(plutil -extract ProgramArguments.0 raw "$plist") == "$dir/${files[i]}" ]] ||
        fail "Unexpected launch job: ${labels[i]}"
    [[ $(stat -f '%u:%g:%Lp' "$dir/${files[i]}") == 0:0:755 ]] || fail 'Unexpected wrapper ownership or mode.'
done
/bin/sh -n boot.sh
mkdir -m 700 "$backup" || fail 'Resolve the existing backup first.'
for file in "${files[@]}"; do
    cp -p "$dir/$file" "$backup/"
    cmp "$dir/$file" "$backup/$file"
done
(cd "$backup" && shasum -a 256 "${files[@]}" > original.sha256)
cp boot.sh "$backup/installed"
trap 'trap - ERR; restore' ERR
# Start gating the consumer first. Even a restarted npud cannot trigger PAS.
for i in 1 0; do replace "${files[i]}" "$backup/installed"; done
trap - ERR
echo "Wrappers updated for next boot. Originals in $backup"
