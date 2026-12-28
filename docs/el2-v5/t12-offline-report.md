# T12-A / T12-B 离线设计与安全审计报告

> 日期：2026-12-28 | 状态：离线设计与单元测试通过（`待上机`：T12-C 放今晚最后）

## 1. T12-A：`x1epil.efi`（净室 AARCH64 UEFI 驱动）

- **源码与构建**：[X1ePil.c](../../tools/stage0-el2/x1epil/X1ePil.c)、[X1ePilSmc.S](../../tools/stage0-el2/x1epil/X1ePilSmc.S)、[X1ePil.dsc](../../tools/stage0-el2/x1epil/X1ePil.dsc)、[X1ePil.inf](../../tools/stage0-el2/x1epil/X1ePil.inf)、[build-x1epil.sh](../../tools/stage0-el2/x1epil/build-x1epil.sh)。
- **产物**：`build/el2-t12/x1epil.efi`（`PE32+ executable for EFI (boot service driver), ARM64, 3 sections`，16 KB，SHA-256 `258cfa79d365c128ee6ebe9bf68b41a3e0e87fdcaa4da44669c08791710600de`）。
- **未修改任何冻结组件**：`el2boot.efi`、`tcblaunch-1.exe`、`darwinboot-el2.efi`、`live.toml` 均保持原样。
- **许可与净室**：仅读规格（Linux `8ba94ea5c001`、自身 `X1EAdspPas.h`/`QcomScm.h`/`QcomMdt.h`），未复制 `qebspil`（GPL-2.0）任何代码。
- **真实 83ED 固件离线解析校验**（只读校验 `/lib/firmware/qcom/x1e80100/LENOVO/83ED/`，固件绝不进 git）：
  - `adsp_dtbs.elf`：`elf64=False`，40,760 B，`reloc=True`，1 load segment，span `0x8b800000..0x8b8083fc`（`0x83fc <= 0x80000` carveout）✅
  - `qcadsp8380.mbn`：`elf64=False`，21,592,504 B，`reloc=True`，57 load segments，span `0x87e00000..0x8b800000`（`0x3a00000 == 0x3a00000` carveout）✅
- **双保险与失败不阻断**：
  1. 严格检查 `CurrentEL == 1`。
  2. 仅在 `\EFI\UniXNU\EL2B\x1epil.arm` 标记文件**且** `{adsp-dtbs.elf,qcadsp8380.mbn}` 均存在时注册 `EVT_SIGNAL_EXIT_BOOT_SERVICES`。
  3. 回调内先停 lite-ADSP（`PAS_SHUTDOWN(31/41)` + `BusyWaitUs(20000)`），`dc civac + dsb sy` 刷 metadata，再按 `INIT_IMAGE` → `MEM_SETUP(Span)`（`Span = ALIGN_UP(MaxEnd - MinPa, 4096)`）→ 加载段 → `dc civac` 分别处理 DTB（PAS 36）与 ADSP（PAS 1），最后统一 `AUTH_AND_RESET(36)` → `AUTH_AND_RESET(1)`（对齐自身 `X1EAdspPas.h:530-890`）；仅放行固定白名单 SCM（`0x42000201 / 0x42000202 / 0x42000205 / 0x42000206 / 0x42000207`，已修正此前 `x1epil_policy.h` 中误写的 `0x42000206` 为 `0x42000207`），每步带 `CNTPCT_EL0` 超时；任何失败只记状态并返回 `EFI_SUCCESS` 不阻断启动。

## 2. T12-B：XNU 接管模式、SMMU 直通策略与安全风险

- **策略与单测**：[x1epil_policy.h](../../tools/stage0-el2/x1epil/x1epil_policy.h)、[x1e_dsp_takeover.h](../../tools/stage0-el2/x1epil/x1e_dsp_takeover.h)、[test_x1epil_policy.c](../../tools/stage0-el2/x1epil/test_x1epil_policy.c)、[test_x1e_dsp_takeover.c](../../tools/stage0-el2/x1epil/test_x1e_dsp_takeover.c)（均已过 ASan+UBSan）。
- **SMMU 流号策略**：
  - ADSP `0x1000`（掩码 `0x0080`，覆盖 `0x1000/0x1080`）→ **BYPASS**（遵循 Linux 上游 `8ba94ea5c001`，避免 SMMU 报错风暴）；
  - CDSP root `0x0c00` → **BYPASS**；
  - CDSP/NPU 用户进程流号 `0x0c01..0x0cff` → **TRANSLATE**（严禁与 `0x0c00` 混淆！）。
