<p align="center">
  <img src="docs/assets/elite-circuit.webp" alt="Snapdragon X Elite" width="100%">
</p>

<h1 align="center">Snapdragon Hackintosh</h1>

<p align="center">
  <b>在骁龙 X Elite 笔记本上，从 UEFI 直接启动 macOS 27</b><br>
  联想 Yoga Slim 7x · X1E-78-100 · 12 核 Oryon · Adreno X1-85 · macOS 27.3（26C60）
</p>

<p align="center">
  <a href="README.md">English</a> · <b>简体中文</b> · <a href="README.zh-TW.md">繁體中文</a>
</p>

<p align="center">
  <a href="https://apple.sqlsec.com/">官网</a> ·
  <a href="docs/zh-CN/install.md">安装教程</a> ·
  <a href="docs/zh-CN/benchmarks.md">跑分与优化</a> ·
  <a href="docs/zh-CN/architecture.md">工作原理</a> ·
  <a href="docs/zh-CN/bringup-pitfalls.md">踩坑记录</a> ·
  <a href="CONTRIBUTING.md">参与贡献</a>
</p>

---

> [!WARNING]
> 这是实验性软件，按现状提供。安装可能导致设备无法启动或数据丢失，请先备份，只在备用机上尝试。本项目由社区独立开展，开源、非营利，与 Apple、高通、联想均无隶属关系。项目**不分发**任何 Apple 系统文件和高通、联想固件。

## 这是什么

Snapdragon Hackintosh 让 macOS 27 **直接跑在骁龙 X Elite 笔记本上**：不用虚拟机，也不借 Linux 宿主。启动链为：

```
原厂 Insyde UEFI → UniXNU 引导菜单 → DarwinBoot → XNU（EL1，Gunyah 在 EL2）+ 原生驱动
```

