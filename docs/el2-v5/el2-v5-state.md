# EL2 虚拟化 V5 当前状态与交接（已达成 **`L4+`**；89 成员 `ios-mirror-r2` 满血增强定版 + App Store iOS 应用与 iPhone 镜像硬件/密码学边界全链路实锤 + 靶机安全回 Windows 11 还原原版菜单）

- **更新时间**：2026-12-28 03:20 UTC
- **当前级别**：**`L4+`**（完整继承 R10 全部能力：P0–P4、G1–G5c、原生 Wi-Fi、M1 ~30 GiB 内存、G5M 六位一体 32 分钟长稳、P5 (`L2`) 真机 EL2 Docker、BT2b/BT3b 蓝牙与 AWDL、P7-A (`L3`) `libx1ehv` + M1 30 GiB 合流监控器、OrbStack 原生 EL2 虚拟化、AWDL R10 同频 SCC 满血共存；在此基础上正式合入 **89 成员 `ios-mirror-r2`**：`0049` 标准 ARMv8.3–8.6 `GPA/APA` PAuth/FPAC 修复 + `X1EEAN` `IONVRAM` 发布 + `AppleVPBootPolicy` 10 客户端 + `mobileactivationd` 常驻零崩溃 + 隔离 ADT 安全启动元数据，并完成 App Store iOS 应用 `-42004`、iPhone 镜像硬件密码学边界以及白苹果真机 M1 Max SEP/AVP 远端合法协同方案可行性的全栈协议解剖与实测闭环）。
- **总结报告 / 进展**：[docs/progress-log.md](../progress-log.md) 顶部、[research/2026-12-28-el2-v5-sep-bridge/REPORT.md](../../research/2026-12-28-el2-v5-sep-bridge/REPORT.md)、[research/2026-12-28-el2-v5-ios-mirror/REPORT.md](../../research/2026-12-28-el2-v5-ios-mirror/REPORT.md)、[el2-v5-p5-bt-p7a-report-20261227.md](el2-v5-p5-bt-p7a-report-20261227.md)、[el2-v5-morning-report-20261227.md](el2-v5-morning-report-20261227.md)。
- **实验归档目录（已完成全量脱敏审计，0 敏感信息）**：`research/2026-12-28-el2-v5-sep-bridge/`（白苹果真机 M1 Max SEP/AVP 协议解剖与三道闸门实测）、`research/2026-12-28-el2-v5-ios-mirror/`（双机日志、分析摘要与截图）；历史归档：`research/2026-12-27-el2-v5-orbstack-airdrop/`。

## 1. 冻结包路径与 SHA-256 哈希（所有历史冻结包完整保留未覆盖）

### 🏆 最新推荐正式满血包 `ios-mirror-r2`（`build/el2-ios-mirror-r2/stage/`，89 成员：R10 全能力 + `0049` PAuth/FPAC + `IONVRAM` + `AppleVPBootPolicy` + `mobileactivationd` 零崩溃，30 GiB QEMU 双回归 & 真机共存回归全 PASS，已同步至 `build/el2-e1a-stage/` 与靶机暂存区）
- `darwinboot-el2.efi`（M1 30 GiB + P7B 监控器）：`c17fa22396c07cbf7e09f715e30f8c58240e9f4777c106e35f5013bbc77ce31e`（0 `CNTPOFF_EL2`）
- `xnu-el2.macho` / `xnu-el1.macho`：`28debe58e5c563ae01161940daee22d7a053d82ec88b1d993b7557b14d919780`（89 成员 = R10 88 成员 + `com.apple.security.AppleVPBootPolicy`，含 `0049` APA/GPA PAuth/FPAC + `X1EEAN` `-DX1E_PUBLISH_IONVRAM=1` + `_sysctl__kern_hv_support` + `_nullfs_vfsops` + AWDL R10，0 探针 / 0 GWDT / 0 自动撤防 / 0 SMC）
- `xnu-el2.macho.adt` / `xnu-el1.macho.adt`：`7e19ced03b690e4e21924faa4e62fd981b87961ff62891a9442edbe99b6ff784`（隔离 ADT：补齐 `/chosen` `secureboot-certificate-format="x509"` 与 `secureboot-key-scheme="rsa4096"`）
- `xnu-el2.macho.trustcache` / `xnu-el1.macho.trustcache`：`3b2df38aad056551d33425bd9d5e813594fc1f423b932266712f5eb02f976231`
- `xnu-el2.macho.gpuaddon` / `xnu-el1.macho.gpuaddon`：`c5a99886cde4678b4825a01348246da50baad17ec945a20c8c4fbbdf1bd3cf42`
- `el2.toml`：`331447f5ad17b95aab95cffb85aadcd0dbc50f758c761aa71fb180c84277627e`（956 B `< 1023 B`，含 `lp-sip0=2050`，移出 `mobileactivationd` 拦截，保留 `x1e-boot-wdog=300` 与 `x1e-gpu-preempt=0`）
- `live.toml`：`2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9`

