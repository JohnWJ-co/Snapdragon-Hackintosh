#!/bin/bash
# SPDX-License-Identifier: MIT
set -e
. "$(dirname "$0")/common.sh"
verify_package
check_dirs
check_machine
acquire_lock
check_idle
check_pas
if exists "$db/x1e-npu-runtime.previous"; then fail '已有运行库备份，请先核查。'; fi

# npu1 与本包只有三份脚本和模块不同。用已校验的新清单还原旧清单，
# 逐项确认固件、主机组件和其余脚本均来自同一套包。
check_npu1() {
    local file
    for file in manifest backup.sha256 dsp runtime/complete; do
        [[ -f $state/$file && ! -L $state/$file ]] || fail "安装记录不完整 $file"
    done
    [[ ! -L $state/runtime ]] || fail '备份目录异常。'
    if exists "$state/restoring"; then fail '撤销尚未完成。'; fi
    awk -v old="$old_module" '
        $2 == "build/cdsp-npu/libx1e_npu_skel.so" { sub($1, old) }
        $2 == "common.sh"  { sub($1, "d042dc023f01488c042e7a9c4ab2dc3be543b7a0bb7cc2278c24e0449097025c") }
        $2 == "install.sh" { sub($1, "4a0de2dd39c28a810b38387b39495e1bd9919408d8c6b50688bd7093f768f1ae") }
        $2 == "undo.sh"    { sub($1, "c5bf66ea8209b55ac3f16939bfe4c9a651f80726677cfe0b4e5c95c83aa6c655") }
        { print }
    ' SHA256SUMS | cmp -s - "$state/manifest" || fail '需要完整的 npu1 安装记录。'
    backup_sums | cmp -s - "$state/backup.sha256" || fail '原始备份校验失败。'
    verify_installed "$old_module"
    check_dsp_files
}

# 每个目标在同一文件系统中暂存，用 rename 提交，清单最后换。
# 原安装的 runtime/、目录标记和备份摘要保留给一次撤销。
finish_upgrade() {
    local rc=$? i
    trap - EXIT
    trap '' HUP INT TERM
    if [[ $rc != 0 ]]; then
        echo '升级中断，正在还原 npu1。' >&2
        for ((i=staged-1; i>=0; --i)); do
            if [[ ! -e ${stage[i]}/new ]]; then
                mv -f "${stage[i]}/old" "${dest[i]}" || fail '回滚失败，保留暂存目录和锁。'
            fi
        done
    fi
    for ((i=0; i<${#stage[@]}; ++i)); do
        rm -f "${stage[i]}/old" "${stage[i]}/new"
        rmdir "${stage[i]}"
    done
    rmdir "$lock"
    exit "$rc"
}

if exists "$state"; then
    old_module=95c47fb5b1c223e7fe824967829ce31724a6af18db92dd070533957f4e587076
    check_npu1
    dest=("${targets[4]}" "${targets[5]}" "$state/manifest")
    stage=()
    staged=0
    trap finish_upgrade EXIT
    for i in "${!dest[@]}"; do
        dst=${dest[i]}
        temp=$(mktemp -d "${dst%/*}/.x1e-upgrade.XXXXXXXX")
        stage[i]=$temp
        cp -p "$dst" "${stage[i]}/old"
        if [[ $dst == "$state/manifest" ]]; then
            install -m 644 SHA256SUMS "${stage[i]}/new"
        else
            install -m 755 "$out/libx1e_npu_skel.so" "${stage[i]}/new"
        fi
        staged=$((staged + 1))
    done
    check_idle
    check_pas
    for i in "${!dest[@]}"; do
        mv -f "${stage[i]}/new" "${dest[i]}"
    done
    verify_installed
    echo '已从 npu1 升级到 npu2，保留首次安装前的备份。'
    exit 0
fi
if exists "$fw/dsp"; then fail '目标 dsp/ 已存在，拒绝覆盖。'; fi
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
