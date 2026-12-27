# 跑分与优化

**简体中文** · [繁體中文](../zh-TW/benchmarks.md) · [English](../en/benchmarks.md)

本页记录当前的性能水平、主要优化带来的提升，以及**统一的测试方法**。提交 PR 时必须按这里的方法测量，并附上前后对比（见 [CONTRIBUTING.md](../../CONTRIBUTING.md)）。

## 主线历史最高成绩（截至 2026-12-19，macOS 27.3 26C60）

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

<a id="dec26"></a>

### 12 月 26 日 扬声器、USB-C 口与雷电 3

Yoga Slim 7x 83ED，macOS 27.3（26C60），`X1E_USB4=1`。以下均为实测。

**电池供电时的扬声器**　在同一个内核上对比两种欠压设置。播放静音文件，同时让 12 个 CPU 核心满载。

| 欠压设置 | 满载时启动成功 | 间歇负载下播放时的掉线次数（两轮） |
| --- | ---: | ---: |
| `0x77`（原设置） | 0 / 4 | 4、4 |
| `0x33`（现设置） | 4 / 4 | 0、0 |

从功放读到的最低电压约 6.2 V。接电源时两种设置都没有出错。最终版驱动随后用电池运行，电量从 40% 降到 37%，期间合盖睡眠两次（158 秒和 655 秒）。3 次播放都正常启动，179 次检查没有掉线。没有供电设置的版本，播放约 5 分钟掉线 6 次。电量 20% 以下满载的情况还没有测过。

**USB-C 口**　扩展坞上的网卡插 11 次，11 次都是 5 Gb/s，见[三个 USB-C 口的 USB 3](usb3-orientation.md)。USB-C 显示器在三个口正反面都能以 3840×2160 60 Hz 点亮。用线直连 MacBook，三个口正反面都是 40 Gb/s，单条 TCP 流发送 15.5 Gb/s、接收 11.7 Gb/s。

**雷电 3**　使用 JHL7440 控制器的 NVMe 硬盘盒，此前无法连接。现在在右侧口插 3 次，3 次都能识别，硬盘为 PCIe Gen3 x2。插头一面协商到 40 Gb/s，另一面只有 20 Gb/s，原因未知。在 20 Gb/s 下，单线程读取 716–1082 MB/s，四线程合计 824 MB/s。没有测试写入。合盖深睡后唤醒，8 秒后硬盘盒重新连上。

<a id="dec25-airdrop"></a>

### 12 月 25 日 隔空投送

Yoga Slim 7x（26C60）与一台 MacBook 放在一起，连接同一个 5 GHz 网络（信道 149，80 MHz）。启动参数为 `x1e-awdl-dp=4 x1e-awdl-dpbulk=24 x1e-awdl-cc=CN`。用时均为实测。

| 测试 | 方向 | 较早版本 | 当前版本 |
| --- | --- | --- | --- |
| 隔空投送 | Yoga → Mac | 135 MB 用 89.8 秒（1.5 MB/s） | 108.7 MB 用 2.2 秒（约 50 MB/s） |
| 隔空投送 | Mac → Yoga | 135 MB 用 172.8 秒（0.8 MB/s） | 108.7 MB 用 2.0 秒（约 54 MB/s） |
| TCP 传 135 MB，间隔 3 秒 | Yoga → Mac | – | 15 次全部传完，中位数 2.8 秒（2.3–10.5 秒） |
| TCP 传 135 MB，间隔 3 秒 | Mac → Yoga | – | 9 次全部传完，中位数 4.8 秒（2.6–6.2 秒） |
| TCP 传 135 MB，间隔 1 秒 | Yoga → Mac | – | 4 次全部传完，中位数 1.8 秒（1.8–4.1 秒） |

