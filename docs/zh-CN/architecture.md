# 工作原理

**简体中文** · [繁體中文](../zh-TW/architecture.md) · [English](../en/architecture.md)

## 启动链

```
按下电源
  └─ 原厂 Insyde UEFI（Gunyah 虚拟机监控器占据 EL2）
       └─ UniXNU.efi           引导菜单，读取 EFI/UniXNU/unixnu.toml
            └─ DarwinBoot.efi  相当于 iBoot：加载 KC、ADT、信任缓存和固件 addon，ExitBootServices
                 └─ XNU（EL1） xnu-12377 + patches/xnu-x1e，三簇 SMP（默认 12 核；可选 10 核 X1P-64-100 配置）
                      └─ 原生 kext + macOS 27.2 / 27.3 自带 kext → launchd → WindowServer → 桌面
```

- **不替换 Gunyah**：XNU 和 Windows、Linux 一样运行在 EL1。看门狗、DSP 启动、部分 SMMU 由 Gunyah 或 TrustZone 处理，驱动通过 SCM / PAS 调用使用这些服务。
- **DarwinBoot 内存窗口**（[问题 #4](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/4)）：ADT 请求 8 GiB。连续空闲区至少有 8.5 GiB 时，优先在高端按内核偏移对齐，顶部留 256 MiB 给 DXE。分配失败回退到原低地址。0035 仅接管窗口下方的合格页。83ED 32 GB 历史实测接管 5,701,120 页，拒绝 0 页，`hw.memsize_usable` 为 31,941,722,112 字节。
- **ADT**：由 `tools/stage1-kernel/build_x1e_adt.py` 生成，包含 CPU 拓扑、GIC、PSCI、机型身份（Mac17,11），以及从 `config/machine.env` 读取的序列号和卷 UUID。默认 `--soc x1e80100-83ed` 为 12 核 / 32 GiB；`--soc x1p-64-100-16g` 为 10 核 4+3+3 / 16 GiB 的可选配置。CPU 调频的利用率分簇取样和 `x1e-memlat` 的 SCMI 掩码在运行时通过 `ml_get_cpu_number()` 探测拓扑，失败时回退 12 核默认。
- 默认 `legacy` 使用 27.2（26B123）vma2 驱动搭配 27.3 系统盘。实验配置 `26C60` 使用同版 27.3 驱动，`26C60-control` 用 27.2 驱动做对照。

## 内核补丁（`patches/xnu-x1e/`）

基线是 macOS-DroidVM 的 k27 树（xnu-12377，提交 `2681bf7`），按 `series` 顺序打补丁。主要内容：

| 范围 | 补丁 |
| --- | --- |
| CPU 启动与 SMP | 0001（16 CPU、Aff2 三簇）、0008、0031（缓存几何）、0032（SSBS） |
| 控制台与诊断 | 0003、0004、0011–0014、0018、0019（NVMe 日志环） |
| 内存 | 0005、0027（16K 用户 VA 对齐）、0035（DRAM 外区域、48 位页表） |
| macOS 27 兼容 | 0015、0016、0017、0022、0030、0036、0039、0040 (ANE)、0041 (26C60)、0042 (VOLFS)、0043 (no-assert)、0044 (mockfs=24) |
| 电源 | 0002、0020（复位跟踪）、0028、0029（启动挂起看门狗）、0038（S2Idle） |
| 性能 | 0024（UI 关键线程组）、0025（热路径缓存与 idle）、0033、0037 |

## 原生驱动（`tools/stage1-kc/`）

全部是净室编写：Linux、Windows 驱动和 ACPI 表只当作规格参考，不复制代码。

| 目录 | 驱动 | 功能 |
| --- | --- | --- |
| `native-nvme/` | X1ENVMeBlock | NVMe 块设备、GPT 写入白名单、内核日志环、APFS 在线扩容 |
| `native-display/` | X1EGopDisplay | DPU 扫描输出、90 Hz、HiDPI、PCC 色彩、10 bit、背光、环境光、电池、CPU 调频、内存调频、Type-C DP、[USB-C 口的 USB 3 通道](usb3-orientation.md) |
| `native-gpu/` | X1EAdreno* | Adreno X1-85：GMU、CP 环、页表、抢占、DCVS、slumber、UBWC 扫描输出 |
| `native-input/` | X1EI2CHID | GENI I²C + HID：键盘、精确式触控板、Goodix 触摸屏（基于 Snapintosh SnapI2CHID，MIT） |
| `native-usb/` | X1EUsbXhci | DWC3 xHCI |
| `native-wifi/` | X1EWifi | WCN7850 Wi-Fi（独立构建的 GPL Ath12k 组件）、Apple80211 接口、AWDL（隔空投送） |
| `native-bt/` | X1EBluetooth | GENI UART + QCA 蓝牙、`/dev/cu.BLTH`、H4 |
| `native-audio/` | X1EAudio | ADSP AudioReach、SoundWire v2.0 四扬声器（4× WSA8845，按 `unique_id` 绑定低/高音通道与 `debug.x1e_audio_chmask`/`debug.x1e_audio_regs` 诊断），以及配套的 CoreAudio HAL 插件 |
| `native-video/` | X1EVpu33 | Iris VPU 3.3 硬件编解码 + VideoToolbox 守护进程 |
| `native-camera/` | X1ECamera | OV02C10 / CAMSS → `tools/stage5-camera/` (ISP, CMIO) |
| `native-cdsp/` | X1ECdspNpu | Hexagon v73 / FastRPC → `tools/cdsp-npu/` (HMX, `x1e-npud`, `x1e-aned`) |
| `native-aes/` | X1ESoftwareAES、X1EEAN | AES 与平台替身 |
| `native-usb4/` | X1EUsb4 | 三口 USB4 主机路由器、外置 NVMe 的 PCIe 隧道、XDomain 发现、ThunderboltIP 网桥与系统信息面板 |

GPU 用户态是 Metal 插件 `NativeAdrenoMetalV2.bundle`，基于 UniXNU/NativeMetal（MIT）和 Mesa 编译器，补丁见 `tools/stage4-native-metal/`（可选的 `X1E_PHOTOS_XR=1` 照片 / Color LCD XR 兼容模块见 `tools/stage4-native-metal/photos/`）。

### USB4、雷电网桥和 DisplayPort 共用端口

**驱动设计**　USB4 默认关闭（`X1E_USB4=0`）。Type-C 控制器分别报告各端口协商出的模式。`X1EUsb4` 只接管正在使用 USB4 的端口，并保存 PHY 和侧带引脚配置。端口换接 DP Alt Mode 显示器或 USB3 设备，或者空置 3 秒后，驱动关闭 USB4、还原配置、释放端口。关闭 PHY 前先按住 MISC 复位，使控制器能再次启动。

- **外接显示器**　`X1ETypecDp.h` 读取显示器 EDID，在链路带宽范围内选择时序，逐段训练 DisplayPort 链路。左下口用过显示器后，如果首次 USB4 Gen3 协商停在 `CLd`，驱动会确认端口空闲、线缆和时钟有效，再复位一次 PS8830 信号重定时器。左上和右侧沿用常规协商。
- **存储**　对实测的 ASM246x 硬盘盒，`X1EUsb4UsbHold` 在 Type-C 协商期间暂时占用 USB 存储接口。USB4 驱动枚举下游路由器，建立 PCIe 隧道，通过 `X1EUsb4NvmeBlock` 注册外置 SSD。若断链引发 Wi-Fi 固件恢复，独立的 Wi-Fi 组件会保护 DMA 分配元数据并延后 AWDL 操作。
- **雷电 3**　PHY 和重定时器的参数与 USB4 不同，待命中的端口换接另一种设备时会重新启动。雷电 3 路由器没有 USB4 寄存器，也不知道自己的上游端口号，驱动改从应答包里取得。设备在每通道 20 Gb/s 下没有应答时，驱动降到 10 Gb/s，直到拔线。
- **网络**　XDomain 发现对端及其网络服务。ThunderboltIP 协商端到端流控，发送分片的默认有效载荷为 2032 字节。

**实测范围**　Yoga Slim 7x 可以在不同端口同时使用直连 BOE 显示器和 USB4 硬盘盒。右侧口另外实测了雷电 3 NVMe 硬盘盒（JHL7440）。USB4 显示隧道、USB3 隧道、扩展坞的显示输出（USB3 与双通道 DP 共用）、DSC 压缩均暂未支持。3840×2400 120 Hz 走 HBR3 四通道，不压缩，每通道 6 位色。[安装](install.md#usb4) · [实测](benchmarks.md#dec23)

### 隔空投送（AWDL）与 Wi-Fi 共用一个射频

**驱动设计**　AWDL 设备按约定在固定信道碰头，每轮 16 个时隙，每个 65.5 ms，约一秒一轮。WCN7850 只有一个射频，要同时服务 `en0` 和 `awdl0`。发现设备和收发少量数据时，驱动只在对应时隙短暂切到该信道。确认某条 TCP 连接在传大文件后，驱动会另开一个走芯片硬件数据通路的接口，数据停下后再关闭。

- **发现设备**　射频提前 20 ms 切到下一时隙的信道；如果上一个时隙正在使用，则提前 32 ms。没有可跟随的时钟时，驱动会去信道 6 搜寻。信号强度取自每一帧自己的描述符，因此 Yoga 不会再误跟远处设备的时钟。
- **帧聚合**　`en0` 和 AWDL 在同一信道时，固件常常收不到对端的管理帧，其中包括同意聚合的应答，结果只能一帧一帧地发。驱动在打开数据通路之前，先让射频去一趟 2.4 GHz；打开后 500 ms 内没有收到管理帧，就重新打开一次。
- **接收**　新建的数据通路，接收窗口只有 1 帧。驱动按对端当前的序号把窗口设为 64 帧，再让对端重新协商。
- **发送**　传输期间，固件可能不上报对端的同步帧，驱动手里的时隙表就会过时。只要最近 300 ms 内听到过对端，驱动在它标为空闲的时隙里也会发送，只避开信道 6 的时隙。如果在这些时隙里丢帧较多，接下来一分钟只用对端宣告的时隙。
- **恢复**　有数据未确认而对端 500 ms 没有动静时，驱动关闭数据通路，退回时隙方式。固件崩溃后，驱动等内存转储写完再重启固件，最多试三次。

**已知限制**　传输前后 `en0` 可能中断约一秒；AWDL 打开期间，`en0` 的下载速度会下降。[设置](install.md#airdrop-slow) · [实测](benchmarks.md#dec25-airdrop)

### 扬声器

四颗 WSA8845 功放分布在两条 SoundWire 总线上。功放遇到时钟异常或电压过低时会锁存故障，此后音频流照常传输，但没有声音，要复位才能恢复。

- **启动**　DSP 确认收到首批音频缓冲区后，驱动才打开功放，确保此时时钟已在运行。
- **恢复**　播放期间，驱动每 2 秒检查一次四颗功放。连续两次读到故障，或者启动失败，就复位功放并重新开始播放，最多三次。连续 30 秒没有故障，或者开始下一次播放时，重新计数。`debug.x1e_audio_status` 中的 `paReset`、`paCheck`、`paLost` 分别是复位、检查和掉线次数。
- **供电**　欠压、限流和升压门槛取决于功放自报的电池串数。驱动在初始化时读取，再写入对应的数值。音量和过流保护不变。
- **欠压门槛**　83ED 的功放自报三串电池，实际是两串。常用门槛换算后约为 6.9 V，CPU 负载高时电池电压会低于这个值，声音随即中断。驱动改用较低的一档，约 5.4 V。两个电压都由实测的每档差值推算。[实测](benchmarks.md#dec26)

## 安全设计

- 内置 NVMe 驱动只接受落在 `[X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST]` 区间内、并且位于 Apple APFS 或 iSC 分区之内的写入。区间外的写入一律拒绝，找不到符合条件的分区时整块盘保持只读。
- 实验启动只用 `BootNext`，原有的 BootOrder 和回退启动项保持不变。
- 每台机器的身份信息由 `tools/gen-identity.py` 随机生成，仓库里不保存任何真实序列号。
