# 29 · XNU 留在 EL1，同时能开虚拟机

> 编写：2026-12-25。**状态：V0 已在靶机通过（`实测`，2026-12-25，一次）：Linux 内核在 EL1，由 EL2 的切换代码开虚拟机。V1 也已在靶机通过（`实测`，2026-12-25，一次）：换成我们自己的最小监控器，XNU 在 EL1，12 核用户态 0 错误。**
> **V2 已在靶机通过（`实测`，2026-12-25，冷启动 1 次；2026-12-26 热重启复测 1 次）。**
> **V3.1（`CNTHP` 防死循环、vGIC 列表寄存器、虚拟定时器、SMC 隔离、多 vCPU 并发）已在靶机通过（`实测`，2026-12-26 热重启，12 核进出平均 515 ns，11345 项 0 错误）。**
> **A 级（V3-A）已在靶机通过（`实测`，2026-12-26 热重启，测试 RAM 盘）：macOS 用户态 `/vmm` 启动双核 Linux 7.3.8（Oryon `0x512f0011`），0.648 秒到用户态并正常退出。**
> **B 级（V3-B）已在靶机通过（`实测`，2026-12-26 热重启，测试 RAM 盘）：双核 Linux（512 MiB）内离线加载 `overlay.ko`、`runc`、`containerd`、`dockerd`、`docker load`/`run`，输出 `V3B CONTAINER OK`，全程 2.279 秒。**
> **C 级（V3-C）已在靶机通过（`实测`，2026-12-26 热重启，测试 RAM 盘）：macOS 端 `/docker` 经 `127.0.0.1:2375` + `virtio-vsock` 操控 guest `dockerd`（`version`/`images`/`run`/`poweroff`），输出 `V3C CONTAINER OK`，全程 2.567 秒，12 核虚拟机进出平均 465 ns。**
> **D1（并发与安全加固 + 4 vCPU）已在靶机通过（`实测`，2026-12-26 热重启，测试 RAM 盘）：监控器拒绝保留区/页表池/vCPU 页映射、修复 `devfs` `DN_CREATE` 死锁与 `in_use` 泄漏、修复 `--vm` 6 路并发竞态、`--selftest`（A/B/C 含 `SIGKILL` 32/32 回收）全过，4 vCPU Linux 7.3.8 跑通 `/docker` 仅 2.268 秒。日常 macOS 桌面可用仍依赖 V4。**
> **P1 已全部在靶机通过（`实测`，2026-12-26）：`Monitor.S` 无锁优化（12 核并发平均 `355 ns`，吞吐 10.1×）+ 修复 `vmm.c` `UIE` 风暴与 PPI 27 活锁后，`p1soak-v2` 连续 30 分钟（`1802 s` / `5478` 轮 Docker + `1.13B` 轮 12 核宿主并发）0 错误、`active_leaked=0`、`errs=0`、`host_verify=PASS`、`free_pages` 稳定（`815878` → `805283`），7 组只读 SMMU 寄存器全部完整落盘；QEMU `--vm` 连续 3 遍 31/31×3 全过。**（首轮 `p1soak` 抓出的 `t=230s` `rcu_exp_gp_kthr` 软锁死旧日志仍保留。）
> **P2 已在靶机一次通过（`实测`，2026-12-26）：日常内核（`k8k9` 去 `0038`，`V4 kernel 1`）+ EL2 监控器 + 8 GiB 窗口 + 严格 13 成员最小 KC（含编译期纯只读 `X1ENVMeBlock`）验证 `x1e_nlog` → 驱动交接零争用（`nlog_writes=96` 零增长）、写拒绝 `EACCES`、4 GiB 顺序读 `1419 MiB/s`、Windows 前后与 macOS 三方 SHA-256 100% 一致、V2（`356 ns`）与 D4（5 轮 0 错）全部通过；靶机已还原原版菜单。**
> 用户决定（2026-12-25）：走 EL1 路线，但要能用虚拟化。
> 来源标记：`实测`、`代码`（读源码或扫描二进制得出）、`对方仓库`、`推断`、`待验证`。

## 一、结论

