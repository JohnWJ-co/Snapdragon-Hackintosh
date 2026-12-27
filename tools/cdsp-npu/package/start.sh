#!/bin/bash
# SPDX-License-Identifier: MIT
set -e
. "$(dirname "$0")/common.sh"

status_on_error() {
    local rc=$?
    if [[ $rc != 0 ]]; then
        if [[ -n $root ]]; then
            echo "演练失败 PAS=${DRY_PAS-0} VPU=${DRY_VPU-就绪} CDSP=${DRY_STATS-模拟}" >&2
        else
            sysctl debug.x1e_vpu_status debug.x1e_cdsp_pas debug.x1e_cdsp_fw \
                debug.x1e_cdsp_pas_status debug.x1e_cdsp_stats debug.x1e_cdsp_irq debug.x1e_cdsp_coherent >&2 || true
        fi
    fi
}

check_video() {
    local vpu
    if [[ -n $root ]]; then
        vpu=${DRY_VPU-'st=20 err=0 cb=71 sysErr=0'}
    else
        pgrep -x WindowServer >/dev/null || fail '图形会话尚未就绪。'
        vpu=$(sysctl -n debug.x1e_vpu_status)
    fi
    [[ "$vpu " == 'st=20 err=0 '*' sysErr=0 '* ]] || fail "VPU 未就绪 $vpu"
}

check_services() {
    local disabled job
    disabled=$(launchctl print-disabled system)
    if grep -Eq '"com[.]apple[.](aned|aneuserd)" *=> *(disabled|true)' <<< "$disabled"; then
        fail 'Apple ANE 服务已停用，请先核查。'
    fi
    for job in com.x1e.aned com.x1e.npud org.x1e.cdsp-npu; do
        if launchctl print "system/$job" >/dev/null 2>&1; then fail "已有服务 $job"; fi
    done
}

set_knob() {
    if [[ -n $root ]]; then
        echo "演练 debug.x1e_cdsp_$1=$2"
    else
        sysctl -w "debug.x1e_cdsp_$1=$2"
    fi
}

ready() {
    local stats
    if [[ -n $root ]]; then
        stats=${DRY_STATS-'stage=11 glinkUp=1 poller=1 rootPdStage=5 activeNpu=0'}
    else
        [[ $(sysctl -n debug.x1e_cdsp_fw) == 1 && $(sysctl -n debug.x1e_cdsp_pas) == 11 ]] || return 1
        stats=$(sysctl -n debug.x1e_cdsp_stats) || return 1
    fi
    [[ "$stats " == 'stage=11 glinkUp=1 '*' rootPdStage=5 '* && " $stats " == *' activeNpu=0 '* ]]
}

trap status_on_error EXIT
verify_package
check_dirs
acquire_lock
trap 'status_on_error; rmdir "$lock"' EXIT
verify_installed
check_machine
check_idle
check_pas
check_video
if [[ -z $root ]]; then
    check_services
    sysctl debug.x1e_cdsp_fw debug.x1e_cdsp_irq debug.x1e_cdsp_coherent
    sleep 3
    check_video
fi
check_idle
check_pas
set_knob fw 1
if [[ -z $root && $(sysctl -n debug.x1e_cdsp_fw) != 1 ]]; then fail '固件模式未生效。'; fi
check_pas
set_knob pas 2
# 仅轮询只读状态。PAS 写入只有上面一次。
for ((i=0; i<15; i++)); do
    if ready || [[ -n $root ]]; then break; fi
    sleep 1
done
ready || fail 'CDSP 传输未就绪。'
set_knob irq 1
set_knob coherent 1
if [[ -n $root ]]; then
    echo '演练完成，前台启动步骤已模拟。'
    exit 0
fi
[[ $(sysctl -n debug.x1e_cdsp_irq) == 1 && $(sysctl -n debug.x1e_cdsp_coherent) == 1 ]] || fail '开关未生效。'
ready || fail 'CDSP 状态已改变。'
echo '请在另一终端运行 /usr/local/bin/x1e-ane-stat，核对 online、hmx=1、vtcm=8192KB。'
/usr/local/bin/x1e-npud
