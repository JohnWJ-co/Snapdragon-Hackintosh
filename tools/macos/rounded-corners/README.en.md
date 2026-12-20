# X1ERoundedCorners (Rounded Screen)

[简体中文](README.md) · [繁體中文](README.zh-TW.md)

On the Yoga Slim 7x OLED panel, four pure-black rounded corner masks reproduce the rounded screen of a real Mac. Pure black emits no light on OLED; this does not modify ADT, the kernel or any system file, and quitting the app restores square corners.

## Features

- Menu bar icon with an on/off toggle for the rounded screen (on by default).
- Corner radius presets: Small 12 pt / Medium 16 pt (default) / Large 20 pt.
- Launch at login (writes `~/Library/LaunchAgents/com.x1e.roundedcorners.plist`; can be turned off in the menu).
- Masks cover all Spaces and full-screen apps and ignore mouse events, so clicks pass through.
- Screenshots and screen recordings do not include the masks (`sharingType = .none`), matching how a real Mac only masks the physical screen.
- Rebuilds automatically when resolution or displays change; masks disappear when the app quits.

Preferences live in the `defaults` domain `com.x1e.roundedcorners`.

## Build

On macOS:

```bash
bash tools/macos/rounded-corners/build.sh
```

Output: `build/rounded-corners/X1ERoundedCorners.app` (arm64, adhoc signed).

## Install

```bash
bash tools/macos/rounded-corners/install.sh              # install to /Applications
bash tools/macos/rounded-corners/install.sh --launch     # install and launch
```

## Uninstall

Choose Quit from the menu, turn off Launch at Login, then remove the app and preferences:

```bash
rm -rf /Applications/X1ERoundedCorners.app
defaults delete com.x1e.roundedcorners
```

If `~/Library/LaunchAgents/com.x1e.roundedcorners.plist` remains, delete it as well.
