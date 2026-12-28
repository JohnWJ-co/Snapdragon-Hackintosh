# EL2 V5 夜间自主推进早报（2026-12-28）

- **做完了什么**：已完成自检、**T1**（`2afa76b`）、**T2**、**T3**、**T4 双次上机**（含 **T16** EL2 GB7 单轮、像素、**T8**、温控、恢复自检）、**T5**、**T6-③ & PR 138**、**T7**（4 套变体全过，原装已还原）、**T11 离线**（`no-pfz`/`with-pfz` + 4.3/4.4 + panic）、**T12-A/B 离线与 C 启动链审计**（因 3 项硬阻断今晚暂缓上机）、**T13 离线**（`build/el2-usbc-r1/` 90 成员 + 4.3/4.4）、**T14 离线**、**T10 预研**、**T15（第 7/8 次上机：A/B/C 实测验收 + D 批离线单测）**、**T17**、**T18**（离线加固）。总上机 **`8 / 10`** 次（剩 2 次余量未用）。
- **Geekbench 7 四项和对照**（**EL2 线与主线严格分表，以下均为靶机单轮 `实测`，全程 `thr=0`，0 GPU 错误/重置**）：
  - **EL2 线**（对照 EL2 `r2` 单轮 `2,169 / 16,234 / 21,258 / 15,803`，-2% 界线 `2,126 / 15,910 / 20,833 / 15,487`）：`el2-cpugpu-r1` 单核 **`2,231`**（+2.86%）/ 多核 **`16,485`**（+1.55%）/ Metal **`21,391`**（+0.63%）/ OpenCL **`15,866`**（+0.40%）；T7 变体 1 Metal **`21,570`** / OpenCL **`16,026`**；T7 变体 3 Metal **`21,687`** / OpenCL **`15,753`**。
  - **主线 26C60**（对照 12-20 中位数 `2,176 / 16,399 / 20,668 / 15,679`，-2% 界线 `2,132 / 16,071 / 20,255 / 15,365`）：干净主线 `xnu-ir6-0ad28bb8` 原装 **`2,217 / 16,222 / 20,723 / 15,691`**；干净主线 + C 批 `bundle-c-batch-no104` Metal **`20,758`**（+0.17% vs 原装）/ OpenCL **`15,684`**（-0.04% vs 原装）；B 批内核（不合）单核 `2,149` / 复测 `2,152`、多核 **`15,434` / `15,117`**、Metal `20,476`、OpenCL **`14,800` / `14,787`**（B 批 + C 批 Metal `19,845` / OpenCL `14,760`）。
- **合并了哪些 PR（编号、合并提交）**：今晚共合并 **5 个**通过全部门槛的 PR 至 `sqlsec/Snapdragon-Hackintosh` `main`（当前 `origin/main` = **`287888cab4aa6b9285dd2ace34a462cb0f1e3ffe`**）：**#149**（`84e2716a53d2e1b53490ccfdb6d71a4728161011`）、**#136**（`7f5302752b45ad3ff1b0335dc06418ce18df099b`）、**#147**（`e2aaa2b215848e31214a517b2d91771f25ea7be4`）、**#123**（`4ea573a8d5578bb0281d222b06793e21df935368`）、**#125**（`287888cab4aa6b9285dd2ace34a462cb0f1e3ffe`）（开工前 #103 已合为 `d503a34e`）。**未合并**：#94（回归）、B 批 9 PR（多核/OpenCL 退化 >5%）、#104（破坏 `photos/frontend.patch`）、D 批 7 PR（需用户在场）。
- **靶机现在的状态**：Windows 11；`menu 2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9`；`ESP free 394 MB`；`one-shot pending: False`；`battery 79%, on mains: True`；`windows up since 12/28/2026 21:03:18`；原装 `X1EAudio.driver`（`d593b2c0…`）与 `NativeAdrenoMetalV2.bundle`（`d48d3d06…`）均已还原校验；本机 `build/el2-e1a-stage/` 与冻结 `r2` 逐字节一致；M1 Max `/tmp/x1e-*` 无残留。
- **需要用户亲眼看的**：① 闪屏四处检查点（物理面板效果**待用户确认**，VNC 抓图不代表面板不闪）：登录界面、桌面、应用启动台、拖窗口；② PR 135 毛玻璃/侧栏灰线、PR 134 低电量外放、D 批合盖/睡眠；③ 靶机未装 Firefox/Zen（不下载），PR 136 网页渲染与 PR 147 HEIC 打开体感待你亲眼看；④ T4-1 VNC 抓拍时可见 OrbStack 许可证提示（未操作）。
- **需要用户决定的**：① **建议将 `build/el2-cpugpu-r1/` 设为新的正式包**（硬门槛与 T16 全过，待你确认闪屏）；② 是否合并纳入 T5 轻载升频保护、T6-③+PR 138 零 SMC 双环抢占、T11（`no-pfz` 或 `with-pfz`）；③ T1 未跟踪文件提交清单与 T6 ①② 方案对比（其实 ③ 已通无需动红线）；④ 是否将 T17-1/3/4 开 PR、T17-2 等 issue 153 报告者复测；⑤ 后续排期 PR 94 修复、B 批退化二分定位、PR 104 对齐、T12 解锁路线（Linux `early_boot`/attach + UEFI `QCOM_SCM_PROTOCOL` + XNU 接入）及 T18 上机验收。

---

## 开工只读自检（第 2 节，`实测`，2026-12-28）

- **冻结包清单校验**：`build/el2-ios-mirror-r2/stage/manifest.txt` 校验通过，且与 `build/el2-e1a-stage/manifest.txt` 逐字节一致。
  - `darwinboot-el2.efi`：`c17fa22396c07cbf7e09f715e30f8c58240e9f4777c106e35f5013bbc77ce31e`
  - `xnu-el2.macho`：`28debe58e5c563ae01161940daee22d7a053d82ec88b1d993b7557b14d919780`
  - `xnu-el2.macho.adt`：`7e19ced03b690e4e21924faa4e62fd981b87961ff62891a9442edbe99b6ff784`
  - `xnu-el2.macho.trustcache`：`3b2df38aad056551d33425bd9d5e813594fc1f423b932266712f5eb02f976231`
  - `xnu-el2.macho.gpuaddon`：`c5a99886cde4678b4825a01348246da50baad17ec945a20c8c4fbbdf1bd3cf42`
  - `el2.toml`：`331447f5ad17b95aab95cffb85aadcd0dbc50f758c761aa71fb180c84277627e`（`bt3b-el2` 参数长度 `956 B`，加恢复自检参数后 `983 B < 1023 B`）
  - `live.toml`：`2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9`
- **开发机编译条件**：`grep -q '^xnu ' /proc/modules` 返回未运行，可以编译与运行 QEMU。
- **靶机状态（`tools/stage0-el2/target.sh status`）**：
  - `menu 2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9`
  - `ESP free 394 MB`
  - `one-shot pending: False`
  - `battery 79%, on mains: True`
  - `windows up since 12/28/2026 12:33:53`
- **参考机 M1 Max**：参考 Apple Silicon Mac（SSH）连通，macOS 27.2.1 (`26B131`)，Xcode 27.3 (`27C47`)，`/tmp` 所在卷剩余 `83 GiB`。
- **公开仓库与 PR/Issue**：`sqlsec/Snapdragon-Hackintosh` `main` = `d503a34ecb28`；T2/T6/T7/T15 相关 PR head 核对一致；22 个 open issue 最新更新停在 `2026-12-28T09:50–09:55Z`（暂无新复测留言）。

---

## 上机次数台账（上限 10 次）

