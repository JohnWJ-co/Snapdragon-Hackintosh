# 跑分与优化

**简体中文** · [繁體中文](../zh-TW/benchmarks.md) · [English](../en/benchmarks.md)

本页记录当前的性能水平、主要优化带来的提升，以及**统一的测试方法**。提交 PR 时必须按这里的方法测量，并附上前后对比（见 [CONTRIBUTING.md](../../CONTRIBUTING.md)）。

## 主线历史最高成绩（截至 2026-12-18，macOS 27.3 26C60）

测试机：联想 Yoga Slim 7x 83ED，X1E-78-100，32 GB LPDDR5X-8448，接交流电源，90 Hz。

### Geekbench 7.1

| 项目 | macOS（本项目） | Windows 11 同机 | Linux 同机 |
| --- | ---: | ---: | ---: |
| CPU 单核 | **2,219** | 2,119 | — |
| CPU 多核 | **16,025** | 14,967 | 12,404 |
| GPU Metal（纯 GPU，不含 NPU） | **20,999** | — | — |
| GPU Metal（Hexagon NPU 协同，`NM_V2_NPU_OFFLOAD=1`） | **22,418** | — | — |
| GPU OpenCL（纯 GPU） | **15,984** | 15,910 | — |

CPU 成绩实测于 12 月 12 日；纯 GPU 最高成绩为 12 月 14 日不同构建的单次最高值（Metal 20,999 来自 5.52f，OpenCL 15,984 来自 5.52j，比同机 Windows 高约 0.5%）。NPU 协同成绩为 12 月 18 日开启 `NM_V2_NPU_OFFLOAD=1` 后的 Geekbench 7 Metal 实测（较同日基线 `20,931` 提升 **+7.10%**；开启动态路由为 `20,733 → 22,402`，**+8.05%**）。

[**Hexagon NPU 编译、部署与复测**](npu.md)

