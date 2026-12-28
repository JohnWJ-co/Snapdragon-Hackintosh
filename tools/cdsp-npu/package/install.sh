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

# 用已发布的摘要还原 npu5 清单，校验升级来源和首次安装时的备份。
check_npu5() {
    local file
    for file in manifest backup.sha256 dsp runtime/complete; do
        [[ -f $state/$file && ! -L $state/$file ]] || fail "安装记录不完整 $file"
    done
    [[ ! -L $state/runtime ]] || fail '备份目录异常。'
    if exists "$state/restoring"; then fail '撤销尚未完成。'; fi
    awk -v old="$old_aned" '
        $2 == "build/cdsp-npu/x1e-aned" { sub($1, old) }
        $2 == "go.command" { sub($1, "1f38b1ce1c0383e47e87557bbfe4c142656a175bbaaf419457798f7694c87a7d") }
        $2 == "ane/switch.sh" { sub($1, "b6f9e96b93e2580fc01d5ab03f7bb272bef3f6d46ca0f90a16ff852793337fe4") }
        $2 == "install.sh" { sub($1, "113c5f765b4932a37a752a40b82888a8a5319b239c3dda8f8dea8f77b7850a78") }
        { print }
    ' SHA256SUMS | cmp -s - "$state/manifest" || fail '需要完整的 npu5 安装记录。'
    backup_sums | cmp -s - "$state/backup.sha256" || fail '原始备份校验失败。'
    verify_installed "$old_aned"
    check_dsp_files
}

# 每个目标在同一文件系统中暂存，用 rename 提交，清单最后换。
# 原安装的 runtime/、目录标记和备份摘要保留给一次撤销。
finish_upgrade() {
    local rc=$? i
    trap - EXIT
    trap '' HUP INT TERM
    if [[ $rc != 0 ]]; then
        echo '升级中断，正在还原 npu5。' >&2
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
    old_aned=375847797dbbf660764fe4ab48bad87dfb568da8d8f44d46e242cf3855fda880
    check_npu5
    dest=("${targets[3]}" "$state/manifest")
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
            install -m 755 "$out/x1e-aned" "${stage[i]}/new"
        fi
        staged=$((staged + 1))
    done
    check_idle
    check_pas
    for i in "${!dest[@]}"; do
        mv -f "${stage[i]}/new" "${dest[i]}"
    done
    verify_installed
    echo '已从 npu5 升级到 npu6，保留首次安装前的备份。'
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
