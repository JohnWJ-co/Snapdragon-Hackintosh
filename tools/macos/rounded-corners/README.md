# X1ERoundedCorners（圆角屏幕）

[繁體中文](README.zh-TW.md) · [English](README.en.md)

在 Yoga Slim 7x 的 OLED 屏幕上，用四个纯黑圆角遮罩模拟真 Mac 的圆角屏幕。纯黑在 OLED 上不发光；不改 ADT、内核或任何系统文件，退出即恢复直角。

## 功能

- 菜单栏图标，点击可「开启/关闭圆角屏幕」（默认开启）。
- 圆角大小：小 12 pt / 中 16 pt（默认）/ 大 20 pt。
- 开机自动启动（写入 `~/Library/LaunchAgents/com.x1e.roundedcorners.plist`，可在菜单关闭）。
- 遮罩覆盖所有空间和全屏应用，鼠标点击穿透，不影响操作。
- 截屏/录屏不包含遮罩（`sharingType = .none`），和真 Mac 只在物理屏幕裁角一致。
- 分辨率或多屏变化时自动贴合；退出 App 后遮罩消失。

偏好保存在 `defaults` 域 `com.x1e.roundedcorners`。

## 构建

在 macOS 终端执行：

```bash
bash tools/macos/rounded-corners/build.sh
```

产物：`build/rounded-corners/X1ERoundedCorners.app`（arm64，adhoc 签名）。

## 安装

```bash
bash tools/macos/rounded-corners/install.sh              # 安装到 /Applications
bash tools/macos/rounded-corners/install.sh --launch     # 安装并启动
```

## 卸载

在菜单里选「退出」，关闭「开机自动启动」，然后删除 App 和偏好：

```bash
rm -rf /Applications/X1ERoundedCorners.app
defaults delete com.x1e.roundedcorners
```

如仍残留 `~/Library/LaunchAgents/com.x1e.roundedcorners.plist`，一并删除。
