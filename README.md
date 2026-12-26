<p align="center">
  <img src="docs/assets/elite-circuit.webp" alt="Snapdragon X Elite" width="100%">
</p>

<h1 align="center">Snapdragon Hackintosh</h1>

<p align="center">
  <b>macOS 27 booting straight from UEFI on a Snapdragon X Elite laptop</b><br>
  Lenovo Yoga Slim 7x · X1E-78-100 · 12-core Oryon · Adreno X1-85 · macOS 27.3 (26C60)
</p>

<p align="center">
  <b>English</b> · <a href="README.zh-CN.md">简体中文</a> · <a href="README.zh-TW.md">繁體中文</a>
</p>

<p align="center">
  <a href="https://apple.sqlsec.com/">Website</a> ·
  <a href="docs/en/install.md">Install guide</a> ·
  <a href="docs/en/benchmarks.md">Benchmarks</a> ·
  <a href="docs/en/architecture.md">How it works</a> ·
  <a href="docs/en/bringup-pitfalls.md">Bring-up pitfalls</a> ·
  <a href="CONTRIBUTING.en.md">Contributing</a>
</p>

---

> [!WARNING]
> This is experimental software, provided as is. Installing it can leave your device unbootable or lose data, so back up first and only try it on a spare machine. This is an independent, open-source, non-profit community project with no affiliation to Apple, Qualcomm or Lenovo. It does **not** distribute any Apple system files or Qualcomm/Lenovo firmware.

## What is it

Snapdragon Hackintosh runs macOS 27 **directly on a Snapdragon X Elite laptop**, with no virtual machine and no Linux host. The boot chain is:

```
Stock Insyde UEFI → UniXNU boot menu → DarwinBoot → XNU (EL1, Gunyah at EL2) + native drivers
```

The kernel is based on Apple's open-source XNU 12377.121.6. The default `legacy` build pairs 27.2 (26B123) vma2 drivers with the 27.3 system disk. The experimental `26C60` profile uses matching 27.3 drivers. `26C60-control` uses the 27.2 drivers for comparison. See [Hardware results from December 19](docs/en/benchmarks.md#dec19) ([December 18](docs/en/benchmarks.md#dec18), [December 16](docs/en/benchmarks.md#dec16)).

## Benchmarks (Geekbench 7 best results, same Yoga Slim 7x 32 GB)

| Test | macOS 27.3 (this project) | Windows 11 (same machine) | Ratio |
| --- | ---: | ---: | ---: |
| CPU single-core | **2,219** | 2,119 | +4.7% |
| CPU multi-core | **16,025** | 14,967 | +7.1% |
| GPU Metal (pure GPU, no NPU) | **20,999** | — | ≈ 1.3× the Win11 GPU score |
| GPU Metal (Hexagon NPU-assisted, `NM_V2_NPU_OFFLOAD=1`) | **22,418** | — | +7.10% over baseline `20,931` (opt-in) |
| GPU OpenCL (pure GPU) | **15,984** | 15,910 | 100.5% |

Smoothness: dragging a frosted-glass window over the Safari start page averages **90.02 FPS**, with a 1% low of 87.58 FPS and 0% of frames over 16 ms. With Maps and Photos launching at the same time, the drag still averages **86.35 FPS**. GPU memory bandwidth is **97 GB/s** and CPU memory bandwidth is **115 GB/s** (on par with Win11). See [Benchmarks](docs/en/benchmarks.md) for the method and the optimization history.

## Hardware support