1. **可行的结构**：换掉 Gunyah，在 EL2 放一个我们自己的小监控器，XNU 仍在 EL1。XNU 要开虚拟机时，用 HVC 请监控器代办。
2. **“保留 Gunyah 又能开虚拟机”目前走不通。** Gunyah 的调用能用，但拿不到创建虚拟机所需的资源管理器凭据（`对方仓库`，[issue 76](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/76)）。
3. **代价没有消失。** Gunyah 一走，电池、声音、GPU、PCIe、睡眠都要重新适配，和 XNU 跑在 EL2 时一样。XNU 留在 EL1 省的是内核改动，不是这部分。
4. **日常启动项不变。** 虚拟化做成另一个启动项，两套并存。

```
日常：    Gunyah（EL2）      → XNU（EL1）              功能完整，没有虚拟机
虚拟化：  我们的监控器（EL2）→ XNU（EL1）+ 虚拟机（EL1） 硬件要逐项恢复
```

## 二、几种做法的比较

| 做法 | 主要好处 | 主要问题 | 结论 |
| --- | --- | --- | --- |
| 保留 Gunyah，由它开虚拟机 | 硬件功能全部保留 | 拿不到凭据 | 有新线索再说 |
| **监控器在 EL2，XNU 在 EL1** | 沿用主线内核和 EL1 的定时器、中断 | 要写监控器；硬件要重新适配 | **选它** |
| XNU 直接在 EL2（[el2-claude](el2-claude.md)） | 已跑通到用户态（E4） | 要长期维护一套 EL2 内核；虚拟机部分同样要写 | 保留成果，不再往桌面做 |
| 纯软件模拟（QEMU TCG） | 现在的日常系统就能试 | 慢 | 临时替代 |

## 三、证据

| 事实 | 来源 |
| --- | --- |
| 苹果自己有这种结构：公开源码列出 `VMAPPLE_NESTED_*` 调用，包括初始化虚拟机、映射内存、运行 vCPU | `代码`，`osfmk/arm64/hv_hvc.h` |
| 26C60 的虚拟机版内核（`vma2`）里有对应的 EL1 客户端：编号 `0x10`–`0x18` 都能找到，运行 vCPU 那处就是 `hvc #0` | `代码`，扫描 `build/26C60/kc-26C60-vma2.bin` |
| 这些调用的公开部分只有编号，没有参数和 vCPU 状态的结构定义；实现不在公开源码里 | `代码` |
| Linux KVM 的 nVHE 模式就是同样的分工：内核在 EL1，切换代码在 EL2。用 E0k 的同一套文件加 `kvm-arm.mode=nvhe`，QEMU 里通过：12 核、4/4 个 Linux 虚拟机、日志 0 错误 | `实测`，QEMU，**缩短版**，2026-12-25 |
| 芯片支持 4K 的第二级页表（`MMFR0.TGran4_2` = 2），不支持 16K | `实测`，EL2 下读的寄存器，见 [stage0-el2](../../tools/stage0-el2/README.md) |
| 4、8 号核进来时 `HCR_EL2` = `0x80000000`，E2H 为 0，所以应当能用非 VHE 模式 | 数值 `实测`，结论 `推断` |
| 我们的切换程序、加载器、从核启动都已在靶机 EL2 通过（E1–E4） | `实测` |
| `qemu-run.py --el1` 里已有一段把每个核降到 EL1、并接管 `CPU_ON` 的小程序，可作监控器的起点 | `代码` |

**V0 靶机结果**（`实测`）：12/12 核，Linux 虚拟机 4/4，日志 0 错误。进出一次虚拟机平均 464 纳秒，最慢的核 512 纳秒。虚拟机能用指针认证，不能用 16K 页。[汇总截图](../../research/2026-12-24-el2-sltest/linux-e0k/logs/v0-target-pass.webp)。它证明硬件和固件允许这种结构，不证明我们的监控器。

## 四、监控器要做的事

| 部分 | 做法 |
| --- | --- |
| 启动 | 加载器先装好监控器，再降到 EL1 进 XNU。监控器的内存从 XNU 的内存表里去掉 |
| 平时 | 不给 XNU 套第二级页表，不拦截普通访问，只在 HVC、SMC 时进来 |
| 从核 | 拦下 PSCI `CPU_ON`，让每个核先经过监控器，再降到 EL1 |
| 指针认证 | 放行指令和密钥寄存器；每个核写同一组初始密钥（E3 的教训） |
| 进出虚拟机 | 保存和恢复通用、向量、系统寄存器和密钥 |
| 内存 | 每个虚拟机一套 4K 第二级页表 |
| 中断 | 硬件中断先退回 XNU；虚拟中断用 GIC 的列表寄存器送入 |
| 定时器 | XNU 和虚拟机都用虚拟定时器，切换时轮换；虚拟机运行期间用 `CNTHP` 替 XNU 计时 |