### ✅ 前代基线与历史冻结包（全部只读保留未覆盖）
- **R10 基线（`build/el2-orb-awdl-r10/stage/`，88 成员）**：监控器 `c17fa223…`、KC `d2a9169f…`、ADT `687bb88f…`、`el2.toml` `d40ae206…`（987 B）；
- **iOS/镜像专题隔离包**：`build/el2-ios-mirror-r1/`、`build/el2-ios-mirror-r2/`、`build/el2-ios-mirror-r3d/`（纯历史诊断留档，请勿推回生产）；
- **AWDL R1–R9 谱系**：`build/el2-orb-awdl/` 与 `build/el2-orb-awdl-r2..r9/`；
- **L3 / G 线 / M 线 / P 线历史冻结包**：`BT3b-P7A`、`BT3b-AWDL`、`BT2b`、`BT2`、`G5M`、`G5c`、`M1`、`G5`、`G5b`、`G4`、`G3`、`W2b`、`G2`、`G1`、`P4`、`P3` 均完整保留未动。

## 2. 核心真机验收结论速查（`实测` / `逆向` / `代码`）

| 项目 / 场景 | 关键实测结论 | 来源与归档 |
|---|---|---|
| **`ios-mirror-r2` 新增系统能力** | `hw.optional.arm.FEAT_PAuth/PAuth2/FPAC/FPACCOMBINE=1`；`X1EEAN` 发布 `IONVRAM`；`AppleVPBootPolicy` 服务 10 活跃客户端；`mobileactivationd` 常驻零崩溃（消除 XPC 4097）；`fairplayd` 冷启 60 s → **97 ms**，`system_profiler` 降至 **0.21 s** | `实测` (`research/2026-12-28-el2-v5-ios-mirror/logs/x1e-r2-discover-and-ma.txt`) |
| **共存回归（R10 全部既有能力）** | 32 GiB RAM（~29.73 GiB 可用）、90 Hz CB4 零拷贝原生 GPU、Wi-Fi/BT、AWDL R10 同频 SCC（`18.22–20.99 MiB/s`，`0% en0` 丢包）、OrbStack `docker run` / `orb run` 全 PASS，0 panic | `实测` (`research/2026-12-27-el2-v5-orbstack-airdrop/` & `r2` 回归) |
| **目标 A：App Store iOS 应用（`discover.app` `-42004`）** | **内核 100% 清白**：MIG 502 原报文（88 B）与 `vm_map_copyout_kernel_buffer` 写出路径字节逐字节完好。**双层硬边界**：① `fairplayd` 收到完好路径后 21.2 µs 纯用户态直接生成畸变 `.sinf` 路径（`split=K//2`、前 `min(7,split)` 字节未写）致 `ENOENT` → `-42004`，其 64 KiB 白盒状态机内嵌 `csr_get_active_config()`（X1E `0x802` vs M1 `0x0`）与 `bootpolicy_get_security_mode()`（X1E `file I/O (4)` vs M1 `0`）；② 下游仍缺 Apple Silicon 芯片产线熔丝 UID/GID 硬件 AES 密钥（`X1ESoftwareAES` 仅软件密钥） | `实测` + `逆向` (`research/2026-12-28-el2-v5-ios-mirror/logs/x1e-r3d-fp-trace.txt`, `x1e-r3d-cold-kt.txt`, `REPORT.md`) |
| **目标 B：iPhone 镜像（`iPhone Mirroring`）** | **已打通**：无线 BLE/AWDL 发现、本地 7 项准入、`AppleVPKeyStore` 本地 SE key、`IONVRAM`/`AppleVPBootPolicy`、`mobileactivationd` 零崩溃。**硬边界**：① 无宿主机 SEP 报 `avp_pka: unsupported host` → `no D-key present`；② 无 Apple 产线熔丝 SIK/工厂证书链，`POST https://tbsc.apple.com/ucrt/vend2` 被 Apple 服务端拒签 **`HTTP 400`**（同端点 M1 Max `HTTP 200` 签发 `ucrt/dcrt/sdcrt`）→ `data_ark.plist` `Unactivated` → 拒签 BAA/DCRT（`IDSBAASignerErrorDomain Code=4`）→ `replicatord` `0 devices` → `noCompatiblePhone` | `实测` + `逆向` (`research/2026-12-28-el2-v5-ios-mirror/logs/x1e-r2-ma-activation-flow.txt`, `screenshots/x1e-r2-iphone-mirroring.png`, `REPORT.md`) |
| **白苹果真机 SEP/AVP 远端协同评估（Remote AVP-PKA / XART Bridge）** | **三道闸门实测 `NO-GO`（不刷入破坏 AirDrop 的 VM 伪装）**：① 官方 VM 激活走 `/product/allow-hactivation` 短路 + `humb.apple.com/humbug/vmbaa`（剥离 `1.2.840.113635.100.10.1`），`Identity.Virtio.vzplugin` Subsystem 5 仅为软件 PKA + 普通 `AVPHostKey`（绝不暴露熔丝 SIK），且 `issueUCRT:`/`issueDCRT:` 对 VM 硬返 `Code=-3`；② `iPhone Mirroring`（Oneness `SFAuthenticationType=7`, bitmask `0x001800e0`）强制要求 P-384 `dcrt.der` + SEP `localAttestedLTK` + `aks_remote_session`，真机普通用户态代理被 `issueDCRT:`（`Code=-7`）、`DeviceIdentity`（`Code=-25`）与内核 `AppleSEPKeyStore`（`0xe00002c1`/`0xe00002c2`）全面拦截；③ 公开虚拟化权限调 `_setStrongIdentityEnabled:`/`_setFairPlayEnabled:` 直接 `brk #0x1` (`SIGTRAP`)，`AvpFairPlayDriver` 不支持 Mach-O 代码页解密；④ 在 X1E 置 `kern.hv_vmm_present=1` 会触发 `sharingd` 9 处 `_SFDeviceIsVirtualMachine` 废掉 AirDrop，故严格保留 `ios-mirror-r2` 生产基线 | `实测` + `逆向` (`research/2026-12-28-el2-v5-sep-bridge/REPORT.md`, `logs/gate-verification-summary.txt`) |
| **`watchdogd` 崩溃循环防护红线** | **严禁测试 `lp-sip0=0`**：会导致 `/private/var/db/com.apple.xpc.launchd/disabled.plist` 被清空成 0 B，重新拉起 `com.apple.watchdogd` 并在无 `IOWatchdog` KEXT + `hv_vmm_present=0` 时 70 ms 自杀 3 次触发 `panic: watchdogd exited` + 60 s 冻屏复位。当前靶机 `disabled.plist` 已完整恢复（1262 B，禁用 `com.apple.watchdogd` 等 12 项） | `实测` + `逆向` (`research/2026-12-28-el2-v5-ios-mirror/logs/x1e-watchdogd-fix-diag.txt`) |