| 序号 | 任务 | 开机目的 | 包哈希（KC / 菜单） | 预计时长 | 结果 | 回退确认 |
| ---: | --- | --- | --- | --- | --- | --- |
| 1 | T4-1 + T16 + T8 | 验证 `el2-cpugpu-r1`（145/137/150/151/124）：冷机 GB7 单轮、timebase、像素回归、Dock/闪屏间接计数、T8 取证、10m CPU + 10m 混压温控 | KC `34f485e0…` / `el2.toml` `331447f5…`（与 r2 逐字节一致） | ~45 分钟 | 通过（硬门槛全过；面板闪屏待用户确认） | 已回 Windows，`menu 21949782…`、`one-shot pending: False`、0 panic |
| 2 | T4-2（恢复自检） | 在 `el2-cpugpu-r1` 上仅追加 `x1e-gpu-recover-selftest=1`，验证 EL2 非 ZAP 软复位、SPI 300 fence 中断与 GPU 渲染 | KC `34f485e0…` / `el2.toml` `208565fd…`（983 B < 1023 B） | ~10 分钟 | 通过（`boot-selftest` 软复位+IRQ PASS，21/21 渲染 `[ok]`，自检外零新增复位） | 已回 Windows，`menu 21949782…`、`one-shot pending: False`、0 panic、`el2-e1a-stage` 已恢复 r2 |
| 3 | T5（轻载升频） | 验证 `X1ECursorBoostPolicy.h` 接入四处光标路径 + `X1ECursorBoost` 计数器：静置 60 s 降档、动光标 10 s 立即升频不掉帧 | KC `99b0a9ab…` / `el2.toml` `331447f5…` | ~15 分钟 | 通过（静置降 `390 MHz`、动光标升 `1250 MHz`、0 错误/复位/SMC；本次动画窗口 `swapSkip=0`） | 已回 Windows，`menu 21949782…`、`one-shot pending: False`、0 panic、`el2-e1a-stage` 已恢复 r2 |
| 4 | T6-③（无 SMC 抢占） | EL2 下跳过 `openCpAperture()`（零 SMC）并设 `x1e-gpu-preempt=3`，实测抢占自检能否通过（失败即关不重试） | KC `80ba4caf…` / `el2.toml` `b8ffe971…`（968 B < 1023 B） | ~10 分钟 | **通过**（零 `CP_SMMU_APERTURE`、`X1EScmCalls=0`、`DUAL-RING LEVEL-1 PREEMPTION SELFTEST PASS`、`active=1 dead=0 cpSw=9 tmo=0`） | 已回 Windows，`menu 21949782…`、`one-shot pending: False`、0 panic、`el2-e1a-stage` 已恢复 r2 |
| 5 | T6-PR138（145+137+138+零 SMC 抢占） | 验证 `145+137+138` 叠加与 T6-③ 零 SMC 抢占：`cross_ring_reads` 跨环读同步与 `pixels_default` 回归 | KC `cff02da1…` / `el2.toml` `b8ffe971…`（968 B，`x1e-gpu-raw` 默认 `1`） | ~12 分钟 | **通过**（`cross_ring_reads` 0/60、`X1EGpuRawErrors=0`、`X1EScmCalls=0`、`cpSw=2190 tmo=0`） | 已回 Windows，`menu 21949782…`、`one-shot pending: False`、0 panic、`el2-e1a-stage` 已恢复 r2 |
| 6 | T7（Metal 插件修复） | 冻结 r2 上备份原装 `NativeAdrenoMetalV2.bundle`，依次测原装及 4 套新插件的 8 探针、像素回归、GB7 Metal/OpenCL 单轮（Firefox 若已装） | r2 KC `28debe58…` / `el2.toml` `331447f5…` | ~30 分钟 | **通过**（变体 1/3 全 10/10 零错且 GB7 全超界线；变体 2 不含 memoryless 按预期 2 项报不支持；变体 4 不含 PR 135 的 5 项全零错；均 `18/21` 无退化；未装 Firefox/Zen） | 原装插件已还原 `d48d3d06…`，`t7-xnu.log` 0 panic，已回 Windows `menu 21949782…`、`one-shot pending: False` |
| 7 | T15 A+B+C（主线隔离验收） | 经 `EL2B/xnu-el1.macho` 一次性启动 `feat/t15-batch-b`（含 `X1E_USB4=1`，113 成员、`kern.uuid=f87f83c3…`），不碰 `Payloads/`；验 B 批 9 PR + 系统项 + 主线 GB7、A 批 `X1ERoundedCorners.app` & `X1EAudio.driver`（测完还原）、C 批 `bundle-c-batch-no104`（5 探针 + 主线 GB7，测完还原） | 主线 KC `69b33d88…` / `control.toml` `c3025cb5…` / `live.toml` `21949782…` | ~35 分钟 | 完成（PR 149 通过并已合为 `84e2716a`；PR 94 丢失 `vmvc`/`volm`/`mute` 回归不合；B 批多核/OpenCL 两轮均跌 >5% 不合；C 批 5 探针零错但受 B 批内核污染，转第 8 次干净主线复测） | 原装 Audio(`d593b2c0…`)/Metal(`d48d3d06…`) 已还原，`t15-b-xnu.log` 4,243 行 0 panic，已回 Windows `menu 21949782…`、`one-shot pending: False`、`el2-e1a-stage` 还原 r2 |
| 8 | T15-C 干净主线复测 + B 批对照 | 仅一次性启动日常干净主线 `xnu-ir6-0ad28bb8`（`live.toml` 原项，不改 `Payloads/` 或 `live.toml`）：测干净主线原装插件 GB7 四项对照 B 批，再测 `bundle-c-batch-no104`（`412c80ba…`）Metal/OpenCL 单轮 GB7 与像素回归（测完还原） | 日常主线 `xnu-ir6-0ad28bb8` / `control.toml`=`live.toml` `21949782…` / C 批插件 `412c80ba…` | ~25 分钟 | **通过**（原装 `2,217 / 16,222 / 20,723 / 15,691` 实锤 B 批退化；C 批 Metal `20,758` +0.17% / OpenCL `15,684` -0.04%、像素 `18/21` 仅 `{04,13,17}`、0 错误/重置；已合 PR `136/147/123/125`） | 原装 Metal `d48d3d06…` 已还原验签、`/tmp/x1e-t15c-clean` 已清、代理全关，`t15-c-clean-xnu.log` 3,968 行 0 panic，已回 Windows `menu 21949782…`、`one-shot pending: False`、`el2-e1a-stage` 还原 r2 |

当前已用：`8 / 10`（剩 2 次余量未用；T12-C 因 3 项硬阻断今晚暂缓上机）。

---

## 任务进展明细

```text
任务：T1
结果：通过
证据：tools/stage0-el2/save-v4-patches.sh 补齐 0014–0018 并验证输出 "v4 patches rebuild all trees cleanly"（总 8090 行）；
      diff -rq 复核 stage1-kc / patches/xnu-x1e / stage1-kernel 每一项均已对应到 patches/xnu-v4/0001..0018；
      r2 原始快照备份于 build/el2-cpugpu-r1/patches-r2-snapshot/；
      本地提交 2afa76b（16 files changed, 2096 insertions(+), 109 deletions(-)，敏感信息扫描 0 命中，未 push）。
没验证的：无（纯离线归档与 round-trip 还原校验）。
需要你决定的：其他未跟踪目录/文件未自动提交，请醒后决定（已排除本地敏感文档与临时杂项）。
  - 建议提交：patches/efi/el2、patches/xnu-el2、tools/stage0-el2/build_v5_*.py、docs/handoff/（排除未审计草稿）、research/2026-12-28-el2-*
  - 建议忽略/清理：临时杂项文件与目录
下一步：T2 合入 PR 145、137、150、151、124 并构建 build/el2-cpugpu-r1/。
```

