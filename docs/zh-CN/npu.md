# 在 Yoga 上复测 Hexagon NPU

**简体中文** · [繁體中文](../zh-TW/npu.md) · [English](../en/npu.md)

适用范围为 Yoga Slim 7x 83ED、32 GB、macOS 27.3 (26C60)。先建立可回退的 [macOS 环境](install.md)。在备用机上使用受信任的管理员账户。除特别说明，命令从同一提交的仓库根目录运行，遇错即停。

## 实测基线和限制

[12 月 18 日实测](benchmarks.md#dec18) 来自多次构建。记录每次的提交、工具链、固件版本、模块摘要和输入，避免把不同构建的峰值拼成一次结果。

| 负载 | 实测对照 → 实验 | 如何解读 |
| --- | --- | --- |
| 中英文实况文本 | 832.50 → 630.00 ms | K1 → K1B，热态中位数。两边已启用 IRQ 和硬件一致性，包含 CPU 和 NPU 的端到端耗时 |
| Geekbench 7.1 Metal | 20,931 → 22,418（+7.10%） | 早期 16 MiB 外部缓冲区上限版本，一对联网成绩 |
| Geekbench 7.1 Metal | 20,733 → 22,402（+8.05%） | 动态选路版本，一对联网成绩。超分辨率热态 25.75 → 10.41 ms |
| 人脸跟踪 | 约 21.6 ms | 后续 VTCM 分块版本的 DSP 耗时。含传输的热态最好约 23.1 ms，仍可能选择 GPU |

此分支使用后续动态选路和分块代码。K1B 当时使用摘要以 `207d7d97` 开头的 DSP 模块，原始图片未随仓库分发。下面能复测方法和正确性，无法保证相同分数。纯 GPU 最高分 20,999 属于另一轮测试。

<a id="startup-retest"></a>

## 自动启动与 GPU 调度复查

**启动实测。** 本机旧任务在 WindowServer 出现后仅等 2 秒就发起 CDSP 初始化，`npud` 等待 60 秒超时后仍会启动。改成只等 VPU 就绪并在 3 秒后复查，仍发生两次意外重启。两次日志都记录到 CDSP 的 Root PD 监听器运行，未捕获明确的 panic。

在 `f1ea160` 的同一内核及配套组件上，改用[延后启动脚本](#boot-guard)后，连续 **3/3** 次从 Windows 一次性引导到 macOS，未手动干预服务。每次均核对 95 项加载记录，CDSP、`npud`、`aned` 各运行一次，HMX 就绪，GPU 重置与 `invErr` 为 0，两图合计 6/6 次识别与参考文本一致。默认像素对照仍为 19/21，保留 4× MSAA 并统一图标后 21/21，输出与前一次相同。

恢复 565、原运行库和 Metal 插件后保留新启动脚本，核对 9 个原文件的摘要，再次自动启动和两图识别均通过。

**限制。** 这是一台机器上的时序缓解措施，代价是开机后 NPU 至少延后约一分钟可用。尚未确认底层复位原因，未验证断电冷启动或其他机型。原有设备必须单独升级启动脚本，拉取代码不会更改系统服务。

### GPU 调度交叉测试

同机接电、90 Hz，静置 5 分钟后，交替测试 `ff6354d` 和 `f1ea160` 的 Metal 插件。用同一微基准程序，每次启动新进程，关闭 NPU 协同。按 ABBA 或 BAAB 顺序切换插件。表中为 `DISPATCH_RAW_500` 中位数，单位为毫秒。每种频率下，565 每个插件测 6 次，候选内核每个插件由 6 次扩至 30 次。565 是原机内核，与 `main` 分开记录。

| 内核 / GPU 频率 | 主线插件 | 候选插件 |
| --- | ---: | ---: |
| `565` / DCVS | 1.665 | 1.605 |
| `565` / OPP11 | 1.360 | 1.395 |
| `f1ea160` / DCVS | 1.475 | 1.525 |
| `f1ea160` / OPP11 | 1.510 | 1.500 |

**整套配置。** 取原主线已完成的 3 次套件记录和延后启动后重新执行的 3 次候选记录的中位数。包含内核、后台服务和插件变化。这里只复测 GPU 微基准和拖窗，没有追加 Geekbench 上传。

| DCVS / OPP11 | `ff6354d` | `f1ea160` |
| --- | ---: | ---: |
| DISPATCH_RAW_500 (ms) | 1.50 / 1.97 | 1.45 / 1.96 |
| DISPATCH_INDEP_500 (ms) | 1.36 / 2.22 | 1.48 / 2.12 |
| BW_VEC4 (GB/s) | 70.98 / 70.59 | 68.80 / 71.18 |
| BLUR3K_6PASS (ms) | 1.15 / 1.17 | 1.17 / 1.14 |
| Safari FPS / 1% low | 90.01 / 87.10 | 90.00 / 85.96 |

**实测解读。** 固定候选内核时，首批各 6 次的动态调频中位数为 1.485 → 1.720 ms，锁频为 1.505 → 1.710 ms。扩至各 30 次后，差值分别为 +0.050 ms 和 −0.010 ms。每种频率下 15 组中各有 9 组候选插件均值较慢，6 组较快。三轮整套配置对照中的动态调频独立缓冲区调度慢 8.8%，带宽低 3.1%。在上述 30 次交叉测试中，这两项差值缩小到 +1.4% 和 −0.6%。

**分段诊断。** 编译[微基准](../../tools/perf-suite/gpu_microbench.mm)后，在 Yoga 上执行 `NM_V2_NPU_OFFLOAD=0 ./gpu_microbench --dispatch-profile`。每个进程预热 3 批，测量 30 批，每批对同一缓冲区调度 500 次，完成后校验 64 个累加值。下表固定候选内核，每行汇总 6 个进程的 180 批热态样本。单位为毫秒，前三列为主机 API 分段耗时中位数，各列独立计算。

| 插件 / 频率 | 编码 p50 | 提交 p50 | 等待 p50 | 总计 p50 | 总计 p95 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `ff6354d` / DCVS | 0.120 | 0.004 | 0.413 | 0.538 | 0.721 |
| `f1ea160` / DCVS | 0.120 | 0.004 | 0.413 | 0.538 | 0.722 |
| `ff6354d` / OPP11 | 0.120 | 0.004 | 0.414 | 0.539 | 0.555 |
| `f1ea160` / OPP11 | 0.120 | 0.004 | 0.413 | 0.538 | 0.547 |

**判断。** 720 批热态样本全部通过数据校验。编码、提交和等待的热态中位数差异均小于 0.002 ms。完整套件在带宽与算术测试后仅计时一批同缓冲区调度，分段诊断则连续测量，不能直接比较绝对耗时。未复现持续两倍的耗时，最初的单次尖峰原因未明。本次保留原调度策略。

[交叉测试](../measurements/npu-f1ea160/dispatch-cross.csv) · [套件结果](../measurements/npu-f1ea160/dispatch-suite.csv) · [分段数据](../measurements/npu-f1ea160/dispatch-phases.csv)

<a id="kernel-ab"></a>

## 重建内核后的单轮实测

**初次启动实测。** 候选版沿用本机的 CDSP 自动启动配置时，两次都在进入桌面后一分钟内意外重启到 Windows。恢复原版 565 后也出现一次类似重启。三份日志均未记录明确的 panic，无法判断是否为同一故障。候选版第三次启动时，等到 VPU 报告 `READY`、CDSP PAS 仍为 0，才手动依次启动 CDSP 和 `x1e-npud`，完成了下表测试。仅凭一次成功无法确定故障原因，也无法确认延后启动能解决问题。

两版均从对应提交重建 26C60 内核集合（KC），使用配套运行库、服务、DSP 模块和 Metal 插件，沿用本地构建依赖与 565 信任缓存。每版均核对了运行中的内核和 95 项加载记录。KC 的 SHA-256 前缀依次为 `b171b9b368ac9ca8`、`d182bcd8bdf35b8f`。

同一台 Yoga，先测 `main` 再测候选版。接电，电量分别为 89% 和 91%，90 Hz，静置 5 分钟。只取每版首轮，启动方式也有差异，不能据此判断稳定增益或归因于单项改动。

| 实测项目 | `main` (`ff6354d`) | `f1ea160` |
| --- | ---: | ---: |
| CPU 单核 / 多核 | 2,167 / 16,048 | 2,173 / 16,167 |
| Metal / OpenCL（纯 GPU） | 20,732 / 15,500 | 20,689 / 15,751 |
| Metal + NPU | — | 22,671 |
| BW_VEC4 DCVS / OPP11 (GB/s) | 69.21 / 70.08 | 77.74 / 73.42 |
| DISPATCH_RAW_500 DCVS / OPP11 (ms) | 1.46 / 1.47 | 3.43 / 3.48 |
| Safari 拖窗均值 / 1% low (FPS) | 90.00 / 86.00 | 90.02 / 85.65 |
| 中英文热态 p50 / p95 (ms) | 792.85 / 842.78 | 629.54 / 652.29 |
| 卡片热态 p50 / p95 (ms) | 797.51 / 810.38 | 645.59 / 651.20 |
| 新进程 p50，中英文 / 卡片 (ms) | 925.25 / 921.58 | 754.23 / 775.67 |

**Geekbench 7.1.0** 在候选版上开启 `NM_V2_NPU_OFFLOAD=1` 后，Metal 得分提高 **9.58%**，计算图执行计数增加 1179。`main` 未测协同模式。表中七次测试均报告上传成功，未返回可核验的公开编号。两版均未观察到新增 `invErr` 或 GPU 重置，`invTo` 在纯 GPU 下也有增长。

人脸跟踪和超分辨率均通过校验并选用 NPU。选路时的热态耗时（GPU → NPU）分别为 27.64 → 23.00 ms、25.72 → 9.35 ms。背景虚化未通过校验，回退到 GPU。

**复核项**　同一缓冲区连续调度 500 次的耗时在两种频率设置下均增加了一倍以上。Safari 拖窗 15 秒，两版都没有超过 16 ms 的帧。两版对照参考机均为默认 19/21（第 4、13 项不同），保留 4× MSAA 并统一图标输入后为 21/21，容差 2。相同条件下跨版本和开关 NPU 的像素差均为 0。

**实况文本**　两版每张图的 3 次预热、30 次热态和 5 次新进程调用都与参考文本一致。中英文和卡片的热态中位耗时分别下降 20.60% 和 19.05%。这里的基线是 `ff6354d`，下文 K1B 对照使用了不同的内核和软件组合。

**回退验证**　原版 565 再次启动后，内核、启动配置和 9 个文件均与备份一致。启动顺序未变，原有服务自动启动成功，两张图再次通过识别校验。

[Geekbench](../measurements/npu-f1ea160/geekbench.csv) · [微基准](../measurements/npu-f1ea160/micro.csv) · [逐帧间隔](../measurements/npu-f1ea160/safari.csv) · [像素对照](../measurements/npu-f1ea160/metal-pixels.csv) · [实况文本](../measurements/npu-f1ea160/live-text.csv)

<a id="retest"></a>

## Yoga 实机复测

**实测范围**　从 `5ccaedf` 构建，修正样张生成器的 Swift 参数名 `withAttributes:`。在 M1 Max 上使用 Xcode 27.3 和已有的 Mesa 依赖构建并验签，在 Yoga 上替换运行库、服务、DSP 模块及 Metal 插件。沿用已启动的 26C60 内核与 CDSP 驱动，IRQ 和硬件一致性均开启。本轮未重新构建内核集合或从空环境安装。

### 实况文本

原有的 K1B 也使用 NPU。两次测试使用同一台机器、相同图片和参考文本。表中为 K1B → 本分支，单位为毫秒。[逐次耗时](../measurements/npu-5ccaedf/live-text.csv)包含 3 次预热、30 次热态和 5 次新进程调用，热态 p95 取排序后第 29 个值。

| 图片 | 热态中位数 | 热态 p95 | 新进程中位数 |
| --- | ---: | ---: | ---: |
| 中英文 | 623.45 → 628.89 | 655.95 → 653.34 | 685.58 → 757.99 |
| 卡片 | 644.14 → 646.50 | 656.43 → 657.36 | 714.14 → 765.59 |

恢复客户端连接后，每个版本每张图均有 38/38 次识别与参考文本逐字节一致，执行 456 次计算图，npud 调用错误为 0。热态中位数分别增加 0.87% 和 0.37%，新进程耗时分别增加 **10.56% 和 7.20%**。本轮只能验证与 K1B 的一致性，未复测 K1 → K1B 的加速幅度。第 4 节生成的样张另测得热态中位数 581.72 ms、418 次图执行。

### Geekbench 7.1.0 Metal

**实测**　同一个候选插件，按关闭 → 开启 `NM_V2_NPU_OFFLOAD` 的顺序交替三组。接电，电量 88%，90 Hz，首轮前静置 5 分钟，使用默认采样配置。测试期间停用 `x1e-aned`，仅保留 `x1e-npud`。两列总分的中位数为 **20,848 → 22,610 (+8.45%)**，三次协同得分均超过历史单次 22,418。这里只比较开关效果，没有测量 `main` 与本分支的差异。

| 组 | 纯 GPU | NPU 协同 | 提升 | 协同组图执行数 | 人脸跟踪热态 ms | 超分辨率热态 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 20,848 | 22,788 | +9.31% | 1179 | 26.17 → 23.27 | 25.63 → 9.36 |
| 2 | 20,865 | 22,610 | +8.36% | 1179 | 26.31 → 23.65 | 25.70 → 9.36 |
| 3 | 20,779 | 22,561 | +8.58% | 1179 | 25.82 → 23.28 | 25.72 → 9.32 |

两项耗时均为同一协同进程选路时的 GPU → NPU 采样。三次均通过精度校验并选择 NPU。背景虚化三次均未通过校验，恢复 GPU 输出。纯 GPU 组图执行增量均为 0。[六次记录](../measurements/npu-5ccaedf/metal.csv)中 `invErr`、npud 调用错误和 GPU 重置均无新增。内核 `invTo` 在纯 GPU 组也持续增加，不能据此声称零超时。每 10 秒采样一次 TSENS，首轮开始后才启动采样，最高读数 68.0 °C。六次命令行均报告上传成功，但只返回编号 0，未取得可核验的公开成绩页。

### 像素验证与回退

**实测**　M1 Max 参考机运行 macOS 27.2.1。旧测试在默认配置下为 18/21。逐字节比较 Yoga 上的原版与候选插件，以及候选插件关闭与开启 NPU 的输出，21 项均一致。第 17 项的 8,192 个差异像素全部位于未初始化的右半张纹理。测试现已先写入已知底色，保持容差 2。

修正后，默认采样和本机图标为 **19/21**。第 4 项有 236 个边缘像素不同，保留 4× MSAA 后通过。第 13 项有 195 个像素在送入 Metal 前就不同，最大通道差为 22。两机均逐字节还原了各自的图标输入。只改变其中一个条件均为 20/21，同时保留 4× MSAA 并回放同一份图标输入后为 **21/21**。四种条件下开关 NPU 均为零像素差。上述跑分使用默认配置，仅作为性能对照。

本机原先已有自定义服务。测试后恢复原插件、运行库、服务、缓存和代理状态，9 个文件的 SHA-256 均与备份记录一致，两张图的识别结果再次通过校验。第 6 节的 Apple 服务恢复步骤只适用于原先启用了这些服务的机器。

## 1. Linux 编译与离线验证

按[安装指南](install.md)第 6.1、7 节使用本分支的 `26C60` 内核与驱动。先备份 ESP 和 GPT，只用一次性 BootNext，保留 Windows 和 Linux 回退项。不要写固件分区。默认 `legacy` 缺少此驱动。以下命令只生成本地文件。需要带 Hexagon 后端的 Clang、LLD、LLVM 工具、C++17、ASan、UBSan 和支持 v73 的 QEMU。

```bash
git rev-parse HEAD
bash tools/cdsp-npu/build.sh
llvm-readelf -lW build/cdsp-npu/libx1e_npu_skel.so
sha256sum build/cdsp-npu/libx1e_npu_skel.so
bash tools/cdsp-npu/tests/run-host.sh
bash tools/cdsp-npu/tests/run-dwconv3-qemu.sh
```

本次 Linux 实测使用 Clang 23.1.7、QEMU 11.1.3。两个 LOAD 段不重叠，模块 SHA-256 为 `5cd0c4ecb362420888a0d9aed492438cb92965db72056d55cfa6227b4d1c56fe`。CDSP 主机测试、30 项输出比对和 103 项卷积测试通过。其他工具链的摘要可能不同。模拟器无法验证硬件时序或 macOS 权限。

## 2. 在 Apple 芯片 Mac 上编译和签名

使用 Xcode 和 macOS 27 SDK。构建脚本对 arm64 组件做本地临时签名，用 [entitlements](../../tools/cdsp-npu/ane_system/x1e-aned.entitlements) 签名 `x1e-aned`。只用于项目开发环境。签名校验成功并不表示系统允许私有权限。若系统拒绝，请停止并按第 6 节回退。

```bash
bash tools/cdsp-npu/build.sh
cd build/cdsp-npu
for f in libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text; do
  codesign --verify --strict "$f" || exit 1
done
codesign -d --entitlements - --xml x1e-aned
otool -L x1e-npud
shasum -a 256 libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text
cd ../..
```

检查 `com.apple.ane.iokit-user-access` 为真，库路径为 `/usr/local/lib/libcdsprpc.dylib`。将这五个文件和 Linux 编译的 `libx1e_npu_skel.so` 放进 Yoga 的 macOS 仓库 `build/cdsp-npu/`，保留可执行权限并核对摘要。内核、运行库、服务、DSP 模块和 Metal 插件要成套使用。

## 3. 在 Yoga 的 macOS 启动 CDSP

交接后，CDSP 释放临时的 CX 和 NSP 请求。VPU33 和显示控制器共用 APPS 的 `mxc.lvl` 请求，因此保留该请求。验证视频加速时，在 CDSP 启动前后分别对同一段视频编码和解码，确认两次 `sysctl -n debug.x1e_vpu_status` 中的硬件帧计数都在增长。新会话打开失败时，VPU 仍可能显示就绪。

**首次安装**　按下方前台流程操作，保留可用的回退内核。若这台 Yoga 已有自动启动任务，请先阅读[升级说明](#boot-guard)，不要同时运行两套服务。

仅使用本机 83ED 配套固件。把 `qccdsp8380.mbn`、`cdsp_dtbs.elf` 和完整 `dsp/` 目录（含 `fastrpc_shell_unsigned_3` 和依赖库）从自己的驱动包复制到下列目录。不要混用通用固件或上传这些文件。备份系统和原有服务配置。旧版用户先按原版流程回退，确认没有自动启动的 npud 或 aned，两个 Apple 服务原本均启用。

```bash
fw=/private/var/firmware/qcom/x1e80100/LENOVO/83ED
ls -l "$fw/qccdsp8380.mbn" "$fw/cdsp_dtbs.elf" "$fw/dsp/fastrpc_shell_unsigned_3"
sw_vers -buildVersion
sysctl debug.x1e_cdsp_pas debug.x1e_cdsp_fw debug.x1e_cdsp_stats
sudo bash tools/cdsp-npu/runtime.sh install
```

[部署脚本](../../tools/cdsp-npu/runtime.sh)备份六个目标文件至 `/private/var/db/x1e-npu-runtime.previous`，安装两份相同的 DSP 模块、RPC 库、两个服务程序和统计工具。以下命令用于新启动且 PAS 为 0 的机器。若已是 11，先核对固件模式为 1 并跳过前两条。其他阶段停下检查 `debug.x1e_cdsp_pas_status`，不要循环重试。

```bash
sudo sysctl debug.x1e_cdsp_fw=1
sudo sysctl debug.x1e_cdsp_pas=2
sysctl debug.x1e_cdsp_pas_status debug.x1e_cdsp_stats
```

等待 `stage=11 glinkUp=1`、`rootPdStage=5` 和 `activeNpu=0`。在终端 A 启用本轮 IRQ 和硬件一致性优化并启动唯一的前台服务。只在本机型测试这两个开关。保持终端打开，直至完成回退。

```bash
sudo sysctl debug.x1e_cdsp_irq=1
sudo sysctl debug.x1e_cdsp_coherent=1
sudo /usr/local/bin/x1e-npud
```

在终端 B 执行 `/usr/local/bin/x1e-ane-stat`，确认 `online`、`hmx=1`、`vtcm=8192KB`。此分支把套接字移到 `/var/run/x1e-npud.sock`，权限为 `root:admin 0660`。仅在隔离测试机运行。若模块加载失败，核对两份模块摘要、DSP 依赖库和 `miss` 字段。不要反复启动服务，UserPD 槽位有限。

## 4. 实况文本对照

使用 Python 3 和图形登录会话。首次在对照环境生成一次样张和参考文本，人工核对后保留这两个文件。后续使用完全相同的输入和参考文本，避免重复生成。也可换成自己有权使用的图片。参考文本和日志留在本机。

```bash
b=build/cdsp-npu
"$b/live-text" --sample "$b/sample.png"
"$b/live-text" "$b/sample.png" 1 "$b/reference.txt"
cat "$b/reference.txt"
```

接下来的安装会停用系统 `com.apple.aned` 和 `com.apple.aneuserd`，由 `com.x1e.aned` 接管。该更改跨重启生效，前台 npud 不会自动启动。**重启或关闭终端 A 之前先回退 ANE 服务。** 只测 Metal 时可跳过本节。

```bash
bash tools/cdsp-npu/ane_system/install-aned.sh
sudo launchctl print system/com.x1e.aned | grep 'state = running'
/usr/local/bin/x1e-ane-stat
python3 tools/cdsp-npu/tests/measure.py live build/cdsp-npu/sample.png build/cdsp-npu/reference.txt
sudo tail -20 /var/db/x1e-ane/gate_status.tsv
/usr/local/bin/x1e-ane-stat
```

首次运行时 CPU 与 NPU 对照，符合精度条件的模型才会进入 `PROMOTED_NPU`。检查检测和识别所用宽度的记录，以及 `x1e-aned` 调用和 `exec_graph` 增量。`DEMOTED_CPU` 表示回退。仅有计数增长不能证明所有模型都使用了 NPU。若服务退出，查看 `/var/log/x1e-aned.log` 并回退。

每组预热 3 次、计时 30 次，再开 5 个独立进程各测一次。分别报告两个中位数，新进程不等于清空系统缓存。识别结果逐字节不同、无文本、服务重启或调用错误均判失败。K1B 的对照需要保存的 K1 构建。只有当前构建时，可分别关闭和开启上述两个 sysctl 做内核对照，记录为 IRQ 与一致性实验。

**切换服务后没有文本**　实测前两次调用返回 `No text`，日志中出现 XPC 4099。先确认 npud 和 `com.x1e.aned` 均正常，停止本轮计时。在当前图形会话下重启媒体分析服务会打断正在进行的分析。等其他任务结束后执行以下命令。重新核对参考文本，仍失败则回退。此次恢复后第一次校验耗时 6.57 秒，未计入正式样本。

```bash
sudo launchctl kickstart -kp "gui/$(id -u)/com.apple.mediaanalysisd"
sleep 3
build/cdsp-npu/live-text build/cdsp-npu/sample.png 1 build/cdsp-npu/reference.txt
```

## 5. Metal 协同和性能验证

先按第 6 节第一步恢复 Apple 服务，关闭其他 NPU 客户端。按[安装指南](install.md)第 8 节准备好 Mac 构建机的 SSH 别名、Xcode、Rust nightly 和 Mesa 工具链。下列命令在 Linux 维护机执行，替换两个 SSH 目标。安装前保留可用的旧插件和安全启动项，记下脚本输出的备份路径。

```bash
export MAC_HOST=mac-builder
bash tools/stage4-native-metal/prepare-sources-on-mac.sh
bash tools/stage4-native-metal/build-bundle-on-mac.sh
TARGET=user@yoga.local bash tools/macos/install-native-metal.sh
```

安装脚本会签名并校验插件。用新进程确认插件已加载。若需重启，先完成第 6 节的服务回退，再用一次性启动项进入原生 GPU 桌面，重复第 3 节的初始化，已安装的运行库无需重复安装。

先在参考 Mac 和 Yoga 上分别编译像素测试。参考 Mac 仅运行第一条测试，将输出目录复制到 Yoga 的相同位置。Yoga 运行循环，每轮都用新目录。

第 13 项将送入 Metal 之前的 16 张系统图标保存到 `13-icon-input.bgra`。下例让两台机器使用同一份输入。第 17 项先清屏，再检查左半边更新后右半边是否保持原值。重新生成参考图，保留原始容差 2。不要提交图标或测试图片。`[ok]` 只表示测试走到输出步骤，请以比较器结果为准。

```bash
clang -O2 -fobjc-arc tools/stage4-native-metal/probes/pixel_regression.m \
  -framework Foundation -framework AppKit -framework CoreImage -framework QuartzCore \
  -framework Metal -framework IOSurface -framework CoreGraphics -o build/cdsp-npu/pixels
# Mac
build/cdsp-npu/pixels build/pixels-ref
# Yoga
test "$(find build/pixels-ref -name '*.rgba8' | wc -l)" -eq 21 || exit 1
for mode in 0 1; do
  NATIVE_METAL_SINGLE_SAMPLE=0 NM_V2_NPU_OFFLOAD=$mode X1E_NPU_DAEMON=1 \
    build/cdsp-npu/pixels "build/pixels-$mode" build/pixels-ref/13-icon-input.bgra || exit 1
  python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-ref "build/pixels-$mode" || exit 1
done
python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-0 build/pixels-1 0
```

上述 `NATIVE_METAL_SINGLE_SAMPLE=0` 只对像素测试进程生效，保留 4× MSAA。另用新目录去掉该设置和图标文件参数，可测默认采样与本机图标。记录两种结果。跑分时保持插件的默认采样配置，勿沿用像素测试的环境变量。

确认两组均为 21/21，再按[基准规范](benchmarks.md)接电、保持电量超过 80%、90 Hz、静置 5 分钟。使用同版本 Geekbench 7.1，确认允许其联网提交成绩。用实际的 arm64 可执行文件路径。脚本会交替测三对，保留每次输出并计算中位数。每次指定新的日志目录。

原始日志可能含有私密认领链接，仅保留在本机。若显示 `uploaded, no public result ID`，请注明无法核验公开页面，不要分享编号为 0 的链接。

```bash
unset NATIVE_METAL_SINGLE_SAMPLE
gb='/Applications/Geekbench 7.app/Contents/Resources/geekbench_aarch64'
sysctl debug.x1e_cdsp_stats debug.x1e_tsens_max_mc
ioreg -lw0 | grep '"X1EGpuResets"'
python3 tools/cdsp-npu/tests/measure.py metal "$gb" build/metal-ab
grep -hE 'VERIFY GRAPH|ROUTE GRAPH|GPU Score' build/metal-ab/*.log
sysctl debug.x1e_cdsp_stats debug.x1e_tsens_max_mc
ioreg -lw0 | grep '"X1EGpuResets"'
```

`NM_V2_NPU_OFFLOAD` 默认为 0。脚本只对测试进程切换 0/1，启用统计和首帧 DualCheck。同一张图应先出现 `VERIFY ... PASS` 再出现 `ROUTE ... -> NPU`。默认要求热态 NPU 耗时不超过 GPU 的 95%。校验失败或提速不足时回到 GPU，曾观察到背景虚化回退。脚本拒绝无有效路由或对照组出现图调用的结果。核对 `invErr` 和 GPU 重置没有增加，记录原始成绩、链接和温度。单项耗时、总分和纯 GPU 成绩分开报告。

## 6. 按相反顺序回退

1. 停止测试。若切换过 ANE，在终端 B 执行下面的命令。确认两个 Apple 服务已重新启用且 `com.x1e.aned` 不再加载。若安装中断也应检查。保留原始配置备份。

```bash
bash tools/cdsp-npu/ane_system/rollback-aned.sh
sudo launchctl print-disabled system | grep -E 'apple.ane|x1e.aned'
```

2. 退出使用实验插件的进程。若换过插件，在 Yoga 上把 `bak` 替换为本次安装时打印的完整备份路径。先验证备份，然后保留实验版并恢复旧版。如果原先没有插件，使用安全启动项并仅移走本次新增的插件。

```bash
dst=/Library/GPUBundles/NativeAdrenoMetalV2.bundle
bak="/Library/GPUBundles/.NativeAdrenoMetalV2.bundle.bak-YYYYMMDD-HHMMSS"
sudo codesign --verify --strict "$bak" &&
  sudo mv "$dst" "$dst.test-$(date +%s)" &&
  sudo mv "$bak" "$dst" &&
  sudo touch /Library/GPUBundles/NativeAdrenoMetal.publish
```

3. 在终端 A 按 Ctrl+C。确认 npud 已退出、`activeNpu=0`，然后恢复初始开关（下例为默认值）和运行库。脚本只移除原先不存在的目标文件，并保留带时间戳的备份。若无法进入桌面，使用已备份的正常系统或安全启动项恢复。重新启动以清除本轮 CDSP 状态，按安装指南回退内核，保持 BootOrder 不变。

```bash
sysctl debug.x1e_cdsp_stats
sudo sysctl debug.x1e_cdsp_irq=0
sudo sysctl debug.x1e_cdsp_coherent=0
sudo bash tools/cdsp-npu/runtime.sh restore
```

<a id="autostart"></a>

## 开机自动启动

先按第 3 节用 `runtime.sh install` 装好运行库，不要做第 4 节的持久切换。做过的先运行 `rollback-aned.sh`。然后执行：

```bash
sudo bash tools/cdsp-npu/autostart/autostart.sh install
sudo bash tools/cdsp-npu/autostart/autostart.sh start    # 立即启动，也可等下次登录
bash tools/cdsp-npu/autostart/autostart.sh status        # 需要 admin 用户，或加 sudo
```

[启动脚本](../../tools/cdsp-npu/autostart/session.sh)等用户登录后，调用 `boot.sh` 完成等待和唯一一次 PAS 初始化，再依次启动 `x1e-npud`、确认 HMX 在线、切换两个 Apple 服务。切换只对本次开机有效，不写 launchd 的持久停用记录，也不留锁文件。任何一步失败都会恢复 Apple 服务。内核没有 CDSP 驱动、系统不是 26C* 时，脚本直接退出，不做任何改动。

同一台机器有多个启动项，只想在 EL2 下启动 NPU 时，用 `install --el2-only`。日志在 `/var/log/x1e-npu.log`。`stop` 结束本次开机的 NPU 服务并恢复 Apple 服务，`restore` 先停止再删除安装的文件。更新运行库前先运行 `restore`，装好后再 `install`。实测机型为 83ED，26C60，EL2 内核，登录后约 1 分半钟可用。EL1 尚未实测。

<a id="boot-guard"></a>

## 已有自动启动任务的升级与回退

仅适用于已经在 Yoga 83ED、26C60 上运行配套 NPU 服务、具备 VPU 驱动的机器。检查 `org.x1e.cdsp-npu` 使用 `x1e-cdsp-npu-boot.sh` 且仅在加载时执行一次，`com.x1e.npud` 使用 `x1e-npud-launch.sh`。保留原启动项和备用内核。此步骤独立于第 3 节的前台流程。

运行 `sudo bash tools/cdsp-npu/manage-boot.sh install`。它把原脚本备份到 `/private/var/db/x1e-cdsp-boot.previous` 并替换两个启动脚本，保留原 plist 和服务启用状态。变更下次启动生效。回退用 `sudo bash tools/cdsp-npu/manage-boot.sh restore`。实机已验证安装、拒绝重复安装、按摘要恢复和再次安装。

核对 `sysctl debug.x1e_vpu_status debug.x1e_cdsp_stats` 和 `/usr/local/bin/x1e-ane-stat`。启动脚本先等 60 秒，再等 WindowServer 和 VPU（`st=20 err=0`、`sysErr=0`）至多 90 秒，3 秒后复查。仅从 PAS 0 发起一次初始化。`npud` 等到固件模式 1、`stage=11 glinkUp=1`、`rootPdStage=5`、IRQ 和一致性均启用后才启动。若 VPU 未初始化或检查超时，NPU 会保持不可用。检查服务日志并回退，避免反复触发 PAS。
