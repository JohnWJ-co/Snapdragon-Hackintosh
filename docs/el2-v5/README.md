# EL2 V5 实验分支总览（`exp/el2-v5`）

本分支集中归档联想 Yoga Slim 7x（Snapdragon X Elite `X1E80100` / `83ED`）**EL2 监控器 + Host EL1 XNU 27.3（`26C60`）** 路线的源码补丁、构建与测试脚本、实验优化尝试（T5 / T6 / T11 / T12 / T13）以及脱敏实测报告。

> [!IMPORTANT]
> - **从零复现请先读**：[reproducing-from-scratch.md](reproducing-from-scratch.md)（含切换代码 `tools/stage0-el2/switch/`、精简设备树 `tools/stage0-el2/dtb/`、`el2-menu-template.toml`、`prepare_v4_tree.sh` 与不依赖历史产物的 `build_v5_clean.py`）。
> - 本分支为**实验归档分支**，基于 `main`（`287888cab4aa6b9285dd2ace34a462cb0f1e3ffe`），未改动 `main` 上的日常 Gunyah EL1 路线文件。
> - 严守净室与许可红线：本分支**不包含**任何 Apple / 高通 / 微软二进制或固件、预编译 `.efi`/`.macho`/`.gpuaddon`、机器序列号、密码、私网 IP 或个人路径。
> - EL2 线稳态红线：无 Gunyah 接管、`0 SMC`、不访问 `0x1c840000`/`0x1c850000` GWDT、不写固件分区、不改 `BootOrder`。

---

## 一、目录结构

| 路径 | 内容 |
| --- | --- |
| `patches/efi/el2/`、`patches/efi/el2-m1/` | 自研 EL2 监控器（含 M1 30 GiB 与 vIRQ/vTimer）补丁 |
| `patches/xnu-el2/`、`patches/xnu-v4/` | Host EL1 XNU 补丁集（`0001..0024`，含 `0048–0052` 与 PR 145/137 扫描输出同步修复） |
| `patches/xnu-v4-experiments/` | 本轮实验优化补丁：T5（光标升频保护）、T6（零 SMC 抢占与 PR 138 跨环同步）、T11（`0053..0059` 上下游小修复）、T13（EL2 4K 外屏 & USB4 适配与 90 成员清单） |
| `tools/stage0-el2/` | EL2 构建、QEMU 回归、`hvlib`（`Hypervisor.framework` 兼容层）、`p5-vmm`（Docker VMM）、`t11-patches/`（中断风暴保护与单测）、`x1epil/`（净室预 EL2 ADSP UEFI 驱动与接管策略单测） |
| `tools/lab/el2-*.sh` | 像素回归（`el2-pixel-regression.sh`）与 10m CPU + 10m 混压温控脚本（`el2-thermal-soak.sh`） |
| `tools/stage1-kc/native-display/` | `X1ECursorBoostPolicy.h` 与主机单测 `test_cursor_boost_policy.cpp`（T5） |
| `docs/el2-v5/` | 架构说明、状态交接、早报、Geekbench 7 单轮对照与 T10/T11/T12 报告 |

---

## 二、各项优化与实验状态总表