```text
任务：T2
结果：通过（离线 + QEMU）
证据：PR 145/137 合入 build/xnu-v4（手工合并 test_scanout_fences.cpp，保留两边用例）；4.3 全部 8/8 ASan+UBSan PASS（t2-host-tests.log）；
      改名 0 fuzz 套入 0050（PR 150）/ 0051（PR 151）/ 0052（PR 124），test_x1e_mmap_align.c T1–T6 ALL PASS；未套 0045；
      tools/stage0-el2/build_v5_cpugpu_r1_kc.py 全量清 obj 构建成功（89 成员、el2.toml 逐字节同 r2、live.toml 21949782…、ADT 仅 random-seed 差异）；
      llvm-nm 核对 ml_timebase_fast_trap / x1e_range_tlbi_available / x1e_mmap_large_align / _sysctl__kern_hv_support / _nullfs_vfsops 全部存在；
      KC SHA-256：34f485e0028fa4199cbadcd75821377bfee0f026e96799e7cdd917b60bc5d916；
      QEMU 4.4 双回归 PASS（cg-hv=0, cg-lnx=0；2027520 pages adopted, 0 refused；HVREF V2 PASS；HVLIB LINUX cpus=1/4 PASS；0 panic），日志：research/2026-12-28-el2-cpugpu/t2-qemu-{hv,lnx}.log；
      save-v4-patches.sh 追加 0019–0024 归档并通过 round-trip 校验（9126 行）。
没验证的：GPU 与显示行为（QEMU 关闭探测，待 T4 靶机验证）。
需要你决定的：无。
下一步：T4 第 1 次上机。
```

```text
任务：T3
结果：通过（离线 + M1 Max）
证据：M1 Max /tmp/x1e-t3a-* 编译 pixel_regression、tbcost、tbver、test_x1e_mmap_align 并验签，拷回 build/el2-cpugpu-r1/probes/，已清理 M1 Max 临时目录（M1MAX_T3A_CLEAN）；
      M1 Max 自比 ref-m1max-21（tol=2）：21/21 PASS，0 错像素（research/2026-12-28-el2-cpugpu/t3a-m1max-selfcheck.log）；
      新增 tools/lab/el2-pixel-regression.sh 与 tools/lab/el2-thermal-soak.sh（零字面私网 IP，均过 bash -n 与 --check）；
      生成 T3-C 独立恢复自检 stage：build/el2-cpugpu-r1-recover/stage/（仅追加 x1e-gpu-recover-selftest=1，args=983 B < 1023 B，el2.toml sha=208565fd…，manifest 校验通过）。
没验证的：靶机执行（待 T4）。
需要你决定的：无。
下一步：T4 上机。
```

```text
任务：T17（issue 立项 5 项，纯离线，未开 PR / 未回复 issue）
结果：通过（离线分支 + 单测 + 审阅）
证据（均在隔离克隆 build/mainline-int/）：
  - T17-1（issue 154）：分支 feat/t17-1-issue154-gpu-fw 提交 83a9174；build-kc-x1e.sh 找不到 GPU 固件改为先解压 .zst、仍缺失直接报错停下；3 场景（原文件 / 仅 .zst / 都缺失）单测全过。
  - T17-2（issue 153）：分支 feat/t17-2-issue153-bt-dlc 提交 12543a9；单独取出 PR 120 提交 aa4f55f（LE Data Length Change 事件）；clang -fsanitize=address,undefined 跑 test_bt_h4_dlc 112 checks PASS（不依赖 PR 120 其他提交）。
  - T17-3（issue 144）：分支 feat/t17-3-issue144-menubar 提交 f3997bc；三语 install.md 写明紧凑菜单栏全屏留约 35 pt 取舍及恢复 Assets.car 步骤。结论：SkyLight 依据 Eraserhead_1986 SVG 刘海高度算菜单栏高度，不改系统私有框架无法同时“压低菜单栏且全屏完全顶边”，只写文档结论。
  - T17-4（issue 102）：分支 feat/t17-4-issue102-gamut 提交 5883a2a；三语 install.md 补注 safe 启动项配预编译 CPU 插件仍可能触发 b3a8 黑屏（标“待验证”）。
  - T17-5（issue 112，PR 97 审阅结论）：tools/macos/x1e-clock-floor.sh 存在两项隐患：
      1. tmp + mv -f 缺 fsync 文件与父目录，断电可能落空文件导致退回 floor=0；
      2. 缺少未来时间上限校验：若某次时间被误设到远未来（如 2099 年），candidate >= prev 会永久污染 /private/var/db/x1e-clock-floor.epoch，此后每次开机反而把正常 NTP 时间强行拉回远未来；建议仅接受来自已校准 NTP 的时间戳或加最大单步上限与手动 reset 开关。
没验证的：T17-2 无同款 BLE HID 鼠标（合并前需等报告者复测）；T17-4 未在 safe 启动项实机复测。
需要你决定的：是否将 T17-1 / T17-3 / T17-4 开 PR；T17-2 等 issue 153 报告者复测后再定。
下一步：继续 T4 与 T18。
```

```text
任务：T18（在线更新，纯离线；未上机 / 未开 PR / 未发 Release）
结果：部分（4 项安全加固 + TDD 单测 + 虚拟 ESP 演练通过；完整 QEMU 启动 PR 86 UniXNU.efi 待验证）
证据（隔离克隆 build/mainline-int/ 分支 feat/t18-ota-hardened，保留 matyle PR 86/87 原提交，新提交 2437bb4）：
  - #1 公开发布白名单：publish_release.py github 模式加 public_github_only=True 与 validate_github_release_assets() 双重门禁，拒绝 kc-x1e.macho / .gpuaddon / .adt / .trustcache / initramfs.img / join.txt / .mbn。
  - #2 Ed25519 验签与防降级：ota_hardening.py verify_signed_manifest() 在 ESP 存在 ota_ed25519.pub 时于写 ESP 前强制验签（拒无签/错签/篡改 1 字节/旧版本冒充，仅允许 ESP 存在 allow_downgrade 时手工回退）。
  - #3 双槽试用自动回退：TrialBootState（X1ETRLB1 + IEEE CRC32 双槽 A/B），连续 2 次未确认健康第 3 次自动返回 macos-prev；已修复 CONFIRMED 优先级竞争。
  - #4 .gpuaddon 保护：字节相同时保留，不同且无 ESP allow_gpuaddon_replace 确认文件时硬拒（不从不可信清单读确认标志）；缺失时保留现有文件。
  - 测试：test_ota_hardening.py 5/5 PASS（TDD 先红后绿）；test_wifi_updater.py PASS（已验证默认拦截不同 .gpuaddon、确认后放行）；test_unixnu_mailbox ASan+UBSan PASS；t18-e2e.log 验证 Flow A（签名更新→试用→确认）、Flow B（坏内核 2 次失败→第 3 次自动回退）、Microsoft/Limine/BootOrder/gpuaddon 零改动。
没验证的：将 PR 86 patch 编入 UniXNU.efi 后在 QEMU 跑完整 FAT32 ESP + iSC 分区启动流程（待验证）；第三步“Yoga 本机自编译内核”可行性调查尚未展开；靶机实机待用户在场。
需要你决定的：后续何时把试运行状态机下沉进 C 版 UniXNU.efi 并在你在场时上机验收。
下一步：进入 Phase 2（T5 轻载升频、T6-③ 抢占尝试、T7 Metal 插件上机、T15 A/B/C 批、离线 T11/T12/T13/T14/T10 与最后 T12-C 上机）。
```

