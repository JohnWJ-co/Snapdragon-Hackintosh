# Benchmarks and optimization

[简体中文](../zh-CN/benchmarks.md) · [繁體中文](../zh-TW/benchmarks.md) · **English**

This page records current performance, what the major optimizations gained, and the **standard test method**. Every PR must be measured this way and include before/after numbers (see [CONTRIBUTING.en.md](../../CONTRIBUTING.en.md)).

## Mainline best results (as of 2026-12-19, macOS 27.3 26C60)

Test machine: Lenovo Yoga Slim 7x 83ED, X1E-78-100, 32 GB LPDDR5X-8448, on AC power, 90 Hz.

### Geekbench 7.1

| Test | macOS (this project) | Windows 11, same machine | Linux, same machine |
| --- | ---: | ---: | ---: |
| CPU single-core | **2,219** | 2,119 | — |
| CPU multi-core | **16,025** | 14,967 | 12,404 |
| GPU Metal (pure GPU, no NPU) | **20,999** | — | — |
| GPU Metal (Hexagon NPU-assisted, `NM_V2_NPU_OFFLOAD=1`) | **22,418** | — | — |
| GPU OpenCL (pure GPU) | **15,984** | 15,910 | — |

CPU results were measured on December 12. Pure-GPU scores are individual best runs from December 14 (Metal 20,999 on 5.52f; OpenCL 15,984 on 5.52j, about 0.5% above Windows on the same laptop). The NPU-assisted Metal score (22,418) was measured on December 18 with opt-in `NM_V2_NPU_OFFLOAD=1` (**+7.10%** over the same-day `20,931` baseline; dynamic router `20,733 → 22,402`, **+8.05%**).

[**Build, deploy and benchmark the Hexagon NPU**](npu.md)