- **安全风险说明**：直通（BYPASS）意味着 ADSP/CDSP 固件子系统可直接 DMA 访问物理内存，不受 XNU Stage-1 页表或监控器页表隔离限制；因此必须配合固定 6 段保留内存排除（`adspslpi 0x87E00000+0x03A00000`、`q6-adsp-dtb 0x8B800000+0x00080000`、`adsp-rpc-remote-heap 0x84B00000+0x00800000`、`adsp-boot-dtb 0x866C0000+0x00040000`、`adsp-boot 0x86B00000+0x00C00000`、`smem 0xFFE00000+0x00200000`），单测已验证从 30 GiB 外部内存中排除后零重叠。
- **接管模式红线**：EL2 下仅允许连接已在运行的 DSP，强制校验 `allow_smc == false && allow_fw_load == false && allow_reset == false`；T14 另要求 `x1e_cdsp_keep == 2`（否则约 60 秒后硬件视频解码失效）。
- **Linux EL2 去 IOMMU 设备树**：`build/el2-t12-linux/slim7x-el2-no-adsp-iommu.dtb`（供 T12-C 第 1 次测试使用）。
- **未验证项**：T12-C 上机（已决定今晚暂缓，见下节）；QEMU 无 OVMF/AAVMF 固件，故未跑 `UniXNU.efi` 菜单直加载 `x1epil.efi`。

## 3. 启动链顺序审计与 T12-C 暂缓上机依据（2026-12-28 实测核查）

- **启动链精确行号（架构顺序成立，`代码`）**：
  1. [el2boot.c](../../research/2026-12-24-el2-sltest/linux/el2boot.c#L88-L93)：调用 `sl_install(file)` 挂钩 `BS->ExitBootServices = sl_ExitBootServices`，随后 `BS->StartImage(kernel)` 启动 Linux。
  2. [el2switch.c](../../research/2026-12-24-el2-sltest/linux/el2switch.c#L156-L157) → [el2switch.c](../../research/2026-12-24-el2-sltest/linux/el2switch.c#L105-L127)：Linux 内核调用 `ExitBootServices` 进入 `sl_ExitBootServices` → 第 110 行 `clean_loader_memory()` → 第 114 行 `real_ExitBootServices()`（此时仍在 **EL1**，会派发所有 `EVT_SIGNAL_EXIT_BOOT_SERVICES` 回调）→ 第 118 行 `SL_CMD_AUTH` → 第 127 行 `SL_CMD_LAUNCH`（切入 **EL2**）。
- **靶机 ESP `\EFI\UniXNU\EL2\` 现状（只读核查，`实测`）**：目录已存在，含 `sltest.efi`、`tcblaunch-1.exe`、`tcblaunch-2.exe`、`el2boot.efi`、`image.efi`、`initrd.zst`、`slim7x-el2.dtb`；`build/el2-linux-stage/initrd.zst` 的 `/init` 会依次加载 `base`、跑 `kvmtest`、加载 `/lists/adsp`（含 `qcom_q6v5_pas.ko`）和 `/lists/battery`、统计 SMMU/SError、保存 `/EFI/UniXNU/EL2/report.txt` 并 `sleep 60; sync; reboot -f`；且 `initrd.zst` 已内置 `lib/firmware/qcom/x1e80100/LENOVO/83ED/{adsp_dtbs.elf,qcadsp8380.mbn}`。
- **今晚暂缓 T12-C 上机的 3 项硬阻断（避免无把握盲试）**：
  1. **Linux 侧无 attach 模式**：对 `initrd.zst` 内 `modules/qcom_q6v5_pas.ko`（Linux `7.3.8` 测试内核）执行 `readelf`/`llvm-objdump` 实测，确认 `x1e80100_adsp_resource+0x68`（`early_boot`）为 `0`（对比 `nord_adsp_resource` 等为 `1`）且无模块参数；`qcom_pas_probe` 不会将 `rproc->state` 置为 `RPROC_DETACHED`，进 EL2 后仍会走 `qcom_pas_start` 调 SMC 启动而非接管（与 `qebspil` README 说明“需额外 Linux 接管补丁”一致）。
  2. **`x1epil.efi` 尚未接入高通 UEFI 协议且未做模拟验证**：[X1ePil.c](../../tools/stage0-el2/x1epil/X1ePil.c) 直接执行裸 `smc #0`，未接入高通 UEFI `QCOM_SCM_PROTOCOL` / PIL Proxy（或 AOSS QMP + RPMh `lcx.lvl`/`lmx.lvl` 投票与 carveout 映射检查）；且开发机缺少 AAVMF，尚未跑过一次模拟 UEFI 直加载验证。此外 `linux.toml` 未挂 `[[driver]] EL2B/x1epil.efi` 且指向旧 `EL2/slim7x-el2.dtb`，`deploy-e1a.ps1` 亦仅支持向 `EL2B\` 拷贝 `live/control/el2.toml`。
  3. **XNU 侧尚未接入**：T12-B 仅完成独立头文件 `x1e_dsp_takeover.h` 与主机单测，尚未接入 `X1EAdspPas.h`/`X1ECdspPas.h`/SMMU 或编出候选 KC。
- **后续解锁路线**：① 准备带 `early_boot=true`/attach 补丁的 EL2 Linux 测试内核与 initrd；② `x1epil.efi` 补齐 `QCOM_SCM_PROTOCOL`/PIL Proxy（或 QMP+RPMh 投票+映射检查）并通过 OVMF/AAVMF 启动验证，同时在专用临时菜单里挂载并引用 `slim7x-el2-no-adsp-iommu.dtb`；③ XNU 侧实际接入 T12-B 接管模式与保留内存排除并编译候选 KC。
