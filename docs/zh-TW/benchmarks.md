# 跑分與最佳化

[简体中文](../zh-CN/benchmarks.md) · **繁體中文** · [English](../en/benchmarks.md)

本頁記錄目前的效能水準、主要最佳化帶來的提升，以及**統一的測試方法**。提交 PR 時必須依此方法量測，並附上前後對比（見 [CONTRIBUTING.zh-TW.md](../../CONTRIBUTING.zh-TW.md)）。

## 主線歷史最高成績（截至 2026-12-18，macOS 27.3 26C60）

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
- **相機**。實景 10 秒擷取 294 格。CMIO 延伸功能在 Photo Booth 和 FaceTime 中持續輸出影像，5.52k 在 Photo Booth 兩次撥動開關，關閉時感測器斷電、指示燈熄滅並輸出黑畫面，開啟後恢復。通話與畫質待驗。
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

### 正確性

改動涉及 GPU 或顯示時，必須同時執行 `tools/stage4-native-metal/probes/pixel_regression.m`，結果須為 21/21 通過。只提升跑分卻破壞繪製正確性的 PR 不會被接受。
