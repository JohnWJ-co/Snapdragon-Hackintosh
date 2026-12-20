# X1ERoundedCorners（圓角螢幕）

[简体中文](README.md) · [English](README.en.md)

在 Yoga Slim 7x 的 OLED 螢幕上，用四個純黑圓角遮罩模擬真 Mac 的圓角螢幕。純黑在 OLED 上不發光；不改 ADT、核心或任何系統檔案，結束 App 即恢復直角。

## 功能

- 選單列圖示，點擊可「開啟/關閉圓角螢幕」（預設開啟）。
- 圓角大小：小 12 pt / 中 16 pt（預設）/ 大 20 pt。
- 開機自動啟動（寫入 `~/Library/LaunchAgents/com.x1e.roundedcorners.plist`，可在選單關閉）。
- 遮罩覆蓋所有空間和全螢幕 App，滑鼠點擊穿透，不影響操作。
- 截圖/錄影不包含遮罩（`sharingType = .none`），和真 Mac 只在實體螢幕裁角一致。
- 解析度或多螢幕變化時自動貼合；結束 App 後遮罩消失。

偏好儲存在 `defaults` 網域 `com.x1e.roundedcorners`。

## 建置

在 macOS 終端機執行：

```bash
bash tools/macos/rounded-corners/build.sh
```

產物：`build/rounded-corners/X1ERoundedCorners.app`（arm64，adhoc 簽章）。

## 安裝

```bash
bash tools/macos/rounded-corners/install.sh              # 安裝到 /Applications
bash tools/macos/rounded-corners/install.sh --launch     # 安裝並啟動
```

## 解除安裝

在選單裡選「結束」，關閉「開機自動啟動」，然後刪除 App 和偏好：

```bash
rm -rf /Applications/X1ERoundedCorners.app
defaults delete com.x1e.roundedcorners
```

如仍殘留 `~/Library/LaunchAgents/com.x1e.roundedcorners.plist`，一併刪除。
