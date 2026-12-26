# 深度睡眠（X1E-78-100 / Yoga Slim 7x）

[简体中文](../zh-CN/sleep.md) · **繁體中文** · [English](../en/sleep.md)

本文記錄 Lenovo Yoga Slim 7x Gen 9（Qualcomm `X1E-78-100` / Hamoa）在 macOS 27.3（Build `26C60`）上的原生深度睡眠架構、預設開關、硬體紅線與統一 `mWh` 原始標尺的實機測量數據。

## 架構概覽

1. **全驅動電源樹與掛起協同**：
   - **顯示與三星 3K OLED 冷斷電**：停 DPU `INTF_5` 掃描 + `DISPCC MDSS_GDSC HW_CTRL` & `MDP/AHB CBCR` 門控 + eDP DPCD D3，隨後嚴格遵循 Samsung `ATNA45DC02-0` Note 3 時序（拉低 PMC8380 `EL_ON3` 等 25 ms 停流，距 `EL_ON3=0` 滿 160 ms 後切斷 `TLMM GPIO 70 / VREG_EDP_3P3`）；喚醒時執行 `SW_MAINLINK_RESET` + Link Retrain + 恢復 `DPCD 0x0300..0x030B` / `0x0720` 與亮度，並觸發 **`MMSS_DP_SDP_CFG3 (0x0AEA064C) UPDATE_SDP (1 -> 0)`** 重發 VSC SDP，確保開蓋秒亮。
   - **GPU / VPU / 音訊 / 藍牙 / 網路 / 儲存 / USB**：GPU（GMU Slumber + RSCC `PDC_SLEEP` 撤票 + `GPU_CC CX_GDSC HW_CTRL` + 時鐘門控）、VPU33（睡眠完整下電）、Audio（13 路 PRM + 3 路 WSA LDO 全撤票）、Bluetooth（SE6 獨佔時鐘門控，不動 QUP1 共享匯流排）、Wi-Fi（AWDL 靜默 + WMI WoW + MHI M3，絕不拉低 `PERST#`）、NVMe（Flush + PS3/PS4 + ASPM L1）、USB（停輪詢執行緒，掛起 PHY，停控制器與互連時鐘，電源域保持供電）、I2C-HID 與 ALS 全部接入 `IOPower`。
   - **ADSP 與 EC 協同**：ADSP Power-Limits Modern Standby 通道（將 `adsp_isl` 推至 `~96.7%`，ADSP 喚醒率降至 `~10 Hz`）+ ADSP SMP2P `sleepstate` bit 12 通知 + AOSS QMP `load_state off -> on` 補齊 + Lenovo Yoga EC 現代待機握手。
2. **板級外設電源門控**：GCC 中 UFS 與 USB4 共 8 組 GDSC 分級門控（`X1EBoardPower.h`）與 PCIe ASPM L1/L1SS 嚴格按規範順序進出。
3. **原生零跳板深度斷電 (`pd_mode=4`)**：11 個次核透過 XNU 原生 `processor_sleep → PSCI_CPU_OFF` 斷電；主核在關中斷單核區武裝 Lid PDC 138 (`INTID 756`) 與 30 s 常電 QTMR 餵狗切片 (`0x17801000`, `INTID 38`)，執行 EL1 計時器遠期停放（`timer_park=2`：`CNTV_CTL=0` + `CNTP=far|3`），編程 APPS RSC DRV2 (`0x17520000`) `SLEEP TCS 3..4` / `WAKE TCS 5..6`（預設 `rpmh_mask=0x546`：`BCM + DDR_ZERO + MM_BCM + CORE_ARC + MXC_ARC`），隨後進入原生零跳板 `PSCI_CPU_SUSPEND (0x4200c354)`（可熱切回退至 `PSCI_SYSTEM_SUSPEND 0xC400000E`）實現 APSS 整簇硬體斷電。
4. **跨深睡 19.2 MHz → 24 MHz 時鐘補償**：`x1e_cntvct_delta_to_ns()` 將硬體 `CNTVCT` 差值無溢位換算至 XNU 24 MHz timebase，消除離線長睡醒後時鐘偏慢 20%。
5. **權威 `mWh` 電量標尺**：`X1EBattery.h` 直接匯出 ADSP 原始 `mWh` 讀數（`debug.x1e_batt_raw`，滿電 `71,440 mWh`），取代早期 12 分鐘 `mAh` 短測估算，避免庫侖計短時量化誤差。

