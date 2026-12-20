# 照片的選用 XR 相容模式

[简体中文](README.md) · [English](README.en.md)

[問題 #5](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/5) 記錄了內建顯示器使用 Color LCD 時，照片在設定 CAMetalLayer 延伸格式時結束的現象。本選項預設關閉，測試環境為 Yoga 83ED、Adreno X1-85 及 26C60 核心建置版本。使用不同核心與使用者空間組合時，請先核對 `sysctl -n kern.osversion`。

## 建置與還原

依照[安裝文件](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/main/docs/zh-TW/install.md)準備 NativeMetal 與 Mesa。在儲存庫根目錄建置，建置前將 `MAC_HOST` 設為你的 Mac。兩次建置會寫入相同位置，請先另存可用的外掛程式。

```bash
X1E_PHOTOS_XR=1 tools/stage4-native-metal/build-bundle-on-mac.sh
```

`X1E_PHOTOS_XR` 和 `X1E_PHOTOS_XR_TRACE` 預設皆為 `0`，只在建置時生效。上方指令會產生關閉 TRACE 的 XR 版。診斷時在同一指令前加上 `X1E_PHOTOS_XR_TRACE=1`，恢復正式版時重新建置。外掛程式不會從執行環境、偏好設定或標記檔讀取這兩個開關。

建置腳本只對產生的 Objective-C++ 前端套用修補程式，無法比對固定的 v59 輸入時會停止。安裝前另存目前的外掛程式並記錄摘要，替換後驗證簽章。儲存工作後重新啟動圖形工作階段，確認照片和 WindowServer 都載入了新套件。還原時取回先前的備份，或用 `X1E_PHOTOS_XR=0` 重新建置並安裝，再次驗證簽章並重新啟動圖形工作階段。

## 適用範圍

只有系統照片和 WindowServer 可查詢新增的 XR 能力。照片透過 FP16 中間紋理寫回 552–555 格式。WindowServer 可自行測試本機 XR 紋理。對於外部共用的 XR 圖面，外掛程式核對格式、配置、寫入世代與種子後僅允許讀取。圖面標記用於一致性檢查，不提供身分驗證。

83ED 是測試機型。執行時檢查系統建置版本、應用程式身分與 X1-85 晶片，不依照虛擬機回報的 Mac 機型判定主機板。照片的 Metal 著色器在圖庫出現前就可能編譯，因此此裝置在照片程序中使用 Tier 2 引數緩衝區編譯選項，不對 OpenCL 或其他應用程式啟用。只有在不帶函式常數的 Core Image 名稱查詢未命中時，才嘗試從原始程式庫恢復同名函式。

### 兩種 554 寫回路徑

- **Core Animation 的零平面圖面**　[匯入檢查](Policy.hpp)要求照片從 QuartzCore 匯入線性 `w30r` IOSurface，`IOSurfaceGetPlaneCount` 傳回 0。紋理須為 `BGR10_XR`（554）、`Managed`、僅 `RenderTarget`，二維、單取樣、單層、單級 mipmap，深度為 1。尺寸須與圖面一致，[配置檢查](Receipt.hpp)還會核對圖面 ID、每像素 4 位元組、列跨度和配置大小。外掛程式自行建立的紋理不會觸發此路徑。
- **單平面圖面**　`&w3r` 的寫入由 [Ticket](Ticket.hpp) 管理。若上一筆 Store 仍在佇列中，主執行緒與提交執行緒會直接拒絕重複使用整個圖面的請求，其他執行緒最多等待 350 毫秒。異常中斷的寫入會在釋放預留前隔離。零平面路徑不使用這套票據。

資格隨每次紋理匯入記錄，同批寫入者合併後必須全部來自合格的 Core Animation 匯入。混合寫入或 CPU 寫入不觸發切層。命令緩衝區尾端的零平面 554 寫入要走[同步提交路徑](frontend.patch)，必須只寫 FP16 副本，且不能帶有直接存取權杖。正常提交時，先等待 GPU 柵欄、寫回並發布線性收據，再發出 Scheduled 通知。只有收據複核通過且種子與本次寫回一致，才會在釋放預留後要求[圖庫比對](Gallery.hpp)。這沿用了單平面路徑的圖層檢查，也保留了 WindowServer 的唯讀限制。

在小端序 ARM64 上，[NEON 轉換](Packing.hpp)以每組 8 像素處理上述線性圖面的解包和打包。解包支援起始位址為奇數的列，打包時來源列的起始位址須為偶數。未滿一組的尾端和不符合對齊條件的列採用純量轉換。單平面 554 的合格用戶端寫回仍使用 NEON 打包。每個 XR 中間圖面上限 128 MiB，每個命令緩衝區累計最多保留 128 MiB 的 XR 複製暫存。

### 圖層與 HDR

主執行緒在內建顯示器的視窗中檢查同裝置、同尺寸、唯一可見的 554 圖層，要求其不透明、使用 Display P3、開啟 `framebufferOnly` 且尚未要求 EDR。比對成功後將圖層切換至 `RGBA16Float` 並關閉 `framebufferOnly`。重新繫結限於同一視窗。舊圖層仍可見或目標不明確時不切換。關閉完整 HDR 會撤回外掛程式自己的 EDR 請求，重新開啟時會再次檢查視窗、顯示器與圖層的唯一性。外掛程式不寫入使用者偏好，不改變顯示器色彩描述檔。

關閉視窗會清除圖庫狀態。調整大小後須由原圖層確認新尺寸，或經新的有效寫回重新比對。定時檢查仍會核對前景狀態、顯示器、可見性與偏好，已接管且穩定的圖層不重複掃描整棵圖層樹。

從側邊欄返回圖庫時，視窗更新或相符的 FP16 繪製可以提前觸發檢查。只有主執行緒能重新確認圖層歸屬並恢復高光。重複通知會合併，過期回呼會失效。若同尺寸圖層已移除，外掛會提前嘗試綁定新圖層，原有定時重試仍保留。

## 驗證

在安裝 macOS 27 SDK 的 Apple 晶片 Mac 上從儲存庫根目錄執行 `bash tools/stage4-native-metal/photos/test.sh`，無需安裝外掛程式。ASan 和 UBSan 測試涵蓋並行能力查詢、寫回取消、圖層替換、兩種 IOSurface 收據、零平面匯入條件及像素轉換。554 解包測試逐位元組比對純量參考結果，涵蓋全部 1024 個碼值、不同對齊與列填補、尾端以及 2400×1398 圖面。

TRACE 在每個程序內依原因計數，每個原因每秒最多輸出一筆事件。照片關閉受觀察的圖庫視窗或正常結束時，若有新事件則輸出累計摘要。可在目標機限定時間與子系統查看記錄。

```bash
log show --last 3m --style compact --predicate 'subsystem == "com.x1e.photos-xr"'
```

**實測**　在 26C60 上，原路徑成功發布了零平面收據，卻未觸發圖庫比對。只調整通知順序後格狀檢視仍空白。增加比對觸發後，在有月、年代表圖的暫用圖庫中，螢幕共享可見所有照片、月和年的縮圖。轉換測試通過，實機 TRACE 可見 `ca-linear` → `publish-linear` → `match1` → `set-ok` → `gallery-pass`。TRACE 回歸與正式版回歸各完成 3 次冷啟動和 30 次圖庫往返。

**推論範圍**　結果支持缺少圖層比對觸發是這次空白的原因。尚未證實 WindowServer 拒絕匯入。實體螢幕表現和 HDR 色準仍需另外確認。

實機請比較預設版和啟用版的 Color LCD 啟動、縮圖、反覆切換側邊欄、單張檢視、編輯與返回、在同一視窗關閉再開啟完整 HDR 及點擊反應。維持相同核心、縮放、亮度與偏好。獨立的 `layer_formats.m` 程序不具備照片的身分，無法單獨驗證本路徑。效能和像素回歸依[基準規範](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/main/docs/zh-TW/benchmarks.md)測量。
