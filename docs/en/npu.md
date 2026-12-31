# Reproducing Hexagon NPU measurements on the Yoga

[简体中文](../zh-CN/npu.md) · [繁體中文](../zh-TW/npu.md) · **English**

Use a spare Yoga Slim 7x 83ED with 32 GB, macOS 27.3 (26C60), a trusted administrator account and a [working recovery path](install.md). Run commands from the repository root at the same commit on each machine. Stop on error.

## Measured baselines and limitations

The [December 18 measurements](benchmarks.md#dec18) span several builds. Record the commit, toolchain, firmware version, module hashes and inputs for each run. Keep results from different builds separate.

| Workload | Measured control → experiment | Interpretation |
| --- | --- | --- |
| Bilingual Live Text | 832.50 → 630.00 ms | K1 → K1B warm median, end-to-end CPU and NPU pipeline. IRQ and hardware coherency enabled on both |
| Geekbench 7.1 Metal | 20,931 → 22,418 (+7.10%) | Early 16 MiB external buffer limit, one online pair |
| Geekbench 7.1 Metal | 20,733 → 22,402 (+8.05%) | Dynamic routing, one online pair. Warm Super Resolution took 25.75 → 10.41 ms |
| Face Tracking | About 21.6 ms | DSP time with later VTCM tiling. Best warm time including transfers was about 23.1 ms. The GPU can still win |

This branch includes later routing and tiling changes. K1B used a DSP module with SHA-256 prefix `207d7d97`. The original images are not distributed. Use the procedure to check behavior and compare runs on your machine. Scores vary. The GPU-only peak of 20,999 came from a separate run.

<a id="startup-retest"></a>

## Startup and GPU dispatch follow-up

**Boot measurements.** The old local job started CDSP two seconds after detecting WindowServer. The npud wrapper launched even after its 60-second wait expired. Waiting for the VPU and checking again three seconds later still resulted in two unexpected reboots. Both logs reached the CDSP Root PD listener without a clear panic.

With [delayed startup](#boot-guard), the same `f1ea160` kernel and matching components completed **3/3** consecutive one-shot boots from Windows into macOS without manual service starts. All 95 loaded entries matched each time. CDSP, `npud` and `aned` each ran once per boot. HMX was ready, GPU resets and `invErr` were zero and all 6/6 transcripts matched across the two images. Pixel results remained 19/21 by default and 21/21 with 4× MSAA and matched icon input. Output matched the previous run.

After restoring 565, the original runtime and the Metal bundle, we kept the new wrappers. Nine original file hashes matched the backup. Automatic startup and both transcript checks passed again.

**Limits.** This timing mitigation delays NPU availability by at least a minute. The underlying reset cause remains unknown. The checks cover one Yoga and warm restarts only. Existing installations need a separate wrapper upgrade. Pulling the code leaves system services unchanged.

### GPU dispatch crossover

On AC at 90 Hz after at least five minutes idle, we alternated the `ff6354d` and `f1ea160` Metal bundles with offload disabled. Each run used the same binary in a fresh process. We used ABBA or BAAB blocks. Values are median `DISPATCH_RAW_500` times in ms. At each clock setting we ran each bundle six times on 565 and extended the initial six runs to 30 on the candidate kernel. The original 565 kernel is a separate control from `main`.

| Kernel / GPU clock | Main bundle | Candidate bundle |
| --- | ---: | ---: |
| `565` / DCVS | 1.665 | 1.605 |
| `565` / OPP11 | 1.360 | 1.395 |
| `f1ea160` / DCVS | 1.475 | 1.525 |
| `f1ea160` / OPP11 | 1.510 | 1.500 |

**Full configurations.** Medians use the three previously completed suite runs on `main` and three new runs with delayed startup. Kernel, services and bundle all vary here. We repeated the GPU microbenchmarks and window drag without additional Geekbench uploads.

| DCVS / OPP11 | `ff6354d` | `f1ea160` |
| --- | ---: | ---: |
| DISPATCH_RAW_500 (ms) | 1.50 / 1.97 | 1.45 / 1.96 |
| DISPATCH_INDEP_500 (ms) | 1.36 / 2.22 | 1.48 / 2.12 |
| BW_VEC4 (GB/s) | 70.98 / 70.59 | 68.80 / 71.18 |
| BLUR3K_6PASS (ms) | 1.15 / 1.17 | 1.17 / 1.14 |
| Safari FPS / 1% low | 90.01 / 87.10 | 90.00 / 85.96 |

**Measured differences.** On the candidate kernel the first six runs per bundle gave 1.485 → 1.720 ms with DCVS and 1.505 → 1.710 ms with OPP11. After 30 runs per bundle the differences were +0.050 ms and −0.010 ms. At each clock setting the candidate bundle had a slower mean in 9 blocks and a faster mean in 6. In the three full-suite runs, independent-buffer dispatch took 8.8% longer with DCVS and bandwidth fell 3.1%. These differences narrowed to +1.4% and −0.6% in the 30-run crossover.

**Phase timings.** Build the [microbenchmark](../../tools/perf-suite/gpu_microbench.mm) and run `NM_V2_NPU_OFFLOAD=0 ./gpu_microbench --dispatch-profile` on the Yoga. Each process runs 3 warmup and 30 measured batches of 500 dispatches to the same buffer and checks 64 accumulated values per batch. Each row pools 180 warm batches across six processes on the candidate kernel. Columns are independently calculated host API elapsed times in ms.

| Bundle / clock | Encode p50 | Commit p50 | Wait p50 | Total p50 | Total p95 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `ff6354d` / DCVS | 0.120 | 0.004 | 0.413 | 0.538 | 0.721 |
| `f1ea160` / DCVS | 0.120 | 0.004 | 0.413 | 0.538 | 0.722 |
| `ff6354d` / OPP11 | 0.120 | 0.004 | 0.414 | 0.539 | 0.555 |
| `f1ea160` / OPP11 | 0.120 | 0.004 | 0.413 | 0.538 | 0.547 |

**Interpretation.** All 720 warm batches passed the value checks. Median differences in each API phase were under 0.002 ms. The suite times a single same-buffer batch after bandwidth and arithmetic work. The profile instead uses consecutive batches, so the absolute times are not directly comparable. The apparent doubling did not persist. The original outlier remains unexplained. Scheduling policy is unchanged.

[Crossover](../measurements/npu-f1ea160/dispatch-cross.csv) · [Suite results](../measurements/npu-f1ea160/dispatch-suite.csv) · [Phase samples](../measurements/npu-f1ea160/dispatch-phases.csv)

<a id="kernel-ab"></a>

## Single run with rebuilt kernels

**Initial boot results.** With the existing CDSP startup jobs, the candidate rebooted into Windows twice within a minute of reaching the desktop. The original 565 build also rebooted unexpectedly once after restoration. None of the three logs showed a clear panic. We could not establish a common cause. On the third candidate boot we waited for VPU `READY` with CDSP PAS still at 0, then started CDSP and `x1e-npud` manually in that order. This allowed the measurements below. One successful boot leaves both the cause and the reliability of delayed startup unresolved.

We rebuilt the 26C60 kernel collection (KC) for each commit and used its matching runtime, services, DSP module and Metal bundle. Both builds reused local dependencies and the 565 trust cache. The running kernel and 95 loaded entries matched each KC. The respective KC SHA-256 prefixes were `b171b9b368ac9ca8` and `d182bcd8bdf35b8f`.

We tested `main` first on the same Yoga, on AC at 89% and 91% respectively, at 90 Hz after five minutes idle. Only the first pass per build is shown. The different startup sequences and single runs limit repeatability and attribution.

| Measurement | `main` (`ff6354d`) | `f1ea160` |
| --- | ---: | ---: |
| CPU single / multi | 2,167 / 16,048 | 2,173 / 16,167 |
| Metal / OpenCL (GPU only) | 20,732 / 15,500 | 20,689 / 15,751 |
| Metal + NPU | — | 22,671 |
| BW_VEC4 DCVS / OPP11 (GB/s) | 69.21 / 70.08 | 77.74 / 73.42 |
| DISPATCH_RAW_500 DCVS / OPP11 (ms) | 1.46 / 1.47 | 3.43 / 3.48 |
| Safari drag mean / 1% low (FPS) | 90.00 / 86.00 | 90.02 / 85.65 |
| Bilingual warm p50 / p95 (ms) | 792.85 / 842.78 | 629.54 / 652.29 |
| Card warm p50 / p95 (ms) | 797.51 / 810.38 | 645.59 / 651.20 |
| Fresh process p50, bilingual / card (ms) | 925.25 / 921.58 | 754.23 / 775.67 |

**Geekbench 7.1.0** on the candidate recorded a **9.58%** increase in Metal score with `NM_V2_NPU_OFFLOAD=1` and 1179 additional graph executions. We did not test assisted Metal on `main`. All seven runs shown reported successful uploads without verifiable public IDs. Neither build showed new `invErr` events or GPU resets. `invTo` increased even on GPU-only runs.

Face Tracking and Super Resolution passed verification and ran on the NPU. Warm routing samples (GPU → NPU) were 27.64 → 23.00 ms and 25.72 → 9.35 ms, respectively. Background Blur failed verification and fell back to the GPU.

**Follow-up needed.** The time for 500 dispatches to the same buffer more than doubled at both clock settings. Neither 15-second Safari drag had a frame over 16 ms. Both builds passed 19/21 reference checks by default (cases 4 and 13 differed) and 21/21 with 4× MSAA and identical icon input at tolerance 2. Under matching conditions, outputs were byte-identical across builds and offload settings.

**Live Text.** Both builds matched the reference text for each image in all 3 warmups, 30 warm calls and 5 fresh processes. Warm medians fell by 20.60% on the bilingual image and 19.05% on the card. This baseline is `ff6354d`. The K1B comparison below used a different combination of kernel and software.

**Recovery check.** On the next boot of 565, the kernel, boot configuration and nine files matched their original values. Boot order was unchanged. The original services started automatically and both images matched the reference transcripts again.

[Geekbench](../measurements/npu-f1ea160/geekbench.csv) · [Microbenchmarks](../measurements/npu-f1ea160/micro.csv) · [Frame intervals](../measurements/npu-f1ea160/safari.csv) · [Pixel checks](../measurements/npu-f1ea160/metal-pixels.csv) · [Live Text](../measurements/npu-f1ea160/live-text.csv)

<a id="retest"></a>

## Yoga hardware retest

**Measured scope.** We built `5ccaedf` with the Swift sample generator corrected to use `withAttributes:`. We built and verified signatures on an M1 Max with Xcode 27.3 and existing Mesa dependencies. On the Yoga we replaced the runtime, daemons, DSP module and Metal bundle. We kept the running 26C60 kernel and CDSP driver with IRQ and hardware coherency enabled. This run did not cover a kernel collection rebuild or an installation from scratch.

### Live Text

The installed K1B control already used the NPU. Both builds ran on the same Yoga with identical images and reference transcripts. Entries show K1B → branch in milliseconds. The [individual timings](../measurements/npu-5ccaedf/live-text.csv) include three warmups, 30 timed calls and five fresh processes. Warm p95 is the 29th sorted measurement.

| Image | Warm median | Warm p95 | Fresh process median |
| --- | ---: | ---: | ---: |
| Bilingual | 623.45 → 628.89 | 655.95 → 653.34 | 685.58 → 757.99 |
| Card | 644.14 → 646.50 | 656.43 → 657.36 | 714.14 → 765.59 |

After reconnecting the client, all 38 transcripts per image per build matched the reference byte for byte. Each set executed 456 graphs with zero npud invoke errors. Warm medians increased by 0.87% and 0.37%. Fresh process medians increased by **10.56% and 7.20%**. This checks agreement with K1B. It does not remeasure the original K1 → K1B gain. A separate run on the generated sample in section 4 took 581.72 ms at the warm median with 418 graph executions.

### Geekbench 7.1.0 Metal

**Measured.** We ran three alternating pairs on the same candidate bundle, first with `NM_V2_NPU_OFFLOAD` off and then on. The Yoga was on AC at 88% charge and 90 Hz with five idle minutes before the series. We kept default sampling and stopped `x1e-aned` while leaving `x1e-npud` running. The two score medians were **20,848 → 22,610 (+8.45%)**. All three assisted runs exceeded the earlier single score of 22,418. This measures the switch on this build. It does not compare this branch with `main`.

| Pair | GPU only | Assisted | Gain | Assisted graph executions | Face Tracking warm ms | Super Resolution warm ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 20,848 | 22,788 | +9.31% | 1179 | 26.17 → 23.27 | 25.63 → 9.36 |
| 2 | 20,865 | 22,610 | +8.36% | 1179 | 26.31 → 23.65 | 25.70 → 9.36 |
| 3 | 20,779 | 22,561 | +8.58% | 1179 | 25.82 → 23.28 | 25.72 → 9.32 |

Both latency columns show GPU → NPU samples taken during routing in each assisted process. Both graphs passed verification and selected the NPU in all three runs. Background Blur failed verification each time and restored GPU output. All GPU controls executed zero NPU graphs. Across [six runs](../measurements/npu-5ccaedf/metal.csv), `invErr`, npud invoke errors and GPU resets stayed at zero. Kernel `invTo` increased even during GPU controls, so this was not a zero-timeout run. We sampled TSENS every ten seconds starting partway through the first run, with a maximum observed value of 68.0 °C. The CLI reported six successful uploads but returned only ID 0. No public result page could be verified.

### Pixel checks and rollback

**Measured.** The M1 Max reference ran macOS 27.2.1. The original probe passed 18/21 with default settings. All 21 outputs matched byte for byte between the installed and candidate Yoga bundles and between the candidate’s offload modes. All 8,192 differing pixels in test 17 fell in the uninitialized right half of the texture. The revised probe initializes the background and keeps tolerance 2.

With that fix, default sampling and local icons passed **19/21**. Test 4 differed at 236 edge pixels and passed with 4× MSAA preserved. In test 13 the two AppKit inputs already differed at 195 pixels before Metal, with a maximum channel difference of 22. Each machine reproduced its own icon bytes exactly. Changing either condition alone yielded 20/21. Preserving 4× MSAA and replaying the same icon input together yielded **21/21**. Toggling NPU offload changed zero pixels in all four configurations. The scores above use default settings for performance comparison only.

This Yoga already ran custom services. We restored the original bundle, runtime, services, cache and proxy settings, checked nine file digests against the SHA-256 backup manifest and reverified both transcripts. The Apple service rollback in section 6 applies only if those services were originally enabled.

## 1. Linux build and offline tests

Use the `26C60` kernel and drivers from this branch per [installation](install.md) steps 6.1 and 7. Back up the ESP and GPT first, keep Windows and Linux available and use one-shot BootNext only. Never write firmware partitions. The default `legacy` profile lacks this driver. The commands below create local files only. Install Clang with Hexagon support, LLD, LLVM tools, C++17, ASan, UBSan and QEMU with v73 support.

```bash
git rev-parse HEAD
bash tools/cdsp-npu/build.sh
llvm-readelf -lW build/cdsp-npu/libx1e_npu_skel.so
sha256sum build/cdsp-npu/libx1e_npu_skel.so
bash tools/cdsp-npu/tests/run-host.sh
bash tools/cdsp-npu/tests/run-dwconv3-qemu.sh
```

Linux measurements with Clang 23.1.7 and QEMU 11.1.3 yielded non-overlapping LOAD segments, module SHA-256 `5cd0c4ecb362420888a0d9aed492438cb92965db72056d55cfa6227b4d1c56fe`, passing CDSP host tests, 30 comparator checks and 103 convolution cases. Other toolchains may produce different hashes. Emulation cannot validate hardware timing or macOS entitlements.

## 2. Build and sign on an Apple silicon Mac

Use Xcode and the macOS 27 SDK. The build script signs arm64 components ad hoc and signs `x1e-aned` with the [project entitlements](../../tools/cdsp-npu/ane_system/x1e-aned.entitlements). Use the project development environment only. Signature verification cannot guarantee that macOS grants a private entitlement. On rejection, stop and follow section 6.

```bash
bash tools/cdsp-npu/build.sh
cd build/cdsp-npu
for f in libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text; do
  codesign --verify --strict "$f" || exit 1
done
codesign -d --entitlements - --xml x1e-aned
otool -L x1e-npud
shasum -a 256 libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text
cd ../..
```

Check that `com.apple.ane.iokit-user-access` is true and the library path is `/usr/local/lib/libcdsprpc.dylib`. Transfer these five files and the Linux-built `libx1e_npu_skel.so` to `build/cdsp-npu/` in the Yoga macOS checkout. Preserve executable permissions and compare hashes. Keep the kernel, RPC library, services, DSP module and Metal plugin together as a set.

## 3. Start CDSP under macOS on the Yoga

CDSP releases its temporary CX and NSP requests after handover. The APPS request for `mxc.lvl` stays in place because VPU33 and the display share it. To verify video acceleration, encode and decode the same clip before and after CDSP starts. Check that the hardware counters in `sysctl -n debug.x1e_vpu_status` advance in both runs. The VPU can still report ready when a new session fails to open.

**First installation.** Follow the foreground procedure below and keep a working recovery kernel. For a Yoga with existing startup jobs see [the upgrade procedure](#boot-guard) first. Avoid starting two sets of services.

Use matching firmware from your own 83ED driver package. Copy `qccdsp8380.mbn`, `cdsp_dtbs.elf` and the entire `dsp/` directory including `fastrpc_shell_unsigned_3` and dependencies to the path below. Do not mix in generic firmware or upload any of these files. Back up the system and service configuration. Roll back any previous installation with its original tools first. Check that no custom npud or aned starts automatically and that both stock Apple services are enabled.

```bash
fw=/private/var/firmware/qcom/x1e80100/LENOVO/83ED
ls -l "$fw/qccdsp8380.mbn" "$fw/cdsp_dtbs.elf" "$fw/dsp/fastrpc_shell_unsigned_3"
sw_vers -buildVersion
sysctl debug.x1e_cdsp_pas debug.x1e_cdsp_fw debug.x1e_cdsp_stats
sudo bash tools/cdsp-npu/runtime.sh install
```

The [runtime installer](../../tools/cdsp-npu/runtime.sh) backs up six destinations to `/private/var/db/x1e-npu-runtime.previous`, then installs two identical copies of the DSP module, the RPC library, two daemons and the statistics tool. Use the next two writes only after a fresh boot with PAS at 0. If already at 11, verify firmware mode 1 and skip both writes. For other stages, stop and inspect `debug.x1e_cdsp_pas_status`. Avoid repeated retries.

```bash
sudo sysctl debug.x1e_cdsp_fw=1
sudo sysctl debug.x1e_cdsp_pas=2
sysctl debug.x1e_cdsp_pas_status debug.x1e_cdsp_stats
```

Wait for `stage=11 glinkUp=1`, `rootPdStage=5` and `activeNpu=0`. In terminal A enable IRQ and hardware coherency for this test on the 83ED only. Start one foreground service and keep that terminal open until rollback.

```bash
sudo sysctl debug.x1e_cdsp_irq=1
sudo sysctl debug.x1e_cdsp_coherent=1
sudo /usr/local/bin/x1e-npud
```

In terminal B run `/usr/local/bin/x1e-ane-stat` and check for `online`, `hmx=1` and `vtcm=8192KB`. This branch moves the socket to `/var/run/x1e-npud.sock` with `root:admin 0660` permissions. Use an isolated test machine. If loading fails, compare the two module digests, DSP dependencies and `miss` field. Repeated launches can exhaust UserPD slots.

## 4. Live Text comparison

Use Python 3 in a graphical login session. Generate one sample and reference on your control setup. Manually review the transcript, then preserve the exact pair across builds. You can substitute your own image. Keep transcripts and logs local.

```bash
b=build/cdsp-npu
"$b/live-text" --sample "$b/sample.png"
"$b/live-text" "$b/sample.png" 1 "$b/reference.txt"
cat "$b/reference.txt"
```

The following installer disables `com.apple.aned` and `com.apple.aneuserd` and registers `com.x1e.aned`. This persists across boots, while foreground npud does not. **Roll back the ANE service before rebooting or closing terminal A.** Skip this section for Metal-only experiments.

```bash
bash tools/cdsp-npu/ane_system/install-aned.sh
sudo launchctl print system/com.x1e.aned | grep 'state = running'
/usr/local/bin/x1e-ane-stat
python3 tools/cdsp-npu/tests/measure.py live build/cdsp-npu/sample.png build/cdsp-npu/reference.txt
sudo tail -20 /var/db/x1e-ane/gate_status.tsv
/usr/local/bin/x1e-ane-stat
```

The daemon compares CPU and NPU outputs before promoting a model to `PROMOTED_NPU`. Check the relevant detection and recognition widths, `x1e-aned` calls and `exec_graph` deltas. `DEMOTED_CPU` means fallback. Counter growth alone cannot identify which models ran on the NPU. If the daemon exits, inspect `/var/log/x1e-aned.log` and roll back.

Each group discards three warmups, times 30 calls and runs five more calls in separate processes. Report both medians. Fresh processes may share system caches. A changed transcript, missing text, daemon restart or invoke error fails the run. Comparing K1B requires a saved K1 control. With only the current build, toggle the two sysctls together between runs and label this an IRQ/coherency comparison.

**Missing text after switching daemons.** Our first two calls returned `No text` and the logs showed XPC 4099. Stop timing and check that npud and `com.x1e.aned` are running. Restarting media analysis interrupts active jobs, so let those finish first. Run the commands below from the logged-in graphical session. Recheck the reference transcript and roll back if it still fails. Our first successful check took 6.57 seconds and was excluded from the timed series.

```bash
sudo launchctl kickstart -kp "gui/$(id -u)/com.apple.mediaanalysisd"
sleep 3
build/cdsp-npu/live-text build/cdsp-npu/sample.png 1 build/cdsp-npu/reference.txt
```

## 5. Metal offload and performance checks

Restore stock ANE services first using step 1 of section 6. Close other NPU clients. Prepare the Mac builder SSH alias, Xcode, Rust nightly and Mesa toolchain per [installation](install.md) step 8. Run these commands on Linux with your SSH destinations. Preserve a working plugin and safe boot entry first. Record the backup path printed during installation.

```bash
export MAC_HOST=mac-builder
bash tools/stage4-native-metal/prepare-sources-on-mac.sh
bash tools/stage4-native-metal/build-bundle-on-mac.sh
TARGET=user@yoga.local bash tools/macos/install-native-metal.sh
```

The installer signs and verifies the bundle. Use a fresh process to check that it loads. If you need to reboot, roll back the services first, use the one-shot native GPU boot entry and repeat the initialization in section 3 without reinstalling the runtime.

Compile the pixel probe on both the reference Mac and Yoga. Run only the reference test on the Mac and copy its output directory to the same path on the Yoga. Run the loop on the Yoga. Use fresh output directories.

Test 13 captures the 16 system icons in `13-icon-input.bgra` before Metal sees them. The commands below replay those inputs across machines. Test 17 clears the texture first and checks that updating the left half preserves the right half. Regenerate the references and keep tolerance 2. Keep icons and images private. The `[ok]` lines mark output attempts. Use the comparator for pass counts.

```bash
clang -O2 -fobjc-arc tools/stage4-native-metal/probes/pixel_regression.m \
  -framework Foundation -framework AppKit -framework CoreImage -framework QuartzCore \
  -framework Metal -framework IOSurface -framework CoreGraphics -o build/cdsp-npu/pixels
# Mac
build/cdsp-npu/pixels build/pixels-ref
# Yoga
test "$(find build/pixels-ref -name '*.rgba8' | wc -l)" -eq 21 || exit 1
for mode in 0 1; do
  NATIVE_METAL_SINGLE_SAMPLE=0 NM_V2_NPU_OFFLOAD=$mode X1E_NPU_DAEMON=1 \
    build/cdsp-npu/pixels "build/pixels-$mode" build/pixels-ref/13-icon-input.bgra || exit 1
  python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-ref "build/pixels-$mode" || exit 1
done
python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-0 build/pixels-1 0
```

`NATIVE_METAL_SINGLE_SAMPLE=0` preserves 4× MSAA for the pixel probe only. Also run in new directories without this setting and without the icon file argument to check default sampling and local icons. Report both results. Keep default sampling for Geekbench and avoid exporting the probe override.

Require 21/21 passes in both modes. Follow the [benchmark protocol](benchmarks.md) on AC, above 80% charge, 90 Hz, after five idle minutes. Use the same Geekbench 7.1 version and confirm you allow online result submission. Point to the actual arm64 executable. The runner alternates three pairs, preserves logs and compares medians. Use a new log directory each time.

Keep raw logs local because they can include private claim links. If the runner prints `uploaded, no public result ID`, report that the public page could not be verified. Omit links with ID 0.

```bash
unset NATIVE_METAL_SINGLE_SAMPLE
gb='/Applications/Geekbench 7.app/Contents/Resources/geekbench_aarch64'
sysctl debug.x1e_cdsp_stats debug.x1e_tsens_max_mc
ioreg -lw0 | grep '"X1EGpuResets"'
python3 tools/cdsp-npu/tests/measure.py metal "$gb" build/metal-ab
grep -hE 'VERIFY GRAPH|ROUTE GRAPH|GPU Score' build/metal-ab/*.log
sysctl debug.x1e_cdsp_stats debug.x1e_tsens_max_mc
ioreg -lw0 | grep '"X1EGpuResets"'
```

`NM_V2_NPU_OFFLOAD` defaults to 0. The runner toggles 0/1 for the test process only and enables statistics and first-frame DualCheck. Look for `VERIFY ... PASS` followed by `ROUTE ... -> NPU` for the same graph. By default the warm NPU time must be at most 95% of the GPU time. Incorrect or slow graphs fall back to GPU, as observed with Background Blur. The runner rejects missing verified routes or graph activity in the control. Check that `invErr` and GPU resets do not increase. Record raw scores, result URLs and temperatures. Report graph latency, overall score and GPU-only scores separately.

## 6. Roll back in reverse order

1. Stop tests. If you switched ANE services, run the following in terminal B. Confirm both Apple services are enabled again and `com.x1e.aned` is unloaded. Check after an interrupted install too. Retain the original configuration backup.

```bash
bash tools/cdsp-npu/ane_system/rollback-aned.sh
sudo launchctl print-disabled system | grep -E 'apple.ane|x1e.aned'
```

2. Close clients of the experimental plugin. If you replaced a bundle, substitute the complete backup path printed by the installer for `bak` on the Yoga. Verify the backup first, preserve the test version and restore the original. If there was no previous plugin, use the safe entry and move only the newly installed bundle aside.

```bash
dst=/Library/GPUBundles/NativeAdrenoMetalV2.bundle
bak="/Library/GPUBundles/.NativeAdrenoMetalV2.bundle.bak-YYYYMMDD-HHMMSS"
sudo codesign --verify --strict "$bak" &&
  sudo mv "$dst" "$dst.test-$(date +%s)" &&
  sudo mv "$bak" "$dst" &&
  sudo touch /Library/GPUBundles/NativeAdrenoMetal.publish
```

3. Press Ctrl+C in terminal A. Verify npud has exited and `activeNpu=0`, then restore the original switch values (defaults below) and runtime. The script removes only files absent before installation and retains a timestamped backup. If the desktop is inaccessible, use your known-good system or safe entry. Reboot to clear CDSP state and follow the installation guide to restore the kernel without changing BootOrder.

```bash
sysctl debug.x1e_cdsp_stats
sudo sysctl debug.x1e_cdsp_irq=0
sudo sysctl debug.x1e_cdsp_coherent=0
sudo bash tools/cdsp-npu/runtime.sh restore
```

<a id="autostart"></a>

## Start the NPU at boot

Install the runtime with `runtime.sh install` from section 3 and skip the persistent switch in section 4. If you already made that switch, run `rollback-aned.sh` first. Then:

```bash
sudo bash tools/cdsp-npu/autostart/autostart.sh install
sudo bash tools/cdsp-npu/autostart/autostart.sh start    # now, or wait for the next login
bash tools/cdsp-npu/autostart/autostart.sh status        # as an admin user, or with sudo
```

The [session script](../../tools/cdsp-npu/autostart/session.sh) waits for a login, then runs `boot.sh` for the settling time and the single PAS attempt. It starts `x1e-npud`, checks that HMX is online and only then switches the two Apple services. The switch lasts for the current boot. Nothing is written to launchd's persistent disabled state and no lock file is left behind. If any step fails, the Apple services are restored. On a kernel without the CDSP driver, or on a system other than 26C*, the script exits without changing anything.

If the machine has several boot entries and only EL2 should start the NPU, use `install --el2-only`. The log is `/var/log/x1e-npu.log`. `stop` ends the NPU services for this boot and restores the Apple ones. `restore` stops them and removes the installed files. To update the runtime, run `restore` first and `install` again afterwards. Measured on the 83ED with 26C60 and an EL2 kernel, where the NPU is ready about a minute and a half after login. Not tested on EL1 yet.

<a id="boot-guard"></a>

## Updating existing startup jobs and rolling back

Use this only on an 83ED running 26C60 with a working VPU driver and matching NPU services already installed. Verify that `org.x1e.cdsp-npu` runs `x1e-cdsp-npu-boot.sh` once at load and `com.x1e.npud` runs `x1e-npud-launch.sh`. Keep the original boot entry and a recovery kernel. Use this procedure separately from the foreground steps in section 3.

Run `sudo bash tools/cdsp-npu/manage-boot.sh install`. It backs up both wrappers in `/private/var/db/x1e-cdsp-boot.previous` and replaces them for the next boot. The plists and enabled states stay intact. To roll back, run `sudo bash tools/cdsp-npu/manage-boot.sh restore`. The Yoga passed installation, duplicate rejection, hash-checked rollback and reinstallation.

Inspect `sysctl debug.x1e_vpu_status debug.x1e_cdsp_stats` and `/usr/local/bin/x1e-ane-stat`. The boot job sleeps 60 seconds, waits up to 90 seconds for WindowServer and the VPU (`st=20 err=0` and `sysErr=0`), then rechecks after three seconds. Only PAS 0 permits a single initialization request. The npud wrapper requires firmware mode 1, `stage=11 glinkUp=1`, `rootPdStage=5`, IRQ and coherency. If the VPU stays idle or the checks time out, the NPU can remain unavailable. Inspect the logs and roll back instead of retrying PAS.