**不能碰**：`CNTPOFF_EL2`（会复位）；`CNTVOFF_EL2` 保持 0；不调用 `CPU_OFF`（会复位）。

**安全边界**：不套第二级页表，意味着 XNU 能改监控器的内存。这里的隔离只针对虚拟机，不防 XNU 自己。

**许可**：可以参考 m1n1 / q1n1（MIT）和 FreeBSD vmm（BSD），保留版权头。Linux KVM 是 GPL，只读不抄。苹果的二进制只用来确认结构，不复制代码。

## 五、步骤

| 步骤 | 内容 | 通过标准 | 靶机 |
| --- | --- | --- | --- |
| V0 ✅ | E0k 改用 nVHE 跑一次 | 12 核都能进出虚拟机，4/4 个 Linux 虚拟机通过 | 要 |
| V1 ✅ | 最小监控器 + EL1 的 XNU，沿用 E4 的 RAM 盘 | 先 QEMU 再靶机；12 核用户态 0 错误 | 要 |
| V2 ✅ | HVC 接口、第二级页表、单个 vCPU | 最小虚拟机能进出、能读写自己的内存，碰不到没分给它的内存 | 要，先 QEMU |
| V3 | 虚拟中断、定时器、PSCI、内核扩展和命令行程序 | 从 macOS 用户态启动一个 Linux 虚拟机 | 要（✅ A/B/C 级均已于 2026-12-26 在靶机测试 RAM 盘通过） |
| V4 | 在这个模式下逐项恢复硬盘、USB、GPU、ADSP | 能进桌面。内容同 [el2-claude](el2-claude.md) 的 E5–E7 | 要 |
| V5 | 给应用的接口 | 先让一个开源虚拟机程序用上我们的库 | 要 |

- V0、V1 已在靶机通过。V2 也已在靶机通过，接着做 V3。
- **给 V4 的数据**：Gunyah 走后 PCIe 的 SMMUv3 关着，并拦下所有访问（`GBPA.ABORT = 1`）。清掉这一位后内置硬盘能读写（`实测`，2026-12-25）。测试日志因此能直接写进硬盘，不用拍照，见 [stage0-el2](../../tools/stage0-el2/README.md)。
- **V2 已给监控器打开 EL2 的 MMU 和缓存，一次 HVC 从约 4.9 微秒降到 32 纳秒**（`实测`，各一次启动）。当时的理由：V1 里一次 HVC 来回约 4.9 微秒（`实测`），V0 的 KVM 进出虚拟机平均 0.46 微秒。两者做的事不同，不能直接比；主要原因应是监控器关着 MMU 和缓存，每次还要读 16 个核的记录（`推断`）。

### V2 做成了什么样

代码仍在 [0003-monitor.patch](../../patches/efi/el2/0003-monitor.patch)，按 Arm 架构手册自己写的，没有借用别人的代码。测试在内核的 `osfmk/arm/x1e_vm.h`（[xnu-el2/0003](../../patches/xnu-el2/0003-monitor.patch)）。

**监控器的 MMU**：4K 页、39 位、地址不变。只映射监控器自己的内存和 XNU 的内存窗口，别的一律不映射，因为推测访问碰到固件保护的内存可能让机器复位（`推断`）。每个核先开 MMU 和缓存，再读写内存。

**HVC 接口**（自己设计，`x0` 放编号；返回 `x0` = 0 或错误码，`x1`–`x3` 放结果，其余寄存器不变）：

