# 運作原理

[简体中文](../zh-CN/architecture.md) · **繁體中文** · [English](../en/architecture.md)

## 開機鏈

```
按下電源
  └─ 原廠 Insyde UEFI（Gunyah 虛擬機監視器位於 EL2）
       └─ UniXNU.efi           開機選單，讀取 EFI/UniXNU/unixnu.toml
            └─ DarwinBoot.efi  相當於 iBoot：載入 KC、ADT、信任快取與韌體 addon，ExitBootServices
                 └─ XNU（EL1） xnu-12377 + patches/xnu-x1e，三叢集 SMP（預設 12 核；可選 10 核 X1P-64-100 設定）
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
| `native-display/` | X1EGopDisplay | DPU 掃描輸出、90 Hz、HiDPI、PCC 色彩、10 bit、背光、環境光、電池、CPU 調頻、記憶體調頻、Type-C DP、[USB-C 連接埠的 USB 3 通道](usb3-orientation.md) |
| `native-gpu/` | X1EAdreno* | Adreno X1-85：GMU、CP 環、分頁表、搶占、DCVS、slumber、UBWC 掃描輸出 |
| `native-input/` | X1EI2CHID | GENI I²C + HID：鍵盤、精確式觸控板、Goodix 觸控螢幕（基於 Snapintosh SnapI2CHID，MIT） |
| `native-usb/` | X1EUsbXhci | DWC3 xHCI |
| `native-wifi/` | X1EWifi | WCN7850 Wi-Fi（獨立建置的 GPL Ath12k 元件）、Apple80211 介面、AWDL（AirDrop） |
| `native-bt/` | X1EBluetooth | GENI UART + QCA 藍牙、`/dev/cu.BLTH`、H4 |
| `native-audio/` | X1EAudio | ADSP AudioReach、SoundWire v2.0 四揚聲器（4× WSA8845，依 `unique_id` 綁定低/高音通道與 `debug.x1e_audio_chmask`/`debug.x1e_audio_regs` 診斷），以及配套的 CoreAudio HAL 外掛 |
| `native-video/` | X1EVpu33 | Iris VPU 3.3 硬體編解碼 + VideoToolbox 常駐程式 |
| `native-camera/` | X1ECamera | OV02C10 / CAMSS → `tools/stage5-camera/` (ISP, CMIO) |
| `native-cdsp/` | X1ECdspNpu | Hexagon v73 / FastRPC → `tools/cdsp-npu/` (HMX, `x1e-npud`, `x1e-aned`) |
| `native-aes/` | X1ESoftwareAES、X1EEAN | AES 與平台替身 |
| `native-usb4/` | X1EUsb4 | 三埠 USB4 主機路由器、外接 NVMe 的 PCIe 通道、XDomain 探索、ThunderboltIP 網路橋接與系統資訊面板 |

GPU 使用者空間是 Metal 外掛 `NativeAdrenoMetalV2.bundle`，基於 UniXNU/NativeMetal（MIT）與 Mesa 編譯器，修補見 `tools/stage4-native-metal/`（選用的 `X1E_PHOTOS_XR=1` 照片 / Color LCD XR 相容模組見 `tools/stage4-native-metal/photos/`）。

### USB4、ThunderboltIP 與 DisplayPort 共用連接埠

**驅動設計**　USB4 預設關閉（`X1E_USB4=0`）。Type-C 控制器分別回報各埠協商出的模式。`X1EUsb4` 只接管正在使用 USB4 的連接埠，並儲存 PHY 與側帶接腳設定。連接埠換接 DP Alt Mode 螢幕或 USB3 裝置，或者閒置 3 秒後，驅動程式關閉 USB4、還原設定並釋放連接埠。關閉 PHY 前先保持 MISC 重設訊號，使控制器能再次啟動。

- **外接螢幕**　`X1ETypecDp.h` 讀取螢幕 EDID，在連線頻寬範圍內選擇時序，逐段訓練 DisplayPort 連線。左下埠用過螢幕後，如果首次 USB4 Gen3 協商停在 `CLd`，驅動程式會確認連接埠閒置、線材和時脈有效，再重設一次 PS8830 訊號重定時器。左上和右側沿用一般協商流程。
- **儲存**　對實測的 ASM246x 外接盒，`X1EUsb4UsbHold` 在 Type-C 協商期間暫時占用 USB 儲存介面。USB4 驅動程式列舉下游路由器，建立 PCIe 通道，透過 `X1EUsb4NvmeBlock` 註冊外接 SSD。若斷線觸發 Wi-Fi 韌體復原，獨立的 Wi-Fi 元件會保護 DMA 配置中繼資料，並延後 AWDL 操作。
- **Thunderbolt 3**　PHY 與重定時器的參數與 USB4 不同，待命中的連接埠換接另一種裝置時會重新啟動。Thunderbolt 3 路由器沒有 USB4 暫存器，也不知道自己的上游連接埠編號，驅動程式改從回應封包中取得。裝置在每通道 20 Gb/s 下沒有回應時，驅動程式降到 10 Gb/s，直到拔線。
- **網路**　XDomain 探索對端及其網路服務。ThunderboltIP 協商端對端流量控制，傳送分段的預設有效負載為 2032 位元組。

**實測範圍**　Yoga Slim 7x 可以在不同連接埠同時使用直連 BOE 螢幕和 USB4 外接盒。右側埠另外實測了 Thunderbolt 3 NVMe 外接盒（JHL7440）。USB4 顯示通道、USB3 通道、擴充底座的顯示輸出（USB3 與雙通道 DP 共用）、DSC 壓縮均尚未支援。3840×2400 120 Hz 走 HBR3 四通道，不壓縮，每通道 6 位元色彩。[安裝](install.md#usb4) · [實測](benchmarks.md#dec23)

### AirDrop（AWDL）與 Wi-Fi 共用一個射頻

**驅動設計**　AWDL 裝置依約定在固定頻道會合，每輪 16 個時槽，每個 65.5 ms，約一秒一輪。WCN7850 只有一個射頻，要同時服務 `en0` 與 `awdl0`。探索裝置與收發少量資料時，驅動程式只在對應時槽短暫切到該頻道。確認某條 TCP 連線在傳大型檔案後，驅動程式會另開一個走晶片硬體資料路徑的介面，資料停下後再關閉。

- **探索裝置**　射頻提前 20 ms 切到下一時槽的頻道；如果前一個時槽正在使用，則提前 32 ms。沒有可跟隨的時鐘時，驅動程式會去頻道 6 搜尋。訊號強度取自每個訊框自己的描述元，因此 Yoga 不會再誤跟遠處裝置的時鐘。
- **訊框聚合**　`en0` 與 AWDL 在同一頻道時，韌體常常收不到對端的管理訊框，其中包括同意聚合的回應，結果只能逐一傳送訊框。驅動程式在開啟資料路徑之前，先讓射頻去一趟 2.4 GHz；開啟後 500 ms 內沒有收到管理訊框，就重新開啟一次。
- **接收**　新建的資料路徑，接收視窗只有 1 個訊框。驅動程式依對端目前的序號把視窗設為 64 個訊框，再讓對端重新協商。
- **傳送**　傳輸期間，韌體可能不回報對端的同步訊框，驅動程式手上的時槽表就會過時。只要最近 300 ms 內聽到過對端，驅動程式在它標為空閒的時槽裡也會傳送，只避開頻道 6 的時槽。如果在這些時槽裡遺失較多訊框，接下來一分鐘只用對端宣告的時槽。
- **復原**　有資料未確認而對端 500 ms 沒有動靜時，驅動程式關閉資料路徑，退回時槽方式。韌體當機後，驅動程式等記憶體傾印寫完再重新啟動韌體，最多試三次。

**已知限制**　傳輸前後 `en0` 可能中斷約一秒；AWDL 開啟期間，`en0` 的下載速度會下降。[設定](install.md#airdrop-slow) · [實測](benchmarks.md#dec25-airdrop)

### 揚聲器

四顆 WSA8845 功率放大器分布在兩條 SoundWire 匯流排上。放大器遇到時脈異常或電壓過低時會鎖存故障，此後音訊串流照常傳輸，但沒有聲音，要重設才能恢復。

- **啟動**　DSP 確認收到首批音訊緩衝區後，驅動程式才開啟放大器，確保此時時脈已在運作。
- **恢復**　播放期間，驅動程式每 2 秒檢查一次四顆放大器。連續兩次讀到故障，或者啟動失敗，就重設放大器並重新開始播放，最多三次。連續 30 秒沒有故障，或者開始下一次播放時，重新計數。`debug.x1e_audio_status` 中的 `paReset`、`paCheck`、`paLost` 分別是重設、檢查與中斷次數。
- **供電**　欠壓、限流與升壓門檻取決於放大器自報的電池串聯數。驅動程式在初始化時讀取，再寫入對應的數值。音量與過電流保護不變。
- **欠壓門檻**　83ED 的放大器自報三串電池，實際是兩串。常用門檻換算後約為 6.9 V，CPU 負載高時電池電壓會低於這個值，聲音隨即中斷。驅動程式改用較低的一檔，約 5.4 V。兩個電壓都由實測的每檔差值推算。[實測](benchmarks.md#dec26)

## 安全設計

- 內建 NVMe 驅動程式只接受落在 `[X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST]` 區間內、且位於 Apple APFS 或 iSC 分割區之內的寫入。區間外的寫入一律拒絕，找不到符合條件的分割區時整顆磁碟維持唯讀。
- 實驗開機只用 `BootNext`，原有的 BootOrder 與備援開機項目維持不變。
- 每台機器的身分資訊由 `tools/gen-identity.py` 隨機產生，儲存庫中不保存任何真實序號。
