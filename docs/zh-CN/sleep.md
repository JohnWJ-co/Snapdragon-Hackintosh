# 深度睡眠（X1E-78-100 / Yoga Slim 7x）

**简体中文** · [繁體中文](../zh-TW/sleep.md) · [English](../en/sleep.md)

本文记录 Lenovo Yoga Slim 7x Gen 9（Qualcomm `X1E-78-100` / Hamoa）在 macOS 27.3（Build `26C60`）上的原生深度睡眠架构、默认开关、硬件红线与统一 `mWh` 原始标尺的实机测量数据。

## 架构概览

1. **全驱动电源树与挂起协同**：
   - **显示与三星 3K OLED 冷断电**：停 DPU `INTF_5` 扫描 + `DISPCC MDSS_GDSC HW_CTRL` & `MDP/AHB CBCR` 门控 + eDP DPCD D3，随后严格遵循 Samsung `ATNA45DC02-0` Note 3 时序（拉低 PMC8380 `EL_ON3` 等 25 ms 停流，距 `EL_ON3=0` 满 160 ms 后切断 `TLMM GPIO 70 / VREG_EDP_3P3`）；唤醒时执行 `SW_MAINLINK_RESET` + Link Retrain + 恢复 `DPCD 0x0300..0x030B` / `0x0720` 与亮度，并触发 **`MMSS_DP_SDP_CFG3 (0x0AEA064C) UPDATE_SDP (1 -> 0)`** 重发 VSC SDP，确保开盖秒亮。
   - **GPU / VPU / 音频 / 蓝牙 / 网络 / 存储 / USB**：GPU（GMU Slumber + RSCC `PDC_SLEEP` 撤票 + `GPU_CC CX_GDSC HW_CTRL` + 时钟门控）、VPU33（睡眠完整下电）、Audio（13 路 PRM + 3 路 WSA LDO 全撤票）、Bluetooth（SE6 独占时钟门控，不动 QUP1 共享总线）、Wi-Fi（AWDL 静默 + WMI WoW + MHI M3，绝不拉低 `PERST#`）、NVMe（Flush + PS3/PS4 + ASPM L1）、USB（停轮询线程，挂起 PHY，停控制器与互联时钟，电源域保持供电）、I2C-HID 与 ALS 全部接入 `IOPower`。
   - **ADSP 与 EC 协同**：ADSP Power-Limits Modern Standby 通道（将 `adsp_isl` 推至 `~96.7%`，ADSP 唤醒率降至 `~10 Hz`）+ ADSP SMP2P `sleepstate` bit 12 通知 + AOSS QMP `load_state off -> on` 补齐 + Lenovo Yoga EC 现代待机握手。
2. **板级外设电源门控**：GCC 中 UFS 与 USB4 共 8 组 GDSC 分级门控（`X1EBoardPower.h`）与 PCIe ASPM L1/L1SS 严格按规范顺序进出。
3. **原生零跳板深度断电 (`pd_mode=4`)**：11 个次核通过 XNU 原生 `processor_sleep → PSCI_CPU_OFF` 断电；主核在关中断单核区武装 Lid PDC 138 (`INTID 756`) 与 30 s 常电 QTMR 喂狗切片 (`0x17801000`, `INTID 38`)，执行 EL1 定时器远期停放（`timer_park=2`：`CNTV_CTL=0` + `CNTP=far|3`），编程 APPS RSC DRV2 (`0x17520000`) `SLEEP TCS 3..4` / `WAKE TCS 5..6`（默认 `rpmh_mask=0x546`：`BCM + DDR_ZERO + MM_BCM + CORE_ARC + MXC_ARC`），随后进入原生零跳板 `PSCI_CPU_SUSPEND (0x4200c354)`（可热切回退至 `PSCI_SYSTEM_SUSPEND 0xC400000E`）实现 APSS 整簇硬件断电。
4. **跨深睡 19.2 MHz → 24 MHz 时钟补偿**：`x1e_cntvct_delta_to_ns()` 将硬件 `CNTVCT` 差值无溢出换算至 XNU 24 MHz timebase，消除离线长睡醒后时钟偏慢 20%。
5. **权威 `mWh` 电量标尺**：`X1EBattery.h` 直接导出 ADSP 原始 `mWh` 读数（`debug.x1e_batt_raw`，满电 `71,440 mWh`），取代早期 12 分钟 `mAh` 短测估算，避免库仑计短时量化误差。