[分支实机复测](npu.md#retest)在同一插件上交替测试三组，纯 GPU → NPU 协同的中位数为 **20,848 → 22,610 (+8.45%)**。

在[重建内核后的单轮对照](npu.md#kernel-ab)中，候选版纯 GPU → NPU 协同为 **20,689 → 22,671 (+9.58%)**。原有自动启动配置曾出现意外重启。改用[延后启动并检查设备状态](npu.md#startup-retest)后连续通过 3 次启动。三轮套件的同缓冲区调度中位耗时（DCVS）为 1.50 → 1.45 ms，底层复位原因未确认。

<a id="dec18"></a>

### 12 月 18 日实机进展

- **Hexagon NPU**：`Live Text` K1B 端到端中位数降至 **630 ms**；`Super Resolution` 整图卸载至 NPU 提速 **2.4x**；`Face Tracking` 启用 VTCM 分块后达 **21.6 ms**；Metal 计算路径在显式开启 `NM_V2_NPU_OFFLOAD=1` 时 Geekbench 7 Metal 达 **22,418**（同时保留纯 GPU 峰值 `20,999` 作为无 NPU 基准）。
- **显示与色彩描述文件**：修正内屏 `SPDisplays` 报告；合入照片/Color XR 扩展格式与像素路径修复（PR #10，`b7acd86`）；修正 `&BGA` BPE 兼容（`4 / 1 / 1024`）及 10-bit 模式校验（Issue #15）。
- **SMC 与开发内核裁剪**：`X1EAppleSmc` 补齐 type-0 与 `0xa8` 枚举，客户端拒绝计数由 `1,928` 降至 **`0`**，`PerfPowerServices` 保持 `0.0%` CPU；可选补丁 `0043-x1e-dev-no-assertions.patch`（`XNU_ASSERTIONS=0`，参考 `AFK-surf/xnulinux#203`）3 轮中位数对比：`open_close_50k` **-28.0%**、`spawn_true_200` **-22.0%**、`mmap_fault_64k_2k` **-19.2%**、`ioreg_smc_25` **-19.0%**。
- **社区 PR 与稳定性**：合入 `SnapI2CHID` 锁序修复（PR #17，`af212fd`）、Metal 命令提交优化（PR #20，`82c86c3`）、GPU 抢占超时恢复与 fence 故障计数修正（Issue #15）、`FairPlayIOKit` KC 保留（Issue #16）及 `ath12k` clang 自动回退（Issue #15），均已在 `565` 实机验证。

<a id="dec16"></a>

### 12 月 16 日实机进展

以下为 Yoga Slim 7x 83ED 32 GB 的分阶段实测，各项来自不同构建。

- **兼容内核**。5.57 使用 XNU 12377.121.6、Darwin 27.3.0 兼容接口和 26C60 驱动。首次启动后意外复位一次，原因待查。同包再次启动进入桌面，94 项加载记录与 KC 一致，像素回归 21/21。5.59 上实况文本两张样图各 6 次均匹配当时的基准。
- **电池**。5.55d 冷启动后健康状态正常、最大容量可读，`powerd` 重新下发 80% 停充、75% 恢复。启用 PowerLog 并关闭 SMC 轮询后，301 秒内 `PerfPowerServices` 平均占用 0.013% CPU，电量记录已写入。24 小时曲线及连续合盖唤醒待验。
- **摄像头**。实景 10 秒采集 294 帧。CMIO 扩展在 Photo Booth 和 FaceTime 中持续出帧，5.52k 在 Photo Booth 中连续两次拨动开关，关闭时传感器断电、指示灯熄灭并输出黑帧，打开后恢复。通话和画质待验。
- **Hexagon**。`cr_td` 文字检测阶段耗时 53.7 ms。加入 AIR 元数据缓存后，两张样图的实况文本热态中位数为 837 / 818 ms。再将 `cj_v3` 的 W450 和 W1000 路径迁到 NPU 后为 832 / 816 ms，两个结果都与逐字基准有差异，仍有错字。以上是混合执行的端到端耗时。

### 微基准与流畅度

| 指标 | 结果 | 参照 |
| --- | ---: | --- |
| GPU 显存带宽（`BENCH_BW_VEC4`） | **97.05 GB/s** | 同机 Linux Mesa 74.69 GB/s |
| CPU 内存带宽 | **115.2 GB/s** | 与 Win11 持平 |
| GPU SGEMM 1024 | **~97 GFLOPS** | — |
| Safari 毛玻璃窗口拖动（90 Hz） | **平均 90.02 FPS**，1% low 87.58 FPS，>16 ms 帧 0% | 满帧 90 FPS |
| 同时冷启动地图和照片时拖窗 | **平均 86.35 FPS** | — |
| 像素回归 `pixel_regression` | **21/21 通过** | 以 Apple M1 Max 的渲染结果为基准 |

## 主要优化历程

| 优化 | 前 | 后 | 提升 |
| --- | ---: | ---: | ---: |
| CPU 按簇调频 + TSENS 温控 + 内存延迟调优（多核） | 13,242 | 16,025 | +21% |
| CPU 单核 | 2,042 | 2,219 | +8.7% |
| 原生 Adreno Metal（替换 CPU 软件渲染）+ GMU 带宽投票 + GPU LLCC + SMMU ACTLR | Metal 4,641 | 13,226 | +185% |
| 修正 GMU LPDDR5x-8448 带宽投票 | GPU 带宽 49.72 GB/s | 81.31 GB/s | +63.5% |
| CPUCP SCMI MEMLAT 解锁内存带宽墙 | CPU 带宽 48.4 GB/s | 115.2 GB/s | +138% |
| 同上（GPU 侧收益） | GPU 带宽 81.31 GB/s | 97.05 GB/s | +19% |
| NativeAdrenoMetalV2 编译器与运行时（`v31`–`v59`：结构化控制流、原生 8 位访存、循环强度削减、UBO 除法特化、大块内存池、只读纹理循环展开） | Metal 13,226 | 20,619 | +55.9% |
| 同上（OpenCL） | OpenCL 10,212 | 15,427 | +51.1% |
| 显示提交路径与 CoreAnimation 节拍优化 | 冷启地图时拖窗掉帧 | 掉帧减少 70% | — |

## 测试方法

### 基本要求

1. 接交流电源，电量 > 80%，刷新率 90 Hz，使用默认的 `macOS 27 (90 Hz, native GPU)` 启动项。
2. 开机进入桌面后**等待 5 分钟**，让 Spotlight 索引等后台任务先跑完。只保留终端，关闭其他 App。
3. 每个项目**至少跑 3 次，取中位数**。注明机型、内存、macOS 版本，以及本次改动的提交号。
4. 前后两组数据必须在**同一台机器、同一套条件**下测得：先测改动前（`main`），再测改动后（你的分支）。

### Geekbench 7

```bash
/Applications/Geekbench\ 7.app/Contents/Resources/geekbench7 --cpu
```

```bash
/Applications/Geekbench\ 7.app/Contents/Resources/geekbench7 --gpu Metal
```

```bash
/Applications/Geekbench\ 7.app/Contents/Resources/geekbench7 --gpu OpenCL
```

附上 Geekbench Browser 的结果链接。

### 一键测试套件

在 Linux 开发机上通过 SSH 跑完整套件（系统信息、GPU 微基准、HiDPI 模式、Safari 拖窗、可选 Geekbench）。目标机需要开启“远程登录”，并允许 `sudo -n sysctl`：

```bash
X1E_LAB_KEY=~/.ssh/id_ed25519 tools/perf-suite/run-full-benchmark.sh results/my-change --target user@yoga.local --with-gb7
```

输出目录里的 `sysinfo.txt`、`microbench-*.txt` 和拖窗 JSON 就是 PR 需要附的原始数据。

### 流畅度（帧节拍）

- `tools/frame-pacing/`：在浏览器里测量帧间隔（`frame-pacing.html`）并生成报告（`report.py`）。
- `tools/perf-suite/ui_smoothness_6layer.py`：从输入到合成到显示，逐层统计 p50 / p95 / p99。
- 主要看**平均 FPS、1% low、超过 16 ms 的帧占比**。90 Hz 下每帧预算是 11.11 ms。

### 正确性

改动涉及 GPU 或显示时，必须同时跑 `tools/stage4-native-metal/probes/pixel_regression.m`，结果须为 21/21 通过。只提升跑分、但破坏渲染正确性的 PR 不会被接受。
