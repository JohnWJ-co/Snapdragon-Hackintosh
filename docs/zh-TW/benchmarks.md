# 跑分與最佳化

[简体中文](../zh-CN/benchmarks.md) · **繁體中文** · [English](../en/benchmarks.md)

本頁記錄目前的效能水準、主要最佳化帶來的提升，以及**統一的測試方法**。提交 PR 時必須依此方法量測，並附上前後對比（見 [CONTRIBUTING.zh-TW.md](../../CONTRIBUTING.zh-TW.md)）。

## 主線歷史最高成績（截至 2026-12-19，macOS 27.3 26C60）

測試機：Lenovo Yoga Slim 7x 83ED，X1E-78-100，32 GB LPDDR5X-8448，接交流電源，90 Hz。

### Geekbench 7.1

| 項目 | macOS（本專案） | Windows 11 同機 | Linux 同機 |
| --- | ---: | ---: | ---: |
| CPU 單核 | **2,219** | 2,119 | — |
| CPU 多核 | **16,025** | 14,967 | 12,404 |
| GPU Metal（純 GPU，不含 NPU） | **20,999** | — | — |
| GPU Metal（Hexagon NPU 協同，`NM_V2_NPU_OFFLOAD=1`） | **22,418** | — | — |
| GPU OpenCL（純 GPU） | **15,984** | 15,910 | — |

CPU 成績實測於 12 月 12 日；純 GPU 最高成績為 12 月 14 日不同建置的單次最高值（Metal 20,999 來自 5.52f，OpenCL 15,984 來自 5.52j，比同機 Windows 高約 0.5%）。NPU 協同成績為 12 月 18 日開啟 `NM_V2_NPU_OFFLOAD=1` 後的 Geekbench 7 Metal 實測（較同日基線 `20,931` 提升 **+7.10%**；開啟動態路由為 `20,733 → 22,402`，**+8.05%**）。

[**Hexagon NPU 編譯、部署與複測**](npu.md)

