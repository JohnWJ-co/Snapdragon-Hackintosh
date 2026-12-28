# 28 · 靶机 EL2 启动方案（XNU 直接跑在 EL2）

> **执行以 [el2-claude.md](el2-claude.md) 为准**（2026-12-24）。它合并了两份审查，修正了本文的簇数、加载器、QEMU 和 E0 拆分等内容。本文保留作背景。

> 编写：2026-12-24。**状态：方案，还没有写代码，也没有动靶机。**
> **当前卡点：E0（EL2 下的 Linux 检查）第一次上机就提前复位，原因未证实。确认切换能稳定进入 EL2 之前，不上机做 E1；E0 通过之前，不上机启动 XNU。**
> 主线不变，仍是 EL1。这是一条独立的实验线，任何一步失败都不影响日常使用。
> 来源标记：`实测`（我们的机器）、`对方仓库`、`代码`（读源码得出）、`推断`、`待验证`。

## 一、目标

**第一个目标很小**：靶机单核启动，屏幕上打印 `CurrentEL=2`，定时器中断正常，然后自动重启回 Windows。

做到以后再逐步加：12 核 → 用户态 → 硬盘 → 桌面。每一步都可以停。

**这份方案不承诺**：
- 能用 Parallels。XNU 跑在 EL2 只是前提，还缺一整套虚拟机支持，见第八节。
- 比 EL1 更快。没有任何数据支持这一点。
- 电池、声音、GPU 在 EL2 下能用。这些要到 E5 之后才知道。

## 二、为什么选这条路

| 做法 | 要做的事 | 结论 |
| --- | --- | --- |
| **XNU 直接跑在 EL2**（SurfaceDarwin） | 改启动交接和少量内核代码，沿用我们的内核和驱动 | **选它** |
| 监控器占 EL2，跑苹果原版内核（Snapintosh） | 移植整个监控器，重做时钟、寄存器表和设备模拟 | 工作量大得多，不选 |
| 保留 Gunyah，由它创建虚拟机（UniXNU-Gunyah） | X1E 上拿不到创建虚拟机的凭据（[issue 76](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/76)） | 目前走不通，不在本方案内 |