| Feature | Status | Notes |
| --- | :---: | --- |
| Oryon CPU (3 clusters, 12 cores) | ✅ | All-core SMP, per-cluster DVFS, TSENS thermal control |
| Adreno X1-85 GPU | ✅ | Native Metal desktop compositing, OpenCL compute, optional [Photos XR / Color LCD compatibility](tools/stage4-native-metal/photos/README.en.md) (`X1E_PHOTOS_XR=1`, off by default; All Photos / Months / Years thumbnails fixed) |
| Built-in 2944×1840 OLED | ✅ | 60 / 90 Hz, 9 HiDPI scales, auto-brightness, True Tone, [On-demand Dynamic Island](docs/en/install.md#dynamic-island) (optional), [lower menu bar with the island](docs/en/install.md#compact-menubar) (optional) |
| NVMe SSD / APFS | ✅ | Boots from the internal SSD, APFS read/write, LBA write whitelist |
| Keyboard / trackpad / touchscreen | ✅ | Native multi-finger gestures; touchscreen mapped to the built-in display |
| USB (xHCI) | ✅ | USB 2/3 peripherals. A USB-C dock ran at 5 Gb/s on all three ports in both plug orientations. [Details](docs/en/usb3-orientation.md) |
| Wi-Fi (WCN7850) | ✅ | WPA2 / WPA3, menu-bar network picker, auto-join at boot |
| Bluetooth | ✅ | Headphones, mice and other peripherals |
| AirDrop | ✅ | Fast two-way transfers with Macs |
| Speakers / microphone | ✅ | Four speakers, built-in mic recording |
| Battery | ✅ | Charge, cycles, health, maximum capacity and PowerLog records. The 80% charge limit returned after a cold boot |
| OV02C10 front camera | ✅ | Optional driver and CMIO extension. Photo Booth and FaceTime received frames. The shutter controls sensor power |
| [Hexagon NPU](docs/en/npu.md) | 🔧 | Live Text K1B `630 ms`, Super Resolution whole-graph offload `2.4x` faster, Face Tracking VTCM tiling `21.6 ms`, opt-in Metal offload `22,418` (`NM_V2_NPU_OFFLOAD=1`) |
| 4K video hardware acceleration | ✅ | H.264 / HEVC encode and decode, VP9 / AV1 decode |
| External display (USB-C DP) | ✅ | Extended desktop tested on all three ports at 3840×2400 60 Hz with the internal OLED at 90 Hz. **3840×2400 120 Hz** tested on the upper-left port. The 2560×1600 panel supports mirroring, extension, 60 / 120 / 144 Hz and 10 HiDPI scales. |
| Single-cable touch monitor | ✅ | One USB-C cable carries picture, touch and USB; touch mapped to the external display, up to 10 fingers (tested with a CYS 2560×1600 touch monitor) |
| Thunderbolt / USB4 | 🔧 | Optional 26C60 build. Tested all three ports with a **40 Gb/s** NVMe enclosure (PCIe Gen3 x4), hot-plug and DP handoff. A Thunderbolt 3 enclosure works on the right port. ThunderboltIP to a MacBook Pro reached **17.1 Gb/s** in a single-stream test. [Setup](docs/en/install.md#usb4) · [Measurements](docs/en/benchmarks.md#dec23) |
| Sleep and wake | ⏳ | Not yet verified |
| iPhone Mirroring / Sidecar / Handoff | ⏳ | Not yet verified |
| App Store iOS / iPadOS apps | ⏳ | Community reports download/install succeed, but launch fails with FairPlay `-42004` (not yet working, tracked in [#19](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/19)) |

✅ verified on real hardware · 🔧 in progress · ⏳ not yet verified. The table covers the Yoga Slim 7x (83ED, X1E-78-100, 32 GB). The optional `X1E_SOC=x1p-64-100-16g` profile targets the 10-core X1P-64-100. A contributor tested it with additional local fixes. [Install guide](docs/en/install.md) · [Community report #59](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/59)

## Quick start

The full walkthrough is in the **[install guide](docs/en/install.md)**. In short:

1. Keep Windows on the Yoga and install an aarch64 Linux next to it for building and deploying.
2. Back up the ESP and partition table: `sudo tools/backup-boot.sh`.
3. Free about 100 GB and create an APFS partition plus an iSC partition.
4. Use [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) to build the kernelcache and system disk from a macOS 27.3 IPSW that you download yourself, then write the disk into the new partitions.
5. Generate a **unique** serial number and disk config for your machine: `tools/gen-identity.py` and `sudo tools/detect-disk-layout.py --write`.
6. Build the bootloader and kernel: `tools/build-unixnu-efi.sh` and `tools/stage1-kc/build-kc-x1e.sh`.
7. Deploy to the ESP and arm a one-time boot: `sudo tools/deploy-esp.sh`, then reboot.

> [!IMPORTANT]
> Every machine must generate its own serial number, MLB and MAC with `tools/gen-identity.py`. Never copy someone else's `config/machine.env`, and never commit yours (`.gitignore` already excludes it).

## Repository layout

| Path | Contents |
| --- | --- |
| [patches/xnu-x1e/](patches/xnu-x1e/) | xnu-12377 kernel patches (SMP, console, PSCI, memory layout, macOS 27 compatibility, sleep, …) |
| [patches/efi/](patches/efi/) | DarwinBoot patches (8 GiB memory window, EBS diagnostics) |
| [patches/drivers/](patches/drivers/) | Upstream driver patches (16 CPUs, RTC clock, the full Ath12kWifi changes) |
| [tools/stage1-kc/](tools/stage1-kc/) | **Native kext sources** and the Kernel Collection build |
| [tools/stage1-kernel/](tools/stage1-kernel/) | XNU kernel build and Apple Device Tree (ADT) generator |
| [tools/stage4-native-metal/](tools/stage4-native-metal/) | Full patches and build scripts for the native Adreno X1-85 Metal plugin (`v59`) |
| [tools/stage5-wifi/](tools/stage5-wifi/), [tools/stage5-bt/](tools/stage5-bt/) | Wi-Fi / Bluetooth userland components |
| [tools/perf-suite/](tools/perf-suite/), [tools/frame-pacing/](tools/frame-pacing/) | Benchmark and smoothness suites (required for PRs) |
| [config/](config/) | Boot menu template and per-machine config template |
| [docs/](docs/) | Documentation in three languages |

## Contributing

PRs are welcome. **Every PR must include before/after benchmark numbers**, or it will not be merged. See [CONTRIBUTING.en.md](CONTRIBUTING.en.md).

## Credits

This project builds on the work of these communities (alphabetical): [UniXNU](https://github.com/UniXNU) (boot, DarwinBoot, driver framework), [Snapintosh](https://github.com/Snapintosh) (X2 Elite, SnapI2CHID), [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) (k27 kernel and KC toolchain), [xnulinux](https://github.com/AFK-surf/xnulinux), [lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro), [yzddmr6](https://github.com/yzddmr6), [CyberK1911](https://github.com/CyberK1911), [mccding](https://github.com/mccding), [Mesa](https://gitlab.freedesktop.org/mesa/mesa), and Apple's open-source [XNU](https://github.com/apple-oss-distributions/xnu). The full list is in [tools/fetch-refs.sh](tools/fetch-refs.sh).

## License

The project's original code is released under the [MIT License](LICENSE); see [NOTICE](NOTICE) for third-party code. Each source file is governed by the license in its header. Code adapted from third parties keeps the original copyright notice (MIT / BSD / APSL). GPL components such as Ath12k Wi-Fi are built as separate components under their original license. This repository contains no Apple, Qualcomm or Lenovo binaries.
