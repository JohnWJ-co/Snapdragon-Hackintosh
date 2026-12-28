#!/bin/bash
# SPDX-License-Identifier: MIT
# 从解压后的包根目录运行。DRY 指向带 83ED 底包和 private/var/db 的模拟系统树。
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C
umask 022
fail() { echo "$*" >&2; exit 1; }
exists() { [[ -e $1 || -L $1 ]]; }

root=
if [[ ${DRY+x} ]]; then
    [[ -n $DRY && -d $DRY ]] || fail 'DRY 需要现有目录。'
    root=$(cd -P -- "$DRY" && pwd -P)
    [[ $root == /* && $root != / ]] || fail 'DRY 不能是根目录。'
    export DRY=$root
elif [[ $EUID != 0 || $(uname -s) != Darwin ]]; then
    fail '需要在目标 macOS 上以管理员身份运行。'
fi
cd -P -- "$(dirname "$0")"
pkg=$PWD
out=build/cdsp-npu
fw=$root/private/var/firmware/qcom/x1e80100/LENOVO/83ED
db=$root/private/var/db
state=$db/x1e-npu1
lock=$db/.x1e-npu1.lock
localdir=$root/usr/local
dirs=(bin lib lib/dsp libexec)
targets=("$localdir/lib/libcdsprpc.dylib" "$localdir/bin/x1e-npud" "$localdir/bin/x1e-ane-stat"
         "$localdir/libexec/x1e-aned" "$localdir/lib/dsp/libx1e_npu_skel.so" "$fw/dsp/libx1e_npu_skel.so")

# 重建清单，允许在 build 里另存实况文本样张。dsp/ 内的文件必须全部在清单中。
verify_package() {
    local file
    [[ -f SHA256SUMS && ! -L SHA256SUMS ]] || fail '缺少总清单。'
    printf '%s\n' common.sh install.sh start.sh undo.sh go.command ane/{up,switch,unswitch}.sh \
        fw/{BASE.SHA256SUMS,SHA256SUMS,dsp/*} \
        "$out"/{libcdsprpc.dylib,libx1e_npu_skel.so,x1e-npud,x1e-aned,x1e-ane-stat,live-text} \
        tools/cdsp-npu/runtime.sh tools/cdsp-npu/tests/{live-text.swift,measure.py} \
        tools/cdsp-npu/ane_system/{install-aned.sh,rollback-aned.sh,com.x1e.aned.plist} |
    sort | while IFS= read -r file; do
        [[ -f $file && ! -L $file ]] || exit 1
        shasum -a 256 "$file" || exit 1
    done | cmp -s - SHA256SUMS || fail '整包摘要或文件列表不符。'
    (cd fw && shasum -a 256 dsp/* | cmp -s - SHA256SUMS) || fail '固件清单不符。'
}

check_dirs() {
    local path
    for path in "$fw/dsp" "$state" "$localdir/bin" "$localdir/lib/dsp" "$localdir/libexec"; do
        while [[ $path != "$root" ]]; do
            [[ ! -L $path && ( ! -e $path || -d $path ) ]] || fail "目录异常 $path"
            path=${path%/*}
        done
    done
    [[ -d $db && -d $localdir && -d $fw ]] || fail '缺少目标系统目录或 83ED 原始固件。'
    if [[ -n $root ]]; then export TMPDIR=$db; fi
}

check_machine() {
    if [[ -z $root ]]; then
        [[ $(sw_vers -productVersion) == 27.3 && $(sw_vers -buildVersion) == 26C60 ]] || fail '系统版本不符。'
        [[ $(sysctl -n hw.model) == Mac17,11 && $(sysctl -n hw.physicalcpu) == 12 &&
           $(sysctl -n hw.memsize) == 34359738368 ]] || fail '机型或配置不符。'
        (cd "$fw" && shasum -a 256 -c "$pkg/fw/BASE.SHA256SUMS") || fail '83ED 固件版本不符。'
    else
        echo '演练使用模拟机型、版本和 83ED 底包。'
    fi
}

check_idle() {
    local job stats
    for job in com.x1e.aned com.x1e.npud org.x1e.cdsp-npu; do
        if exists "$root/Library/LaunchDaemons/$job.plist"; then fail "已有启动项 $job"; fi
    done
    if [[ -z $root ]]; then
        if pgrep -x x1e-aned >/dev/null || pgrep -x x1e-npud >/dev/null; then fail 'NPU 服务正在运行。'; fi
        stats=$(sysctl -n debug.x1e_cdsp_stats)
        [[ " $stats " == *' activeNpu=0 '* ]] || fail "设备忙 $stats"
    fi
}

check_pas() {
    local pas
    if [[ -n $root ]]; then pas=${DRY_PAS-0}; else pas=$(sysctl -n debug.x1e_cdsp_pas); fi
    [[ $pas == 0 ]] || fail "需要 PAS=0，当前值为 $pas。"
}

runtime() {
    X1E_NPU_PACKAGE=1 /bin/bash tools/cdsp-npu/runtime.sh "$1"
}

backup_sums() (
    cd "$state/runtime" || exit 1
    for dst in "${targets[@]}"; do
        file=.${dst#"$root"}
        if [[ ! -f $file ]]; then file=$file.absent; fi
        [[ ! -L $file && -f $file ]] || fail "缺少备份 $dst"
        shasum -a 256 "$file" || exit 1
    done
)

# 升级和撤销前也检查隐藏文件。
check_dsp_files() (
    local file
    shopt -s dotglob nullglob
    for file in "$fw/dsp"/*; do
        [[ ${file##*/} == libx1e_npu_skel.so || -f fw/dsp/${file##*/} ]] || fail "额外文件 $file"
    done
)

verify_installed() {
    local file dst old_aned=${1-}
    if [[ -z $old_aned ]]; then
        cmp -s SHA256SUMS "$state/manifest" || fail '找不到本包的安装记录。'
    fi
    for dst in "${targets[@]}"; do
        [[ -f $dst && ! -L $dst ]] || fail "目标异常 $dst"
        if [[ -n $old_aned && ${dst##*/} == x1e-aned ]]; then
            [[ $(shasum -a 256 "$dst") == "$old_aned  $dst" ]] || fail "原 x1e-aned 已变动 $dst"
        else
            cmp -s "$out/${dst##*/}" "$dst" || fail "运行库或程序已变动 $dst"
        fi
    done
    for file in fw/dsp/*; do
        dst=$fw/dsp/${file##*/}
        [[ -f $dst && ! -L $dst ]] && cmp -s "$file" "$dst" || fail "固件已变动 $dst"
    done
}

# runtime 在备份全部完成后才写目标。失败时它也可能已自行恢复并归档备份。
restore_files() {
    local file i dir dst backup
    if [[ -f $state/runtime/complete ]]; then runtime restore; fi
    if [[ -f $state/dsp ]]; then
        for file in fw/dsp/*; do rm -f "$fw/dsp/${file##*/}"; done
        if [[ -d $fw/dsp ]]; then rmdir "$fw/dsp"; fi
    fi
    for ((i=${#dirs[@]}-1; i>=0; i--)); do
        dir=$localdir/${dirs[i]}
        if [[ -f $state/dir$i && -d $dir && -z $(ls -A "$dir") ]]; then rmdir "$dir"; fi
        rm -f "$state/dir$i"
    done
    for backup in "$state/runtime" "$state"/runtime.restored.*; do
        [[ -d $backup && ! -L $backup ]] || continue
        for dst in "${targets[@]}"; do
            file=$backup${dst#"$root"}
            rm -f "$file" "$file.absent"
        done
        rm -f "$backup/complete"
        find "$backup" -depth -type d -empty -delete
    done
    rm -f "$state/dsp" "$state/manifest" "$state/restoring" "$state/backup.sha256"
    rmdir "$state"
}

acquire_lock() {
    mkdir -m 700 "$lock" || fail '有其他 NPU 操作或遗留锁。'
    trap 'rmdir "$lock"' EXIT
    trap 'exit 1' HUP INT TERM
}