- “较早版本”是当天上午的版本，已包含发现设备的改动，还没有数据通路的改动。隔空投送每个数字只测了一次。
- 隔空投送的用时取自 `sharingd` 日志里的上传时长。TCP 各行来自测试程序：每次新建一条连接，在 `awdl0` 上单流传输。
- **最慢的一次**：10.5 秒里有 6.4 秒耗在建立连接之前，原因是一个握手包丢失；传数据本身用了 4.1 秒。这个问题还没修。
- **参照**：同一 TCP 测试在 iMac 和 MacBook 之间测了 3 次，全部传完，用时 5.0–6.8 秒。
- **发现设备**：打开隔空投送窗口后 1.4–4.5 秒收到 MacBook 应答，共 9 轮，用当天上午更早的版本测得。
- **对 Wi-Fi 的影响**：9 轮测试中有 1 轮 `en0` 中断约一秒。较早版本在 AWDL 打开时，`en0` 下载速度从 30–62 MB/s 降到约 8 MB/s，当前版本没有重测。
- **固件崩溃**：用诊断版人为触发了四种崩溃，Wi-Fi 每次都自动恢复，断网约 8–38 秒。
- **当前版本没有测过**：与 iPhone 互传、其他信道、长时间运行。

<a id="release-26c60"></a>

### 12 月 23 日 外接显示器 3840×2400 120 Hz

以下为 Yoga Slim 7x（26C60）左上口的实测。右侧口和左下口目前只测过 60 Hz。

| 项目 | 60 Hz | 120 Hz |
| --- | --- | --- |
| 时序 | 显示器声明的时序 | 分辨率和刷新率不变，总时序缩短为 3920×2420（1138.4 MHz） |
| 色彩 | 每通道 8 位 | 每通道 6 位加抖动 |
| 链路 | DisplayPort 四通道 | HBR3 四通道，不压缩 |
| 外屏欠载 | 0 | 0 |

- 外屏中断换算为每秒 **120.0** 次，内屏同时保持 90 Hz。在系统里来回切换 60 / 120 Hz 五次，全部成功。
- 这台显示器声明的 120 Hz 时序需要 588 MHz 的显示引擎时钟，芯片上限为 575 MHz，直接使用会欠载。缩短消隐区后不再欠载。
- **应用动画的帧率**　内屏（90 Hz）为主显示器时，应用在外屏上的动画帧率取决于它使用的同步接口：

  | 主显示器 | 同步接口 | 每秒回调 | 每秒画面交换 |
  | --- | --- | ---: | ---: |
  | 内屏 90 Hz | `CADisplayLink` | 90.2 | 89.5 |
  | 内屏 90 Hz | `CVDisplayLink` | 121.7 | 118.7 |
  | 外屏 120 Hz | `CADisplayLink` | 120.1 | 118.7 |

  只有 `CADisplayLink` 受主显示器影响。把外屏设为主显示器后，两种接口都约为每秒 120 次画面交换。M1 Max 上也观察到同样的差别：主屏 120 Hz 时，165 Hz 虚拟屏上 `CADisplayLink` 为 120.2 次/秒，`CVDisplayLink` 为 165.8 次/秒。推测与 macOS 的多显示器同步机制有关，具体原因待验证，尚未用实体外屏在 Mac 上对照。
- **网页动画**　Safari 使用的 WebKit 默认把网页动画限制在约 60 帧。内屏作主显示器时，外屏上的 Safari 实测 60.0 帧/秒。同一引擎关闭 `PreferPageRenderingUpdatesNear60FPSEnabled` 后为 119.1 帧/秒，testufo 显示 118–123 帧，并经现场目视确认。testufo 仍会提示同步失败，原因待查。

<a id="dec23"></a>

### 12 月 23 日 USB4 / 雷电与外接显示器实测

在运行 macOS 27.3（26C60）的联想 Yoga Slim 7x 上，三个 USB-C 口连接 USB4 NVMe 硬盘盒时均协商到 **40 Gb/s**，PCIe 为 Gen3 x4，两个卷每次都自动挂载。三个口分别接外屏时均可扩展桌面，外屏为 **3840×2400 60 Hz**，内屏为 **2944×1840 90 Hz**。每次检查时外屏欠载计数均为 0。

在测试版 v7 上，左下口从 DisplayPort 显示器换接硬盘盒时，链路协商卡在 `CLd`。自动重试 14 轮仍未连上，手动复位信号重定时器后恢复。v8 在该口用过 DisplayPort、首次 Gen3 协商卡在同一状态时，自动复位一次。左下口连续三轮“外屏 → 硬盘盒 → 外屏”测试**全部通过（3/3）**，覆盖正反两种插头方向。每次安全弹盘后换回外屏都能点亮。