```text
任务：T4（候选包 el2-cpugpu-r1 双次上机）
结果：通过（硬门槛全过；面板闪屏待用户确认）
证据：
  - 第 1 次启动（KC 34f485e0… / el2.toml 331447f5…，48 s 进桌面，立即撤防 debug.x1e_boot_wdog=0）：
    * PR 150/124（t4-boot1-timebase-mmap.log）：mach_absolute_time 37.5 / 37.5 / 37.6 ns（降自 ~298 ns）、mach_continuous_time 39.9 ns、gettimeofday 42.1 ns、tbver samples=51745999 bad=0 ratio=1.000000；test_x1e_mmap_align T1–T6 ALL PASS。
    * T3-A 像素回归（靶机实测 vs ref-m1max-21，tol=2）：原版 pixel_regression 得 18/21 PASS（仅失败历史已知 {04, 13, 17}，0 退化，t4-boot1-pixels.log）；probes.md 加 clear 版 pixels_default 在 M1 Max 与靶机同二进制对照得 19/21 PASS（仅 {04, 13}，第 17 项 0 错像素，t4-boot1-pixels-case17-clear.log）。两种口径均达标。
    * Dock 扫动 10 s（t4-boot1-dock-sweep.log，1472x920 y=890）：WindowServer PID 174 稳定、%CPU 峰值 49.1%（静置 0.0%），gpuMHz 升至 1250（结束后回 390），flips 16246->17221（+975），X1EPresentLatch gpuskip=0 timeouts=0 gaveup=0，X1EGpuManifestTooMany=391 无增长，X1EGpuManifestUnresolved=0；VNC 抓拍确认画面正常（不代表物理面板不闪）。注：日志每秒 dFlips 存在 0 与 351/382 突跳，疑与 IORegistry 刷新/读取时机有关。
    * T3-B 满载温控（t4-boot1-thermal.csv，607 行采样，GPU_BIN=pixel_regression）：cpu 300 采样 max=78.8°C / mean=67.00°C / min=56.5°C / thr=0 / abort=0；cool 15 采样 max=58.9°C / mean=51.45°C / thr=0；mixed 292 采样 max=77.0°C / mean=71.23°C / min=60.1°C / thr=0 / abort=0；CSV 中 gpu_resets 全为 0。（脚本收尾时远端 status 文件已被清理触发 scp 警告并残留 10 个 yes，已手动清理并复核 NONE/NO_YES。）
    * 结束计数（t4-boot1-gpu-start.txt -> t4-boot1-gpu-end.txt）：X1EGpuResets=0、X1EGpuRawErrors=0、X1EGpuRecoveryFailures=0、X1EGpuIrqTimeouts=0、X1EScmCalls=0、X1EDpuFlipFallbacks=0、X1EDpuUnderrunCount=0、X1EGpuManifestUnresolved=0、debug.x1e_memlat_status rc=0/st=0（无 -6）、WindowServer PID=174 不变；t4-boot1-xnu.log（3,604 行，已脱敏）panic_matches=0。
  - 第 2 次启动（恢复自检 el2-cpugpu-r1-recover，el2.toml 208565fd…，983 B，49 s 进桌面，立即撤防 wdog=0）：
    * t4-boot2-xnu.log（3,311 行，已脱敏，0 panic）：
      - no-ZAP[BRINGUP]: RBBM_SECVID_TRUST_CNTL(0x0F400) 0x1 -> 0, RBBM_STATUS3 0 -> 0 (OK)
      - HANG RECOVERY START (reason=boot-selftest) ... scratch=0x5e9a7500 (MATCH!) ... no-ZAP[RECOVERY]: OK
      - *** GPU HANG RECOVERY SUCCEEDED (reason=boot-selftest, resets=1, epoch=1, RBBM_STATUS3=0) ***
      - Post-recovery IRQ verification: PASS (irqFence=2)
    * 恢复后跑 pixel_regression 全部 21 项输出 [ok]（42 个输出文件，退出码 0）。
    * t4-boot2-gpu-start.txt -> t4-boot2-gpu-end.txt：X1EGpuResets 保持 1（自检外零新增）、X1EGpuRecoveryEpoch=1、X1EGpuRecoveryFailures=0、X1EGpuRawErrors=0、X1EScmCalls=0、X1EGpuIrqTimeouts=0、WindowServer PID=174 不变。
  - 收尾：已回 Windows，target.sh restore && status 确认 menu 21949782…、one-shot pending: False、battery 79%、on mains: True；build/el2-e1a-stage/ 已还原为冻结 r2（manifest cmp 一致）。
  - 区分环境：以上均为靶机实测；QEMU 见 T2；M1 Max 自比见 T3。
没验证的：物理面板闪屏（需用户亲眼看登录界面、桌面、应用启动台、拖窗口四处）；WorkBuddy/抖音未安装按规则跳过；合盖睡眠不在 EL2 范围。
需要你决定的：建议将 build/el2-cpugpu-r1/ 设为新的正式包（今晚未替换 build/el2-ios-mirror-r2/）。
下一步：T5、T6 第 ③ 种、T7 上机与 T15。
```

```text
任务：T16（Geekbench 7 单轮，随 T4-1 上机）
结果：通过（四项全部高于 EL2 r2 单轮对照与 2% 界线）
证据（靶机实测，单轮，接电源，90 Hz 内屏，无外屏，日志 research/2026-12-28-el2-cpugpu/t4-boot1-gb7.log）：
  - Single-Core：2,231（r2 对照 2,169 / 界线 2,126，+2.86%）
  - Multi-Core：16,485（r2 对照 16,234 / 界线 15,910，+1.55%）
  - Metal：21,391（r2 对照 21,258 / 界线 20,833，+0.63%）
  - OpenCL：15,866（r2 对照 15,803 / 界线 15,487，+0.40%）
  - 温度与降频：pre-cpu 53.6°C → post-cpu 55.7°C → pre-metal 57.7°C → post-metal 51.7°C → pre-opencl 51.7°C → post-opencl 50.5°C；全程 thr=0；X1EGpuRawErrors=0、X1EGpuResets=0、X1EScmCalls=0。
  - 临时代理（USB 10/100 LAN）跑后已复验 web/secureweb/socks 全部 Enabled: No。
没验证的：无（单轮防退化已通过，无需重跑）。
需要你决定的：无。
下一步：T7 新插件、T15 B/C 批上机时各跑一轮 Metal/OpenCL 或四项对照。
```

```text
任务：T8（重模糊/WebGL 计数采集，随 T4-1）
结果：部分（已取到 EL2 基线计数与 WindowServer nmv2-pass-emit 日志；未跑重模糊+WebGL 复现压测与根因分类）
证据：
  - IORegistry 快照：research/2026-12-28-el2-cpugpu/t4-boot1-t8-{before,counters}.txt；结束时 X1EGpuTlb vaCalls=32901 vaPages=659274 all=5143 batch=1 bFlush=37962 bDrain=203342 bOvl=33149，X1ESurfFence on=1 hits=20790 misses=3 saved=20790。
  - Unified Logging（/usr/bin/log，157 行，research/2026-12-28-el2-cpugpu/t4-boot1-t8-nmv2-log.txt）：WindowServer 末行 submits=19968 gmem=0 sysmem=293060 ... ios_h=0 ios_ah=5 ios_m=54 ios_e=2 ios_rej=41/1/0/0；DesktopSettings 可见 ios_h=26 ios_ah=16 ios_m=6 ios_e=0 ios_rej=0/0/0/0。
没验证的：在重模糊叠加 WebGL 场景下复现掉帧并按原因拆分 ios_m 未命中计数。
需要你决定的：无。
下一步：后续离线分析 NativeMetal IOSurface 缓存命中/驱逐/生命周期路径。
```

```text
任务：T7 / T15-A（离线与 M1 Max 预备编译，利用 T3-B 温控空档完成）
结果：通过（离线 + M1 Max 编译验签；尚未上机）
证据：
  - T15-A（build/t15-batch-a-out/）：M1 Max 隔离编译验签 X1EAudio.driver（universal arm64+arm64e，-Wall -Wextra -Werror，SHA-256 7dad2977…）与 X1ERoundedCorners.app（arm64，SHA-256 8acda977…），已清理 M1 Max。
  - T7 / T15-C（build/el2-cpugpu-t7/，日志 research/2026-12-28-el2-cpugpu/t7-mac-build.log）：
    * 本地 refs/UniXNU_NativeMetal 已有 f884d7e；在 M1 Max /tmp/x1e-t7-work APFS 克隆 mesa 并应用 mesa-85fda3b-loop-fmad.patch，干净重建全部 11 个 Mesa 静态库（不碰 ~/x1e-native-metal/）。
    * 编译验签 8 个新增探针（backdrop_vibrancy、buffer_texture_rows、depth_reuse、framebuffer_fetch_order、gl_depth_steps、random_passes、resource_completion、transient_attachments）。
    * 编译验签 5 套 NativeAdrenoMetalV2.bundle（均 0 x30 left、无 Vulkan/LLVM 依赖）：
      1. bundle-136-135-147（含 memoryless）：ec666d2e…
      2. bundle-136-135nomem-147（不含 memoryless）：818e2d60…
      3. bundle-136-135-147-123-104-125（含 memoryless，分支合并继承自 v1）：fdcf3f99…
      4. bundle-c-batch-no104（136+147+123+125，不含 135）：412c80ba…
      5. bundle-c-batch-with104（136+147+123+125+104，不含 135）：558b592b…
    * 主机单测（research/2026-12-28-el2-cpugpu/t7-host-tests.log）：PR 125 test_bitcode_value_symtab ASan+UBSan T1–T5 ALL PASS；PR 123 test_bicubic_linear PASS。
    * M1 Max 临时目录 /tmp/x1e-t7-work 已删除且无残留构建进程（注意 /tmp/x1e-face-build 与 /tmp/x1e-pt 为更早遗留，未动）。
没验证的：靶机实测与 GB7 Metal/OpenCL（待 Phase 2 T7 上机）。
需要你决定的：无。
下一步：Phase 2 开展 T5、T6-③、T7 上机与 T15 合并。
```