| 项目 | 补丁 / 源码位置 | 状态（区分验证环境） | 关键实测证据 |
| --- | --- | --- | --- |
| **T2 / T4 (`el2-cpugpu-r1`)** | `patches/xnu-v4/0019..0024`、`tools/stage0-el2/build_v5_cpugpu_r1_kc.py` | 靶机实测通过（物理面板闪屏待人工复核） | `mach_absolute_time` 298 → 37.5 ns；`mmap` 对齐 T1–T6 PASS；像素原版 18/21、clear 版 19/21；温控 max `78.8°C` / `77.0°C` `thr=0`；`boot-selftest` 软复位+IRQ PASS |
| **T5（轻载光标升频保护）** | `patches/xnu-v4-experiments/t5-cursor-boost.patch`、`X1ECursorBoostPolicy.h` | 主机单测 + QEMU + 靶机实测通过 | 静置降 `390 MHz`、动光标升 `1250 MHz`、`0` 错误/复位/SMC（纯色窗口刷新未复现 issue 82 锁频，`swapSkip=0`） |
| **T6-③ & PR 138（零 SMC 抢占）** | `patches/xnu-v4-experiments/t6-no-smc-preempt.patch`、`t6-138-cross-ring.patch` | 主机单测 + QEMU + 靶机实测通过 | 跳过 `openCpAperture()`、`X1EScmCalls=0`、`DUAL-RING LEVEL-1 PREEMPTION SELFTEST PASS`、`cpSw=2190 tmo=0`、`cross_ring_reads` `0/60` |
| **T7（Metal 插件修复）** | 见 `morning-report-20261228.md` | 靶机实测通过（已还原原装，主线已合 #136/#147/#123/#125） | 变体 1/3 `10/10` 探针零错且 GB7 全超界线；像素 `18/21` 无退化 |
| **T11（8 项上下游小修复）** | `patches/xnu-v4-experiments/t11/0053..0059`、`tools/stage0-el2/t11-patches/` | 离线构建两版 + QEMU 双回归 + panic 验证（未上机） | `no-pfz` / `with-pfz` 均 89 成员、`0 panic(`、panic 文本完整且 20 s 自动请求重启 |
| **T12-A/B（预 EL2 ADSP）** | `tools/stage0-el2/x1epil/` | 离线构建 + 真实固件 MDT 校验 + ASan/UBSan 单测（C 暂缓上机） | 启动链审计成立；因 Linux `qcom_q6v5_pas.ko` `early_boot=0`、`X1ePil.c` 未接 `QCOM_SCM_PROTOCOL`/AAVMF、XNU 未接入，详见 [t12-offline-report.md](t12-offline-report.md) |
| **T13（EL2 4K 外屏 & USB4）** | `patches/xnu-v4-experiments/t13-usbc-el2.patch`、`t13-members-allowlist.txt`、`build_v5_usbc_r1_kc.py` | 离线 90 成员构建 + 4.3/4.4 QEMU 双回归（未上机） | 去掉 `X1E_V4_MINIMAL_GOP`，加 `X1E_EL2_NO_GWDT=1`、`X1E_EL2_NO_SLEEP=1`、`X1E_EL2_DEFAULTS=1`，无 `0x1c840000`/`0x1c850000` |
| **虚拟机与内存** | `patches/xnu-v4/0025..0030`、`patches/efi/el2-m1/0006..0008`、`hvlib/` | QEMU + 靶机实测通过 | VMPal 的 Windows、OrbStack、三个 MuMu 虚拟机同时运行；内存按需分配，压缩与交换和 Mac 一致 |
| **USB-C、外接屏、电池、雷电 3、声音** | `patches/xnu-v4/0031..0045`、`tools/stage0-el2/switch/adsp_start.h`、`build_v5_clean.py --usbc` | 主机单测 + QEMU + 靶机实测通过 | 基于 T13 与 #132、#133、#134（含 #89、#105），完整版 ADSP 由 `el2boot.efi` 在切换前启动；步骤和已知问题见 [reproducing-from-scratch.md](reproducing-from-scratch.md) 第五节第 7 条 |
| **视频硬解** | `patches/xnu-v4/0046..0048`、`0051`、`build_v5_clean.py --usbc` | 主机单测 + QEMU + 靶机实测通过 | H.264 / HEVC / VP9 / AV1，最高测到 4K 10 位；没有 Gunyah，由驱动自己启动视频处理器，零安全调用；要配套新版 `x1e-vt-encoderd`，步骤见 [reproducing-from-scratch.md](reproducing-from-scratch.md) 第五节第 7 条 |
| **自动亮度、摄像头** | `patches/xnu-v4/0052..0054`、`build_v5_clean.py --usbc`（摄像头另加 `--camera-linux`）、`tools/macos/x1e-sensor-data.sh` | 主机单测 + QEMU + 靶机实测通过 | 屏幕随光线变化；摄像头室内约 15 帧/秒。需要自己 Windows 里的传感器数据，步骤见 [reproducing-from-scratch.md](reproducing-from-scratch.md) 第五节第 7 条 |
| **NPU 启动与接管** | `patches/xnu-v4/0065`、`tools/stage0-el2/switch/cdsp_start.h`、`build_v5_clean.py --npu` | 83ED 真机通过：启动、接管、计算、实况文本、与视频硬解共用、合盖睡眠 1 次 | `el2boot.efi` 在切换前启动 CDSP，内核接管，零安全调用；步骤见 [reproducing-from-scratch.md](reproducing-from-scratch.md) 第五节第 10 条 |
| **T14（EL2 NPU 策略）** | `tools/stage0-el2/x1epil/x1e_dsp_takeover.h` | 离线策略单测通过（未上机） | 区分 `0x0c00` bypass 与 `0x0c01+` translate，强制 `x1e_cdsp_keep=2` |
| **T10（Metal 四项预研）** | [t10-metal4-rt-mesh-fnptr-research.md](t10-metal4-rt-mesh-fnptr-research.md) | 纯调研完成（未改 `supports*`） | 函数指针 3 探针、Turnip `ray_query` 与 MTL4/Mesh 回退分析 |