内核基于 Apple 开源的 XNU 12377.121.6。默认 `legacy` 使用 27.2（26B123）vma2 驱动搭配 27.3 系统盘。实验配置 `26C60` 使用同版 27.3 驱动，`26C60-control` 用 27.2 驱动做对照。见[12 月 19 日实机进展](docs/zh-CN/benchmarks.md#dec19)（历史：[12 月 18 日](docs/zh-CN/benchmarks.md#dec18)、[12 月 16 日](docs/zh-CN/benchmarks.md#dec16)）。

## 跑分（Geekbench 7 历史最高，同一台 Yoga Slim 7x 32 GB）

| 项目 | macOS 27.3（本项目） | Windows 11（同机） | 对比 |
| --- | ---: | ---: | ---: |
| CPU 单核 | **2,219** | 2,119 | +4.7% |
| CPU 多核 | **16,025** | 14,967 | +7.1% |
| GPU Metal（纯 GPU，不含 NPU） | **20,999** | — | 约为同机 Win11 GPU 得分的 1.3 倍 |
| GPU Metal（Hexagon NPU 协同，`NM_V2_NPU_OFFLOAD=1`） | **22,418** | — | 较基线 `20,931` 提升 +7.10%（可选开关） |
| GPU OpenCL（纯 GPU） | **15,984** | 15,910 | 100.5% |

流畅度：在 Safari 起始页拖动带毛玻璃效果的窗口，平均 **90.02 FPS**，1% low 87.58 FPS，0% 的帧超过 16 ms。同时启动地图和照片时拖窗平均 **86.35 FPS**。GPU 显存带宽 **97 GB/s**，CPU 内存带宽 **115 GB/s**（与 Win11 持平）。测试方法和逐版本优化见[跑分与优化](docs/zh-CN/benchmarks.md)。

## 硬件支持

| 功能 | 状态 | 说明 |
| --- | :---: | --- |
| Oryon CPU（3 簇 12 核） | ✅ | 全核 SMP，按簇调频，TSENS 温控 |
| Adreno X1-85 GPU | ✅ | 原生 Metal 桌面合成，OpenCL 计算，可选 [Photos XR / Color LCD 兼容补丁](tools/stage4-native-metal/photos/README.md)（`X1E_PHOTOS_XR=1`，默认关闭；已修复“所有照片/月/年”三视图缩略图） |
| 内置 OLED 2944×1840 | ✅ | 60 / 90 Hz，9 档 HiDPI，自动亮度，原彩显示，[灵动岛按需显示](docs/zh-CN/install.md#dynamic-island)（可选），[压低菜单栏、保留灵动岛](docs/zh-CN/install.md#compact-menubar)（可选） |
| NVMe SSD / APFS | ✅ | 从内置 SSD 启动，APFS 读写，带 LBA 写保护白名单 |
| 键盘 / 触控板 / 触摸屏 | ✅ | 原生多指手势，触屏绑定内置显示器 |
| USB（xHCI） | ✅ | USB 2/3 外设。三个 USB-C 口正反面插扩展坞，实测均为 5 Gb/s。[说明](docs/zh-CN/usb3-orientation.md) |
| Wi-Fi（WCN7850） | ✅ | WPA2 / WPA3，菜单栏选网，开机自动连接 |
| 蓝牙 | ✅ | 耳机、鼠标等外设 |
| 隔空投送 | ✅ | 与 Mac 双向高速传输 |
| 扬声器 / 麦克风 | ✅ | 四扬声器外放，内置麦克风录音 |
| 电池 | ✅ | 电量、循环、健康度、最大容量和 PowerLog 记录。冷启动后恢复 80% 充电上限 |
| OV02C10 前置摄像头 | ✅ | 可选驱动和 CMIO 扩展，Photo Booth 与 FaceTime 取流，物理开关控制传感器供电 |
| [Hexagon NPU](docs/zh-CN/npu.md) | 🔧 | 实况文本 K1B `630 ms`、Super Resolution 整图卸载快 `2.4x`、Face Tracking VTCM 分块 `21.6 ms`，开启 `NM_V2_NPU_OFFLOAD=1` 时 Geekbench 7 Metal 达 **22,418** |
| 4K 视频硬件加速 | ✅ | H.264 / HEVC 硬编硬解，VP9 / AV1 硬解 |
| 外接显示器（USB-C DP） | ✅ | 三个口均实测 3840×2400 60 Hz 扩展桌面，内屏保持 90 Hz。左上口另外实测了 **3840×2400 120 Hz**。2560×1600 屏支持镜像与扩展、60 / 120 / 144 Hz 切换和 10 档 HiDPI。 |
| 一线通触控显示器 | ✅ | 一根 USB-C 线同时传画面、触控和 USB，触控绑定外屏，最多 10 指（实测 CYS 2560×1600 触控屏） |
| 雷电 / USB4 | 🔧 | 26C60 可选构建。三口实测 **40 Gb/s** NVMe 硬盘盒（PCIe Gen3 x4），支持热插拔和同口换屏。右侧口另外实测了雷电 3 硬盘盒。雷电网桥直连 MacBook Pro，单流实测 **17.1 Gb/s**。 [安装](docs/zh-CN/install.md#usb4) · [实测](docs/zh-CN/benchmarks.md#dec23) |
| 睡眠与唤醒 | ⏳ | 待验证 |
| iPhone 镜像 / 随航 / 接力 | ⏳ | 待验证 |
| App Store iOS / iPadOS 应用 | ⏳ | 社区实测可下载安装，启动阶段因 FairPlay `-42004` 失败（尚未验证可用，跟踪在 [#19](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/19)） |

✅ 已在实机验证 · 🔧 调试中 · ⏳ 待验证。表中结果来自 Yoga Slim 7x（83ED，X1E-78-100，32 GB）。可选配置 `X1E_SOC=x1p-64-100-16g` 面向 10 核 X1P-64-100，社区实测使用了另含本地修复的构建。[安装教程](docs/zh-CN/install.md) · [社区实测 #59](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/59)

## 快速开始

完整步骤见 **[安装教程](docs/zh-CN/install.md)**。大致流程如下：

1. 在 Yoga 上保留 Windows，安装一个 aarch64 Linux，用来构建和部署。
2. 备份 ESP 和分区表：`sudo tools/backup-boot.sh`。
3. 腾出约 100 GB 空间，新建 APFS 分区和 iSC 分区。
4. 用 [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) 从你自己下载的 macOS 27.3 IPSW 生成内核缓存和系统盘，再写入新分区。
5. 为本机生成**独立的**序列号和磁盘配置：`tools/gen-identity.py`、`sudo tools/detect-disk-layout.py --write`。
6. 构建引导器和内核：`tools/build-unixnu-efi.sh`、`tools/stage1-kc/build-kc-x1e.sh`。
7. 部署到 ESP，并设置一次性启动项：`sudo tools/deploy-esp.sh`，然后重启。

> [!IMPORTANT]
> 每台机器必须用 `tools/gen-identity.py` 生成自己的序列号、MLB 和 MAC。不要复制别人的 `config/machine.env`，也不要把自己的提交到仓库（`.gitignore` 已经排除了这个文件）。

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| [patches/xnu-x1e/](patches/xnu-x1e/) | xnu-12377 内核补丁（SMP、控制台、PSCI、内存布局、macOS 27 适配、睡眠等） |
| [patches/efi/](patches/efi/) | DarwinBoot 补丁（8 GiB 内存窗口、EBS 诊断） |
| [patches/drivers/](patches/drivers/) | 上游驱动补丁（16 CPU、RTC 时钟、Ath12kWifi 完整改动） |
| [tools/stage1-kc/](tools/stage1-kc/) | **原生 kext 源码**与 Kernel Collection 构建脚本 |
| [tools/stage1-kernel/](tools/stage1-kernel/) | XNU 内核构建、Apple 设备树（ADT）生成 |
| [tools/stage4-native-metal/](tools/stage4-native-metal/) | Adreno X1-85 原生 Metal 插件（`v59`）的完整补丁与构建脚本 |
| [tools/stage5-wifi/](tools/stage5-wifi/)、[tools/stage5-bt/](tools/stage5-bt/) | Wi-Fi / 蓝牙用户态组件 |
| [tools/perf-suite/](tools/perf-suite/)、[tools/frame-pacing/](tools/frame-pacing/) | 跑分与流畅度测试套件（提交 PR 时必须用） |
| [config/](config/) | 引导菜单模板、本机配置模板 |
| [docs/](docs/) | 三语文档 |

## 参与贡献

欢迎提交 PR。**每个 PR 都必须附上跑分和优化前后的对比数据**，否则不会被合并。详见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 致谢

本项目站在这些社区项目的肩膀上（按字母排序）：[UniXNU](https://github.com/UniXNU)（引导、DarwinBoot、驱动框架）、[Snapintosh](https://github.com/Snapintosh)（X2 Elite、SnapI2CHID）、[macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)（k27 内核与 KC 工具链）、[xnulinux](https://github.com/AFK-surf/xnulinux)、[lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)、[yzddmr6](https://github.com/yzddmr6)、[CyberK1911](https://github.com/CyberK1911)、[mccding](https://github.com/mccding)、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)，以及 Apple 开源的 [XNU](https://github.com/apple-oss-distributions/xnu)。完整列表见 [tools/fetch-refs.sh](tools/fetch-refs.sh)。

## 许可证

本项目原创代码以 [MIT 许可证](LICENSE) 发布，第三方代码说明见 [NOTICE](NOTICE)。各源文件以文件头标注的许可证为准。改写自第三方的代码保留原作者版权头（MIT / BSD / APSL）。GPL 组件（如 Ath12k Wi-Fi）作为独立组件构建，保持原许可证。本仓库不包含任何 Apple、高通或联想的二进制文件。