The [branch retest](npu.md#retest) used three alternating pairs on one bundle. Median GPU-only → assisted scores were **20,848 → 22,610 (+8.45%)**.

In the [single run with rebuilt kernels](npu.md#kernel-ab), the candidate scored **20,689 → 22,671 (+9.58%)** on Metal (GPU only → NPU assisted). Unexpected restarts occurred with the old startup jobs. [Delayed startup and readiness checks](npu.md#startup-retest) passed three consecutive boots. Median same-buffer dispatch time with DCVS was 1.50 → 1.45 ms across three suite runs. The underlying reset cause is unknown.

<a id="dec26"></a>

### December 26: speakers, USB-C ports and Thunderbolt 3

Yoga Slim 7x 83ED, macOS 27.3 (26C60), `X1E_USB4=1`. All values are measured.

**Speakers on battery.** The two undervoltage settings were compared on one kernel with a silent audio file, while all 12 CPU cores were kept busy.

| Undervoltage setting | Successful starts under full load | Shut-offs during playback with load pulses, two runs |
| --- | ---: | ---: |
| `0x77`, previous | 0 of 4 | 4 and 4 |
| `0x33`, current | 4 of 4 | 0 and 0 |

The lowest voltage read from the amplifiers was about 6.2 V. On AC power neither setting failed. The final driver then ran on battery from 40% to 37% with two lid-close sleeps of 158 s and 655 s. It had no failed start in 3 playbacks and no shut-off in 179 checks. A build without the supply settings had 6 shut-offs in about 5 minutes of playback. Full load below 20% charge has not been tested.

**USB-C ports.** The network adapter of a dock ran at 5 Gb/s in 11 of 11 plugs, see [USB 3 on the USB-C ports](usb3-orientation.md). A USB-C monitor showed 3840×2160 at 60 Hz on all three ports in both orientations. A direct cable to a MacBook linked at 40 Gb/s on all three ports in both orientations, with 15.5 Gb/s sent and 11.7 Gb/s received over one TCP stream.

**Thunderbolt 3.** An NVMe enclosure with a JHL7440 controller did not connect before. It now appeared in 3 of 3 plugs on the right port, with the drive at PCIe Gen3 x2. It linked at 40 Gb/s in one orientation and at 20 Gb/s in the other, cause unknown. Reads at 20 Gb/s reached 716–1082 MB/s with one thread and 824 MB/s in total with four. Writes were not tested. After a lid-close deep sleep the enclosure was back 8 s after wake.

<a id="dec25-airdrop"></a>

### December 25: AirDrop transfers

A Yoga Slim 7x (26C60) next to a MacBook, both joined to the same 5 GHz network (channel 149, 80 MHz). Boot arguments: `x1e-awdl-dp=4 x1e-awdl-dpbulk=24 x1e-awdl-cc=CN`. All times are measured.

| Test | Direction | Earlier build | This build |
| --- | --- | --- | --- |
| AirDrop | Yoga → Mac | 135 MB in 89.8 s (1.5 MB/s) | 108.7 MB in 2.2 s (about 50 MB/s) |
| AirDrop | Mac → Yoga | 135 MB in 172.8 s (0.8 MB/s) | 108.7 MB in 2.0 s (about 54 MB/s) |
| 135 MB over TCP, 3 s apart | Yoga → Mac | – | 15 of 15 completed, median 2.8 s (2.3–10.5 s) |
| 135 MB over TCP, 3 s apart | Mac → Yoga | – | 9 of 9 completed, median 4.8 s (2.6–6.2 s) |
| 135 MB over TCP, 1 s apart | Yoga → Mac | – | 4 of 4 completed, median 1.8 s (1.8–4.1 s) |

- The earlier build is from the morning of the same day. It already had the discovery changes, but not the data path changes. Each AirDrop figure is a single transfer.
- AirDrop times are the upload durations in the `sharingd` log. The TCP rows come from a test program that sends one stream over `awdl0` with a new connection each time.
- **Slowest run:** 6.4 of the 10.5 s passed before the connection was up, because a handshake packet was lost. The data itself took 4.1 s. This is not fixed.
- **Reference:** the same TCP test between an iMac and the MacBook completed three out of three, in 5.0–6.8 s.
- **Discovery:** the MacBook answered 1.4–4.5 s after the AirDrop window opened, in nine rounds on a still earlier build of that morning.
- **Effect on Wi-Fi:** `en0` lost about one second in one of nine test rounds. On the earlier builds, downloads over `en0` fell from 30–62 MB/s to about 8 MB/s while AWDL was on. This has not been measured again.
- **Firmware crashes:** a diagnostic build forced four kinds of crash. Wi-Fi came back on its own each time, after about 8–38 s.
- **Not tested with this build:** iPhone transfers, other channels, and long uptime.

<a id="release-26c60"></a>

### December 23: external display at 3840×2400 120 Hz

Measured on the upper-left port of a Yoga Slim 7x (26C60). The right and lower-left ports have only been tested at 60 Hz so far.

| Item | 60 Hz | 120 Hz |
| --- | --- | --- |
| Timing | As advertised by the display | Same resolution and refresh rate, totals shortened to 3920×2420 (1138.4 MHz) |
| Color | 8 bits per channel | 6 bits per channel with dithering |
| Link | Four DisplayPort lanes | Four HBR3 lanes, uncompressed |
| External underruns | 0 | 0 |

- External display interrupts work out to **120.0** per second while the internal panel stays at 90 Hz. Switching between 60 and 120 Hz in System Settings succeeded five times out of five.
- The 120 Hz timing this display advertises needs a 588 MHz display engine clock. The chip tops out at 575 MHz, so that timing underruns. Shorter blanking removes the underruns.
- **App animation rate:** with the 90 Hz internal panel as the main display, animation on the external display depends on which sync API the app uses:

  | Main display | Sync API | Callbacks per second | Swaps per second |
  | --- | --- | ---: | ---: |
  | Internal, 90 Hz | `CADisplayLink` | 90.2 | 89.5 |
  | Internal, 90 Hz | `CVDisplayLink` | 121.7 | 118.7 |
  | External, 120 Hz | `CADisplayLink` | 120.1 | 118.7 |

  Only `CADisplayLink` follows the main display. With the external display as main, both APIs reach about 120 swaps per second. An M1 Max shows the same split: with a 120 Hz main display, a 165 Hz virtual display gets 120.2 callbacks per second from `CADisplayLink` and 165.8 from `CVDisplayLink`. We suspect macOS multi-display synchronization, but the cause is unconfirmed and we have not repeated the comparison on a Mac with a physical external display.
- **Web animation:** WebKit, the engine Safari uses, holds web animation near 60 fps by default. Safari on the external display measured 60.0 fps with the internal panel as main. The same engine with `PreferPageRenderingUpdatesNear60FPSEnabled` off measured 119.1 fps, and testufo reported 118–123 fps, confirmed by eye on site. testufo still reports a sync failure, cause not yet known.

<a id="dec23"></a>

### USB4 / Thunderbolt and external display tests on December 23

On a Lenovo Yoga Slim 7x running macOS 27.3 (26C60), all three USB-C ports negotiated **40 Gb/s** with a USB4 NVMe enclosure. The drive used PCIe Gen3 x4 and both volumes mounted automatically each time. In extended desktop mode, each port drove the external monitor at **3840×2400 (60 Hz)** while the built-in display ran at **2944×1840 (90 Hz)**. The external display reported zero underruns at each check.

On test build v7, switching the lower-left port from DisplayPort to the enclosure stalled link training in `CLd`. After 14 unsuccessful retries, a manual retimer reset restored the link. In v8, the driver resets the retimer once if the first Gen3 attempt stalls there after DisplayPort use. The lower-left port passed **3/3 consecutive display → enclosure → display cycles** across both plug orientations. The display came back each time after we ejected the drive and reconnected the monitor.

| Enclosure port | Monitor location | v8 link setup time | Full USB4 restarts passed |
|---|---|---|---|
| Lower left (Port 1) | Unplugged from this port | 4.458, 4.517, 4.563 s (median **4.517 s**) | v7 · 5/5 |
| Right (Port 2) | Lower left | 1.783 s (one run) | v8 · 3/3 |
| Upper left (Port 0) | Right | 2.188 s (one run) | v6 · 3/3 |

We timed each connection from cable detection until the driver reported success. In separate tests, we ejected the drive and left the enclosure plugged in while we shut down and restarted USB4. Every restart restored the 40 Gb/s link and both volumes.

An earlier v1 test measured disk read throughput. Four parallel reads totaling 8 GiB took 3.28 s (about **2.62 GB/s**) both with and without an animation running on the external display.

#### Separate December 21 tests on earlier USB4 builds (before v8)

- **ThunderboltIP** used the default 2032 B fragment payload and end-to-end flow control (E2E). Over a direct connection from the Yoga to an M1 Max MacBook Pro, iperf3 measured **17.1 Gb/s** with one TCP stream for 10 s and **16.6 Gb/s** total with four streams for 60 s.
- **USB4 enclosure (exFAT)** read/write medians over three runs were **2177/1684 MiB/s** with one thread and **2502/2255 MiB/s** with four. Each test transferred 1 GiB. Write timing stopped before the final flush. In a follow-up, single-thread writes reached about 1350 MiB/s when the file cache filled memory and 1775 MiB/s after we cleared it.

<a id="dec19"></a>

### Hardware results from December 20

- **3-port USB4 / Thunderbolt 4 open-sourced (`X1E_USB4=1` + `x1e-usb4=7`)**. Integrated `tools/stage1-kc/native-usb4/` and the read-only firmware extraction helper `tools/usb4/extract-uc-fw.sh` (default builds keep `X1E_USB4=0`), preserving all PRs merged earlier (`#25/#27/#28/#30/#34/#35/#44/#45/#46` and Issues `#31–33`). Verified on 83ED `26C60` with 9 vtables (`0 problem slots`), `verify_26c60.py --usb4-u1 --loaded` (`com.x1e.driver.Usb4 1.0.0` loaded, `97 loaded UUIDs match KC`), `SPThunderboltDataType` enumerating `Bus 0 / Bus 1 / Bus 2` (Port 1 `mode=usb4-gen3 spd=20G`, `crc=0`, `fault=0`, `gfsr=0`), `pixel_regression` **21/21 PASS**, `threadgroup_memory` **PASS**, 24-byte all-`0xff` `AppleDiagnosticDataSysCfg`, and `X1EBlockModesSelfTestPassed = Yes`.
- **1-round benchmark (`main` `be5273c` 3-run median → `main` + all PRs + USB4, 90 Hz)**. CPU single `2,176 → 2,223` (**+2.16%**), multi `16,399 → 16,382` (-0.10%), Metal `20,668 → 20,853` (**+0.90%**), OpenCL `15,679 → 15,713` (**+0.22%**), `BENCH_BW_VEC4` DCVS `69.12 → 69.20` GB/s (+0.12%), OPP11 `68.94 → 68.98` GB/s (+0.06%), Safari drag avg `90.004 → 89.962` FPS, 1% low `84.856 → 83.625` (-1.45%, `>16ms = 0.074%`). Note: one self-recovered GPU preemption timeout occurred early after boot while restoring multiple GUI apps (`X1EGpuResets=1`, `RecoveryFailures=0`, `X1EGpuPoisoned=No`), with `0` additional resets during the entire benchmark run (`1 → 1`).

### Hardware results from December 19

- **Photos (XR) and Color LCD compatibility**. Fixed blank All Photos / Months / Years thumbnails on the zero-plane 554 path under Color LCD (publish the linear receipt before scheduling, restrict writers per batch, trigger the gallery scan, and speed up ARM64 NEON 554 writeback to ~2.2–2.4 ms). On 26C60, both the trace and release builds passed three cold starts, 30 Library/Collections round trips, single-asset viewing, edit, and full HDR toggle with `0` GPU resets. `X1E_PHOTOS_XR=0` remains the default; please visually verify short-frame flicker and HDR color accuracy on the physical OLED panel. See [Photos XR notes](../../tools/stage4-native-metal/photos/README.en.md).
- **Compact menu bar with Dynamic Island (`compact_menubar.py`)** · On 26C60, changing `Eraserhead_1986` in the local `Assets.car` reduced the menu bar from 45 to 35 pt. The active card measured about 57×28 pt, 4 pt below the top edge. A contributor measured the same 35 pt inset after rebooting 26C62. The card still needs a visual check on that build. [Setup](install.md#compact-menubar) · [Community report #65](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/65)
- **Thunderbolt / USB4 (milestone, driver source integrated December 20)**. Completed cold boot of all three Host Routers (10,000 control reads with 0 errors; System Information shows `Qualcomm 0x05C6:0x0938`), eliminated CL0 hard resets, achieved bidirectional XDomain discovery with an M1 Max MacBook Pro (enumerating `Qualcomm / Yoga Slim 7x` and `Internet Protocol`), and brought up the ThunderboltIP bridge `en5` (`ping` 10/10 0% loss; 64 MiB TCP Yoga→Mac **380.13 MiB/s / 3.189 Gbps**). PCIe/USB3/DP tunneling and multi-port concurrent stress testing remain in progress.
- **Community fixes (`6ba03ad`, `#21/#22/#23/#24`)**. Lowered `FT_MOCKFS` to `24` (`vfs.generic.maxtypenum` `1836016492 → 29`, `lsvfs` `0.00s`), fixed 6 SMMU GR0 `TLBIALLNSNH` offsets (`0x78 → 0x68`), added ELAN `0x04f3:0x3303` touchpad descriptor support, and hardened `SnapI2CHID` with the leaf-locked `SnapHIDReportQueue` ring buffer. Verified on 83ED `26C60` with zero watchdogs, zero GPU resets, and zero new crashes.

<a id="dec18"></a>

### Hardware results from December 18

- **Hexagon NPU**. `Live Text` K1B median dropped to **630 ms**; `Super Resolution` whole-graph NPU offload ran **2.4x** faster; `Face Tracking` reached **21.6 ms** with VTCM tiling; opt-in `NM_V2_NPU_OFFLOAD=1` lifted Geekbench 7 Metal to **22,418**, while the pure-GPU peak (**20,999**) remains tracked separately as the no-NPU baseline.
- **Display and color profile**. Fixed built-in `SPDisplays` reporting; merged Photos/Color XR extended-range pixel fixes (PR #10, `b7acd86`); fixed `&BGA` BPE (`4 / 1 / 1024`) and 10-bit digital-out validation (Issue #15).
- **SMC and kernel assertions**. `X1EAppleSmc` added type-0 and `0xa8` enumeration (`X1EAppleSmcRefusedClients` `1,928 → 0`, `PerfPowerServices` steady at `0.0%` CPU); optional `0043-x1e-dev-no-assertions.patch` (`XNU_ASSERTIONS=0`, inspired by `AFK-surf/xnulinux#203`) yielded 3-run median gains of **-28.0%** on `open_close_50k`, **-22.0%** on `spawn_true_200`, **-19.2%** on `mmap_fault_64k_2k`, and **-19.0%** on `ioreg_smc_25`.
- **Community PRs and stability**. Merged `SnapI2CHID` lock-ordering fix (PR #17, `af212fd`), Metal submit optimization (PR #20, `82c86c3`), GPU preemption timeout recovery and fence fault accounting fix (Issue #15), `FairPlayIOKit` KC keep (Issue #16), and `ath12k` clang fallback (Issue #15), all verified on build `565`.

<a id="dec16"></a>

### Hardware results from December 16

These measurements come from several builds on the 32 GB Yoga Slim 7x 83ED.

- **Compatibility kernel**. Build 5.57 used XNU 12377.121.6 with Darwin 27.3.0 compatibility and 26C60 drivers. One reset after the first boot remains unexplained. The same build reached the desktop on retry, all 94 loaded entries matched the KC and 21/21 pixel checks passed. On 5.59 both Live Text samples matched the then current reference in six runs each.
- **Battery**. After a cold boot on 5.55d, health read Normal, maximum capacity was visible and `powerd` restored the 80% stop and 75% resume thresholds. With PowerLog enabled and SMC polling disabled, `PerfPowerServices` averaged 0.013% CPU over 301 seconds and battery records appeared. The 24-hour chart and repeated lid sleep cycles await verification.
- **Camera**. A real scene yielded 294 frames in 10 seconds. The CMIO extension delivered frames to Photo Booth and FaceTime. In two shutter cycles in Photo Booth on 5.52k the sensor powered down, the light went off and the stream went black. Reopening restored capture. Call quality awaits verification.

  On 2026-12-27 the colours were calibrated on a Yoga Slim 7x (26C60) with a white sheet: raw R/G falls by 10 % and B/G rises by 8 % from the centre to the corners (fit error about 1 %), and `x1e_isp.h` undoes both. White balance uses only near-neutral areas. On made-up frames with a face over 40 % of the picture, the cast of a gray wall fell from 40 steps of 255 to less than one. Processing takes about 12 ms per frame, up from 11. The preview app used to leak 8 MB per frame and crash after 72 seconds; it now stays at 60 MB over 94 seconds. Apps received a steady 15 fps in room light; the sensor runs at 30 fps in good light.
- **HEIC pictures**. Preview used to take about 4 seconds to open a 4032×4032 HEIC: a VideoToolbox shader was over the compile budget and was tried 14 times. With a larger budget it compiles, in about 2.3 seconds the first time in each app and about 30 ms from the disk cache after that. Eight turns and flips match an M4 Pro byte for byte.
- **App launcher flicker**. A submission with more than 160 surfaces has its access list cut short. The kernel took the list as complete and flipped 9.1 ms before the GPU had finished. It now treats such a submission as a possible write to any surface, and the flicker is gone. `X1EGpuManifestTooMany` and `X1EGpuManifestUnresolved` count them.
- **Hexagon**. The `cr_td` detection stage took 53.7 ms. After AIR metadata caching, warm median Live Text times on two images were 837 / 818 ms. Moving `cj_v3` W450 and W1000 to the NPU brought these to 832 / 816 ms. Both outputs differed from the reference and still had recognition errors. The Live Text times cover the entire mixed pipeline.

### Microbenchmarks and smoothness

| Metric | Result | Reference |
| --- | ---: | --- |
| GPU memory bandwidth (`BENCH_BW_VEC4`) | **97.05 GB/s** | Linux Mesa on the same machine: 74.69 GB/s |
| CPU memory bandwidth | **115.2 GB/s** | On par with Win11 |
| GPU SGEMM 1024 | **~97 GFLOPS** | — |
| Safari frosted-glass window drag (90 Hz) | **avg 90.02 FPS**, 1% low 87.58 FPS, 0% of frames > 16 ms | Full rate is 90 FPS |
| Window drag while Maps and Photos cold-launch | **avg 86.35 FPS** | — |
| `pixel_regression` | **21/21 pass** | Golden images rendered on an Apple M1 Max |

## Optimization history

| Optimization | Before | After | Gain |
| --- | ---: | ---: | ---: |
| Per-cluster CPU DVFS + TSENS thermal control + memory-latency tuning (multi-core) | 13,242 | 16,025 | +21% |
| CPU single-core | 2,042 | 2,219 | +8.7% |
| Native Adreno Metal (replacing CPU software rendering) + GMU bandwidth vote + GPU LLCC + SMMU ACTLR | Metal 4,641 | 13,226 | +185% |
| Fixed GMU LPDDR5x-8448 bandwidth vote | GPU BW 49.72 GB/s | 81.31 GB/s | +63.5% |
| CPUCP SCMI MEMLAT lifts the memory-bandwidth wall | CPU BW 48.4 GB/s | 115.2 GB/s | +138% |
| Same change, GPU side | GPU BW 81.31 GB/s | 97.05 GB/s | +19% |
| NativeAdrenoMetalV2 compiler and runtime (`v31`–`v59`: structured control flow, native 8-bit loads/stores, loop strength reduction, UBO division specialization, large slab pools, read-only texture loop unrolling) | Metal 13,226 | 20,619 | +55.9% |
| Same (OpenCL) | OpenCL 10,212 | 15,427 | +51.1% |
| Display submit path and CoreAnimation pacing | Dropped frames dragging during Maps cold launch | 70% fewer dropped frames | — |

## Test method

### Ground rules

1. On AC power with the battery above 80%, at 90 Hz, using the default `macOS 27 (90 Hz, native GPU)` boot entry.
2. **Wait 5 minutes** after reaching the desktop so background work such as Spotlight indexing finishes. Close every app except Terminal.
3. Run each test **at least 3 times and report the median**. Include the model, RAM, macOS version and the commit you tested.
4. Take both sets of numbers on **the same machine under the same conditions**: `main` first, then your branch.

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

Include the Geekbench Browser result links.

### One-shot suite

From the Linux dev machine, run the full suite over SSH (system info, GPU microbenchmarks, HiDPI modes, Safari window drag, optional Geekbench). The target needs Remote Login enabled and must allow `sudo -n sysctl`:

```bash
X1E_LAB_KEY=~/.ssh/id_ed25519 tools/perf-suite/run-full-benchmark.sh results/my-change --target user@yoga.local --with-gb7
```

The `sysinfo.txt`, `microbench-*.txt` and drag JSON files in the output folder are the raw data your PR should attach.

### Smoothness (frame pacing)

- `tools/frame-pacing/`: measures frame intervals in a browser (`frame-pacing.html`) and builds a report (`report.py`).
- `tools/perf-suite/ui_smoothness_6layer.py`: p50 / p95 / p99 for each layer, from input through compositing to display.
- The key numbers are **average FPS, 1% low, and the share of frames over 16 ms**. At 90 Hz each frame has an 11.11 ms budget.
- On the kernel side, read `X1EPresentLatch` in IORegistry. `slow` counts frames that waited more than 60 ms for the GPU before they were shown, `slowmax` is the longest of them in microseconds, and `gaveup` counts frames that were still not drawn after 1 s and were completed without a flip. `gpuskip` and `gaveup` should stay at 0 in normal use; when they grow, the screen can flash a half-drawn frame. A few dozen `slow` frames around login are normal, but the number should not keep growing afterwards.

### Correctness

If your change touches the GPU or display, also run `tools/stage4-native-metal/probes/pixel_regression.m`; it must pass 21/21. A PR that raises scores but breaks rendering will not be accepted.

If it touches translucency, blur or `[[color(n)]]` reads, also run `framebuffer_fetch_order.mm`, `transient_attachments.mm` and `backdrop_vibrancy.mm` from the same directory. The build command is at the top of each file; exit status 0 means passed. Run the first two once more with `WS=1` to reach the code paths that are only enabled for WindowServer. The reference values in `backdrop_vibrancy` come from an Apple M4 Pro.

To check compute stores at different mip levels, build and run `tools/stage4-native-metal/probes/mip_writes.mm` using the command in its header. The probe rotates bindings and switches pipelines for 2, 4 and 8 textures. All 12 rows should report `bad=0`. A value from a higher mip at level 0 can indicate that stores still target the base level.

The five programs below cover broken browser drawing and cache errors. The build command is at the top of each file. They compute the right answer themselves, so no reference image is needed; exit status 0 means passed.

| Program (`tools/stage4-native-metal/probes/`) | What it checks | Output when it passes |
| --- | --- | --- |
| `gl_depth_steps.m` | OpenGL depth written and read back one step at a time | `correct 1024 of 1024` for all three formats |
| `resource_completion.mm` | A resource the GPU still uses must not report that it is complete | `0 of 20` on every line |
| `buffer_texture_rows.mm` | Copies between buffers and textures, including row pitches that are not a multiple of 64 bytes | `0 of N copies wrong`; the slowest copy should take a few milliseconds |
| `random_passes.mm` | Random drawing, copies and uploads compared with a CPU model | `0 of N cases wrong` |
| `depth_reuse.mm` | Depth that is loaded again is not affected by earlier passes | `0 cases wrong` |

The four programs below cover depth textures with several levels, which Weather uses, ASTC compressed textures, which its map uses, and the formats of HDR video. The build command is at the top of `depth_mips_shader_read.mm`, `astc_textures.mm` and `two_plane_formats.mm`; build `depth_stencil_mips.mm` the same way. Exit status 0 means passed.

| Program (`tools/stage4-native-metal/probes/`) | What it checks | Output when it passes |
| --- | --- | --- |
| `native-metal/depth_stencil_mips.mm` | Drawing to one depth/stencil level, copying it and reading it back. It runs only on this project's driver; Apple GPUs do not allow the texture views it uses | `PASS D32S8` |
| `depth_mips_shader_read.mm` | Shaders reading and sampling every depth/stencil level | Six `ok` lines, then `PASS` |
| `astc_textures.mm` | ASTC textures with all 14 block sizes, LDR and sRGB. First run `write ref.bin` on a Mac with an Apple GPU to make the reference data, then `check ref.bin` on the Yoga | `PASS 112 of 112` |
| `two_plane_formats.mm` | The two private two-plane formats HDR video is read through. HDR layers are black when they are missing. Nearest chroma in `read()` is reported, not failed | Four `ok` lines, then `PASS` |