| 编号 | 作用 | 参数 | 结果 |
| --- | --- | --- | --- |
| `0xC6007831` | 监控器在不在 | 无 | 标识、版本 2 和缓存状态、经过的核 |
| `0xC6007840` | 建虚拟机 | 放页表的内存：物理地址、大小（至少 3 页） | 虚拟机号、特性、地址位数（39） |
| `0xC6007841` | 删虚拟机 | 虚拟机号 | 页表内存还给 XNU |
| `0xC6007842` | 映射内存 | 虚拟机号、虚拟机地址、物理地址、页数（1–512）、权限（1 读、2 写、4 执行） | 做完的页数 |
| `0xC6007843` | 取消映射 | 虚拟机号、虚拟机地址、页数 | 原来有映射的页数 |
| `0xC6007844` | 运行 vCPU | 虚拟机号、vCPU 页的物理地址 | 退出原因、`ESR_EL2`、虚拟机物理地址 |

- 错误码：-1 不支持，-2 参数不对，-3 正在运行，-4 页表内存用完，-5 已经映射。
- 退出原因：1 有中断要给 XNU，2 虚拟机发了 HVC，3 访问了没有这样映射的内存，4 其他被拦下的指令，5 SError。
- vCPU 页的布局写在 `Monitor.S` 开头。最多 32 台虚拟机，每台一个 vCPU。

**做法**：

| 部分 | 现在的做法 |
| --- | --- |
| 内存 | 每台虚拟机一套 4K 第二级页表。页表内存由 XNU 交出，监控器自己不分配。只收 XNU 窗口里的物理页 |
| 缓存 | 芯片有 FWB（`MMFR2`，`实测`），虚拟机关着 MMU 时内存也走缓存 |
| 切换 | 通用、向量、EL1 系统寄存器、指针认证密钥、浮点状态全部换掉；同一张表负责两边的保存和恢复 |
| 拦下的 | SMC、WFI、GIC、性能计数器、调试、物理定时器、厂商私有寄存器 |
| 中断 | 一来就退出，XNU 回到 EL1 后自己处理 |
| `CNTVOFF_EL2`、`CNTPOFF_EL2` | 前者一直是 0，后者不碰 |

**已知的缺口，留给 V3**：
- 虚拟机运行时 XNU 的虚拟定时器照常走，但虚拟机能写它。退出时会恢复，可是一个关掉定时器又死循环的虚拟机，会占住这个核，直到别的中断到来。V3 用 `CNTHP` 解决。
- 没有虚拟中断、虚拟定时器、PSCI、多 vCPU。
- XNU 被完全信任：它把页表内存或 vCPU 页映射给虚拟机，监控器不会拒绝。

### V1 做成了什么样

代码是 [0003-monitor.patch](../../patches/efi/el2/0003-monitor.patch)（`Monitor.S`、`Monitor.h`，自己写的，没有借用别人的代码），用法和测试见 [stage0-el2](../../tools/stage0-el2/README.md) 的 V1 一节。

| 部分 | 现在的做法 |
| --- | --- |
| 启动参数 | `x1e-monitor=1`。不能和 `x1e-el2=1` 同时用，加载器会拒绝 |
| 内存 | V1 是 32 KiB，V2 起 152 KiB。UEFI 类型为保留，在 XNU 的内存窗口之外 |
| MMU | V1 关着，V2 起打开 |
| 每个核 | 进来时把 EL2 寄存器全部重写一遍，写同一组指针认证密钥，再降到 EL1 |
| SMC | 全部拦下再转发。`CPU_ON` 改成先进监控器；`CPU_OFF`、断电类 `CPU_SUSPEND`、`SYSTEM_SUSPEND` 直接拒绝 |
| HVC | 只有 `0xC6007831`：返回标识、版本、哪些核经过了监控器。V2 加了上面五个，其余返回 -1 |
| 出错 | 屏幕上画四行方块（向量号和核号、ESR、ELR、FAR），停 30 秒后重启 |

**内核要改两处**：中断驱动要接受 GICv4（没有 Gunyah，EL1 直接看到硬件），启动时确认监控器在。
- V4 和 V2、V3 互不依赖，但要在 macOS 桌面里用虚拟机，两边都得完成。

## 六、V4：进入日常 macOS 桌面还缺什么

A/B/C 三级均只在 **最小 9 成员 KC + RAM 盘测试系统** 上通过，不能等同于日常桌面可用。要在无 Gunyah 的 EL1 宿主 + EL2 监控器路线上进入日常 macOS 桌面并使用 Docker，还缺以下部分：