## 實機測量數據（統一 `mWh` 原始標尺）

> 測試機型：Lenovo Yoga Slim 7x Gen 9（`X1E-78-100`，32 GB RAM，Samsung 3K OLED `ATNA45DC02-0`，macOS 27.3 `26C60`，BIOS `Flip to Boot = Disabled`）。所有功耗均以離電 `>= 30 分鐘` 的原始 `mWh` 淨差值折算。

| 階段 | 實測離電合蓋功耗 | APSS 硬體斷電佔比 | 備註 |
| :--- | ---: | ---: | :--- |
| 初始 S2Idle 基線（實測） | `10 – 13 W` | `0%` | 機身發熱，醒後 Wi-Fi 偶發 `-108` 卡死 |
| 驅動電源樹 + Retention（實測） | `7.57 W` | `0%` | 5.57 h 穩定不當機 |
| `pd_mode=4` + `rpmh_mask=0x42`（R0 基線，4 h 離電覆核） | `~3.93 W` | `>99%` | 統一 `mWh` 標尺覆核（修正早期 12 min `mAh` 誤判） |
| R1 + R2 外設撤票（VPU / Audio / BT / GPU RSCC / ADSP PLD，52 min 離電） | 毛 `3.47 W` / 純深睡 `~3.59–3.66 W` | `99.6%` | 淨耗 `3,280 mWh`，`adsp_isl ~96.6%`（喚醒降至 `~10 Hz`） |
| 原廠 Ubuntu 6.17 `deep` 對照（實測） | `~3.05 W` | `apss` 遞增 | `aosd/cxsd/ddr` 同為 0 |
| **本 PR（R3.4 OLED 冷斷電 + `rpmh_mask=0x146`，8h24m 跨夜離電）** | **毛 `1.28 W` / 純深睡 `~1.25 W`** | **`99.48%`** | `60,750 → 49,960 mWh`（淨耗 `10,790 mWh` / 掉電 15%）；連續 1,003 個 30 s 切片 0 重啟 0 誤醒 0 報錯，`adsp_isl 96.69%`，開蓋秒亮；滿電理論合蓋待機約 **56 小時** |
| **本 PR（R4.1 滿血預設組合，68m20s 離電實測）** | **毛 `1.36 W` / 純深睡 `~1.28–1.32 W`** | **`99.05%`** | `66,130 → 64,580 mWh`（淨耗 `1,550 mWh` / 僅掉 3%）；`rpmh_mask=0x546 + gpu_rscc=2 + dispcc=2 + timer_park=2 + psci_ss3=1`，連續 136 切片 0 重啟 0 報錯，`adsp_isl 96.68%`，開蓋 `120 ms` 秒亮 |

> **關於 `CXSD / AOSD / DDR LPM` 的邊界說明**：R4.0/R4.1 全套新增最佳化（`rpmh_mask=0x546` 疊加 `mxc.lvl`、`gpu_rscc_sleep=2`、`dispcc_sleep_mode=2`、`timer_park=2`、`psci_ss3=1`）均已通過單變數實測與 68 分鐘（136 切片）滿血離電實測驗收。在目前執行於 Gunyah EL2 之下的 EL1 架構中（與原廠 Ubuntu 6.17 一致），由於 `MDSS_GDSC` 需保留 DPU 9.2 暫存器上下文以及 PCIe / EL1 屏障限制，AOP 側 `cxsd/aosd/ddr` 計數仍維持為 `0`，`~1.25–1.30 W` 為該架構下的真實硬體功耗地板；繼續下探需要剝離 Gunyah 遷往 EL2 與冷重建 DPU，超出目前安全穩定邊界。