---

## 三、Geekbench 7.1.0 单轮实测对照（`实测`，EL2 与主线严格分表）

### 3.1 EL2 线（无 Gunyah、0 SMC、无 NPU 协同，接电源，90 Hz 内屏）

| 配置（均为靶机单轮） | Single-Core | Multi-Core | Metal | OpenCL |
| --- | ---: | ---: | ---: | ---: |
| EL2 `ios-mirror-r2`（基线） | 2,169 | 16,234 | 21,258 | 15,803 |
| EL2 -2% 界线 | 2,126 | 15,910 | 20,833 | 15,487 |
| **`el2-cpugpu-r1`（T4-1）** | **2,231** (+2.86%) | **16,485** (+1.55%) | **21,391** (+0.63%) | **15,866** (+0.40%) |
| T7 变体 1（`136+135+147` 含 memoryless） | — | — | **21,570** | **16,026** |
| T7 变体 3（`+123+104+125` 含 memoryless） | — | — | **21,687** | **15,753** |

### 3.2 主线 `26C60`（有 Gunyah，接电源，90 Hz 内屏，详见早报）

| 配置（均为靶机单轮） | Single-Core | Multi-Core | Metal | OpenCL |
| --- | ---: | ---: | ---: | ---: |
| 主线 12-20 中位数（基线） | 2,176 | 16,399 | 20,668 | 15,679 |
| 干净主线 `ir6` + 原装插件 | 2,217 | 16,222 | 20,723 | 15,691 |
| 干净主线 `ir6` + C 批（`136+147+123+125`） | — | — | **20,758** (+0.17%) | **15,684** (-0.04%) |
| B 批候选内核（9 PR，已拒绝合并） | 2,149 / 2,152 | 15,434 / 15,117 | 20,476 | 14,800 / 14,787 |

---

## 四、使用说明与环境变量

- 远端操作脚本（`tools/stage0-el2/target.sh`、`warm-start.sh`、`cold-start.sh`、`wait-windows.sh`、`fetch-log.py`、`hvf-ref/run-m1.sh`、`tools/lab/el2-*.sh`）均已去硬编码，使用前需显式传入 `WIN_IP`、`WIN_USER`、`X1E_MACOS_HOST`、`MAC`、`X1E_LAB_KEY`。
- `tools/stage0-el2/deploy-e1a.ps1` 要求显式传入 `-DiskNumber`、`-PartitionNumber`、`-ExpectedOffset`、`-ExpectedSize`、`-ExpectedLabel`。
- 独立主机单测示例：
  - `clang++ -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Itools/stage1-kc/native-display tools/stage1-kc/native-display/test_cursor_boost_policy.cpp -o /tmp/t5 && /tmp/t5`
  - `clang++ -std=c++17 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Itools/stage0-el2/t11-patches tools/stage0-el2/t11-patches/test_irq_storm_guard.cpp -o /tmp/t11 && /tmp/t11`
  - `clang -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Itools/stage0-el2/x1epil tools/stage0-el2/x1epil/test_x1epil_policy.c -o /tmp/t12a && /tmp/t12a`
  - `clang -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -Itools/stage0-el2/x1epil tools/stage0-el2/x1epil/test_x1e_dsp_takeover.c -o /tmp/t12b && /tmp/t12b`

## 五、文档索引

- [morning-report-20261228.md](morning-report-20261228.md) — 完整夜间推进早报（含 T1–T18 汇总与 T15 合并结果）
- [el2-v5-state.md](el2-v5-state.md) — EL2 V5 `L4+` 状态交接
- [geekbench7-20261228.md](geekbench7-20261228.md) — EL2 V5 `ios-mirror-r2` Geekbench 7.1.0 基线报告
- [28-el2-native-xnu-plan.md](28-el2-native-xnu-plan.md) — 原生 EL2 方案背景
- [29-el1-host-el2-monitor.md](29-el1-host-el2-monitor.md) — Host EL1 + EL2 监控器架构
- [t10-metal4-rt-mesh-fnptr-research.md](t10-metal4-rt-mesh-fnptr-research.md) — Metal 四项进阶能力预研
- [t11-patch-provenance.md](t11-patch-provenance.md) — T11 补丁来源与许可证清单
- [t12-offline-report.md](t12-offline-report.md) — T12-A/B 离线审计与 C 暂缓依据
