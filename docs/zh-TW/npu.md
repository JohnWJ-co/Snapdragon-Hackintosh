# 在 Yoga 上複測 Hexagon NPU

[简体中文](../zh-CN/npu.md) · **繁體中文** · [English](../en/npu.md)

適用範圍為 Yoga Slim 7x 83ED、32 GB、macOS 27.3 (26C60)。先建立可回退的 [macOS 環境](install.md)。在備用機上使用受信任的管理員賬戶。除特別說明，命令從同一提交的倉庫根目錄執行，遇錯即停。

## 實測基線和限制

[12 月 18 日實測](benchmarks.md#dec18) 來自多次建置。記錄每次的提交、工具鏈、韌體版本、模組摘要和輸入，避免把不同建置的峰值拼成一次結果。

| 負載 | 實測對照 → 實驗 | 如何解讀 |
| --- | --- | --- |
| 中英文原況文字 | 832.50 → 630.00 ms | K1 → K1B，熱態中位數。兩邊已啟用 IRQ 和硬體一致性，包含 CPU 和 NPU 的端到端耗時 |
| Geekbench 7.1 Metal | 20,931 → 22,418（+7.10%） | 早期 16 MiB 外部緩衝區上限版本，一對聯網成績 |
| Geekbench 7.1 Metal | 20,733 → 22,402（+8.05%） | 動態選路版本，一對聯網成績。超解析度熱態 25.75 → 10.41 ms |
| 人臉跟蹤 | 約 21.6 ms | 後續 VTCM 分塊版本的 DSP 耗時。含傳輸的熱態最好約 23.1 ms，仍可能選擇 GPU |

此分支使用後續動態選路和分塊程式碼。K1B 當時使用摘要以 `207d7d97` 開頭的 DSP 模組，原始圖片未隨倉庫分發。下面能複測方法和正確性，無法保證相同分數。純 GPU 最高分 20,999 屬於另一輪測試。

<a id="startup-retest"></a>

## 自動啟動與 GPU 派送複查

**啟動實測。** 本機舊工作在 WindowServer 出現後僅等 2 秒就發起 CDSP 初始化，`npud` 等待 60 秒逾時後仍會啟動。改成只等 VPU 就緒並在 3 秒後複查，仍發生兩次意外重新啟動。兩次記錄都顯示 CDSP 的 Root PD 監聽器已運作，未擷取到明確的 panic。

在 `f1ea160` 的同一核心和配套元件上，改用[延後啟動指令碼](#boot-guard)後，連續 **3/3** 次從 Windows 單次引導至 macOS，未手動介入服務。每次均核對 95 項載入記錄，CDSP、`npud`、`aned` 各執行一次，HMX 就緒，GPU 重設與 `invErr` 為 0，兩圖合計 6/6 次辨識與參考文字一致。預設像素比對仍為 19/21，保留 4× MSAA 並統一圖示後 21/21，輸出與前一次相同。

還原 565、原執行階段程式庫和 Metal 外掛後保留新啟動指令碼，核對 9 個原檔案的摘要，再次自動啟動和兩圖辨識均通過。

**限制。** 這是一台機器上的時序緩解措施，代價是開機後 NPU 至少延後約一分鐘可用。尚未確認底層重設原因，未驗證斷電冷啟動或其他機型。原有裝置必須單獨升級啟動指令碼，拉取程式碼不會變更系統服務。

### GPU 派送交叉測試

同機接電、90 Hz，靜置 5 分鐘後，交替測試 `ff6354d` 和 `f1ea160` 的 Metal 外掛。用同一微基準程式，每次啟動新行程，關閉 NPU 協同。依 ABBA 或 BAAB 順序切換外掛。表中為 `DISPATCH_RAW_500` 中位數，單位為毫秒。每種頻率下，565 每個外掛測 6 次，候選核心每個外掛由 6 次擴至 30 次。565 是原機核心，與 `main` 分開記錄。

| 核心 / GPU 頻率 | 主線外掛 | 候選外掛 |
| --- | ---: | ---: |
| `565` / DCVS | 1.665 | 1.605 |
| `565` / OPP11 | 1.360 | 1.395 |
| `f1ea160` / DCVS | 1.475 | 1.525 |
| `f1ea160` / OPP11 | 1.510 | 1.500 |

**整套設定。** 取原主線已完成的 3 次套件記錄與延後啟動後重新執行的 3 次候選記錄的中位數。包含核心、背景服務和外掛變更。這裡只複測 GPU 微基準及拖曳視窗，沒有追加 Geekbench 上傳。

| DCVS / OPP11 | `ff6354d` | `f1ea160` |
| --- | ---: | ---: |
| DISPATCH_RAW_500 (ms) | 1.50 / 1.97 | 1.45 / 1.96 |
| DISPATCH_INDEP_500 (ms) | 1.36 / 2.22 | 1.48 / 2.12 |
| BW_VEC4 (GB/s) | 70.98 / 70.59 | 68.80 / 71.18 |
| BLUR3K_6PASS (ms) | 1.15 / 1.17 | 1.17 / 1.14 |
| Safari FPS / 1% low | 90.01 / 87.10 | 90.00 / 85.96 |

**實測解讀。** 固定候選核心時，首批各 6 次的動態調頻中位數為 1.485 → 1.720 ms，鎖頻為 1.505 → 1.710 ms。擴至各 30 次後，差值分別為 +0.050 ms 和 −0.010 ms。每種頻率下 15 組中各有 9 組候選外掛平均較慢，6 組較快。三輪整套設定對照中的動態調頻獨立緩衝區派送慢 8.8%，頻寬低 3.1%。在上述 30 次交叉測試中，這兩項差值縮小到 +1.4% 和 −0.6%。

**分段診斷。** 編譯[微基準](../../tools/perf-suite/gpu_microbench.mm)後，在 Yoga 上執行 `NM_V2_NPU_OFFLOAD=0 ./gpu_microbench --dispatch-profile`。每個行程預熱 3 批，量測 30 批，每批對同一緩衝區派送 500 次，完成後校驗 64 個累加值。下表固定候選核心，每列彙整 6 個行程的 180 批熱態樣本。單位為毫秒，前三個數值為主機 API 分段耗時中位數，各欄獨立計算。

| 外掛 / 頻率 | 編碼 p50 | 提交 p50 | 等待 p50 | 總計 p50 | 總計 p95 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `ff6354d` / DCVS | 0.120 | 0.004 | 0.413 | 0.538 | 0.721 |
| `f1ea160` / DCVS | 0.120 | 0.004 | 0.413 | 0.538 | 0.722 |
| `ff6354d` / OPP11 | 0.120 | 0.004 | 0.414 | 0.539 | 0.555 |
| `f1ea160` / OPP11 | 0.120 | 0.004 | 0.413 | 0.538 | 0.547 |

**判斷。** 720 批熱態樣本全部通過資料校驗。編碼、提交與等待的熱態中位數差異均小於 0.002 ms。完整套件在頻寬與運算測試後僅計時一批同緩衝區派送，分段診斷則連續量測，不能直接比較絕對耗時。未重現持續兩倍的耗時，最初的單次尖峰原因未明。本次保留原派送策略。

[交叉測試](../measurements/npu-f1ea160/dispatch-cross.csv) · [套件結果](../measurements/npu-f1ea160/dispatch-suite.csv) · [分段資料](../measurements/npu-f1ea160/dispatch-phases.csv)

<a id="kernel-ab"></a>

## 重建核心後的單輪實測

**首次啟動實測。** 候選版沿用本機的 CDSP 自動啟動設定時，兩次都在進入桌面後一分鐘內意外重新啟動到 Windows。還原原版 565 後也出現一次類似的重新啟動。三份記錄均未顯示明確的 panic，無法判斷是否為同一故障。候選版第三次啟動時，等到 VPU 回報 `READY`、CDSP PAS 仍為 0，才手動依序啟動 CDSP 和 `x1e-npud`，完成了下表測試。僅憑一次成功無法確定故障原因，也無法確認延後啟動能解決問題。

兩版均從對應提交重建 26C60 核心集合（KC），使用配套執行階段程式庫、服務、DSP 模組和 Metal 外掛，沿用本機建置依賴與 565 信任快取。每版均核對了執行中的核心和 95 項載入記錄。KC 的 SHA-256 前綴依序為 `b171b9b368ac9ca8`、`d182bcd8bdf35b8f`。

同一台 Yoga，先測 `main` 再測候選版。接電，電量分別為 89% 和 91%，90 Hz，靜置 5 分鐘。只取每版首輪，啟動方式也有差異，無法據此判斷穩定增益或歸因於單項改動。

| 實測項目 | `main` (`ff6354d`) | `f1ea160` |
| --- | ---: | ---: |
| CPU 單核 / 多核 | 2,167 / 16,048 | 2,173 / 16,167 |
| Metal / OpenCL（純 GPU） | 20,732 / 15,500 | 20,689 / 15,751 |
| Metal + NPU | — | 22,671 |
| BW_VEC4 DCVS / OPP11 (GB/s) | 69.21 / 70.08 | 77.74 / 73.42 |
| DISPATCH_RAW_500 DCVS / OPP11 (ms) | 1.46 / 1.47 | 3.43 / 3.48 |
| Safari 拖曳視窗平均 / 1% low (FPS) | 90.00 / 86.00 | 90.02 / 85.65 |
| 中英文熱態 p50 / p95 (ms) | 792.85 / 842.78 | 629.54 / 652.29 |
| 卡片熱態 p50 / p95 (ms) | 797.51 / 810.38 | 645.59 / 651.20 |
| 新行程 p50，中英文 / 卡片 (ms) | 925.25 / 921.58 | 754.23 / 775.67 |

**Geekbench 7.1.0** 在候選版上開啟 `NM_V2_NPU_OFFLOAD=1` 後，Metal 得分提高 **9.58%**，計算圖執行計數增加 1179。`main` 未測協同模式。表中七次測試均回報上傳成功，未傳回可驗證的公開編號。兩版均未觀察到新增 `invErr` 或 GPU 重設，`invTo` 在純 GPU 下也有增加。

人臉追蹤和超解析度均通過校驗並選用 NPU。選路時的熱態耗時（GPU → NPU）分別為 27.64 → 23.00 ms、25.72 → 9.35 ms。背景模糊未通過校驗，退回 GPU。

**待複查**　同一緩衝區連續派送 500 次的耗時在兩種頻率設定下均增加了一倍以上。Safari 拖曳視窗 15 秒，兩版都沒有超過 16 ms 的影格。兩版對照參考機均為預設 19/21（第 4、13 項不同），保留 4× MSAA 並統一圖示輸入後為 21/21，容差 2。相同條件下跨版本和開關 NPU 的像素差均為 0。

**原況文字**　兩版每張圖的 3 次預熱、30 次熱態和 5 次新行程呼叫都與參考文字一致。中英文和卡片的熱態中位耗時分別下降 20.60% 和 19.05%。這裡的基準是 `ff6354d`，下文 K1B 對照使用了不同的核心和軟體組合。

**復原驗證**　原版 565 再次啟動後，核心、啟動設定和 9 個檔案均與備份一致。啟動順序未變，原有服務自動啟動成功，兩張圖再次通過辨識校驗。

[Geekbench](../measurements/npu-f1ea160/geekbench.csv) · [微基準](../measurements/npu-f1ea160/micro.csv) · [逐幀間隔](../measurements/npu-f1ea160/safari.csv) · [像素比對](../measurements/npu-f1ea160/metal-pixels.csv) · [原況文字](../measurements/npu-f1ea160/live-text.csv)

<a id="retest"></a>

## Yoga 實機複測

**實測範圍**　從 `5ccaedf` 建置，修正樣張產生器的 Swift 參數名稱 `withAttributes:`。在 M1 Max 上使用 Xcode 27.3 與既有的 Mesa 相依套件建置並驗證簽章，在 Yoga 上替換執行階段程式庫、服務、DSP 模組與 Metal 外掛。沿用已啟動的 26C60 核心與 CDSP 驅動程式，IRQ 和硬體一致性均已開啟。本次未重新建置核心集合或從空白環境安裝。

### 原況文字

原有的 K1B 也使用 NPU。兩次測試使用同一部機器、相同圖片與參考文字。表中為 K1B → 本分支，單位為毫秒。[逐次耗時](../measurements/npu-5ccaedf/live-text.csv)包含 3 次預熱、30 次熱態與 5 次新程序呼叫，熱態 p95 取排序後第 29 個值。

| 圖片 | 熱態中位數 | 熱態 p95 | 新程序中位數 |
| --- | ---: | ---: | ---: |
| 中英文 | 623.45 → 628.89 | 655.95 → 653.34 | 685.58 → 757.99 |
| 卡片 | 644.14 → 646.50 | 656.43 → 657.36 | 714.14 → 765.59 |

恢復用戶端連線後，每個版本每張圖均有 38/38 次辨識與參考文字逐位元組一致，執行 456 次運算圖，npud 呼叫錯誤為 0。熱態中位數分別增加 0.87% 和 0.37%，新程序耗時分別增加 **10.56% 和 7.20%**。本次只能驗證與 K1B 的一致性，未複測 K1 → K1B 的加速幅度。第 4 節產生的樣張另測得熱態中位數 581.72 ms、418 次運算圖執行。

### Geekbench 7.1.0 Metal

**實測**　同一個候選外掛，依關閉 → 開啟 `NM_V2_NPU_OFFLOAD` 的順序交替三組。接電，電量 88%，90 Hz，首輪前靜置 5 分鐘，使用預設取樣設定。測試期間停用 `x1e-aned`，僅保留 `x1e-npud`。兩欄總分的中位數為 **20,848 → 22,610 (+8.45%)**，三次協同得分均超過歷史單次 22,418。這裡只比較開關效果，沒有測量 `main` 與本分支的差異。

| 組 | 純 GPU | NPU 協同 | 提升 | 協同組運算圖執行次數 | 人臉追蹤熱態 ms | 超解析度熱態 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 20,848 | 22,788 | +9.31% | 1179 | 26.17 → 23.27 | 25.63 → 9.36 |
| 2 | 20,865 | 22,610 | +8.36% | 1179 | 26.31 → 23.65 | 25.70 → 9.36 |
| 3 | 20,779 | 22,561 | +8.58% | 1179 | 25.82 → 23.28 | 25.72 → 9.32 |

兩項耗時均為同一協同程序選路時的 GPU → NPU 取樣。三次均通過精度驗證並選擇 NPU。背景模糊三次均未通過驗證，恢復 GPU 輸出。純 GPU 組運算圖執行增量均為 0。[六次記錄](../measurements/npu-5ccaedf/metal.csv)中 `invErr`、npud 呼叫錯誤與 GPU 重設均無新增。核心 `invTo` 在純 GPU 組也持續增加，不能據此宣稱零逾時。每 10 秒取樣一次 TSENS，首輪開始後才開始取樣，最高讀數 68.0 °C。六次命令列均回報上傳成功，但只傳回編號 0，未取得可核實的公開成績頁。

### 畫素驗證與回退

**實測**　M1 Max 參考機執行 macOS 27.2.1。舊測試在預設設定下為 18/21。逐位元組比較 Yoga 上的原版與候選外掛，以及候選外掛關閉與開啟 NPU 的輸出，21 項均一致。第 17 項的 8,192 個差異畫素全部位於未初始化的右半張紋理。測試現已先寫入已知底色，保持容差 2。

修正後，預設取樣和本機圖示為 **19/21**。第 4 項有 236 個邊緣畫素不同，保留 4× MSAA 後通過。第 13 項有 195 個畫素在送入 Metal 前就不同，最大通道差為 22。兩部機器均逐位元組還原了各自的圖示輸入。只改變其中一個條件均為 20/21，同時保留 4× MSAA 並重播同一份圖示輸入後為 **21/21**。四種條件下開關 NPU 均為零畫素差。上述跑分使用預設設定，僅作為效能對照。

本機原先已有自訂服務。測試後恢復原外掛、執行階段程式庫、服務、快取與代理伺服器設定，9 個檔案的 SHA-256 均與備份記錄一致，兩張圖的辨識結果再次通過驗證。第 6 節的 Apple 服務恢復步驟只適用於原先啟用了這些服務的機器。

## 1. Linux 編譯與離線驗證

按[安裝指南](install.md)第 6.1、7 節使用本分支的 `26C60` 核心與驅動。先備份 ESP 和 GPT，只用一次性 BootNext，保留 Windows 和 Linux 回退項。不要寫韌體分割槽。預設 `legacy` 缺少此驅動。以下命令只生成本地檔案。需要帶 Hexagon 後端的 Clang、LLD、LLVM 工具、C++17、ASan、UBSan 和支援 v73 的 QEMU。

```bash
git rev-parse HEAD
bash tools/cdsp-npu/build.sh
llvm-readelf -lW build/cdsp-npu/libx1e_npu_skel.so
sha256sum build/cdsp-npu/libx1e_npu_skel.so
bash tools/cdsp-npu/tests/run-host.sh
bash tools/cdsp-npu/tests/run-dwconv3-qemu.sh
```

本次 Linux 實測使用 Clang 23.1.7、QEMU 11.1.3。兩個 LOAD 段不重疊，模組 SHA-256 為 `5cd0c4ecb362420888a0d9aed492438cb92965db72056d55cfa6227b4d1c56fe`。CDSP 主機測試、30 項輸出比對和 103 項卷積測試通過。其他工具鏈的摘要可能不同。模擬器無法驗證硬體時序或 macOS 權限。

## 2. 在 Apple 晶片 Mac 上編譯和簽署

使用 Xcode 和 macOS 27 SDK。建置指令碼對 arm64 元件做本地臨時簽署，用 [entitlements](../../tools/cdsp-npu/ane_system/x1e-aned.entitlements) 簽署 `x1e-aned`。只用於專案開發環境。簽署校驗成功並不表示系統允許私有權限。若系統拒絕，請停止並按第 6 節回退。

```bash
bash tools/cdsp-npu/build.sh
cd build/cdsp-npu
for f in libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text; do
  codesign --verify --strict "$f" || exit 1
done
codesign -d --entitlements - --xml x1e-aned
otool -L x1e-npud
shasum -a 256 libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text
cd ../..
```

檢查 `com.apple.ane.iokit-user-access` 為真，庫路徑為 `/usr/local/lib/libcdsprpc.dylib`。將這五個檔案和 Linux 編譯的 `libx1e_npu_skel.so` 放進 Yoga 的 macOS 倉庫 `build/cdsp-npu/`，保留可執行權限並核對摘要。核心、執行階段程式庫、服務、DSP 模組和 Metal 外掛程式要成套使用。

## 3. 在 Yoga 的 macOS 啟動 CDSP

交接後，CDSP 釋放暫時的 CX 和 NSP 要求。VPU33 和顯示控制器共用 APPS 的 `mxc.lvl` 要求，因此保留該要求。驗證視訊加速時，在 CDSP 啟動前後分別對同一段影片編碼和解碼，確認兩次 `sysctl -n debug.x1e_vpu_status` 中的硬體影格計數都在增加。新工作階段開啟失敗時，VPU 仍可能顯示就緒。

**首次安裝**　依下方前景流程操作，保留可用的復原核心。若這台 Yoga 已有自動啟動工作，請先閱讀[升級說明](#boot-guard)，不要同時執行兩套服務。

僅使用本機 83ED 配套韌體。把 `qccdsp8380.mbn`、`cdsp_dtbs.elf` 和完整 `dsp/` 目錄（含 `fastrpc_shell_unsigned_3` 和依賴庫）從自己的驅動程式套件複製到下列目錄。不要混用通用韌體或上傳這些檔案。備份系統和原有服務配置。舊版使用者先按原版流程回退，確認沒有自動啟動的 npud 或 aned，兩個 Apple 服務原本均啟用。

```bash
fw=/private/var/firmware/qcom/x1e80100/LENOVO/83ED
ls -l "$fw/qccdsp8380.mbn" "$fw/cdsp_dtbs.elf" "$fw/dsp/fastrpc_shell_unsigned_3"
sw_vers -buildVersion
sysctl debug.x1e_cdsp_pas debug.x1e_cdsp_fw debug.x1e_cdsp_stats
sudo bash tools/cdsp-npu/runtime.sh install
```

[部署指令碼](../../tools/cdsp-npu/runtime.sh)備份六個目標檔案至 `/private/var/db/x1e-npu-runtime.previous`，安裝兩份相同的 DSP 模組、RPC 庫、兩個服務程式和統計工具。以下命令用於新啟動且 PAS 為 0 的機器。若已是 11，先核對韌體模式為 1 並跳過前兩條。其他階段停下檢查 `debug.x1e_cdsp_pas_status`，不要迴圈重試。

```bash
sudo sysctl debug.x1e_cdsp_fw=1
sudo sysctl debug.x1e_cdsp_pas=2
sysctl debug.x1e_cdsp_pas_status debug.x1e_cdsp_stats
```

等待 `stage=11 glinkUp=1`、`rootPdStage=5` 和 `activeNpu=0`。在終端機 A 啟用本輪 IRQ 和硬體一致性最佳化並啟動唯一的前臺服務。只在本機型測試這兩個開關。保持終端開啟，直至完成回退。

```bash
sudo sysctl debug.x1e_cdsp_irq=1
sudo sysctl debug.x1e_cdsp_coherent=1
sudo /usr/local/bin/x1e-npud
```

在終端機 B 執行 `/usr/local/bin/x1e-ane-stat`，確認 `online`、`hmx=1`、`vtcm=8192KB`。此分支把通訊端移到 `/var/run/x1e-npud.sock`，權限為 `root:admin 0660`。僅在隔離測試機執行。若模組載入失敗，核對兩份模組摘要、DSP 依賴庫和 `miss` 欄位。不要反覆啟動服務，UserPD 槽位有限。

## 4. 原況文字對照

使用 Python 3 和圖形介面的登入工作階段。首次在對照環境生成一次樣張和參考文字，人工核對後保留這兩個檔案。後續使用完全相同的輸入和參考文字，避免重複生成。也可換成自己有權使用的圖片。參考文字和日誌留在本機。

```bash
b=build/cdsp-npu
"$b/live-text" --sample "$b/sample.png"
"$b/live-text" "$b/sample.png" 1 "$b/reference.txt"
cat "$b/reference.txt"
```

接下來的安裝會停用系統 `com.apple.aned` 和 `com.apple.aneuserd`，由 `com.x1e.aned` 接管。該更改跨重啟生效，前臺 npud 不會自動啟動。**重啟或關閉終端機 A 之前先回退 ANE 服務。** 只測 Metal 時可跳過本節。

```bash
bash tools/cdsp-npu/ane_system/install-aned.sh
sudo launchctl print system/com.x1e.aned | grep 'state = running'
/usr/local/bin/x1e-ane-stat
python3 tools/cdsp-npu/tests/measure.py live build/cdsp-npu/sample.png build/cdsp-npu/reference.txt
sudo tail -20 /var/db/x1e-ane/gate_status.tsv
/usr/local/bin/x1e-ane-stat
```

首次執行時 CPU 與 NPU 對照，符合精度條件的模型才會進入 `PROMOTED_NPU`。檢查檢測和識別所用寬度的記錄，以及 `x1e-aned` 呼叫和 `exec_graph` 增量。`DEMOTED_CPU` 表示回退。僅有計數增長不能證明所有模型都使用了 NPU。若服務退出，檢視 `/var/log/x1e-aned.log` 並回退。

每組預熱 3 次、計時 30 次，再開 5 個獨立程序各測一次。分別報告兩個中位數，新程序不等於清空系統快取。辨識結果逐位元組不同、無文字、服務重啟或呼叫錯誤均判失敗。K1B 的對照需要儲存的 K1 建置。只有當前建置時，可分別關閉和開啟上述兩個 sysctl 做核心對照，記錄為 IRQ 與一致性實驗。

**切換服務後沒有文字**　實測前兩次呼叫傳回 `No text`，日誌中出現 XPC 4099。先確認 npud 和 `com.x1e.aned` 均正常，停止本輪計時。在目前的圖形工作階段重新啟動媒體分析服務會中斷進行中的分析。等其他工作結束後執行以下命令。重新核對參考文字，仍失敗則回退。此次恢復後第一次驗證耗時 6.57 秒，未計入正式樣本。

```bash
sudo launchctl kickstart -kp "gui/$(id -u)/com.apple.mediaanalysisd"
sleep 3
build/cdsp-npu/live-text build/cdsp-npu/sample.png 1 build/cdsp-npu/reference.txt
```

## 5. Metal 協同和效能驗證

先按第 6 節第一步恢復 Apple 服務，關閉其他 NPU 客戶端。按[安裝指南](install.md)第 8 節準備好 Mac 建置機的 SSH 別名、Xcode、Rust nightly 和 Mesa 工具鏈。下列命令在 Linux 維護機執行，替換兩個 SSH 目標。安裝前保留可用的舊外掛程式和安全啟動項，記下指令碼輸出的備份路徑。

```bash
export MAC_HOST=mac-builder
bash tools/stage4-native-metal/prepare-sources-on-mac.sh
bash tools/stage4-native-metal/build-bundle-on-mac.sh
TARGET=user@yoga.local bash tools/macos/install-native-metal.sh
```

安裝指令碼會簽署並校驗外掛程式。用新程序確認外掛程式已載入。若需重啟，先完成第 6 節的服務回退，再用一次性啟動項進入原生 GPU 桌面，重複第 3 節的初始化，已安裝的執行階段程式庫無需重複安裝。

先在參考 Mac 和 Yoga 上分別編譯畫素測試。參考 Mac 僅執行第一條測試，將輸出目錄複製到 Yoga 的相同位置。Yoga 執行迴圈，每輪都用新目錄。

第 13 項將送入 Metal 之前的 16 張系統圖示存到 `13-icon-input.bgra`。下例讓兩部機器使用同一份輸入。第 17 項先清除紋理，再檢查左半邊更新後右半邊是否保留原值。重新產生參考圖，保留原始容差 2。不要提交圖示或測試圖片。`[ok]` 只表示測試走到輸出步驟，請以比較器結果為準。

```bash
clang -O2 -fobjc-arc tools/stage4-native-metal/probes/pixel_regression.m \
  -framework Foundation -framework AppKit -framework CoreImage -framework QuartzCore \
  -framework Metal -framework IOSurface -framework CoreGraphics -o build/cdsp-npu/pixels
# Mac
build/cdsp-npu/pixels build/pixels-ref
# Yoga
test "$(find build/pixels-ref -name '*.rgba8' | wc -l)" -eq 21 || exit 1
for mode in 0 1; do
  NATIVE_METAL_SINGLE_SAMPLE=0 NM_V2_NPU_OFFLOAD=$mode X1E_NPU_DAEMON=1 \
    build/cdsp-npu/pixels "build/pixels-$mode" build/pixels-ref/13-icon-input.bgra || exit 1
  python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-ref "build/pixels-$mode" || exit 1
done
python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-0 build/pixels-1 0
```

上述 `NATIVE_METAL_SINGLE_SAMPLE=0` 只對畫素測試程序生效，保留 4× MSAA。另用新目錄移除該設定和圖示檔案參數，可測試預設取樣與本機圖示。記錄兩種結果。跑分時維持外掛的預設取樣設定，勿沿用畫素測試的環境變數。

確認兩組均為 21/21，再按[基準規範](benchmarks.md)接電、保持電量超過 80%、90 Hz、靜置 5 分鐘。使用同版本 Geekbench 7.1，確認允許其聯網提交成績。用實際的 arm64 執行檔路徑。指令碼會交替測三對，保留每次輸出並計算中位數。每次指定新的日誌目錄。

原始日誌可能含有私密認領連結，僅保留在本機。若顯示 `uploaded, no public result ID`，請註明無法核實公開頁面，不要分享編號為 0 的連結。

```bash
unset NATIVE_METAL_SINGLE_SAMPLE
gb='/Applications/Geekbench 7.app/Contents/Resources/geekbench_aarch64'
sysctl debug.x1e_cdsp_stats debug.x1e_tsens_max_mc
ioreg -lw0 | grep '"X1EGpuResets"'
python3 tools/cdsp-npu/tests/measure.py metal "$gb" build/metal-ab
grep -hE 'VERIFY GRAPH|ROUTE GRAPH|GPU Score' build/metal-ab/*.log
sysctl debug.x1e_cdsp_stats debug.x1e_tsens_max_mc
ioreg -lw0 | grep '"X1EGpuResets"'
```

`NM_V2_NPU_OFFLOAD` 預設為 0。指令碼只對測試程序切換 0/1，啟用統計和首幀 DualCheck。同一張圖應先出現 `VERIFY ... PASS` 再出現 `ROUTE ... -> NPU`。預設要求熱態 NPU 耗時不超過 GPU 的 95%。校驗失敗或提速不足時回到 GPU，曾觀察到背景虛化回退。指令碼拒絕無有效路由或對照組出現圖呼叫的結果。核對 `invErr` 和 GPU 重置沒有增加，記錄原始成績、連結和溫度。單項耗時、總分和純 GPU 成績分開報告。

## 6. 按相反順序回退

1. 停止測試。若切換過 ANE，在終端機 B 執行下面的命令。確認兩個 Apple 服務已重新啟用且 `com.x1e.aned` 不再載入。若安裝中斷也應檢查。保留原始配置備份。

```bash
bash tools/cdsp-npu/ane_system/rollback-aned.sh
sudo launchctl print-disabled system | grep -E 'apple.ane|x1e.aned'
```

2. 退出使用實驗外掛程式的程序。若換過外掛程式，在 Yoga 上把 `bak` 替換為本次安裝時列印的完整備份路徑。先驗證備份，然後保留實驗版並恢復舊版。如果原先沒有外掛程式，使用安全啟動項並僅移走本次新增的外掛程式。

```bash
dst=/Library/GPUBundles/NativeAdrenoMetalV2.bundle
bak="/Library/GPUBundles/.NativeAdrenoMetalV2.bundle.bak-YYYYMMDD-HHMMSS"
sudo codesign --verify --strict "$bak" &&
  sudo mv "$dst" "$dst.test-$(date +%s)" &&
  sudo mv "$bak" "$dst" &&
  sudo touch /Library/GPUBundles/NativeAdrenoMetal.publish
```

3. 在終端機 A 按 Ctrl+C。確認 npud 已退出、`activeNpu=0`，然後恢復初始開關（下例為預設值）和執行階段程式庫。指令碼只移除原先不存在的目標檔案，並保留帶時間戳的備份。若無法進入桌面，使用已備份的正常系統或安全啟動項恢復。重新啟動以清除本輪 CDSP 狀態，按安裝指南迴退核心，保持 BootOrder 不變。

```bash
sysctl debug.x1e_cdsp_stats
sudo sysctl debug.x1e_cdsp_irq=0
sudo sysctl debug.x1e_cdsp_coherent=0
sudo bash tools/cdsp-npu/runtime.sh restore
```

<a id="autostart"></a>

## 開機自動啟動

先依第 3 節用 `runtime.sh install` 裝好執行庫，不要做第 4 節的持久切換。做過的先執行 `rollback-aned.sh`。然後執行：

```bash
sudo bash tools/cdsp-npu/autostart/autostart.sh install
sudo bash tools/cdsp-npu/autostart/autostart.sh start    # 立即啟動，也可等下次登入
bash tools/cdsp-npu/autostart/autostart.sh status        # 需要 admin 使用者，或加 sudo
```

[啟動指令碼](../../tools/cdsp-npu/autostart/session.sh)等使用者登入後，呼叫 `boot.sh` 完成等待和唯一一次 PAS 初始化，再依序啟動 `x1e-npud`、確認 HMX 在線、切換兩個 Apple 服務。切換只對本次開機有效，不寫 launchd 的持久停用記錄，也不留鎖檔。任何一步失敗都會還原 Apple 服務。核心沒有 CDSP 驅動程式、系統不是 26C* 時，指令碼直接結束，不做任何變更。

同一台機器有多個啟動項，只想在 EL2 下啟動 NPU 時，用 `install --el2-only`。日誌在 `/var/log/x1e-npu.log`。`stop` 結束本次開機的 NPU 服務並還原 Apple 服務，`restore` 先停止再刪除安裝的檔案。更新執行庫前先執行 `restore`，裝好後再 `install`。實測機型為 83ED，26C60，EL2 核心，登入後約 1 分半鐘可用。EL1 尚未實測。

<a id="boot-guard"></a>

## 既有自動啟動工作的升級與復原

僅適用於已在 Yoga 83ED、26C60 上執行配套 NPU 服務、具備 VPU 驅動程式的機器。檢查 `org.x1e.cdsp-npu` 使用 `x1e-cdsp-npu-boot.sh` 且僅在載入時執行一次，`com.x1e.npud` 使用 `x1e-npud-launch.sh`。保留原開機項目及備用核心。此步驟獨立於第 3 節的前景流程。

執行 `sudo bash tools/cdsp-npu/manage-boot.sh install`。它將原指令碼備份到 `/private/var/db/x1e-cdsp-boot.previous` 並替換兩個啟動指令碼，保留原 plist 與服務啟用狀態。變更下次啟動生效。復原用 `sudo bash tools/cdsp-npu/manage-boot.sh restore`。實機已驗證安裝、拒絕重複安裝、依摘要復原和再次安裝。

核對 `sysctl debug.x1e_vpu_status debug.x1e_cdsp_stats` 和 `/usr/local/bin/x1e-ane-stat`。啟動指令碼先等 60 秒，再等 WindowServer 和 VPU（`st=20 err=0`、`sysErr=0`）至多 90 秒，3 秒後複查。僅從 PAS 0 發起一次初始化。`npud` 等到韌體模式 1、`stage=11 glinkUp=1`、`rootPdStage=5`、IRQ 和一致性均啟用後才啟動。若 VPU 未初始化或檢查逾時，NPU 會保持無法使用。檢查服務記錄並復原，避免重複觸發 PAS。
