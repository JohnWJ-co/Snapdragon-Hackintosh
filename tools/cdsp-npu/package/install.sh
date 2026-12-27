#!/bin/bash
# SPDX-License-Identifier: MIT
set -e
. "$(dirname "$0")/common.sh"
verify_package
check_dirs
check_machine
check_idle
check_pas
acquire_lock
if exists "$fw/dsp"; then fail '目标 dsp/ 已存在，拒绝覆盖。'; fi
if exists "$db/x1e-npu-runtime.previous"; then fail '已有运行库备份，请先核查。'; fi
mkdir -m 700 "$state"
rollback() {
    trap - EXIT
    trap '' HUP INT TERM
    echo '安装中断，正在还原。' >&2
    restore_files
    rmdir "$lock"
    echo '安装前状态已恢复。' >&2
}
trap rollback EXIT
for i in "${!dirs[@]}"; do
    dir=$localdir/${dirs[i]}
    if [[ ! -d $dir ]]; then
        touch "$state/dir$i"
        mkdir "$dir"
    fi
done
mkdir "$fw/dsp"
touch "$state/dsp" || { rmdir "$fw/dsp"; exit 1; }
for file in fw/dsp/*; do
    install -m 755 "$file" "$fw/dsp/${file##*/}"
done
(cd "$fw" && shasum -a 256 -c "$pkg/fw/SHA256SUMS")
check_pas
runtime install
backup_sums > "$state/backup.sha256"
cp SHA256SUMS "$state/manifest"
verify_installed
trap 'rmdir "$lock"' EXIT
echo '安装完成。CDSP 需手动启动。'