| 硬盘盒接口 | 外屏位置 | v8 建链用时 | USB4 完整启停通过次数 |
|---|---|---|---|
| 左下（Port 1） | 从同一口拔下 | 4.458、4.517、4.563 秒（中位数 **4.517 秒**） | v7 · 5/5 |
| 右侧（Port 2） | 左下 | 1.783 秒（单次） | v8 · 3/3 |
| 左上（Port 0） | 右侧 | 2.188 秒（单次） | v6 · 3/3 |

建链用时从检测到线缆开始，至驱动报告连接成功为止。另测 USB4 完整启停时，每轮先安全弹盘，保持硬盘盒连接，再关闭并重新启动 USB4。每次都恢复到 40 Gb/s，两个卷均重新挂载。

早期测试版 v1 测过硬盘读取速度。4 路并行只读共 8 GiB，用时 3.28 秒（约 **2.62 GB/s**），外屏同时播放动画时也为 3.28 秒。

#### 12 月 21 日独立测试（v8 之前的 USB4 测试版）

- **ThunderboltIP** 默认每个分片最多承载 2032 B，并启用端到端流量控制（E2E）。Yoga 直连 M1 Max MacBook Pro，用 iperf3 从 Yoga 向 Mac 发送数据，单条 TCP 流测 10 秒为 **17.1 Gb/s**，四条流并发测 60 秒合计 **16.6 Gb/s**。
- **USB4 硬盘盒（exFAT）** 的三轮读写中位数分别为单线程 **2177/1684 MiB/s**、四线程 **2502/2255 MiB/s**。每项读或写共 1 GiB，写入计时截至最后一次刷盘前。另一次对照中，文件缓存占满内存时单线程写约 1350 MiB/s，清空缓存后约 1775 MiB/s。

<a id="dec19"></a>

### 12 月 20 日实机进展

- **三口 USB4 / 雷电 4 开源整合（`X1E_USB4=1` + `x1e-usb4=7`）**：整合 `tools/stage1-kc/native-usb4/` 与只读固件提取脚本 `tools/usb4/extract-uc-fw.sh`（默认构建保持 `X1E_USB4=0`），并保留今日合入的全部 PR（`#25/#27/#28/#30/#34/#35/#44/#45/#46` 及 Issue `#31–33`）。在 83ED `26C60` 上构建通过 9 组 vtable（`0 problem slots`）、`verify_26c60.py --usb4-u1 --loaded`（`com.x1e.driver.Usb4 1.0.0` 已加载，`97 loaded UUIDs match KC`），`SPThunderboltDataType` 完整枚举 `Bus 0 / Bus 1 / Bus 2`（Port 1 `mode=usb4-gen3 spd=20G`，`crc=0`、`fault=0`、`gfsr=0`）；`pixel_regression` **21/21 PASS**，`threadgroup_memory` **PASS**，`AppleDiagnosticDataSysCfg` 24 字节全 `0xff` 与 `X1EBlockModesSelfTestPassed = Yes` 均通过。
- **1 轮基准对比（`main` `be5273c` 3 轮中位数 → `main` + 全部 PR + USB4 1 轮，90 Hz）**：CPU 单核 `2,176 → 2,223`（**+2.16%**）、多核 `16,399 → 16,382`（-0.10%）、Metal `20,668 → 20,853`（**+0.90%**）、OpenCL `15,679 → 15,713`（**+0.22%**）、`BENCH_BW_VEC4` DCVS `69.12 → 69.20` GB/s（+0.12%）、OPP11 `68.94 → 68.98` GB/s（+0.06%）、Safari 拖窗 avg FPS `90.004 → 89.962`、1% low `84.856 → 83.625`（-1.45%，`>16ms = 0.074%`）。注：开机初期（多 GUI 窗口与壁纸解码并发期间）捕获到 1 次已自愈的 GPU 抢占超时（`X1EGpuResets=1`，`RecoveryFailures=0`，`X1EGpuPoisoned=No`），基准全程 `0` 新增重置（`1 → 1`）。