| 缺口 | 当前状态 | 说明 |
| --- | --- | --- |
| **PCIe SMMUv3 隔离与 NVMe 驱动** | P2 只读 NVMe 已通过；SMMU 隔离留 P6 | Gunyah 走后 SMMUv3 关着且 `GBPA.ABORT = 1`，目前仍靠清 `GBPA.ABORT` 全放行（**无 DMA 隔离**）；P2 已完成 `x1e_nlog` → 编译期只读 `X1ENVMeBlock` 交接、写拒绝 `EACCES`、4 GiB 顺序读 `1419 MiB/s` 及三方 SHA-256 一致验证 |
| **完整桌面 kext 集合** | P2 已增至 13 成员 | 在 9 成员基线上已新增 `IOStorageFamily`、`apfs`、`AppleEffaceableStorage`、只读 `X1ENVMeBlock`；显示/键盘触控板/桌面成员留 P3 |
| **USB / Type-C 与输入设备** | 未在无 Gunyah 下恢复 | 键盘、触控板、USB 网卡、外设均需无 Gunyah 时钟/电源域与中断验证 |
| **GPU / 显示** | 仅早期 framebuffer | Adreno GPU 加速、背光、WindowServer 与外接显示尚未在无 Gunyah 下适配 |
| **ADSP（音频、电池、传感器、充电）** | 未在无 Gunyah 下恢复 | 需重新适配固件加载、共享内存 IPC 与电源/热管理 |
| **Wi-Fi / 蓝牙与网络栈** | 仅 `lo0` loopback | PCIe Wi-Fi 依赖 SMMU 隔离、DMA 和驱动；容器对外联网需要宿主侧用户态网络（NAT/gvproxy 类） |
| **休眠 / 唤醒与多核热插拔** | 未实现 | 监控器目前拒绝 `CPU_OFF` 和断电类 `CPU_SUSPEND`/`SYSTEM_SUSPEND` |
| **监控器与 `/dev/x1evm` 安全加固** | P1 压测已通过；`/dev/x1evm` 权限待 P5 改 | `p1soak-v2`（`实测`）：12 核并发 `355 ns`（快 14.8×），30 分钟 `5478` 轮 0 错、`active_leaked=0`、`errs=0`、`host_verify=PASS`、`free_pages` 稳定（`815878`→`805283`）；`--vm` 3/3 全过（`QEMU`）。`/dev/x1evm` 当前仍 `0666`，进桌面前（P5）须改为仅 root 并限制锁定内存 |
| **生产级 VMM 与 Docker 体验** | D1–D4 已通过（测试系统） | 已通过 4 vCPU、并发 `virtio-vsock`（`epoll`、HTTP/1.1 `keep-alive`/`chunked`/`Upgrade: tcp`、信用流控、端口转发、多容器互通）、`virtio-blk` ext4 跨重启持久化、`virtio-fs` 双向共享（内存后端）及 5 轮综合压测+宿主机并发负载；仍缺官方 macOS `docker` CLI 完整兼容与 V4 桌面接入 |

### D1–D4 实测性能基线（仅测试 RAM 盘系统，非日常桌面）

| 指标 | QEMU（6 vCPU TCG） | 靶机（X1E80100，12 核） | 备注 |
| --- | --- | --- | --- |
| EL2 监控器空调用 | — | `32 ns`（`实测`） | `version 3`，MMU 与缓存开启 |
| `V2 RESULT` 单次 VM 进出（平均） | `145–236 µs`（`实测`） | P1-a `5251 ns` → **P1-b `355 ns`**（12-CPU 200 ms 同步基准，`实测`） | 改后 1-CPU `413 ns`、12-CPU 总吞吐 `6.77M runs`（提升 10.1×）；`V2 RESULT` 均 `354 ns` |
| 离线容器完整启停平均耗时（5 轮） | `11276 ms`（`实测`） | **`104 ms`**（`实测`） | `create -> start -> wait -> logs -> delete` |
| `flow8m`（8 路 512 KiB 全双工） | `19158 KiB/s`（`实测`） | **`120117 KiB/s`（117.3 MiB/s）**（`实测`） | `rx_cap=3732..3732`，`credit_req` 正常触发，`active_leaked=0` |
| 端口转发 `127.0.0.1:8080`（4×1 MiB） | `3896 KiB/s`（`实测`） | **`70865 KiB/s`（69.2 MiB/s）**（`实测`） | 经 `docker-proxy` + `docker0` + `epoll` + `virtio-vsock` |
| `exec` + `virtio-fs` `voltest`（256 KiB 写+fsync+读回） | `189 KiB/s`（`实测`） | **`9309 KiB/s`（9.1 MiB/s）**（`实测`） | 含 `POST /containers/<id>/exec` 启动开销，非纯块/文件系统峰值 |
| `virtio-blk` / `virtio-fs` / `vsock` 错误与泄漏 | `errs=0`、`host_verify=PASS`、`active_leaked=0` | `errs=0`、`host_verify=PASS`、`active_leaked=0` | VMM 内存池：`guest_ram=512 MiB`、`vblk=96 MiB`、`vfs_pool=8 MiB`、`vsock_pool=8 MiB`；D4 靶机 `total_exits=555126` |

