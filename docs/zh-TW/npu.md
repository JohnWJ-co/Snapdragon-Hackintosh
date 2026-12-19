# 在 Yoga 上複測 Hexagon NPU

[简体中文](../zh-CN/npu.md) · **繁體中文** · [English](../en/npu.md)

適用範圍為 Yoga Slim 7x 83ED、32 GB、macOS 27.3 (26C60)。先建立可回退的 [macOS 環境](install.md)。在備用機上使用受信任的管理員賬戶。以下為依據原始碼整理的實驗流程，整套公開版本仍需實機複測。除特別說明，命令從同一提交的倉庫根目錄執行，遇錯即停。

## 實測基線和限制

[12 月 18 日實測](benchmarks.md#dec18) 來自多次建置。記錄每次的提交、工具鏈、韌體版本、模組摘要和輸入，避免把不同建置的峰值拼成一次結果。

| 負載 | 實測對照 → 實驗 | 如何解讀 |
| --- | --- | --- |
| 中英文原況文字 | 832.50 → 630.00 ms | K1 → K1B，熱態中位數。兩邊已啟用 IRQ 和硬體一致性，包含 CPU 和 NPU 的端到端耗時 |
| Geekbench 7.1 Metal | 20,931 → 22,418（+7.10%） | 早期 16 MiB 外部緩衝區上限版本，一對聯網成績 |
| Geekbench 7.1 Metal | 20,733 → 22,402（+8.05%） | 動態選路版本，一對聯網成績。超解析度熱態 25.75 → 10.41 ms |
| 人臉跟蹤 | 約 21.6 ms | 後續 VTCM 分塊版本的 DSP 耗時。含傳輸的熱態最好約 23.1 ms，仍可能選擇 GPU |

此分支使用後續動態選路和分塊程式碼。K1B 當時使用摘要以 `207d7d97` 開頭的 DSP 模組，原始圖片未隨倉庫分發。下面能複測方法和正確性，無法保證相同分數。純 GPU 最高分 20,999 屬於另一輪測試。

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
codesign -d --entitlements :- x1e-aned
otool -L x1e-npud
shasum -a 256 libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text
cd ../..
```

檢查 `com.apple.ane.iokit-user-access` 為真，庫路徑為 `/usr/local/lib/libcdsprpc.dylib`。將這五個檔案和 Linux 編譯的 `libx1e_npu_skel.so` 放進 Yoga 的 macOS 倉庫 `build/cdsp-npu/`，保留可執行權限並核對摘要。核心、執行階段程式庫、服務、DSP 模組和 Metal 外掛程式要成套使用。

## 3. 在 Yoga 的 macOS 啟動 CDSP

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

```bash
clang -O2 -fobjc-arc tools/stage4-native-metal/probes/pixel_regression.m \
  -framework Foundation -framework AppKit -framework CoreImage -framework QuartzCore \
  -framework Metal -framework IOSurface -framework CoreGraphics -o build/cdsp-npu/pixels
# Mac
build/cdsp-npu/pixels build/pixels-ref
# Yoga
test "$(find build/pixels-ref -name '*.rgba8' | wc -l)" -eq 21 || exit 1
for mode in 0 1; do
  NM_V2_NPU_OFFLOAD=$mode build/cdsp-npu/pixels "build/pixels-$mode" || exit 1
  python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-ref "build/pixels-$mode" || exit 1
done
```

確認兩組均為 21/21，再按[基準規範](benchmarks.md)接電、保持電量超過 80%、90 Hz、靜置 5 分鐘。使用同版本 Geekbench 7.1，確認允許其聯網提交成績。用實際的 arm64 執行檔路徑。指令碼會交替測三對，保留每次輸出並計算中位數。每次指定新的日誌目錄。

```bash
gb='/Applications/Geekbench 7.app/Contents/Resources/geekbench_aarch64'
python3 tools/cdsp-npu/tests/measure.py metal "$gb" build/metal-ab
grep -hE 'VERIFY GRAPH|ROUTE GRAPH|GPU Score' build/metal-ab/*.log
sysctl debug.x1e_cdsp_stats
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