## 实机测量数据（统一 `mWh` 原始标尺）

> 测试机型：Lenovo Yoga Slim 7x Gen 9（`X1E-78-100`，32 GB RAM，Samsung 3K OLED `ATNA45DC02-0`，macOS 27.3 `26C60`，BIOS `Flip to Boot = Disabled`）。所有功耗均以离电 `>= 30 分钟` 的原始 `mWh` 净差值折算。

| 阶段 | 实测离电合盖功耗 | APSS 硬件断电占比 | 备注 |
| :--- | ---: | ---: | :--- |
| 初始 S2Idle 基线（实测） | `10 – 13 W` | `0%` | 机身发热，醒后 Wi-Fi 偶发 `-108` 卡死 |
| 驱动电源树 + Retention（实测） | `7.57 W` | `0%` | 5.57 h 稳定不死机 |
| `pd_mode=4` + `rpmh_mask=0x42`（R0 基线，4 h 离电复核） | `~3.93 W` | `>99%` | 统一 `mWh` 标尺复核（修正早期 12 min `mAh` 误判） |
| R1 + R2 外设撤票（VPU / Audio / BT / GPU RSCC / ADSP PLD，52 min 离电） | 毛 `3.47 W` / 纯深睡 `~3.59–3.66 W` | `99.6%` | 净耗 `3,280 mWh`，`adsp_isl ~96.6%`（唤醒降至 `~10 Hz`） |
| 原厂 Ubuntu 6.17 `deep` 对照（实测） | `~3.05 W` | `apss` 递增 | `aosd/cxsd/ddr` 同为 0 |
| **本 PR（R3.4 OLED 冷断电 + `rpmh_mask=0x146`，8h24m 跨夜离电）** | **毛 `1.28 W` / 纯深睡 `~1.25 W`** | **`99.48%`** | `60,750 → 49,960 mWh`（净耗 `10,790 mWh` / 掉电 15%）；连续 1,003 个 30 s 切片 0 重启 0 误醒 0 报错，`adsp_isl 96.69%`，开盖秒亮；满电理论合盖待机约 **56 小时** |
| **本 PR（R4.1 满血默认组合，68m20s 离电实测）** | **毛 `1.36 W` / 纯深睡 `~1.28–1.32 W`** | **`99.05%`** | `66,130 → 64,580 mWh`（净耗 `1,550 mWh` / 仅掉 3%）；`rpmh_mask=0x546 + gpu_rscc=2 + dispcc=2 + timer_park=2 + psci_ss3=1`，连续 136 切片 0 重启 0 报错，`adsp_isl 96.68%`，开盖 `120 ms` 秒亮 |

> **关于 `CXSD / AOSD / DDR LPM` 的边界说明**：R4.0/R4.1 全套新增优化（`rpmh_mask=0x546` 叠加 `mxc.lvl`、`gpu_rscc_sleep=2`、`dispcc_sleep_mode=2`、`timer_park=2`、`psci_ss3=1`）均已通过单变量实测与 68 分钟（136 切片）满血离电实测验收。在当前运行于 Gunyah EL2 之下的 EL1 架构中（与原厂 Ubuntu 6.17 一致），由于 `MDSS_GDSC` 需保留 DPU 9.2 寄存器上下文以及 PCIe / EL1 屏障限制，AOP 侧 `cxsd/aosd/ddr` 计数仍保持为 `0`，`~1.25–1.30 W` 为该架构下的真实硬件功耗地板；继续下探需要剥离 Gunyah 迁往 EL2 与冷重建 DPU，超出当前安全稳定边界。

