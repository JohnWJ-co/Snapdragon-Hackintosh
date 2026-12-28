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
check_dsp_files
touch "$state/restoring"
restore_files
echo '已还原安装前的运行库和固件目录。'