```text
任务：T5（轻载升频，独立候选包 build/el2-cpugpu-t5/）
结果：通过（机制与硬门槛全过；未复现 issue 82 冗余光标 swap 锁频现象）
证据：
  - 代码与构建：X1ECursorBoostPolicy.h 接入 X1EGopDisplay.cpp 四处（6564/6577/7114/7124 行附近，param 与 swap 独立状态机，SnapI2CHID/bus.cpp 不动），导出 X1ECursorBoost 属性，补丁 build/el2-cpugpu-t5/t5-cursor-boost.patch；复用 r1 内核，89 成员 KC SHA-256 99b0a9ab…，el2.toml 与 r2 逐字节一致；r1 源码已还原。
  - 开发机单测（research/2026-12-28-el2-cpugpu/t5-host-tests.log）：8/8 GPU 单测 + test_cursor_boost_policy ASan+UBSan PASS。
  - QEMU 4.4（t5-qemu-{hv,lnx}.log）：cg-hv=0（HVREF V2 PASS、P7A HVLIB PASS）、cg-lnx=0（cpus=1/4 PASS、P7A HVLIB LINUX PASS）、2027520 pages adopted, 0 refused、0 panic。
  - 靶机实测（t5-boost-test.log / t5-gpu-{start,end}.txt / t5-xnu.log 4,449 行 0 panic）：
    * Phase A（静置 60 s）：前 40 s 开机后台活跃停在 1175 MHz，t=46 s 起稳定降至 390 MHz（opp=2），wakeBoost 停在 49 不增，swapReal=1 swapSkip=0。
    * Phase B（10 s 光标/Dock 扫动）：瞬间升频至 1250 MHz（opp=11），dFlips 85–131（均值 ~105 fps，不低于 T4-1），swapReal 增至 874，停下 2 s 回落 800 → 390 MHz。
    * Phase C（30 s 持续刷新 AppKit 窗口但光标静止）：swapReal 保持 874、swapSkip=0、paramReal=0、paramSkip=0；窗口重绘期间 GPU 在 390–1175 MHz 间按需波动（wakeBoost 55→330），停止后立即稳定回落 390 MHz（opp=2）。
    * 硬门槛：X1EGpuResets=0、X1EGpuRawErrors=0、X1EScmCalls=0、WindowServer PID 174 不变。
  - 收尾：已回 Windows，target.sh restore && status 确认 menu 21949782…、one-shot pending: False；el2-e1a-stage 已还原 r2。
没验证的：未用 Firefox/重模糊视频场景验证是否会触发 swapSkip>0（本次纯色 30 fps 窗口未产生冗余光标更新）。
需要你决定的：是否将该保护策略（低风险、无退化）纳入正式候选包。
下一步：T6 第 ③ 种（无 SMC 抢占自检，第 4 次上机）。
```

```text
任务：T6 第 ③ 种（无 SMC GPU 抢占，独立候选包 build/el2-cpugpu-t6/）
结果：通过（保持零 SMC 红线且双环一级抢占自检一次通过；待合入 PR 138 并跑 cross_ring_reads.mm）
证据：
  - 代码与构建：X1EAdrenoCp.cpp:2082 改为 if (preemptArg > 0u && !isEl2MonitorPresent()) openCpAperture();，导出补丁 build/el2-cpugpu-t6/t6-no-smc-preempt.patch；复用 r1 内核，89 成员 KC SHA-256 80ba4caf…，el2.toml（b8ffe971…）仅把 bt3b-el2 的 x1e-gpu-preempt=0 改为 3（968 B）；r1 源码已还原。
  - 开发机单测（research/2026-12-28-el2-cpugpu/t6-host-tests.log）：8/8 GPU ASan+UBSan PASS。
  - QEMU 4.4（t6-qemu-{hv,lnx}.log）：cg-hv=0、cg-lnx=0、2027520 pages adopted, 0 refused、0 panic。
  - 靶机实测（t6-gpu-{start,end}.txt / t6-xnu.log 3,385 行）：
    * panic_matches=0，cp_smmu_aperture_matches=0，X1EScmCalls=0。
    * 启动日志：[x1e-gpu] *** DUAL-RING LEVEL-1 PREEMPTION SELFTEST PASS (0->1->0, scratch=0x5e9a7511, cpSw=2, lastUs=116) ***
    * 计数变化：X1EGpuPreempt 从 "mode=3 active=1 dead=0 aperture=0/0xffffffff r0=111 r1=14 trig=7 comp=7 nudge=0 tmo=0 cpSw=7 lastUs=117" 推进至 "r0=112 r1=176 trig=9 comp=9 nudge=0 tmo=0 cpSw=9 lastUs=114"。
    * pixel_regression 21 项全部 [ok]（42 文件，退出码 0）；X1EGpuResets=0、X1EGpuRawErrors=0、X1EGpuRecoveryFailures=0、X1EGpuIrqTimeouts=0、WindowServer PID 174 不变。
  - 收尾：已回 Windows，target.sh restore && status 确认 menu 21949782…、one-shot pending: False；build/el2-e1a-stage/ 已还原为 r2。
没验证的：PR 138（145+137+138 叠加）及 cross_ring_reads.mm 实机验证、长时重负载抢占压测。
需要你决定的：无需动“零 SMC”红线（方案 ①② 不再需要）；是否将第 ③ 种方案设为正式默认并合入 PR 138（待今晚补测 PR 138 + cross_ring_reads.mm 后给结论）。
下一步：回交规划模型安排 PR 138 + T7 Metal 插件上机。
```

```text
任务：T6-PR138（145 + 137 + 138 + T6-③ 零 SMC 抢占，build/el2-cpugpu-t6-138/）
结果：通过（145+137+138 叠加与零 SMC 双环抢占实机全过）
证据：
  - 构建：PR 138（head 0516b020…，x1e-gpu-raw 默认 1）叠加 T6-③ 守卫（补丁 build/el2-cpugpu-t6-138/t6-138.patch），复用 r1 内核，89 成员 KC SHA-256 cff02da1…，el2.toml b8ffe971…（968 B）；r1 全部 5 文件已还原。
  - 单测与 QEMU：8/8 GPU 单测 ASan+UBSan PASS（t6-138-host-tests.log，含 test_gpu_ring_deps 20000 views）；QEMU 4.4 cg-hv=0 / cg-lnx=0 / 2027520 pages adopted, 0 refused / 0 panic（t6-138-qemu-{hv,lnx}.log）。
  - 靶机实测（第 5/10 次上机，t6-138-cross-ring.log / t6-138-gpu-{start,end}.txt / t6-138-xnu.log 3,803 行）：
    * cross_ring_reads（sudo launchctl asuser 501）：0 of 60 updates showed an unfinished surface, 0 not on screen within 120 ms, 3 slow submissions, 23.1 ms（RC=0）。
    * 跨环依赖计数：X1EGpuRawEnabled=Yes、Batches=2785、Kicks=338、Slices=240、Proceeded=0、Errors=0、WaitTimeout=0、WaitPeakUs=23711。
    * 双环抢占：DUAL-RING LEVEL-1 PREEMPTION SELFTEST PASS，cpSw=2190，r0=1385，r1=1626，trig=2190，comp=2190，tmo=0，lastUs=68；cp_smmu_aperture_matches=0，X1EScmCalls=0。
    * 硬门槛：X1EGpuResets=0、X1EGpuRawErrors=0、X1EGpuRecoveryFailures=0、X1EGpuIrqTimeouts=0、X1EPresentLatch gpuskip=0 timeouts=0 gaveup=0、WindowServer PID 174 不变、panic_matches=0。
    * 像素回归：pixels_default 对比 ref-m1max-21 得 18/21（仅已知 {04,13,17}，0 退化，t6-138-pixels.log）。
  - 收尾：已回 Windows 还原 menu 21949782…、one-shot pending: False 与 r2 stage。
没验证的：PR 138 正文提及的毛玻璃偏暗 8–9 级与 CP_MEMCPY 吞吐问题（属已知限制）；长时重负载抢占压测。
需要你决定的：是否将 T6-③ + PR 138 一并纳入正式候选包。
下一步：T7 Metal 插件修复上机（第 6 次上机）。
```

