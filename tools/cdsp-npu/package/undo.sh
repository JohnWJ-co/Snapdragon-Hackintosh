#!/bin/bash
# SPDX-License-Identifier: MIT
set -e
. "$(dirname "$0")/common.sh"
verify_package
check_dirs
acquire_lock
check_idle
cmp -s SHA256SUMS "$state/manifest" || fail '找不到本包的安装记录。'
if [[ ! -f $state/restoring ]]; then
    verify_installed
    [[ -f $state/runtime/complete && -f $state/dsp ]] || fail '备份或安装记录不完整。'
fi
if [[ -f $state/runtime/complete ]]; then
    backup_sums | cmp -s - "$state/backup.sha256" || fail '原始备份校验失败。'
fi
# 删除前检查整个目录，包含隐藏文件。遇到非本包文件时保留现场。
shopt -s dotglob nullglob
for file in "$fw/dsp"/*; do
    [[ ${file##*/} == libx1e_npu_skel.so || -f fw/dsp/${file##*/} ]] || fail "额外文件 $file"
done
shopt -u dotglob nullglob
touch "$state/restoring"
restore_files
echo '已还原安装前的运行库和固件目录。'