## 預設開關、啟動參數與回退方法

> `config/unixnu.toml` 的啟動參數已接近 UniXNU 的 `1023 bytes` 上限（`1009/1023 B`），所有經實機驗收的深度睡眠能力都由 `x1e-sleep=1` 這一個參數開啟；不帶它時各項均為 `0`，行為與沒有深度睡眠時相同。

* **啟用**：在 `unixnu.toml` 對應啟動項加入 `x1e-sleep=1`，各項即取下列預設值（單項啟動參數仍可覆蓋）：
  * 核心預設：`pd_mode=4`、`rpmh_mask=0x546`、`pdc_mode=3`、`timer_park=2`、`psci_ss3=1`、`mask_irq=1`、`poll_ms=200`。
  * 驅動預設：`edp_pwr_sleep=1`（`flags=0x1F`）、`edp_d3_mode=2`、`dpu_sleep_mode=1`、`dispcc_sleep_mode=2`、`board_gdsc_mode=2`、`usb_sleep_mode=5`、`nvme_sleep_mode=2`、`nvme_aspm_sleep=2`、`wifi_sleep_mode=2`、`wifi_aspm_sleep=2`、`gpu_sleep_clk=1`、`gpu_rscc_sleep=2`、`vpu_sleep_mode=1`、`audio_sleep_mode=2`、`bt_sleep_mode=2`、`adsp_pwr_lmts=1`、`adsp_smp2p_sleep=1`、`ec_sleep_mode=1`、`aoss_cxsd_only=0`。
* **線上熱降級（免重啟、免 `sudo`）**：
  ```bash
  sysctl -w debug.x1e_sleep_rpmh_mask=0
  sysctl -w debug.x1e_sleep_pd_mode=0
  sysctl -w debug.x1e_edp_pwr_sleep=0
  sysctl -w debug.x1e_dispcc_sleep_mode=0
  sysctl -w debug.x1e_gpu_rscc_sleep=0
  sysctl -w debug.x1e_usb_sleep_mode=0
  ```
* **引導參數應急回退**：加入 `x1e-sleep-pd=0 x1e-sleep-rpmh-mask=0 x1e-sleep-pdc=0 x1e-edp-pwr-sleep=0`（或直接 `x1e-sleep=0`）；單模組回退亦支援 `x1e-sleep-psci-ss3=0`、`x1e-sleep-timer-park=1`、`x1e-dispcc-sleep-mode=0`、`x1e-gpu-rscc-sleep=0`、`x1e-adsp-smp2p-sleep=0`。

## 硬體實測紅線（嚴禁開啟）

* **RPMh 禁區位**：嚴禁開啟 `0x10 (mmcx.lvl)`（DPU 掉電致永久黑屏）、`0x80 (xo.lvl)` 與 `0x800 (lnoc.lvl / xo2.lvl)`（均實測觸發硬重啟回 Ubuntu；程式碼層已透過上限 `0x7FF` 攔截 `0x800`）。
* **USB 電源域**：睡眠時只停時鐘，不斷 USB 電源域。斷開閒置埠的域後，三個控制器醒來都無法存取記憶體，只有重啟能恢復（Yoga Slim 7x 實測）；Linux 主線也把這 9 個域標為 `PWRSTS_RET_ON`，軟體從不斷開它們。
* **USB3 PHY 時鐘**：插著裝置的埠停掉 PHY 的 `aux` / `com_aux` 時鐘（`usb_sleep_mode=6`）後，USB3 裝置會斷鏈，醒來重新列舉（實測），因此預設只用到 `5`。
* **外設與韌體約束**：藍牙睡眠嚴禁關閉 QUP1 共享匯流排時鐘（會傷及 I2C9 觸控螢幕並觸發 SError）；Wi-Fi 睡眠嚴禁拉低 `PERST#`；BIOS 需保持 `Flip to Boot = Disabled`。