## 3. 作废旧包声明（保持不变）

> **旧包 `build/el2-p3-passed/stage/`（`52238c57…`）与 `build/el2-p4-passed/stage/`（`437495f0…`）已作废**，仅作只读归档，严禁恢复或推送。

## 4. 靶机现状（实测，2026-12-28 01:47 UTC 实时状态）

- **当前系统**：**Windows 11**（已从 `r3d` 有序重启回归，`X1ELOG01` 实测 `vfs_unmountall(system) end` → `platform_halt_restart`，**0 panic**）
- **ESP 启动菜单**：**已还原为原版菜单 `2194978235d0235c1faec29e49e51a8dfbe80dad32a16b6782f140f22d1a86b9`**
- **一次性引导项**：`one-shot pending: False`（`BootOrder` 全程未动）
- **电源与空间**：`battery 79%, on mains: True`、`ESP free 394 MB`
- **靶机持久化组件（完整保留）**：`/private/var/db/com.apple.xpc.launchd/disabled.plist`（1262 B，已恢复禁用 `com.apple.watchdogd` 等 12 项）、`/usr/local/lib/x1ehv/`、`/usr/local/bin/x1e-orbstack`、`~/.orbstack/vmconfig.json`、`/Applications/OrbStack.app/Contents/MacOS/OrbStack`（净室 `x1e_exec_shim`）、`OrbStack.real` 以及用户 Apple ID 登录态。
- **本地与靶机暂存区**：开发机 `build/el2-e1a-stage/` 与靶机暂存区当前同步的是正式无探针增强包 **`build/el2-ios-mirror-r2/stage/`**（`c17fa223…` / `28debe58…` / `7e19ced0…` / `331447f5…`）。