[分支實機複測](npu.md#retest)在同一外掛上交替測試三組，純 GPU → NPU 協同的中位數為 **20,848 → 22,610 (+8.45%)**。

在[重建核心後的單輪對照](npu.md#kernel-ab)中，候選版純 GPU → NPU 協同為 **20,689 → 22,671 (+9.58%)**。原有自動啟動設定曾出現意外重新啟動。改用[延後啟動並檢查裝置狀態](npu.md#startup-retest)後連續通過 3 次啟動。三輪套件的同緩衝區派送中位耗時（DCVS）為 1.50 → 1.45 ms，底層重設原因未確認。

<a id="dec26"></a>

### 12 月 26 日 揚聲器、USB-C 連接埠與 Thunderbolt 3

Yoga Slim 7x 83ED，macOS 27.3（26C60），`X1E_USB4=1`。以下均為實測。

**電池供電時的揚聲器**　在同一個核心上比較兩種欠壓設定。播放靜音檔案，同時讓 12 個 CPU 核心滿載。

| 欠壓設定 | 滿載時啟動成功 | 間歇負載下播放時的中斷次數（兩輪） |
| --- | ---: | ---: |
| `0x77`（原設定） | 0 / 4 | 4、4 |
| `0x33`（現設定） | 4 / 4 | 0、0 |

從放大器讀到的最低電壓約 6.2 V。接電源時兩種設定都沒有出錯。最終版驅動程式隨後以電池運作，電量從 40% 降到 37%，期間闔蓋睡眠兩次（158 秒與 655 秒）。3 次播放都正常啟動，179 次檢查沒有中斷。沒有供電設定的版本，播放約 5 分鐘中斷 6 次。電量 20% 以下滿載的情況還沒有測過。

**USB-C 連接埠**　擴充底座上的網路卡插 11 次，11 次都是 5 Gb/s，見[三個 USB-C 連接埠的 USB 3](usb3-orientation.md)。USB-C 螢幕在三個連接埠正反面都能以 3840×2160 60 Hz 顯示。用線直連 MacBook，三個連接埠正反面都是 40 Gb/s，單一 TCP 串流傳送 15.5 Gb/s、接收 11.7 Gb/s。

**Thunderbolt 3**　使用 JHL7440 控制器的 NVMe 外接盒，先前無法連線。現在在右側埠插 3 次，3 次都能辨識，硬碟為 PCIe Gen3 x2。插頭一面協商到 40 Gb/s，另一面只有 20 Gb/s，原因未知。在 20 Gb/s 下，單執行緒讀取 716–1082 MB/s，四執行緒合計 824 MB/s。沒有測試寫入。闔蓋深睡後喚醒，8 秒後外接盒重新連上。

<a id="dec25-airdrop"></a>

### 12 月 25 日 AirDrop

Yoga Slim 7x（26C60）與一台 MacBook 放在一起，連接同一個 5 GHz 網路（頻道 149，80 MHz）。開機參數為 `x1e-awdl-dp=4 x1e-awdl-dpbulk=24 x1e-awdl-cc=CN`。用時均為實測。

| 測試 | 方向 | 較早版本 | 目前版本 |
| --- | --- | --- | --- |
| AirDrop | Yoga → Mac | 135 MB 用 89.8 秒（1.5 MB/s） | 108.7 MB 用 2.2 秒（約 50 MB/s） |
| AirDrop | Mac → Yoga | 135 MB 用 172.8 秒（0.8 MB/s） | 108.7 MB 用 2.0 秒（約 54 MB/s） |
| TCP 傳 135 MB，間隔 3 秒 | Yoga → Mac | – | 15 次全部傳完，中位數 2.8 秒（2.3–10.5 秒） |
| TCP 傳 135 MB，間隔 3 秒 | Mac → Yoga | – | 9 次全部傳完，中位數 4.8 秒（2.6–6.2 秒） |
| TCP 傳 135 MB，間隔 1 秒 | Yoga → Mac | – | 4 次全部傳完，中位數 1.8 秒（1.8–4.1 秒） |

- 「較早版本」是當天上午的版本，已包含探索裝置的改動，還沒有資料路徑的改動。AirDrop 每個數字只測了一次。
- AirDrop 的用時取自 `sharingd` 日誌裡的上傳時長。TCP 各列來自測試程式：每次新建一條連線，在 `awdl0` 上單一串流傳輸。
- **最慢的一次**：10.5 秒裡有 6.4 秒耗在建立連線之前，原因是一個交握封包遺失；傳資料本身用了 4.1 秒。這個問題還沒修。
- **參照**：同一 TCP 測試在 iMac 與 MacBook 之間測了 3 次，全部傳完，用時 5.0–6.8 秒。
- **探索裝置**：開啟 AirDrop 視窗後 1.4–4.5 秒收到 MacBook 回應，共 9 輪，用當天上午更早的版本測得。
- **對 Wi-Fi 的影響**：9 輪測試中有 1 輪 `en0` 中斷約一秒。較早版本在 AWDL 開啟時，`en0` 下載速度從 30–62 MB/s 降到約 8 MB/s，目前版本沒有重測。
- **韌體當機**：用診斷版人為觸發了四種當機，Wi-Fi 每次都自動復原，斷網約 8–38 秒。
- **目前版本沒有測過**：與 iPhone 互傳、其他頻道、長時間執行。

<a id="release-26c60"></a>

### 12 月 23 日 外接螢幕 3840×2400 120 Hz

以下為 Yoga Slim 7x（26C60）左上連接埠的實測。右側和左下連接埠目前只測過 60 Hz。

| 項目 | 60 Hz | 120 Hz |
| --- | --- | --- |
| 時序 | 螢幕宣告的時序 | 解析度和更新率不變，總時序縮短為 3920×2420（1138.4 MHz） |
| 色彩 | 每通道 8 位元 | 每通道 6 位元加抖動 |
| 連結 | DisplayPort 四通道 | HBR3 四通道，不壓縮 |
| 外接螢幕欠載 | 0 | 0 |

- 外接螢幕中斷換算為每秒 **120.0** 次，內建螢幕同時維持 90 Hz。在系統中來回切換 60 / 120 Hz 五次，全部成功。
- 這台螢幕宣告的 120 Hz 時序需要 588 MHz 的顯示引擎時脈，晶片上限為 575 MHz，直接使用會欠載。縮短消隱區後不再欠載。
- **應用程式動畫的幀率**　內建螢幕（90 Hz）為主要顯示器時，應用程式在外接螢幕上的動畫幀率取決於它使用的同步介面：

  | 主要顯示器 | 同步介面 | 每秒回呼 | 每秒畫面交換 |
  | --- | --- | ---: | ---: |
  | 內建螢幕 90 Hz | `CADisplayLink` | 90.2 | 89.5 |
  | 內建螢幕 90 Hz | `CVDisplayLink` | 121.7 | 118.7 |
  | 外接螢幕 120 Hz | `CADisplayLink` | 120.1 | 118.7 |

  只有 `CADisplayLink` 受主要顯示器影響。把外接螢幕設為主要顯示器後，兩種介面都約為每秒 120 次畫面交換。M1 Max 上也觀察到同樣的差別：主螢幕 120 Hz 時，165 Hz 虛擬螢幕上 `CADisplayLink` 為 120.2 次/秒，`CVDisplayLink` 為 165.8 次/秒。推測與 macOS 的多顯示器同步機制有關，具體原因待驗證，尚未用實體外接螢幕在 Mac 上對照。
- **網頁動畫**　Safari 使用的 WebKit 預設把網頁動畫限制在約 60 幀。內建螢幕作為主要顯示器時，外接螢幕上的 Safari 實測 60.0 幀/秒。同一引擎關閉 `PreferPageRenderingUpdatesNear60FPSEnabled` 後為 119.1 幀/秒，testufo 顯示 118–123 幀，並經現場目視確認。testufo 仍會提示同步失敗，原因待查。

<a id="dec23"></a>

### 12 月 23 日 USB4 / Thunderbolt 與外接螢幕實測

在執行 macOS 27.3（26C60）的 Lenovo Yoga Slim 7x 上，三個 USB-C 連接埠接上 USB4 NVMe 硬碟外接盒時，連線速率均達 **40 Gb/s**，PCIe 為 Gen3 x4，兩個卷宗每次都自動掛載。三個連接埠分別接上外接螢幕時均可延伸桌面，外接螢幕為 **3840×2400 60 Hz**，內建螢幕為 **2944×1840 90 Hz**。每次檢查時外接螢幕的欠載計數均為 0。

在測試版 v7 上，左下方連接埠從 DisplayPort 螢幕換接硬碟外接盒時，連線協商卡在 `CLd`。自動重試 14 輪仍無法連線，手動重設訊號重定時器後恢復。v8 在該埠用過 DisplayPort、首次 Gen3 協商卡在相同狀態時，自動重設一次。左下方連接埠連續三輪「外接螢幕 → 硬碟外接盒 → 外接螢幕」測試**全部通過（3/3）**，涵蓋正反兩種插頭方向。每次安全退出硬碟後換回螢幕都能顯示畫面。

| 硬碟外接盒連接埠 | 外接螢幕位置 | v8 建立連線所需時間 | USB4 完整啟停通過次數 |
|---|---|---|---|
| 左下（Port 1） | 從同一埠拔下 | 4.458、4.517、4.563 秒（中位數 **4.517 秒**） | v7 · 5/5 |
| 右側（Port 2） | 左下 | 1.783 秒（單次） | v8 · 3/3 |
| 左上（Port 0） | 右側 | 2.188 秒（單次） | v6 · 3/3 |

建立連線的時間從偵測到線材開始，至驅動程式回報連線成功為止。另測 USB4 完整啟停時，每輪先安全退出硬碟，保持外接盒連接，再關閉並重新啟動 USB4。每次都恢復到 40 Gb/s，兩個卷宗均重新掛載。

早期測試版 v1 測過硬碟讀取速度。4 路平行唯讀共 8 GiB，耗時 3.28 秒（約 **2.62 GB/s**），外接螢幕同時播放動畫時也為 3.28 秒。

#### 12 月 21 日獨立測試（v8 之前的 USB4 測試版）

- **ThunderboltIP** 預設每個分段最多承載 2032 B，並啟用端對端流量控制（E2E）。Yoga 直連 M1 Max MacBook Pro，用 iperf3 從 Yoga 向 Mac 傳送資料，單一 TCP 串流測 10 秒為 **17.1 Gb/s**，四個串流並行測 60 秒合計 **16.6 Gb/s**。
- **USB4 硬碟外接盒（exFAT）** 的三輪讀寫中位數分別為單執行緒 **2177/1684 MiB/s**、四執行緒 **2502/2255 MiB/s**。每項讀取或寫入共 1 GiB，寫入計時到最後一次同步至磁碟前為止。另一次對照中，檔案快取占滿記憶體時單執行緒寫入約 1350 MiB/s，清空快取後約 1775 MiB/s。

<a id="dec19"></a>

### 12 月 20 日實機進度

- **三埠 USB4 / Thunderbolt 4 開源整合（`X1E_USB4=1` + `x1e-usb4=7`）**：整合 `tools/stage1-kc/native-usb4/` 與唯讀韌體擷取腳本 `tools/usb4/extract-uc-fw.sh`（預設建置維持 `X1E_USB4=0`），並保留今日合入的全部 PR（`#25/#27/#28/#30/#34/#35/#44/#45/#46` 及 Issue `#31–33`）。於 83ED `26C60` 上建置通過 9 組 vtable（`0 problem slots`）、`verify_26c60.py --usb4-u1 --loaded`（`com.x1e.driver.Usb4 1.0.0` 已載入，`97 loaded UUIDs match KC`），`SPThunderboltDataType` 完整列舉 `Bus 0 / Bus 1 / Bus 2`（Port 1 `mode=usb4-gen3 spd=20G`，`crc=0`、`fault=0`、`gfsr=0`）；`pixel_regression` **21/21 PASS**，`threadgroup_memory` **PASS**，`AppleDiagnosticDataSysCfg` 24 位元組全 `0xff` 與 `X1EBlockModesSelfTestPassed = Yes` 均通過。
- **1 輪基準對比（`main` `be5273c` 3 輪中位數 → `main` + 全部 PR + USB4 1 輪，90 Hz）**：CPU 單核 `2,176 → 2,223`（**+2.16%**）、多核 `16,399 → 16,382`（-0.10%）、Metal `20,668 → 20,853`（**+0.90%**）、OpenCL `15,679 → 15,713`（**+0.22%**）、`BENCH_BW_VEC4` DCVS `69.12 → 69.20` GB/s（+0.12%）、OPP11 `68.94 → 68.98` GB/s（+0.06%）、Safari 拖曳 avg FPS `90.004 → 89.962`、1% low `84.856 → 83.625`（-1.45%，`>16ms = 0.074%`）。註：開機初期（多 GUI 視窗與桌布解碼並發期間）捕獲到 1 次已自癒的 GPU 搶占逾時（`X1EGpuResets=1`，`RecoveryFailures=0`，`X1EGpuPoisoned=No`），基準全程 `0` 新增重設（`1 → 1`）。

### 12 月 19 日實機進度

- **照片（Photos XR）與 Color LCD 色彩描述檔**：修復 Color LCD 下零平面 554 路徑的「所有照片 / 月 / 年」圖庫格狀檢視縮圖空白（先發布線性收據再喚醒、依批次限定實際寫者並觸發圖庫切層，搭配 ARM64 NEON 554 寫回 ~2.2–2.4 ms）。在 26C60 完成 TRACE 版與正式版各 3 次冷啟動、30 次圖庫往返、單張檢視、編輯及完整 HDR 開關實測，GPU 重設 `0`。預設仍為 `X1E_PHOTOS_XR=0`（實體螢幕短幀閃爍與 HDR 色準仍建議目視核對）。詳見 [Photos XR 說明](../../tools/stage4-native-metal/photos/README.zh-TW.md)。
- **靈動島與矮選單列（`compact_menubar.py`）** · 在 26C60 上修改本機 `Assets.car` 中的 `Eraserhead_1986` 後，選單列從 45 pt 降至 35 pt，活動卡片約 57×28 pt，離頂 4 pt。社群在 26C62 重新開機後也測得 35 pt 的頂端內縮，該版本的卡片顯示待目視確認。[安裝教學](install.md#compact-menubar) · [社群實測 #65](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/65)
- **USB4 / Thunderbolt 4（階段里程碑，原始碼已於 12 月 20 日合入儲存庫）**：完成 Port 0/1/2 三埠 Host Router 冷啟動（10,000 次控制讀 0 錯，系統資訊顯示 `Qualcomm 0x05C6:0x0938`）、根治 CL0 硬重設、與 M1 Max MacBook Pro 完成雙向 XDomain 發現（列舉 `Qualcomm / Yoga Slim 7x` 與 `Internet Protocol`）及 ThunderboltIP 網路橋接 `en5`（雙向 `ping` 10/10 0% 遺失，64 MiB TCP Yoga→Mac 實測 **380.13 MiB/s / 3.189 Gbps**）。PCIe/USB3/DP 通道及多埠並發壓測仍在推進中。
- **社群修復（`6ba03ad`，`#21/#22/#23/#24`）**：`mockfs` 型別號改為 `24`（`vfs.generic.maxtypenum` `1836016492 → 29`，`lsvfs 0.00s`）、6 處 SMMU GR0 `TLBIALLNSNH` 偏移修正（`0x78 → 0x68`）、ELAN `0x04f3:0x3303` 觸控板支援與 `SnapI2CHID` 葉鎖保護環形佇列加固。已於 83ED `26C60` 實機驗收通過（三看門狗與 GPU 重設為 `0`，零新增當機）。

<a id="dec18"></a>

### 12 月 18 日實機進度

- **Hexagon NPU**：`Live Text` K1B 端到端中位數降至 **630 ms**；`Super Resolution` 整圖卸載至 NPU 提速 **2.4x**；`Face Tracking` 啟用 VTCM 分塊後達 **21.6 ms**；Metal 計算路徑在顯式開啟 `NM_V2_NPU_OFFLOAD=1` 時 Geekbench 7 Metal 達 **22,418**（同時保留純 GPU 峰值 `20,999` 作為無 NPU 基準）。
- **顯示與色彩描述檔**：修正內建螢幕 `SPDisplays` 報告；合入照片/Color XR 擴展格式與像素路徑修復（PR #10，`b7acd86`）；修正 `&BGA` BPE 相容（`4 / 1 / 1024`）及 10-bit 模式校驗（Issue #15）。
- **SMC 與開發核心最佳化**：`X1EAppleSmc` 補齊 type-0 與 `0xa8` 列舉，用戶端拒絕計數由 `1,928` 降至 **`0`**，`PerfPowerServices` 維持 `0.0%` CPU；選用修補 `0043-x1e-dev-no-assertions.patch`（`XNU_ASSERTIONS=0`，參考 `AFK-surf/xnulinux#203`）3 輪中位數對比：`open_close_50k` **-28.0%**、`spawn_true_200` **-22.0%**、`mmap_fault_64k_2k` **-19.2%**、`ioreg_smc_25` **-19.0%**。
- **社群 PR 與穩定性**：合入 `SnapI2CHID` 鎖序修復（PR #17，`af212fd`）、Metal 命令提交最佳化（PR #20，`82c86c3`）、GPU 搶占逾時恢復與 fence 故障計數修正（Issue #15）、`FairPlayIOKit` KC 保留（Issue #16）及 `ath12k` clang 自動回退（Issue #15），均已在 `565` 實機驗證。

<a id="dec16"></a>

### 12 月 16 日實機進度

以下為 Yoga Slim 7x 83ED 32 GB 分階段實測，各項來自不同建置。

- **相容核心**。5.57 使用 XNU 12377.121.6、Darwin 27.3.0 相容介面與 26C60 驅動程式。首次開機後意外重啟一次，原因待查。同版再次開機進入桌面，94 項載入紀錄與 KC 相符，像素回歸 21/21。5.59 上原況文字兩張樣圖各 6 次均符合當時的基準。
- **電池**。5.55d 冷開機後健康狀態正常、最大容量可讀，`powerd` 重新下發 80% 停充、75% 恢復。啟用 PowerLog 並關閉 SMC 輪詢後，301 秒內 `PerfPowerServices` 平均占用 0.013% CPU，電量紀錄已寫入。24 小時曲線與連續闔蓋喚醒待驗。
- **相機**。實景 10 秒擷取 294 格。CMIO 延伸功能在 Photo Booth 和 FaceTime 中持續輸出影像，5.52k 在 Photo Booth 兩次撥動開關，關閉時感測器斷電、指示燈熄滅並輸出黑畫面，開啟後恢復。通話待驗。

  2026-12-27 在 Yoga Slim 7x（26C60）上依實機白紙校準顏色：原始 R/G 從中心到四角降 10%，B/G 升 8%，擬合誤差約 1%，已在 `x1e_isp.h` 補償。白平衡只參考接近中性的區域。模擬畫面裡人臉占 40% 時，灰牆偏色從 40 級（滿量程 255）降到 1 級以內。每格處理約 12 ms，原本約 11 ms。預覽程式原先每格漏 8 MB，72 秒後當機，修復後 94 秒內穩定在 60 MB。室內光線下應用程式穩定取得 15 fps，光線充足時感測器為 30 fps。
- **HEIC 圖片**。預覽程式打開 4032×4032 的 HEIC 原先約 4 秒：VideoToolbox 的著色器超出編譯預算，反覆重試 14 次。提高預算後可以編譯，每個應用程式首次約 2.3 秒，之後讀磁碟快取約 30 ms。旋轉和翻轉共 8 組結果與 M4 Pro 逐位元組一致。
- **啟動台頻閃**。一次提交登記的貼圖超過 160 項時，清單會被截斷，核心原先誤當作完整清單，在 GPU 畫完前 9.1 ms 就翻頁。現在這類提交按「可能寫入任何表面」處理，頻閃消失。計數見 `X1EGpuManifestTooMany` 和 `X1EGpuManifestUnresolved`。
- **Hexagon**。`cr_td` 文字偵測階段耗時 53.7 ms。加入 AIR 中繼資料快取後，兩張樣圖的原況文字暖機後中位數為 837 / 818 ms。再將 `cj_v3` 的 W450 與 W1000 路徑移到 NPU 後為 832 / 816 ms，兩項結果都和逐字基準有差異，仍有錯字。以上是混合執行的端到端耗時。

### 微基準與流暢度

| 指標 | 結果 | 參照 |
| --- | ---: | --- |
| GPU 顯示記憶體頻寬（`BENCH_BW_VEC4`） | **97.05 GB/s** | 同機 Linux Mesa 74.69 GB/s |
| CPU 記憶體頻寬 | **115.2 GB/s** | 與 Win11 持平 |
| GPU SGEMM 1024 | **~97 GFLOPS** | — |
| Safari 毛玻璃視窗拖曳（90 Hz） | **平均 90.02 FPS**，1% low 87.58 FPS，>16 ms 影格 0% | 滿幀 90 FPS |
| 同時冷啟動地圖與照片時拖曳視窗 | **平均 86.35 FPS** | — |
| 像素回歸 `pixel_regression` | **21/21 通過** | 以 Apple M1 Max 的繪製結果為基準 |

## 主要最佳化歷程

| 最佳化 | 前 | 後 | 提升 |
| --- | ---: | ---: | ---: |
| CPU 依叢集調頻 + TSENS 溫控 + 記憶體延遲調校（多核） | 13,242 | 16,025 | +21% |
| CPU 單核 | 2,042 | 2,219 | +8.7% |
| 原生 Adreno Metal（取代 CPU 軟體繪圖）+ GMU 頻寬投票 + GPU LLCC + SMMU ACTLR | Metal 4,641 | 13,226 | +185% |
| 修正 GMU LPDDR5x-8448 頻寬投票 | GPU 頻寬 49.72 GB/s | 81.31 GB/s | +63.5% |
| CPUCP SCMI MEMLAT 解除記憶體頻寬牆 | CPU 頻寬 48.4 GB/s | 115.2 GB/s | +138% |
| 同上（GPU 端效益） | GPU 頻寬 81.31 GB/s | 97.05 GB/s | +19% |
| NativeAdrenoMetalV2 編譯器與執行階段（`v31`–`v59`：結構化控制流、原生 8 位元存取、迴圈強度削減、UBO 除法特化、大區塊記憶體池、唯讀紋理迴圈展開） | Metal 13,226 | 20,619 | +55.9% |
| 同上（OpenCL） | OpenCL 10,212 | 15,427 | +51.1% |
| 顯示提交路徑與 CoreAnimation 節拍最佳化 | 冷啟動地圖時拖曳視窗掉幀 | 掉幀減少 70% | — |

## 測試方法

### 基本要求

1. 接交流電源，電量 > 80%，更新率 90 Hz，使用預設的 `macOS 27 (90 Hz, native GPU)` 開機項目。
2. 開機進入桌面後**等待 5 分鐘**，讓 Spotlight 索引等背景工作先跑完。只保留終端機，關閉其他 App。
3. 每個項目**至少跑 3 次，取中位數**。註明機型、記憶體、macOS 版本，以及本次改動的提交編號。
4. 前後兩組資料必須在**同一台機器、同一套條件**下取得：先測改動前（`main`），再測改動後（你的分支）。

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

附上 Geekbench Browser 的結果連結。

### 一鍵測試套件

在 Linux 開發機上透過 SSH 執行完整套件（系統資訊、GPU 微基準、HiDPI 模式、Safari 拖曳視窗、選用 Geekbench）。目標機需開啟「遠端登入」，並允許 `sudo -n sysctl`：

```bash
X1E_LAB_KEY=~/.ssh/id_ed25519 tools/perf-suite/run-full-benchmark.sh results/my-change --target user@yoga.local --with-gb7
```

輸出目錄中的 `sysinfo.txt`、`microbench-*.txt` 與拖曳視窗 JSON 就是 PR 需要附上的原始資料。

### 流暢度（影格節拍）

- `tools/frame-pacing/`：在瀏覽器中量測影格間隔（`frame-pacing.html`）並產生報告（`report.py`）。
- `tools/perf-suite/ui_smoothness_6layer.py`：從輸入、合成到顯示，逐層統計 p50 / p95 / p99。
- 主要看**平均 FPS、1% low、超過 16 ms 的影格比例**。90 Hz 下每個影格的預算是 11.11 ms。
- 核心端看 IORegistry 的 `X1EPresentLatch`：`slow` 是等 GPU 超過 60 ms 才上屏的影格數，`slowmax` 是其中最長的一次（微秒），`gaveup` 是等滿 1 秒仍沒畫完、放棄翻頁的影格數。`gpuskip` 和 `gaveup` 在正常使用中應維持 0。它們增加時，螢幕可能閃出沒畫完的畫面。登入前後有幾十個 `slow` 影格屬正常，之後不應持續增加。

### 正確性

改動涉及 GPU 或顯示時，必須同時執行 `tools/stage4-native-metal/probes/pixel_regression.m`，結果須為 21/21 通過。只提升跑分卻破壞繪製正確性的 PR 不會被接受。

改動涉及半透明、模糊或 `[[color(n)]]` 讀取時，再執行同一目錄下的 `framebuffer_fetch_order.mm`、`transient_attachments.mm` 和 `backdrop_vibrancy.mm`。編譯指令寫在各檔案開頭，傳回 0 即通過。前兩個加上 `WS=1` 再執行一次，可以走到只對 WindowServer 啟用的程式碼路徑。`backdrop_vibrancy` 的標準值取自 Apple M4 Pro。

要檢查運算著色器寫入不同 mip 層級的結果，請依 `tools/stage4-native-metal/probes/mip_writes.mm` 檔案開頭的指令編譯並執行。測試輪替綁定並切換管線，分別涵蓋 2、4、8 張紋理。12 行結果應全部為 `bad=0`。若第 0 層讀到較高層級的值，請檢查寫入是否仍指向紋理基準層。

下面五個程式針對瀏覽器畫面破損和快取錯誤，編譯指令寫在各檔案開頭。它們自帶標準答案，不需要參考圖，傳回 0 即通過：

| 程式（`tools/stage4-native-metal/probes/`） | 檢查內容 | 通過時的輸出 |
| --- | --- | --- |
| `gl_depth_steps.m` | OpenGL 深度逐級寫入和讀回 | 三種格式都是 `correct 1024 of 1024` |
| `resource_completion.mm` | GPU 還在使用的資源不能回答「已完成」 | 每行 `0 of 20` |
| `buffer_texture_rows.mm` | 緩衝區與紋理互相複製，含非 64 位元組對齊的列距 | `0 of N copies wrong`，最慢一次應在幾毫秒內 |
| `random_passes.mm` | 隨機繪製、複製、上傳與 CPU 模型對比 | `0 of N cases wrong` |
| `depth_reuse.mm` | 重新載入的深度不受先前畫面影響 | `0 cases wrong` |

下面四個程式針對多層深度紋理（「天氣」會用到）、ASTC 壓縮紋理（「天氣」的地圖會用到）和 HDR 影片的像素格式。編譯命令寫在 `depth_mips_shader_read.mm`、`astc_textures.mm` 和 `two_plane_formats.mm` 開頭，`depth_stencil_mips.mm` 用同樣的命令編譯。返回 0 即通過：

| 程式（`tools/stage4-native-metal/probes/`） | 檢查內容 | 通過時的輸出 |
| --- | --- | --- |
| `native-metal/depth_stencil_mips.mm` | 向某一層深度/模板繪製、複製和回讀。只能在本專案的驅動上執行，蘋果 GPU 不允許它用到的紋理檢視 | `PASS D32S8` |
| `depth_mips_shader_read.mm` | 著色器讀取和取樣每一層深度/模板 | 六行 `ok`，最後是 `PASS` |
| `astc_textures.mm` | 14 種區塊大小的 ASTC 紋理，LDR 與 sRGB。先在蘋果 GPU 的 Mac 上執行 `write ref.bin` 產生參考資料，再在 Yoga 上執行 `check ref.bin` | `PASS 112 of 112` |
| `two_plane_formats.mm` | HDR 影片讀取畫面所用的兩種私有雙平面格式，缺少時 HDR 畫面全黑。`read()` 傳回最近點色度時只作提示，不算失敗 | 四行 `ok`，最後是 `PASS` |
