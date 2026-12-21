# 運作原理

[简体中文](../zh-CN/architecture.md) · **繁體中文** · [English](../en/architecture.md)

## 開機鏈

```
按下電源
  └─ 原廠 Insyde UEFI（Gunyah 虛擬機監視器位於 EL2）
       └─ UniXNU.efi           開機選單，讀取 EFI/UniXNU/unixnu.toml
            └─ DarwinBoot.efi  相當於 iBoot：載入 KC、ADT、信任快取與韌體 addon，ExitBootServices
                 └─ XNU（EL1） xnu-12377 + patches/xnu-x1e，三叢集 SMP（預設 12 核；支援 10 核 X1P-64-100）
                      └─ 原生 kext + macOS 27.2 / 27.3 內建 kext → launchd → WindowServer → 桌面
```

- **不取代 Gunyah**：XNU 與 Windows、Linux 一樣執行在 EL1。看門狗、DSP 啟動與部分 SMMU 由 Gunyah 或 TrustZone 處理，驅動程式透過 SCM / PAS 呼叫使用這些服務。
- **DarwinBoot 記憶體視窗**（[問題 #4](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/4)）：ADT 要求 8 GiB。連續可用區至少有 8.5 GiB 時，優先在高位址依核心偏移對齊，頂端保留 256 MiB 給 DXE。配置失敗便回到原低位址。0035 僅接管視窗下方的合格頁面。83ED 32 GB 歷史實測接管 5,701,120 頁，拒絕 0 頁，`hw.memsize_usable` 為 31,941,722,112 位元組。
- **ADT**：由 `tools/stage1-kernel/build_x1e_adt.py` 產生，包含 CPU 拓撲、GIC、PSCI、機型身分（Mac17,11），以及從 `config/machine.env` 讀取的序號與卷宗 UUID。預設 `--soc x1e80100-83ed` 為 12 核 / 32 GiB；`--soc x1p-64-100-16g` 為 10 核 4+3+3 / 16 GiB 的選配配置。CPU 調頻的利用率分叢集取樣與 `x1e-memlat` 的 SCMI 遮罩在執行時透過 `ml_get_cpu_number()` 探測拓撲，失敗時回到 12 核預設。
- 預設 `legacy` 使用 27.2（26B123）vma2 驅動程式搭配 27.3 系統碟。實驗設定 `26C60` 使用同版 27.3 驅動程式，`26C60-control` 用 27.2 驅動程式作對照。

## 核心修補（`patches/xnu-x1e/`）

基線是 macOS-DroidVM 的 k27 樹（xnu-12377，提交 `2681bf7`），依 `series` 順序套用修補。主要內容：

| 範圍 | 修補 |
| --- | --- |
| CPU 啟動與 SMP | 0001（16 CPU、Aff2 三叢集）、0008、0031（快取幾何）、0032（SSBS） |
| 主控台與診斷 | 0003、0004、0011–0014、0018、0019（NVMe 日誌環） |
| 記憶體 | 0005、0027（16K 使用者 VA 對齊）、0035（DRAM 外區域、48 位元分頁表） |
| macOS 27 相容 | 0015、0016、0017、0022、0030、0036、0039、0040 (ANE)、0041 (26C60)、0042 (VOLFS)、0043 (no-assert)、0044 (mockfs=24) |
| 電源 | 0002、0020（重設追蹤）、0028、0029（開機卡住看門狗）、0038（S2Idle） |
| 效能 | 0024（UI 關鍵執行緒群組）、0025（熱路徑快取與 idle）、0033、0037 |

## 原生驅動程式（`tools/stage1-kc/`）

全部採淨室撰寫：Linux、Windows 驅動程式與 ACPI 表只作為規格參考，不複製程式碼。

| 目錄 | 驅動程式 | 功能 |
| --- | --- | --- |
| `native-nvme/` | X1ENVMeBlock | NVMe 區塊裝置、GPT 寫入白名單、核心日誌環、APFS 線上擴充 |
| `native-display/` | X1EGopDisplay | DPU 掃描輸出、90 Hz、HiDPI、PCC 色彩、10 bit、背光、環境光、電池、CPU 調頻、記憶體調頻、Type-C DP |
| `native-gpu/` | X1EAdreno* | Adreno X1-85：GMU、CP 環、分頁表、搶占、DCVS、slumber、UBWC 掃描輸出 |
| `native-input/` | X1EI2CHID | GENI I²C + HID：鍵盤、精確式觸控板、Goodix 觸控螢幕（基於 Snapintosh SnapI2CHID，MIT） |
| `native-usb/` | X1EUsbXhci | DWC3 xHCI |
| `native-wifi/` | X1EWifi | WCN7850 Wi-Fi（獨立建置的 GPL Ath12k 元件）、Apple80211 介面、AWDL（AirDrop） |
| `native-bt/` | X1EBluetooth | GENI UART + QCA 藍牙、`/dev/cu.BLTH`、H4 |
| `native-audio/` | X1EAudio | ADSP AudioReach、SoundWire，以及配套的 CoreAudio HAL 外掛 |
| `native-video/` | X1EVpu33 | Iris VPU 3.3 硬體編解碼 + VideoToolbox 常駐程式 |
| `native-camera/` | X1ECamera | OV02C10 / CAMSS → `tools/stage5-camera/` (ISP, CMIO) |
| `native-cdsp/` | X1ECdspNpu | Hexagon v73 / FastRPC → `tools/cdsp-npu/` (HMX, `x1e-npud`, `x1e-aned`) |
| `native-aes/` | X1ESoftwareAES、X1EEAN | AES 與平台替身 |
| `native-usb4/` | X1EUsb4 | 三埠 USB4 / Thunderbolt 4 Host Router、40 Gb/s CL0、雙向 XDomain、非阻塞面板與 ThunderboltIP 網路橋接（`X1E_USB4=1` + `x1e-usb4=7`） |

GPU 使用者空間是 Metal 外掛 `NativeAdrenoMetalV2.bundle`，基於 UniXNU/NativeMetal（MIT）與 Mesa 編譯器，修補見 `tools/stage4-native-metal/`（選用的 `X1E_PHOTOS_XR=1` 照片 / Color LCD XR 相容模組見 `tools/stage4-native-metal/photos/`）。

三埠 USB4 / Thunderbolt 4 驅動原始碼（`tools/stage1-kc/native-usb4/`）與韌體唯讀擷取腳本（`tools/usb4/extract-uc-fw.sh`）已合入儲存庫，預設建置仍維持關閉（`X1E_USB4=0`），顯式設定 `X1E_USB4=1` 並搭配 `x1e-usb4=7` 可啟用三埠 Host Router 冷啟動、40 Gb/s CL0、雙向 XDomain、非阻塞面板與 ThunderboltIP 網路橋接；PCIe/USB3/DP 通道及多埠並發壓測仍在推進中。

## 安全設計

- NVMe 驅動程式只接受落在 `[X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST]` 區間內、且位於 Apple APFS 或 iSC 分割區之內的寫入。區間外的寫入一律拒絕，找不到符合條件的分割區時整顆磁碟維持唯讀。
- 實驗開機只用 `BootNext`，原有的 BootOrder 與備援開機項目維持不變。
- 每台機器的身分資訊由 `tools/gen-identity.py` 隨機產生，儲存庫中不保存任何真實序號。
