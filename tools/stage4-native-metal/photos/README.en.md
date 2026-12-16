# Optional XR compatibility for Photos

[简体中文](README.md) · [繁體中文](README.zh-TW.md)

[Issue #5](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/5) reports that Photos exits when setting an extended CAMetalLayer format on the built-in display with Color LCD. This option is off by default. The test platform uses the Yoga 83ED, Adreno X1-85 and kernel build 26C60. On systems with a different kernel and user space, check `sysctl -n kern.osversion` first.

## Build and rollback

Prepare NativeMetal and Mesa using the [installation guide](../../../docs/en/install.md). Set MAC_HOST to your Mac and build from the repository root. Save a separate copy of the working bundle before rebuilding because both configurations use the same output path.

```bash
X1E_PHOTOS_XR=1 tools/stage4-native-metal/build-bundle-on-mac.sh
```

The build script patches only the generated Objective-C++ frontend. It stops if the patch no longer matches the pinned v59 inputs. After normal installation, reboot so Photos and WindowServer load the same plugin. To roll back, rebuild with `X1E_PHOTOS_XR=0` and install as before, or restore the previously saved bundle. Then reboot.

## Scope

- The opt-in build adds the XR capability query only in system Photos and WindowServer. Photos uses FP16 intermediate textures to write formats 552–555. WindowServer can test its own XR textures. Importing an external shared XR surface requires matching format, layout, write generation and seed, and permits reads only. Surface metadata provides consistency checks without authenticating the sender.
- After a validated 554 store, the gallery checks the built-in display window and layer. Rebinding requires a single visible matching target in the same window. It stops if the previous layer is still visible, the target is ambiguous or its properties differ. Turning Full HDR off withdraws the plugin’s EDR request while keeping the same layer under observation. Turning it back on triggers another check of the window, display and layer uniqueness. The plugin does not write preferences or change the display color profile.
- On ARM64, eligible Photos 554 stores use NEON for groups of eight pixels and scalar conversion for the tail. Fence waits, locking, seed validation and publication keep their ordering.

83ED is the test model. Runtime checks cover the kernel build, process identity and X1-85 chip. The synthetic Mac model is not used to identify the board. The renderer can compile Metal shaders before the gallery appears, so the Photos process on that device uses the Tier 2 argument-buffer compilation option across stages. The override excludes OpenCL and other applications. Only a missing Core Image name in a lookup without function constants can trigger an exact-name fallback in the original library.

Closing the window clears the gallery state. After resizing, the original layer can confirm its new dimensions or a new validated store can trigger matching. Periodic checks still verify foreground state, display, visibility and preferences. An unchanged layer that already owns the request skips the full layer-tree scan.

A frame awaiting writeback cannot be reused. Main and submit threads reject this conflict immediately. Other threads may wait up to 350 ms. Aborted writes are quarantined before their reservations are released. Each XR intermediate surface is capped at 128 MiB. Each command buffer can retain at most 128 MiB of XR copy staging in total. Concurrent surfaces and command buffers have separate limits.

When returning to the library from the sidebar, a window update or a matching FP16 draw can trigger an earlier check. Only the main thread can revalidate layer ownership and restore EDR. Duplicate notifications coalesce and stale callbacks expire. If the previous layer has detached, the plugin tries a same-size replacement early and keeps the original timed retries.

## Validation

Run `bash tools/stage4-native-metal/photos/test.sh` from the repository root on an Apple Silicon Mac with the macOS 27 SDK. The ASan and UBSan tests cover concurrent first queries, cancelled writes, pixel conversion, repeated layer replacement and IOSurface publication without installing the plugin.

On the target, compare default and opt-in builds for Color LCD launch, thumbnails, repeated sidebar navigation, individual photos, editing and returning, toggling Full HDR off and back on in one window, and click response. Keep kernel, scaling, brightness and preferences fixed. The standalone `layer_formats.m` process does not have the Photos identity, so it cannot validate this path on its own. Follow the [benchmark protocol](../../../docs/en/benchmarks.md) for performance and pixel regression.