## 默认开关、启动参数与回退方法

> `config/unixnu.toml` 的启动参数已接近 UniXNU 的 `1023 bytes` 上限（`1009/1023 B`），所有经实机验收的深度睡眠能力都由 `x1e-sleep=1` 这一个参数打开；不带它时各项均为 `0`，行为与没有深度睡眠时相同。

* **启用**：在 `unixnu.toml` 对应启动项加入 `x1e-sleep=1`，各项即取下列默认值（单项启动参数仍可覆盖）：
  * 内核默认：`pd_mode=4`、`rpmh_mask=0x546`、`pdc_mode=3`、`timer_park=2`、`psci_ss3=1`、`mask_irq=1`、`poll_ms=200`。
  * 驱动默认：`edp_pwr_sleep=1`（`flags=0x1F`）、`edp_d3_mode=2`、`dpu_sleep_mode=1`、`dispcc_sleep_mode=2`、`board_gdsc_mode=2`、`usb_sleep_mode=5`、`nvme_sleep_mode=2`、`nvme_aspm_sleep=2`、`wifi_sleep_mode=2`、`wifi_aspm_sleep=2`、`gpu_sleep_clk=1`、`gpu_rscc_sleep=2`、`vpu_sleep_mode=1`、`audio_sleep_mode=2`、`bt_sleep_mode=2`、`adsp_pwr_lmts=1`、`adsp_smp2p_sleep=1`、`ec_sleep_mode=1`、`aoss_cxsd_only=0`。
* **在线热降级（免重启、免 `sudo`）**：
  ```bash
  sysctl -w debug.x1e_sleep_rpmh_mask=0
  sysctl -w debug.x1e_sleep_pd_mode=0
  sysctl -w debug.x1e_edp_pwr_sleep=0
  sysctl -w debug.x1e_dispcc_sleep_mode=0
  sysctl -w debug.x1e_gpu_rscc_sleep=0
  sysctl -w debug.x1e_usb_sleep_mode=0
  ```
* **引导参数应急回退**：加入 `x1e-sleep-pd=0 x1e-sleep-rpmh-mask=0 x1e-sleep-pdc=0 x1e-edp-pwr-sleep=0`（或直接 `x1e-sleep=0`）；单模块回退亦支持 `x1e-sleep-psci-ss3=0`、`x1e-sleep-timer-park=1`、`x1e-dispcc-sleep-mode=0`、`x1e-gpu-rscc-sleep=0`、`x1e-adsp-smp2p-sleep=0`。

## 硬件实测红线（严禁开启）

* **RPMh 禁区位**：严禁开启 `0x10 (mmcx.lvl)`（DPU 掉电致永久黑屏）、`0x80 (xo.lvl)` 与 `0x800 (lnoc.lvl / xo2.lvl)`（均实测触发硬重启回 Ubuntu；代码层已通过上限 `0x7FF` 拦截 `0x800`）。
* **USB 电源域**：睡眠时只停时钟，不断 USB 电源域。断开空闲口的域后，三个控制器醒来都无法访问内存，只有重启能恢复（Yoga Slim 7x 实测）；Linux 主线也把这 9 个域标为 `PWRSTS_RET_ON`，软件从不断开它们。
* **USB3 PHY 时钟**：插着设备的口停掉 PHY 的 `aux` / `com_aux` 时钟（`usb_sleep_mode=6`）后，USB3 设备会断链，醒来重新枚举（实测），因此默认只用到 `5`。
* **外设与固件约束**：蓝牙睡眠严禁关闭 QUP1 共享总线时钟（会伤及 I2C9 触摸屏并触发 SError）；Wi-Fi 睡眠严禁拉低 `PERST#`；BIOS 需保持 `Flip to Boot = Disabled`。
