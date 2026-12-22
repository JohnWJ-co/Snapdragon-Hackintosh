<!--
简体中文 / 繁體中文 / English — 任选一种语言填写 · 任選一種語言填寫 · Fill in any one language.
没有跑分对比的 PR 不会被合并 · 沒有跑分對比的 PR 不會被合併 · PRs without before/after benchmarks will not be merged.
See CONTRIBUTING.md / CONTRIBUTING.zh-TW.md / CONTRIBUTING.en.md
-->

关联 issue / Related issue: <!-- 关联问题用 Refs #编号。实机确认已解决时用 Fixes #编号。 / Use Refs #N for related issues. Use Fixes #N once the fix is verified on hardware. -->

## 改动说明 · 改動說明 · Summary

<!-- 做了什么、为什么 · 做了什麼、為什麼 · What and why
     同类排查：同一根因的其他位置及处理；因根因修复而删除的旧规避 · Same-cause sites and workarounds removed -->

## 验证 · 驗證 · Validation

<!-- 按 CONTRIBUTING「回归、同因与证据规则」填写：
     • 宿主测试：实际运行的测试命令与结果；新增测试在修复前失败/修复后通过；
     • 真机回归：受影响场景修改前后结果与基本检查；未执行的物理检查标 PENDING_USER；
     • 性能/功耗（如适用）：方法、样本数、中位数/范围及相关指标；
     • 未测试范围与阻塞项。
     Per CONTRIBUTING "Regression, same-cause and evidence rules":
     • Host tests actually run, with commands/results; new tests fail before / pass after;
     • On-device regression before/after and basic checks; unexecuted physical checks marked PENDING_USER;
     • Performance/power where applicable (method, sample count, median/range, related metrics);
     • Untested scope and blockers. -->

## 测试环境 · 測試環境 · Test environment

- 机型 / Model & RAM:
- macOS 版本 / version & build:
- 启动项与参数 / Boot entry & args:
- 基线提交 / Baseline commit (main):
- 本 PR 提交 / This PR commit:
- 电源 / Power: AC · 刷新率 / Refresh: 90 Hz

## 跑分对比（必填）· 跑分對比（必填）· Benchmarks (required)

每项至少 3 次取中位数 · 每項至少 3 次取中位數 · Median of ≥ 3 runs. Method: `docs/*/benchmarks.md`

| 项目 · Item | main（前 · before） | 本 PR（后 · after） | 变化 · Δ |
| --- | ---: | ---: | ---: |
| GB7 CPU Single-Core | | | |
| GB7 CPU Multi-Core | | | |
| GB7 Metal | | | |
| GB7 OpenCL | | | |
| GPU BW `BENCH_BW_VEC4` (GB/s) | | | |
| Safari drag avg FPS / 1% low | | | |
| 专项指标 · Feature-specific metric | | | |

- Geekbench Browser 链接 / links:
- 原始数据 / raw data (`tools/perf-suite/run-full-benchmark.sh` output):
- `pixel_regression`（涉及 GPU / 显示时必填 · required for GPU/display）: __ / 21

## 检查清单 · 檢查清單 · Checklist

- [ ] 附上了前后对比数据 · 附上了前後對比數據 · Before/after benchmark data attached
- [ ] 没有提交 `config/machine.env`、序列号、UUID、密码、密钥、内网 IP · No machine.env, serials, UUIDs, passwords, keys or private IPs
- [ ] 没有写固件分区 / 改 BootOrder / 放宽 NVMe 写白名单 · No firmware writes, BootOrder changes or wider NVMe write whitelist
- [ ] 没有复制 Linux / Windows / GPL 代码进 Darwin 源码，没有提交 Apple 或厂商文件 · Clean-room; no Apple/vendor files
- [ ] 新启动参数的默认值保持原有行为 · New boot-args default to existing behavior
- [ ] 文档已同步三种语言（或请求协助）· Docs updated in all three languages (or help requested)
- [ ] 成绩下降 > 2% 时已说明原因 · Regressions > 2% explained
- [ ] 已列出同一根因的其他位置与删除的旧规避 · 已列出同一根因的其他位置與刪除的舊規避 · Same-cause sites and removed workarounds listed
- [ ] 已写明未验证/`PENDING_USER` 范围 · 已寫明未驗證/`PENDING_USER` 範圍 · Untested / `PENDING_USER` scope stated