```text
任务：T7（Metal 插件修复，冻结 r2 上第 6/10 次上机）
结果：通过（4 套变体全测完，原装插件严格还原；未装 Firefox/Zen，不下载）
证据：
  - 离线编签（t7-mac-build.log、t7-host-tests.log）：M1 Max 隔离 APFS 克隆 mesa 重建 11 个静态库，编出 8 探针与 5 套 NativeAdrenoMetalV2.bundle（均 0 x30 left、无 Vulkan/LLVM）；PR 125 ASan+UBSan T1–T5 与 PR 123 单测 PASS；已清理 M1 Max。
  - 原装基线（t7-orig-bundle.txt d48d3d06…、t7-orig-probes.log）：backdrop_vibrancy 900/3600 wrong、buffer_texture_rows 最慢 1331.21 ms、depth_reuse 10 cases wrong、framebuffer_fetch_order（含 WS=1）31–32/40 wrong、random_passes 11/200 wrong、resource_completion 20/20 complete、transient_attachments 不支持 memoryless、gl_depth_steps 无加速 GL 上下文。
  - 变体 1（bundle-136-135-147，ec666d2e…，含 memoryless；t7-v1-{probes,pixels,gb7}.log）：10/10 探针 RC=0 零错（buffer_texture_rows 1.08 ms、gl_depth_steps 三项 1024/1024、transient_attachments 含 WS=1 0/200 wrong / 629 memoryless）；像素回归 18/21（仅 {04,13,17}）；GB7 单轮 Metal 21,570 / OpenCL 16,026（thr=0，均超界线）。
  - 变体 2（bundle-136-135nomem-147，818e2d60…，不含 memoryless；t7-v2-nomem-{probes,pixels}.log）：除预期 backdrop_vibrancy 与 transient_attachments 不报 memoryless 外全 RC=0（buffer_texture_rows 1.07 ms）；像素回归 18/21（仅 {04,13,17}）。
  - 变体 3（bundle-136-135-147-123-104-125，fdcf3f99…，含 memoryless；t7-v3-{probes,pixels,gb7}.log）：10/10 探针 RC=0 零错（buffer_texture_rows 1.00 ms）；像素回归 18/21（仅 {04,13,17}）；GB7 单轮 Metal 21,687 / OpenCL 15,753（thr=0，均超 r2 2% 界线 20,833 / 15,487）。
  - 变体 4（bundle-c-batch-no104，412c80ba…，136+147+123+125 不含 PR 135；t7-v4-cbatch-{probes,pixels}.log）：5 个 PR 136/147 探针全 RC=0 零错（buffer_texture_rows 1.07 ms、depth_reuse 0 wrong、gl_depth_steps 三项 1024/1024、random_passes 0/200、resource_completion 0/20）；像素回归 18/21（仅 {04,13,17}）。
  - 还原与收尾（t7-gpu-{start,end}.txt、t7-xnu.log 3,513 行）：已还原原装插件校验 SHA-256=d48d3d06…、XnuCpuMetal.bundle 完整、代理三项 Enabled: No、/tmp/x1e-t7-* 已清；panic=0、X1EGpuResets=0、X1EGpuRawErrors=0、X1EGpuRecoveryFailures=0、X1EGpuIrqTimeouts=0、X1EDpuFlipFallbacks=0、X1EScmCalls=0、WindowServer PID 174 不变；已回 Windows 还原 menu 21949782…、one-shot pending: False。
没验证的：靶机未装 Firefox/Zen（不下载），实际网页渲染与 PR 135 毛玻璃观感待用户亲眼确认；Preview 打开 HEIC 体感耗时未做交互计时。
需要你决定的：PR 135（含 memoryless）与 PR 104（需重对齐 photos/frontend.patch）是否后续合入。
下一步：T15 B 批隔离编译与 A+B 批主线联合上机（第 7 次上机），随后按门槛合并 A/B/C 批（不含 PR 104/135）。
```

```text
任务：T11（第二个候选包：8 项上下游小修复，纯离线，今晚不上机）
结果：通过（两版构建 + 4.3/4.4 QEMU 双回归全过；panic 文本与自动重启已验证）
证据：
  - 来源与许可证清单：research/2026-12-28-el2-cpugpu/t11-patch-provenance.md。
  - 隔离树 build/xnu-v4-t11/（未污染冻结 build/xnu-v4/）；0053..0059 全部 --fuzz=0 套入（0054 按 video_console.c:1232-1247 人工重生成至 0 fuzz）；ArmCpuIrqStormGuard.h 接入 ArmCpu.cpp（保留原 diagnosePower && ++drained>128），test_irq_storm_guard.cpp ASan+UBSan PASS。
  - 构建脚本 tools/stage0-el2/build_v5_cpugpu_r2_kc.py（两版均清 obj/dst/sym/tmp/cache 干净重编，89 成员，el2.toml 逐字节同 r2 331447f5…）：
    * no-pfz（0053..0058 + #8）：xnu-el2.macho = 49bb70e53a2f01e9d7b2faa87d700469fc0e55a748198dd1048230318e936afb（t11-build-no-pfz.log）
    * with-pfz（0053..0059 + #8）：xnu-el2.macho = c3e6dc6cd60979cfe392875a6589ce4ed3f7ce0f4a8e7cffa5038b05f39efc21（t11-build-with-pfz.log）
  - 4.3 单测（t11-host-tests.log）：8/8 GPU ASan+UBSan PASS。
  - 4.4 QEMU 双回归（t11-{nopfz,pfz}-qemu-{hv,lnx}.log）：两版均 HVREF V2 RESULT: PASS (failures 0)、P7A HVLIB RESULT: PASS、HVLIB LINUX RESULT: PASS (cpus=1/4)、2027520 pages adopted, 0 refused、0 panic(。
  - QEMU panic 验证（with-pfz）：
    * t11-qemu-panic-wifi.log（--expect "panic("）：15 s 完整输出 panic(cpu 1 caller 0xfffffff00a0f1584): Unhandled implementation specific error；
    * t11-qemu-panic-reboot.log（无 --expect，--time 45）：20 s 自动请求重启（QEMU ended by itself (kernel asked for a restart)），串口末尾因异步并发截断为 :NNNN。
没验证的：靶机实机（今晚不上机，待用户看过 T4/T11 后决定）。
需要你决定的：后续上机优先试 no-pfz 还是 with-pfz 版。
下一步：收尾 T15 第 7 次上机与 T13 离线构建，最后做 T12-C 上机。
```