## 5. 本轮正式源码与文档变更（未 push / 未 `git add -A`，已完成敏感信息审计）

- `build/xnu-v4/patches/xnu-x1e/0049-x1e-commpage-pauth-from-isar1.patch` 与 `build/xnu-v4/build/xnu-x1e/xnu/osfmk/arm/commpage/commpage.c`（标准 ARMv8.3–8.6 `GPA/APA` PAuth/FPAC 支持；XNU 临时诊断探针 `kern_newsysctl.c`/`ipc_mig.c`/`vm_map.c` 已全部还原）
- `build/xnu-v4/tools/stage1-kc/native-aes/X1EEAN.cpp`（条件宏 `-DX1E_PUBLISH_IONVRAM=1` 发布 `IOResources/"IONVRAM"`）
- `tools/stage0-el2/build_v5_ios_mirror_r1_kc.py`、`tools/stage0-el2/build_v5_ios_mirror_r2_kc.py`（独立构建 89 成员正式包；临时诊断脚本 `r3`/`r3d` 已清理）
- 归档与文档：`research/2026-12-28-el2-v5-sep-bridge/`（含 `REPORT.md` 与 `logs/gate-verification-summary.txt`）、`research/2026-12-28-el2-v5-ios-mirror/`（含 `REPORT.md`、脱敏日志、分析摘要与截图）、`docs/progress-log.md`、`docs/handoff/el2-v5-state.md`。

## 6. 正在跑的后台任务

无。所有后台任务与双机临时文件均已彻底清理。

## 7. 后续使用提示

1. **一键启动最新正式包 `ios-mirror-r2`**：在 Windows 11 下执行 `warm-start.sh el2` 即可进入 **89 成员 `ios-mirror-r2`（`28debe58…`）**（上线后第一时间 `sudo -n sysctl -w debug.x1e_boot_wdog=0` 撤防看门狗），同时保有 32 GiB RAM、90 Hz 原生 GPU、Wi-Fi/BT、AWDL R10、OrbStack EL2 虚拟化、完整 PAuth/FPAC、`AppleVPBootPolicy` 与 `mobileactivationd` 零崩溃。
2. **严禁尝试 `lp-sip0=0`**：保持 `lp-sip0=2050`，避免 `disabled.plist` 被清空触发 `watchdogd` 崩溃重启；如遇异常可对照 `/private/var/db/x1e-ane-backup-disabled.plist` 恢复。
3. **关于 iOS 应用与 iPhone 镜像的现实边界**：两项均已从内核、白盒用户态与 Apple 服务端协议层双机对照定案，分别止步于 FairPlay DRM（白盒环境完整性校验 + 产线熔丝 UID/GID AES 密钥）与 Apple 服务端远端证明（`tbsc.apple.com` 产线 SIK/BAA/UCRT 证书链）。非加密 / 自签名 / 本地开发构建的 iOS/Catalyst 应用与跨账号 AirDrop 不受此硬件证明限制。
