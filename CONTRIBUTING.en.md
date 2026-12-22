# Contributing

[简体中文](CONTRIBUTING.md) · [繁體中文](CONTRIBUTING.zh-TW.md) · **English**

Thanks for helping improve Snapdragon Hackintosh! So that every change can be **verified, rolled back and compared**, please follow these rules when you open a PR.

## Requirements for every PR

### 1. Before/after benchmarks (required)

**PRs without comparison data will not be merged.** Even if a change looks unrelated to performance (a driver bug fix, say), show that it doesn't cause a regression.

- Follow [docs/en/benchmarks.md](docs/en/benchmarks.md): on **the same machine under the same conditions**, measure `main` first, then your branch.
- Run each test at least 3 times and report the median.
- Fill in the table below, link the Geekbench Browser results, and attach the raw output of `tools/perf-suite/run-full-benchmark.sh` (as an attachment or a Gist).

| Test | main (before) | This PR (after) | Δ |
| --- | ---: | ---: | ---: |
| GB7 CPU single-core | | | |
| GB7 CPU multi-core | | | |
| GB7 Metal | | | |
| GB7 OpenCL | | | |
| GPU BW `BENCH_BW_VEC4` (GB/s) | | | |
| Safari drag avg FPS / 1% low | | | |
| Feature-specific metric (Wi-Fi throughput, boot time, power, …) | | | |

- If the change touches the GPU or display, also attach the `pixel_regression` result (must be 21/21).
- If any result drops by more than 2%, explain why and what the trade-off buys (correctness or stability, for example).

### 2. Describe the test environment

Model and RAM, macOS version and build, boot entry and boot args, commit hashes, whether the laptop was on AC, and the refresh rate.

### 3. Stay safe

- No writes to firmware partitions, no BootOrder changes, and no widening of the NVMe write whitelist.
- For changes to the boot chain or NVMe, explain how a user recovers if something goes wrong.

### 4. Protect privacy and secrets

- **Never commit** `config/machine.env`, serial numbers, MLB, ECID, volume UUIDs, Wi-Fi passwords, SSH keys, private IP addresses or personal paths.
- Redact logs and screenshots before uploading. About This Mac shows the serial number, so always cover it.

### 5. Licensing and clean-room rules

- Linux / Windows drivers and ACPI tables are specifications only. **Do not copy their code into the Darwin sources.**
- When adapting MIT / BSD / APSL code, keep the original copyright header and credit the source. GPL code may only be used as a separate component.
- Never commit Apple system files (IPSW, kernelcache, KDK, dyld cache) or Qualcomm / Lenovo firmware.

### 6. Code and commits

- One topic per PR. Open an issue to discuss large changes first.
- Put new boot args in `config/unixnu.toml` and document them in the PR. Defaults must keep the existing behavior.
- Logic that can be unit-tested on the host (for example `tools/stage1-kc/native-*/test_*.c*`) needs tests that pass under ASan / UBSan.
- Kernel changes go into `patches/xnu-x1e/` as patch files and must be added to `series`.
- If you change user-visible behavior, update the docs in all three languages (简体中文, 繁體中文, English). If translating is a problem, ask a maintainer for help in the PR.

### 7. Regression, same-cause and evidence rules

- **Host tests must be able to fail.** New deterministic tests should fail on the pre-fix code (or on a plausible mistake) and pass after the fix; run them under ASan/UBSan where supported. A test that only restates a constant or cannot fail is not evidence.
- **Device regression must state scope.** For an affected scenario, record before/after results on the Yoga and list the basic checks that were run (boot to desktop, display/input, Wi-Fi reconnection, audio, charging, camera when relevant). If a physical check (GUI app, hotplug, unplug, reboot) cannot be performed, mark it `PENDING_USER` and give the exact command/step; do not claim it passed.
- **Fix the class, not one instance.** Name the root cause and list every other site with the same cause (or say none found with paths checked); remove delays, retries, slower polling or special cases that the root-cause fix made unnecessary.
- **Performance and power need comparable numbers.** State the metric, tool and conditions; give before/after results and, where available, the same-machine Ubuntu reference; for a varying metric take at least five samples per set and report median and range; also show related metrics did not regress.
- **Mark claims.** Use `[measured]`, `[upstream]` or `[inference]` in evidence notes; state unverified scope and stale/blocked items explicitly.

## Regression and same-cause evidence checklist

Before opening a PR, confirm:

1. Affected host tests were run after the last edit; new tests fail before the fix.
2. The affected device scenario and any basic checks are listed before/after; unexecuted physical checks are `PENDING_USER`.
3. Same-cause sites are fixed or listed, and workarounds removed by the fix are named.
4. Benchmark/power numbers have method, sample count, median/range and related metrics.
5. Untested scope is explicit; nothing is marked passed unless actually run.

## Reporting issues

Use the issue template and include your model, macOS version, boot entry, and the log from `sudo tools/fetch-xnu-log.sh` (**with serials and UUIDs removed**).

## Code of conduct

Be kind and keep discussion about the work, not the person. This is an independent, non-profit community project with no affiliation to Apple, Qualcomm or Lenovo.