```text
任务：T12-A/B & T14 离线（净室 x1epil.efi + XNU DSP 接管与 SMMU 直通策略）
结果：通过（离线构建 + 真实 83ED 固件校验 + 主机单测；QEMU OVMF 直加载因开发机缺 AAVMF 待验证）
证据：
  - 报告：research/2026-12-28-el2-cpugpu/t12-offline-report.md（含 SMMU BYPASS 安全风险说明）。
  - 净室 UEFI 驱动（EDK2 build/edk2-env/mu_basecore，未改 el2boot.efi/tcblaunch/DarwinBoot.efi）：build/el2-t12/x1epil.efi（16 KB，PE32+ ARM64，SHA-256 258cfa79d365c128ee6ebe9bf68b41a3e0e87fdcaa4da44669c08791710600de）；已修正为 X1EAdspPas.h 一致顺序（PAS_SHUTDOWN 31/41 → INIT_IMAGE/MEM_SETUP(Span)/load/dc civac → 统一 AUTH_AND_RESET 36/1），仅认 x1epil.arm 双保险，失败只记状态返回 EFI_SUCCESS。
  - 真实 83ED 固件只读解析校验：adsp_dtbs.elf（40,760 B, Span=0x9000 <= 0x80000）与 qcadsp8380.mbn（21,592,504 B, 57 load segs, Span=0x3a00000 == 0x3a00000）全部落于 carveout；固件不进 git。
  - 单测：test_x1epil_policy.c（已修正 QCOM_SCM_PAS_IS_SUPPORTED=0x42000207ULL）与 test_x1e_dsp_takeover.c（SMMU 0x1000/0x0c00 bypass vs 0x0c01+ translate、零 SMC 接管、x1e_cdsp_keep=2、30 GiB 排除零重叠）均 ASan+UBSan PASS。
没验证的：QEMU 模拟 UEFI 菜单直加载 x1epil.efi（缺 AAVMF/QEMU_EFI.fd）；靶机实机（放今晚最后，T12-C 最多 2 次）。
需要你决定的：无。
下一步：T13 离线构建与 T12-C 上机（最后阶段）。
```

```text
任务：T10 离线预研（Metal 四项进阶能力，不改 supports*）
结果：通过（纯研究调研完成）
证据：research/2026-12-28-el2-cpugpu/t10-metal4-rt-mesh-fnptr-research.md（确认 UniXNU_NativeMetal 已有 visible_function_table 解析框架，拟定 3 个最小探针、MIT Turnip ray_query 最小路径与 MTL4/Mesh Shader 应用依赖与回退结论）。
没验证的：未编码、未上机、未改任何 supports* 上报。
需要你决定的：后续排期优先级。
下一步：收尾 T15 与 T13 离线。
```

```text
任务：T13 离线（EL2 4K 外屏与 USB4 候选包 build/el2-usbc-r1/）
结果：通过（离线构建 + 4.3 + 4.4 QEMU 双回归；上机等 T12 通过与用户接设备）
证据：
  - 隔离树 build/xnu-v4-t13/（未碰冻结 build/xnu-v4/），复用 r1 内核；构建脚本 tools/stage0-el2/build_v5_usbc_r1_kc.py。
  - 四改项：去掉 X1E_V4_MINIMAL_GOP（编入电量/Type-C/外屏/x1eSignalUsbPort）；新增 -DX1E_EL2_NO_GWDT=1 排除 0x1c840000/0x1c850000/x1e_hw_wdog（仅留软计时）；新增 -DX1E_EL2_NO_SLEEP=1 将 x1e_sleep_enabled() 置 false；新增 -DX1E_EL2_DEFAULTS=1 将 dpAuto=3/typecPan=3/battMode=1/qrtrProbe=1/portMask=7 设为编译期默认（el2.toml 维持 968 B 331447f5…）。
  - 成员清单（build/el2-usbc-r1/members-allowlist.txt）：90 成员（较 r2 89 仅新增 com.x1e.driver.Usb4，0 移除）；xnu-el2.macho = a4aff1906561dd41590403eb20b38358c8377d0383ac02a3e312beaedc0afa40。
  - 4.3（t13-host-tests.log）：8/8 GPU ASan+UBSan PASS。
  - 4.4 QEMU 双回归（t13-qemu-{hv,lnx}.log，关无硬件探测）：HVREF V2 RESULT: PASS (failures 0)、P7A HVLIB RESULT: PASS、HVLIB LINUX RESULT: PASS (cpus=1/4)、2027520 pages adopted, 0 refused、0 panic(。
没验证的：靶机 4K 60/120 Hz 外屏与 USB4 40 Gb/s 硬盘盒（等 T12 通过且用户接设备）。
需要你决定的：无。
下一步：收尾 T15 第 7 次上机并逐批合并，随后做 T12-C 上机前核查。
```

```text
任务：T15（公开仓库 PR 分批验收与合并，第 7/8 次上机）
结果：通过（共合并 5 个达标 PR 至 sqlsec/Snapdragon-Hackintosh main；其余严格不合）
证据：
  - 远端 head 复核：23 个候选 PR 均为 OPEN 且与评估文档第 7 节一致；合并后 origin/main = 287888cab4aa6b9285dd2ace34a462cb0f1e3ffe。
  - 已合并（均带 --merge --match-head-commit 锁定 head，且与对应测试补丁逐字节 0 差异）：
    * A 批 #149（head d7aa57a50f…）→ 84e2716a53d2e1b53490ccfdb6d71a4728161011（2026-12-28T12:33:44Z；PR149_MERGE_EXACT_MATCH；实测 RC_SIGN_OK、RC_ALIVE_AFTER_3S=YES、RC_CRASH_DELTA=0）。
    * C 批 #136（head 0e5ad857ef…）→ 7f5302752b45ad3ff1b0335dc06418ce18df099b（2026-12-28T13:04:15Z）。
    * C 批 #147（head 843ba3a772…）→ e2aaa2b215848e31214a517b2d91771f25ea7be4（2026-12-28T13:04:22Z）。
    * C 批 #123（head 429f7cd0e6…）→ 4ea573a8d5578bb0281d222b06793e21df935368（2026-12-28T13:04:28Z）。
    * C 批 #125（head 32db91e2a1…）→ 287888cab4aa6b9285dd2ace34a462cb0f1e3ffe（2026-12-28T13:04:34Z；CBATCH_MERGE_EXACT_MATCH）。
  - 严格未合：
    * A 批 #94（X1EAudio.driver 7dad2977…，t15-a-target-checks.log）：回归！原装 d593b2c0… 下 default_input_dev inpt control_list count=5，has vmvc(inpt)=True vms(inpt,0)=True mute(inpt,0)=True、get vmvc(inpt)=1.000(rc=0)；PR 94 下变为 count=3、三项全 False、get vmvc rc=2003332927（osascript input volume 返回 missing value）。原装已还原校验。
    * B 批 9 PR（90/126/131/119/114/113/146/152/99，主线 KC 69b33d88… 113 成员，kern.uuid=F87F83C3…，t15-b-{host-tests,target-checks,gb7-clockfixed,gb7-cpu-opencl-retry,xnu}.log）：主机单测全过（Python 仅原有 test_dp_hidpi.py 失败），PR 152 smbfs 需 kmutil load 按需加载（104 com.apple.filesystems.smbfs 7.0），PR 113/119 两轮 en0 off/on 幂等无崩（实验室有线环境 Wi-Fi 未关联 err=-19 同冻结 r1），t15-b-xnu.log 4,243 行 0 panic；但 GB7 单轮+复测多核（15,434 / 15,117）与 OpenCL（14,800 / 14,787）均低于 -2% 界线 16,071 / 15,365，且显著低于干净主线对照 16,222 / 15,691（降约 4.9%–6.8% / 5.7%），严格不合。另实证 issue 112 开机时钟落在 Wed Dec 2 导致首轮 TLS 失败（保留失败日志 t15-b-gb7.log）。
    * C 批 #104（14b21c088a…）：会破坏 photos/frontend.patch，未合。
    * D 批 7 PR（135/134/88/93/109/92/95，feat/t15-batch-d e29bf0d）：离线单测全过（t15-d-host-tests.log），需用户在场未合。
  - C 批第 8 次干净主线验证（xnu-ir6-0ad28bb8，kern.uuid=67749737…，bundle-c-batch-no104 412c80ba…）：
    * 探针（t15-c-probes.log，第 7 次主线）：5/5 RC=0 零错（buffer_texture_rows 0.69 ms、depth_reuse 0 wrong、gl_depth_steps 三项 1024/1024、random_passes 0/200、resource_completion 0/20）。
    * GB7 单轮（t15-c-clean-{orig,new}-gb7.log，thr=0，0 错误/重置）：Metal 20,758（vs 原装 20,723 +0.17%，门槛 >=20,309）、OpenCL 15,684（vs 原装 15,691 -0.04%，门槛 >=15,378）。
    * 像素回归（t15-c-clean-pixels.log）：18/21 仅已知 {04,13,17}，unexpected_fail=[]。
    * 还原与收尾（t15-c-clean-{restore,gpu-end,xnu}.log）：原装 d48d3d06… 已还原验签、XnuCpuMetal 完整、代理全关、WindowServer PID 174 不变、X1EGpuResets=0、RawErrors=0、RecoveryFailures=0、3,968 行 0 panic。
  - 另注：t15-b-xnu.log 意外记录到 WD Blue SN570 1TB SSD USB4 硬盘盒热拔插；t15-c-clean-baseline.log 再次复现主线开机时钟 Wed Dec 2 08:27:22 UTC 2026。
没验证的：靶机未装 Firefox/Zen，PR 136/147 实际应用观感待用户亲眼确认；B 批内 9 PR 具体哪个导致退化未逐个二分。
需要你决定的：是否二分排查 B 批退化、如何修复 PR 94（保留设备级 inpt vmvc/volm/mute）、是否对齐合入 PR 104 与验收 D 批。
下一步：收工（靶机已回 Windows 11 还原完毕）。
```