[SurfaceDarwin](https://github.com/Terry577/Snapdragon-SurfaceDarwin) 基于我们的公开仓库，已在 Surface Pro 13（X2 Elite）上用 12 核、EL2 进入 26C60 桌面（`对方仓库`）。它的显示走固件画面，没有 GPU 加速，桌面明显卡顿。

**它和我们的关键差别**：Surface 的固件一开始就在 EL2；我们的固件在 EL1，EL2 被 Gunyah 占着，要先用 slbounce 换掉它。

## 三、已经知道的事

| 事实 | 来源 |
| --- | --- |
| `tcblaunch` 26100.1 能让靶机进入 EL2；只试过一次，用户目视 | `实测`，[记录](../../research/2026-12-24-el2-sltest/README.md) |
| 第一次在靶机用切换代码启动 Linux：约 50 秒后回到 Windows，没有报告，**失败，原因未证实** | `实测`，[记录](../../research/2026-12-24-el2-sltest/linux/README.md) |
| 靶机固件交给 DarwinBoot 时在 EL1 | `实测`，[阶段 0.3](../../research/2026-11-30-stage0-unixnu/README.md) |
| slbounce 在 `ExitBootServices` 返回前切换，返回后 CPU 已在 EL2 | `代码`，`bounce_main.c` |
| DarwinBoot 只在 `ExitBootServices` **之前**检查 EL1，所以这个检查不用改 | `代码`，`DarwinBoot.c` 的 `Boot()` |
| slbounce 离开时设 `HCR_EL2 = E2H + TGE`，正是 SurfaceDarwin 内核入口要求的状态 | `代码`，`trans.s` 与 `surface_el2_entry.inc` |
| 本机型 EL2 物理定时器是 PPI 10，即中断号 26，与 SurfaceDarwin 用的相同 | `实测`，本机 `/proc/device-tree/timer` |
| 看门狗 `0x1c840000` 由 Gunyah 实现，EL2 下必须停用 | slbounce 的 `x1e-el2.dtso`（“seems to prevent booting in EL2”） |
| EL2 下 PCIe 的 SMMUv3（`0x15400000`）要由系统自己管；硬盘和 Wi-Fi 都在它后面 | 同上，加上 Linux 上游设备树 |
| EL2 下不需要 GPU 的 ZAP 安全固件 | 同上 |
| SurfaceDarwin 的 EL2 核心补丁能打到我们的内核树上 | `实测`，只试打，没有编译，见下 |

**补丁试打结果**（2026-12-24，`patch --dry-run`，对象是 `build/xnu-x1e` 的内核树和 `ArmCpu`）：

| 补丁 | 结果 |
| --- | --- |
| `0001-native-el2`（入口、特权级常量、异常返回、定时器） | 全部能打上，有行号偏移 |
| `0002-armcpu-el2`（定时器中断 27 → 26） | 能打上 |
| `0005-armcpu-boot-irq`（先装中断处理函数再开 GIC） | 能打上 |
| `0003-arm-init-checkpoints`（启动检查点） | 4 处中 1 处打不上，要手工改 |

能打上只说明上下文对得上，**不等于能编译或能启动**。

## 四、启动链

```
Insyde UEFI（EL1）
  → UniXNU.efi 菜单
    → DarwinBoot-EL2.efi：装入内核和设备树，准备 slbounce 数据
      → ExitBootServices
        → AUTH → LAUNCH（tcblaunch 26100.1）→ 回到我们的代码，已在 EL2
      → 关 MMU 和缓存，确认 E2H / TGE，屏蔽旧定时器
        → XNU（EL2，4K 页）
```

### 三个设计决定

**1. 不用全局驱动装 slbounce。**
菜单里的 `[[driver]]` 对**所有**启动项生效（`代码`，`Inject.c`），装上后日常 macOS 也会被切到 EL2。所以只有启动参数里带 `x1e-el2=1` 时，DarwinBoot-EL2 才执行切换。没带就走原来的 EL1 流程，可作对照。

**2. 切换代码用 `el2switch.c`，不用原版 slbounce。**
原版退出 UEFI 时会刷新大片内存的缓存，在 Surface Pro 12 上会让固件崩溃（`对方仓库`）。`research/2026-12-24-el2-sltest/linux/el2switch.c` 已改成只清理加载器自己的内存，并在每一步画色块。它由另一个会话负责，要**还没在靶机上成功过**，要等 E0 通过再借用。

**3. 优先从 U 盘启动，不动实验 ESP。**
U 盘上放完整的一套：`UniXNU.efi`、菜单、DarwinBoot-EL2、`tcblaunch`、内核。好处是不改现有菜单和 161 个启动项，拔掉就恢复。
- 菜单会先读自己所在卷的配置，所以 U 盘上的菜单不会和实验 ESP 混在一起（`代码`，`Config.c`）。
- `待验证`：靶机能否从 U 盘启动。
- 不行就退回实验 ESP，文件放独立目录，菜单先备份，做法同 `deploy-el2.ps1`。这时**不能替换**现有的 `DarwinBoot.efi`，它被所有启动项共用。

## 五、要改的代码

全部放在新目录，不改主线文件。构建输出用独立的 `build/xnu-el2/`，**不复用** `build/xnu-x1e/`。

| 部分 | 位置 | 改什么 | 参考 |
| --- | --- | --- | --- |
| 加载器 | `patches/efi/el2/` | 按 `x1e-el2=1` 调用切换代码；`DarwinEnter` 增加 EL2 分支；切换失败时显示红块，15 秒后重启 | SurfaceDarwin `surface-m2/0001`，`el2switch.c` |
| 内核入口 | `patches/xnu-el2/0001` | 检查 EL2、E2H、TGE、VM=0；异常返回改用 EL2 状态 | SurfaceDarwin `0001` |
| 定时器 | 同上 | 虚拟定时器改为 EL2 物理定时器，中断 27 → 26 | SurfaceDarwin `0001`、`0002` |
| 从核入口 | `patches/xnu-el2/0002` | 从核由 PSCI 唤醒后设好 E2H / TGE 再进内核 | SurfaceDarwin `surface-m4` |
| 看门狗 | 启动参数和 `X1EGopDisplay` | EL2 下不映射、不启动 `0x1c840000` | 我们自己的代码 |
| 设备树 | `build_x1e_adt.py` 增加 EL2 选项 | 定时器中断号、标记 EL2、去掉依赖 Gunyah 的节点 | — |

**三处不能照抄 SurfaceDarwin**：
- 簇数。它是 2 簇 12 核，我们是 3 簇 12 核。它的 `0001` 会把 `MAX_CPU_CLUSTERS` 改成 1，单核阶段可以用，E3 起必须改成适合我们的值。
- 内存检查。它只接受 4 / 8 / 12 GiB 窗口，并核对自己的机型名。E1–E4 先固定用 4 GiB。
- 屏幕地址。我们是 `0xe4800000`，2944 × 1840。

**许可**：SurfaceDarwin 原创部分是 MIT，slbounce 是 BSD-3，借用时保留版权头并注明来源。Linux 和 qebspil 是 GPL，只当规格书看。`tcblaunch.exe` 是微软文件，只放在 git 忽略的 `build/`，不分发。

## 六、分步计划

每一步只有上一步通过才做。每一步的写入和重启都要单独经用户批准。

### E0 · EL2 下的 Linux 检查（前置，另一个会话负责）

- **现状**　第一次失败。修改版已在本机备好：少刷缓存、加 `id_aa64mmfr0.ecv=1`、每一步画色块，等用户批准重测。

- **回答**：切换代码能否撑过真正的退出 UEFI；12 核能否都起来；硬盘、ADSP、电池在 EL2 下能否工作。
- **为什么先做**：Linux 对 EL2 的支持是成熟的。它失败，问题多半在切换或硬件；它成功，后面 XNU 出错就能归到我们自己的代码。
- **通过标准**：内核打印 `All CPU(s) started at EL2`，12 核在线。硬盘和 ADSP 的结果只作记录，不影响进入 E1。
- **如果还是失败**　看色块停在哪一步。停在切换之前或切换途中，E1 也会遇到，必须先解决；已经切到 EL2、之后 Linux 才出错，可以用 E1 的探针继续查。
- 记录：[research/2026-12-24-el2-sltest/linux](../../research/2026-12-24-el2-sltest/linux/README.md)

### E1 · 探针（不启动 XNU）

- **做什么**　把阶段 0 的自检内核（`tools/stage0-unixnu/x1e_stage0_kernel.c`）改成 EL2 版，经 DarwinBoot-EL2 启动，在屏幕上打印后自动重启。
- **读什么**
  - `CurrentEL`、`HCR_EL2`、`SCTLR_EL2`。
  - `ID_AA64MMFR0/1/2`、`ID_AA64PFR0`、`ID_AA64ISAR1/2`：是否有 VHE、嵌套虚拟化（`FEAT_NV2`）、16K 页、PAC。Gunyah 在时读到的值可能被改过，EL2 下才是真实值（`推断`）。
  - GIC 版本、EL2 定时器能否走动。
  - `0x17410000` 看门狗是否在计时。Gunyah 没了，没人喂它可能导致自动重启（`待验证`）。
- **通过标准**　三次冷启动结果一致，PSCI 能重启，之后能正常进 Windows。
- **不碰**　`0x80000000` 起的 Gunyah 保护区。issue 76 报告读它会让整机复位。

### E2 · 单核 XNU

- **做什么**　独立的 EL2 内核，`cpus=1`，4 GiB 窗口，不带硬盘和 USB 驱动。
- **通过标准**　屏幕打印 `CurrentEL=2 E2H=1 TGE=1`，定时器中断数大于 0，走到 `bsd_init`，`x1e-reset-after` 能自动重启。
- **先在本机做**　QEMU 用 `virtualization=on` 跑同一份内核。QEMU 不能模拟 slbounce，也不能模拟我们的 GIC 布局，只能查内核的 EL2 改动。

### E3 · 12 核

- **做什么**　2 核同簇 → 2 核跨簇 → 12 核，每次只加一档。
- **通过标准**　`total_online=12/12`，每个核都有定时器中断和核间中断。
- **注意**　Gunyah 不在后，PSCI 直接由安全固件响应，从核进来时的状态要在 E1 / E3 实测，不能假设和 EL1 一样。

### E4 · 用户态（RAM 盘）

- **做什么**　用 KC 加 RAM 盘启动 `launchd`，和阶段 1.3 相同，只是换成 EL2 内核。
- **通过标准**　`fork` / `execve` / `wait4` 正常，PAC 正常，12 核跑 30 分钟不崩。

> **决策点**　E4 通过后停下来，和用户一起决定要不要继续。前面只证明内核能跑，后面才是大头：每个驱动都要重新验证。

### E5 · 硬盘（只读）

- **做什么**　先配置 PCIe 的 SMMUv3，再只读识别硬盘。XNU 目前没有这个驱动，要新写一小块：最简单的做法是让硬盘的流直通（`待验证`）。
- **通过标准**　读到 GPT 和 APFS 卷，校验值与 Linux 读到的一致，**全程不写**。
- **风险**　SMMU 配错时硬盘可能写错内存。这一步只用只读驱动，先不挂载。

### E6 · 桌面（软件合成）

- 用固件画面，只接 USB 键鼠，从外接硬盘启动，不动内置硬盘上的 macOS。
- **通过标准**　进桌面，能操作 30 分钟，三次冷启动都正常。预计会卡，SurfaceDarwin 也是如此。

### E7 · 逐个恢复硬件

| 硬件 | EL2 下的变化 | 难度估计（`推断`） |
| --- | --- | --- |
| Wi-Fi | 在同一个 SMMUv3 后面，E5 做完后大多能沿用 | 中 |
| GPU | 跳过 ZAP 加载，改为直接切换安全模式；GPU 的 SMMU 要复查 | 中 |
| ADSP（电池、声音、Type-C） | 没有 Gunyah 帮忙启动，要自己设 SMMU 流再走安全固件加载；Linux 社区报告过电池和声音失效 | 高 |
| 视频、摄像头、NPU | 都依赖 SMMU 和安全固件调用，逐个重测 | 高 |
| 睡眠 | 现有流程依赖 Gunyah，要重做 | 高 |

## 七、安全规则

1. **不动日常系统**：不改 `BootOrder`、默认启动项、现有内核和 `DarwinBoot.efi`。只用 U 盘启动，或一次性的 `bootsequence`。
2. **不写固件变量和固件分区**。E5 之前，内核里不带任何能写硬盘的驱动（例外：只写 512 KiB 日志区的 `x1e-nlog=2`）。
3. **每次只改一处**，每次启动都要有屏幕证据。照片存进 `research/<日期>-el2-xnu/`。
4. **先设自动重启**：内核带 `x1e-reset-after`，并在上机前确认它在 EL2 下有效（E1）。卡死时长按电源键约 10 秒。
5. 用户必须在靶机旁边。EL2 早期没有网络，出错只能看屏幕。
6. 测试前确认电量充足。EL2 下可能没有充电管理（`待验证`）。
7. `tcblaunch` 只用 26100.1。别的版本没测过，新版已知会失败。

**停止条件**，遇到任何一条就停下来，不再上机：
- 同一步连续三次失败，而且没有新的线索。
- 出现测试以外的变化：Windows 起不来、启动顺序变了、内置硬盘内容变了。
- E0 反复失败，而且确认问题出在切换本身。

## 八、和虚拟机（Parallels）的关系

XNU 占住 EL2 后，理论上可以自己创建虚拟机，但还需要：
- 内核里的虚拟机支持：第二级页表、虚拟中断、虚拟 CPU 切换。公开的 XNU 源码只有一层接口（`osfmk/kern/hv_support_kext.c`，由 `HYPERVISOR` 编译开关控制），真正的实现不在里面（`代码`，关键字搜索得出）。
- 对外提供 `Hypervisor.framework` 需要的接口。我们的内核没有打开 `HYPERVISOR`，所以没有 `kern.hv_support`。
- 页大小：我们用 4K 页，苹果的虚拟机软件按 16K 页设计。

这部分工作量比 E1–E6 加起来还大（`推断`）。**如果目标只是跑 Linux 虚拟机，E4 通过后可以单独评估一个最小实现**，不必等桌面。

## 九、需要用户决定或准备的

| 什么时候 | 需要什么 |
| --- | --- |
| E0 | 批准那个会话写入靶机并重启 |
| E1 之前 | 一个 U 盘（会被清空），并批准制作和测试启动 |
| E1–E4 每次 | 批准一次重启，人在靶机旁拍照 |
| E4 之后 | 决定是否继续做硬盘和桌面 |

**现在就能做、不碰靶机的**：下载 SurfaceDarwin 到 `refs/`，建独立构建目录，移植内核补丁并编译，在 QEMU 里跑通单核。这些不依赖 E0 的结果。