### 对接标准 macOS 官方 `docker` CLI 仍缺的协议与接口

1. **Unix domain socket 代理**（已在 M1 Max `p5-vmm/` 实测通过）：`0600` 权限、不监听 `2375`、启动只清理自有旧 socket；靶机桌面待验收。
2. **容器对外联网（NAT / 用户态网络）**（已在 M1 Max `p5-vmm/p5_net.c` 零 GPL 自研实现并实测通过 `hello-world` / `alpine:3.21` 拉取与 TLS 校验）；靶机待验收。
3. **动态 `PortBindings` 端口转发**（已在 M1 Max `p5-vmm/p5_docker_proxy.c` 实测通过，仅绑 `127.0.0.1` 容器退出即释放）；靶机待验收。
4. **HTTP 请求体流式能力**（已在 M1 Max 实测通过 `docker build` / `buildx build --load` / `docker cp` `chunked` 与 `Expect: 100-continue`）；靶机待验收。
5. **完整流式控制接口**（已在 M1 Max 实测通过 `exec -it` PTY `40 120`、`logs -f` 断开释放、`/events`）；靶机待验收。
6. **真实持久后端**（已在 M1 Max 实测通过 `virtio-blk` `F_FULLFSYNC` + `e2fsck -fn` 断电回放 0 错，以及 `virtio-fs` POSIX `O_RESOLVE_BENEATH` 4 MiB 双向一致与 `-v /etc:/x`、`-v /:/x` 返回 `403` 拒接）；靶机待验收。
7. **自研 `Hypervisor.h` 库 `libx1ehv`（P7-A）**（已在 QEMU 实测通过 `hvref_x1e` `failures 0` 以及纯 `Hypervisor.h` 启动 1 核 & 4 核 Linux 7.3.8）；靶机待机旁验收。
8. **日常桌面环境（V4）**：P3 已冻结就绪于 `build/el2-e1a-stage/`，P4 USB 桌面包已离线构建并通过 QEMU（`build/el2-p4-passed/stage/`）；尚无靶机桌面实测证据。

## 七、不承诺的

- **Parallels、UTM 直接能用。** 它们找的是苹果 `Hypervisor.framework` 和苹果内核之间的私有接口。
  - 2026-12-26 更新：用户的长期目标包含 UTM、OrbStack 等现成程序，但目前没有可行性证据。先做按公开头文件写的同名库，分级目标和步骤见 [V5 执行手册](../handoff/el2-v5-execution-handbook.md)。
- **硬件全部恢复。** 尤其是 ADSP（电池、声音、Type-C）和睡眠。
- **虚拟机里跑 macOS。** 目标先定为 Linux。

可参考 [UniXNU-Gunyah](https://github.com/TongHuaQWQ/UniXNU-Gunyah)：它在 SM7675 上做了类似 `Hypervisor.framework` 的库和虚拟机程序。底层是 Gunyah，不能直接用；接口层的思路可以看，许可要先核对。

## 八、重做 QEMU 验证

```bash
research/2026-12-24-el2-sltest/linux-e0k/qemu-e0k.py nvhe --args="kvm-arm.mode=nvhe e0k_irq=30" --expect "Hyp nVHE mode initialized" --expect "E0K RESULT: PASS" --expect "Linux machines passed 4/4" --reject PROBLEM
```

约 95 秒。`e0k_irq=30` 是因为内核降到 EL1 后换用另一个定时器；不加会误报 FAIL。