### 12 月 19 日实机进展

- **照片（Photos XR）与 Color LCD 色彩描述文件**：修复 Color LCD 下零平面 554 路径的“所有照片 / 月 / 年”图库网格缩略图空白（先发布线性收据再唤醒、按批次限定实际写者并触发图库切层，搭配 ARM64 NEON 554 写回 ~2.2–2.4 ms）。在 26C60 完成 TRACE 版与正式版各 3 次冷启动、30 次图库往返、单张查看、编辑及完整 HDR 开关实测，GPU 重置 `0`。默认仍为 `X1E_PHOTOS_XR=0`（实体屏短帧闪烁与 HDR 色准仍建议目视核对）。详见 [Photos XR 说明](../../tools/stage4-native-metal/photos/README.md)。
- **灵动岛与矮菜单栏（`compact_menubar.py`）** · 在 26C60 上修改本机 `Assets.car` 中的 `Eraserhead_1986` 后，菜单栏从 45 pt 降至 35 pt，活动卡片约 57×28 pt，离顶 4 pt。社区在 26C62 重启后也测得 35 pt 的顶部内缩，该版本的卡片显示待目视确认。[安装教程](install.md#compact-menubar) · [社区实测 #65](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/65)
- **USB4 / 雷电 4（阶段里程碑，源码已于 12 月 20 日合入仓库）**：完成 Port 0/1/2 三口 Host Router 冷启（10,000 次控制读 0 错，系统信息显示 `Qualcomm 0x05C6:0x0938`）、根治 CL0 硬复位、与 M1 Max MacBook Pro 完成双向 XDomain 发现（枚举 `Qualcomm / Yoga Slim 7x` 与 `Internet Protocol`）及 ThunderboltIP 雷电网桥 `en5`（双向 `ping` 10/10 0% 丢包，64 MiB TCP Yoga→Mac 实测 **380.13 MiB/s / 3.189 Gbps**）。PCIe/USB3/DP 隧道及动态并发多口压测仍在推进中。
- **社区修复（`6ba03ad`，`#21/#22/#23/#24`）**：`mockfs` 类型号改为 `24`（`vfs.generic.maxtypenum` `1836016492 → 29`，`lsvfs 0.00s`）、6 处 SMMU GR0 `TLBIALLNSNH` 偏移修正（`0x78 → 0x68`）、ELAN `0x04f3:0x3303` 触控板支持与 `SnapI2CHID` 叶锁保护环形队列加固。已在 83ED `26C60` 实机验收通过（三看门狗与 GPU 重置为 `0`，零新增崩溃）。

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
- **摄像头**。实景 10 秒采集 294 帧。CMIO 扩展在 Photo Booth 和 FaceTime 中持续出帧，5.52k 在 Photo Booth 中连续两次拨动开关，关闭时传感器断电、指示灯熄灭并输出黑帧，打开后恢复。通话待验。

  2026-12-27 在 Yoga Slim 7x（26C60）上按实机白纸校准颜色：原始 R/G 从中心到四角降 10%，B/G 升 8%，拟合误差约 1%，已在 `x1e_isp.h` 补偿。白平衡只参考接近中性的区域。模拟画面里人脸占 40% 时，灰墙偏色从 40 级（满量程 255）降到 1 级以内。每帧处理约 12 ms，原来约 11 ms。预览程序原先每帧漏 8 MB，72 秒后崩溃，修复后 94 秒内稳定在 60 MB。室内光线下应用稳定取得 15 fps，光线充足时传感器为 30 fps。
- **HEIC 图片**。预览打开 4032×4032 的 HEIC 原先约 4 秒：VideoToolbox 的着色器超出编译预算，反复重试 14 次。提高预算后可以编译，每个应用首次约 2.3 秒，之后读磁盘缓存约 30 ms。旋转和翻转共 8 组结果与 M4 Pro 逐字节一致。
- **启动台频闪**。一次提交登记的贴图超过 160 项时，清单会被截断，内核原先误当作完整清单，在 GPU 画完前 9.1 ms 就翻页。现在这类提交按“可能写入任何表面”处理，频闪消失。计数见 `X1EGpuManifestTooMany` 和 `X1EGpuManifestUnresolved`。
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
- 内核侧看 IORegistry 的 `X1EPresentLatch`：`slow` 是等 GPU 超过 60 ms 才上屏的帧数，`slowmax` 是其中最长的一次（微秒），`gaveup` 是等满 1 秒仍没画完、放弃翻页的帧数。`gpuskip` 和 `gaveup` 在正常使用中应保持 0。它们增加时，屏幕可能闪出没画完的画面。登录前后有几十帧 `slow` 属正常，之后不应持续增加。

### 正确性

改动涉及 GPU 或显示时，必须同时跑 `tools/stage4-native-metal/probes/pixel_regression.m`，结果须为 21/21 通过。只提升跑分、但破坏渲染正确性的 PR 不会被接受。

改动涉及半透明、模糊或 `[[color(n)]]` 读取时，再跑同一目录下的 `framebuffer_fetch_order.mm`、`transient_attachments.mm` 和 `backdrop_vibrancy.mm`。编译命令写在各文件开头，返回 0 即通过。前两个加 `WS=1` 再跑一次，可以走到只对 WindowServer 启用的代码路径。`backdrop_vibrancy` 的标准值取自 Apple M4 Pro。

要检查计算着色器向不同 mip 层写入的结果，请按 `tools/stage4-native-metal/probes/mip_writes.mm` 文件开头的命令编译并运行。测试轮换绑定并切换管线，分别覆盖 2、4、8 张纹理。12 行结果应全部为 `bad=0`。若第 0 层读到更高层的值，请检查写入是否仍指向纹理基准层。

下面五个程序针对浏览器花屏和缓存错误，编译命令写在各文件开头。它们自带标准答案，不需要参考图，返回 0 即通过：

| 程序（`tools/stage4-native-metal/probes/`） | 检查内容 | 通过时的输出 |
| --- | --- | --- |
| `gl_depth_steps.m` | OpenGL 深度逐级写入和回读 | 三种格式都是 `correct 1024 of 1024` |
| `resource_completion.mm` | GPU 还在使用的资源不能回答“已完成” | 每行 `0 of 20` |
| `buffer_texture_rows.mm` | 缓冲区与纹理互拷，含非 64 字节对齐的行距 | `0 of N copies wrong`，最慢一次应在几毫秒内 |
| `random_passes.mm` | 随机绘制、拷贝、上传与 CPU 模型对比 | `0 of N cases wrong` |
| `depth_reuse.mm` | 重新载入的深度不受早先画面影响 | `0 cases wrong` |

下面四个程序针对多层深度纹理（“天气”会用到）、ASTC 压缩纹理（“天气”的地图会用到）和 HDR 视频的像素格式。编译命令写在 `depth_mips_shader_read.mm`、`astc_textures.mm` 和 `two_plane_formats.mm` 开头，`depth_stencil_mips.mm` 用同样的命令编译。返回 0 即通过：

| 程序（`tools/stage4-native-metal/probes/`） | 检查内容 | 通过时的输出 |
| --- | --- | --- |
| `native-metal/depth_stencil_mips.mm` | 向某一层深度/模板绘制、拷贝和回读。只能在本项目的驱动上运行，苹果 GPU 不允许它用到的纹理视图 | `PASS D32S8` |
| `depth_mips_shader_read.mm` | 着色器读取和采样每一层深度/模板 | 六行 `ok`，最后是 `PASS` |
| `astc_textures.mm` | 14 种块大小的 ASTC 纹理，LDR 与 sRGB。先在苹果 GPU 的 Mac 上运行 `write ref.bin` 生成参考数据，再在 Yoga 上运行 `check ref.bin` | `PASS 112 of 112` |
| `two_plane_formats.mm` | HDR 视频读取画面所用的两种私有双平面格式，缺少时 HDR 画面全黑。`read()` 返回最近点色度时只作提示，不算失败 | 四行 `ok`，最后是 `PASS` |