```text
任务：T16（主线 26C60 Geekbench 7 单轮对照表，与 EL2 线严格分表）
结果：通过（全部留档，低分不挑高）
证据（靶机实测，接电源 80%，90 Hz 内屏，无外屏，全程 thr=0、X1EGpuResets=0、RawErrors=0，临时代理跑完均已复验关闭）：
  | 配置 | 单核 | 多核 | Metal | OpenCL | 日志 |
  | --- | ---: | ---: | ---: | ---: | --- |
  | 主线 12-20 中位数（基线） | 2,176 | 16,399 | 20,668 | 15,679 | benchmarks.md |
  | 主线 -2% 界线 | 2,132 | 16,071 | 20,255 | 15,365 | — |
  | 干净主线 ir6 + 原装（单轮） | 2,217 | 16,222 | 20,723 | 15,691 | t15-c-clean-orig-gb7.log |
  | 干净主线 ir6 + C 批 no104（单轮） | — | — | 20,758 | 15,684 | t15-c-clean-new-gb7.log |
  | B 批内核 + 原装（首轮，Dec 2 TLS 失败） | FAIL(255) | FAIL(255) | — | — | t15-b-gb7.log（保留） |
  | B 批内核 + 原装（校时后单轮） | 2,149 | 15,434 | 20,476 | 14,800 | t15-b-gb7-clockfixed.log |
  | B 批内核 + 原装（唯一复测） | 2,152 | 15,117 | — | 14,787 | t15-b-gb7-cpu-opencl-retry.log |
  | B 批内核 + C 批 no104（单轮） | — | — | 19,845 | 14,760 | t15-c-probes.log |
没验证的：无。
需要你决定的：无。
下一步：收工。
```

```text
任务：T12-C（EL2 Linux/XNU 上机前审计与暂缓决策）
结果：暂缓上机（保留 2/10 余量，绝不盲试）
证据（详见 research/2026-12-28-el2-cpugpu/t12-offline-report.md 第 3 节）：
  - 启动链行号审计成立：el2boot.c:88-93 -> el2switch.c:105-127（real_ExitBootServices 仍在 EL1，随后 SL_CMD_AUTH -> SL_CMD_LAUNCH 切 EL2）。
  - 靶机 ESP \EFI\UniXNU\EL2\ 已存在（sltest/tcblaunch-1/2/el2boot/image/initrd/slim7x-el2.dtb）；initrd.zst 已含 83ED 固件且 /init 自带 60s 自动重启。
  - 三项硬阻断：
    1. initrd 内 qcom_q6v5_pas.ko（Linux 7.3.8 测试内核）实测 x1e80100_adsp_resource+0x68（early_boot）= 0 且无模块参数，不会设为 RPROC_DETACHED 接管；
    2. X1ePil.c 直接裸 smc #0，未接 QCOM_SCM_PROTOCOL / PIL Proxy（或 QMP+RPMh 投票+映射检查），且开发机缺 AAVMF 未跑模拟 UEFI 直加载；
    3. T12-B 仅完成 x1e_dsp_takeover.h 与单测，尚未接入 XNU 或编成 KC。
  - 依序第 5 条，T12 未通过则 T13/T14 止步于已完成的离线部分。
没验证的：T12-C/T13/T14 靶机实机。
需要你决定的：后续是否按报告第 3 节路线解锁（Linux early_boot/attach + UEFI QCOM_SCM_PROTOCOL + XNU 接入）。
下一步：收工。
```

---

## T6 GPU 抢占四方案对比（等用户决策 ①②）

背景：`x1e-gpu-preempt > 0` 时，`X1EAdrenoCp.cpp:2082-2083` 会调用 `openCpAperture()`（第 1596–1610 行），其中发出两次 SMC：`0x42000601`（`QCOM_SCM_INFO_IS_CALL_AVAIL`）与 `0x42000C1B`（`QCOM_SCM_MP_CP_SMMU_APERTURE_ID`）。EL2 线当前红线为“稳态零 SMC”。

| 方案 | 做法 | 动“零 SMC”红线？ | 风险与代价 | 涉及文件 | 验证方法 | 今晚状态 |
| --- | --- | :---: | --- | --- | --- | --- |
| ① 监控器白名单拦截 | EL2 `Monitor.S` 截获这两次固定功能号/固定参数的 SMC，只放行 `0x42000601(0x42000C1B)` 和 `0x42000C1B(0xFFFF0000,...)` | 是（需放宽为“白名单一次性”） | 需修改冻结的监控器 `darwinboot-el2.efi` 并重走 P0–P7 回归；若参数校验有漏洞有越权风险 | `Monitor.S`、`X1EAdrenoCp.cpp`、重编 EFI | 单元测试拦截/拒绝非法 SMC + 靶机检查 `X1EScmCalls` 与 `CP_SMMU_APERTURE` | 未写（等用户选） |
| ② 启动期允许一次后禁止 | 内核仅在 GPU 首次 bring-up 放行 `openCpAperture()`，之后锁死禁止再次发 SMC | 是（破例启动期 2 次） | 不改监控器；但 `X1EScmCalls` 启动期非零，且异常软复位/恢复后是否需重开待验证 | `X1EAdrenoCp.cpp`、计数器口径 | 靶机查启动期 `scm=2` 稳态增量 `0` + 抢占自检 + 恢复自检 | 未写（等用户选） |
| ③ 不调用直接测抢占 | EL2 下跳过 `openCpAperture()`（保持 `X1EScmCalls=0`），直接开 `x1e-gpu-preempt=3` 跑 `runPreemptBringupSelftestLocked()` | **否** | 若 TZ 默认关闭了 CP SMMU aperture，自检将失败（可能产生 GPU 错误/复位，需恢复自检先通过） | `X1EAdrenoCp.cpp`、独立 `el2-cpugpu-t6` | 日志无 `CP_SMMU_APERTURE`、`X1EScmCalls=0`、抢占自检通过；失败即关 | **✅ 实测通过**（`X1EScmCalls=0`，`cp_smmu_aperture_matches=0`，`active=1 dead=0 cpSw=9 tmo=0`） |
| ④ 保持关闭 | 维持 `x1e-gpu-preempt=0` | **否** | 零风险；代价是重负载/长计算着色器时无法抢占桌面合成，也不能合入 PR 138 | 无 | 现状已验证 | 当前默认 |
