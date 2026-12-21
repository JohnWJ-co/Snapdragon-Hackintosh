# Bring-up pitfalls: from building the kernel to a working display

[简体中文](../zh-CN/bringup-pitfalls.md) · [繁體中文](../zh-TW/bringup-pitfalls.md) · **English**

This page collects the pitfalls hit on a Yoga Slim 7 14Q8X9 (83ED) between the evening of 2026-12-18 and the afternoon of 2026-12-19, while moving macOS 27 from "the kernel builds and deploys" to "the desktop runs at 90 Hz with correct colors". It only covers the first bring-up and a working display; later work on external display scaling, battery, sleep, Wi-Fi and the camera is out of scope. Numbers come from on-device logs measured at the time; items marked "inferred" are conclusions from code inspection or early guesses later corrected by new evidence.

## Timeline (measured)

| When | What happened |
| --- | --- |
| 12-18 23:00 | First KC build and deploy; boot1 starts |
| 12-19 00:45–02:00 | boot2–4: userspace plugin crashes → crashes stop but the screen stays black |
| 12-19 02:20–03:40 | boot5–7: fix `&b38` row stride and bridge length; **boot7 reaches the desktop for the first time** (CPU software rendering, 60 Hz, sluggish) |
| 12-19 12:37 | boot9 reaches a 90 Hz native-GPU desktop, but colors are oversaturated with banding |
| 12-19 14:07 | boot11 is stable at 90 Hz with correct colors and working brightness keys — **first normal desktop** |

## Pitfalls

### 1. Build and deploy: missing profile library, nearly full ESP

- Symptom (measured): kernel link failed on a missing AppleClang profile library; deploy reported 95 MiB needed on the ESP with only 92 MiB free, and a later attempt had only 23–24 MiB left.
- Cause: the build template hard-coded an AppleClang profile library that was not installed on the host; old payloads filled the ESP.
- Fix: compiled the 6 compiler-rt profile sources into `libcc_kext_profile.a` and adjusted `LD_KERNEL_LIBS`; after backing up, removed only our own old `Payloads/`.
- Lesson: provide the minimal runtime dependency instead of dropping link entries; compute the net size delta before touching the ESP, and delete only old artifacts you created — keep vendor partitions and other boot entries.

### 2. A published accelerator is not userspace Metal (boot1)

- Symptom (measured): the display driver was already `on=1`, yet `frames=0`; WindowServer was spawned 18 times, every time aborting with SIGABRT (`sig=6`).
- Cause: `/Library/GPUBundles` was empty and the userspace GPU plugin was missing, so WindowServer aborted and restarted whenever it failed to create graphics.
- Fix: on Linux, mounted the macOS data volume offline with `apfs.ko` and injected `XnuCpuMetal.bundle`.
- Lesson: the kernel accelerator and the userspace bundle are two layers. Check frames, exit status and respawn count first to tell which layer is failing.

### 3. `&b38` mismatch across three layers: no crash does not mean fixed (boot2–7)

- Symptom (measured): boot2/3 each saw 15 SIGSEGV crashes; on boot4–6 WindowServer stayed alive and the first swap was submitted, but the screen remained black.
- Cause (isolated layer by layer; inferred):
  1. the userspace plugin did not linearize the 16-row tile stride of `&b38` (measured 94208); the writeback used `Copy(BufferRange)`, and a diagnostic loop read out of bounds and crashed;
  2. the display layer did not recognize `&b38`;
  3. the bridge's `region_bytes` accounted fmt 550 with `row=2944`, while runtime required `row=5888`, leaving every frame exactly 2944 B short (measured 5,414,016 B vs 5,416,960 B) and rejected with `get_bytes: Invalid(Copy(BufferRange))`.
- Fix: stopped the out-of-bounds diagnostic, then aligned all three layers: an `&b38` fast path plus `bpr>>4=5888` in the plugin, 4 B/texel for formats 550/551, and the matching bridge length; boot7 lit up.
- Lesson: stopping crashes is not a fix. Check pixel formats across "format recognition → row stride → total byte length" in every layer; a value printed in the kernel log changing does not mean the field the downstream math uses has changed — look at the length-check failures in the userspace unified log.

### 4. Native GPU formats and color range (boot8–9)

- Symptom (measured): boot8 ran plain Metal at 90 Hz, but WindowServer aborted 16 times; boot9 reached the desktop oversaturated, crushed and with banding in the wallpaper, and switching to sRGB did not help.
- Cause (inferred from code): fmt 550 was not mapped to a pixel format (texture creation returned nil and tripped a SkyLight assert) and the `&b38` `bpr/16` path was missing; the DPU then still decoded full-range BGR10A2 as XR10 through PCC at roughly 2×.
- Fix: mapped formats 550/551/554/555 to `Bgr10A2Unorm` and added the `&b38` BPE; routed the path into 10-bit scanout (`kScan10Bit`) and changed scaled copies to `>>2`.
- Lesson: verify the pixel format of WindowServer's main frames first, then the color range and encoding. Producing pixels is not the same as displaying correctly; continuous gradients and dark areas in the wallpaper expose banding fastest.

### 5. Preemption timeout freezes the desktop (boot10–11)

- Symptom (measured): the picture stopped updating about 5 seconds after reaching the desktop, while the pointer and DPU kept moving.
- Cause: the 150th CP switch hit a 1-second timeout (measured), and the fallback submitted Ring0 commands onto the still-loaded Ring1; after a 30-second fence timeout the recovery left NMv2 permanently faulted. Why the 150th switch never completed was not established by the logs at the time (inferred).
- Fix: boot11 first bypassed it as a single-variable change with `x1e-gpu-preempt=0` (single ring) to keep a usable desktop, then fixed the wrong-ring fallback and added recovery-epoch self-healing.
- Lesson: use the smallest bypass to keep a deliverable build first, then fix the root cause. GPU recovery is not client recovery; the recovery path must self-heal.

### 6. Two debugging-method pitfalls

- Unified logs across reboots must be filtered by `bootUUID`: the RTC overlaps after each reset, so without per-boot filtering you splice logs from different boots together.
- There was no automated pixel check at the time; "normal" on boot7/9/11 relied on looking at the real screen. Later work should add repeatable pixel regression (such as the repository's `pixel_regression`).

## Checklist for porters

- [ ] Check every layer in order — kernel accelerator, userspace bundle, display layer, bridge layer — using frame counts, process exit reasons and swap counts.
- [ ] Make compressed formats (such as `&b38`) agree on recognition, row stride and total byte length across all layers.
- [ ] Match pixel format mapping with color range, and inspect dark and gradient content on the real screen for oversaturation and banding.
- [ ] Bucket debug logs by `bootUUID`; change one variable at a time and keep the previous kernel for rollback.
- [ ] A bypass (such as disabling preemption) is only a stopgap; fix the root cause.
