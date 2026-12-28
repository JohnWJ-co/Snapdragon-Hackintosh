# T11 补丁来源与许可证清单（`build/el2-cpugpu-r2/`）

> 全部补丁均在隔离副本 `build/xnu-v4-t11/` 中审阅与试套，不污染冻结 `r1` 的 `build/xnu-v4/`。

| 顺序 | EL2 树文件名 | 原始来源仓库与提交/路径 | 许可证 | 审阅结论与改动说明 |
| ---: | --- | --- | --- | --- |
| 1 | `0053-x1e-pmap-lost-updates.patch` | `nwjq/Snapdragon-Hackintosh` `fd0d9cdb` (`patches/xnu-x1e/0071-x1e-pmap-lost-updates.patch`) | APSL-2.0（XNU 补丁） | 修复 `pmap_enter_options_internal()` 丢锁重查与 `pmap_unnest_options_internal()` `pte_is_valid(spte)` 两处竞争；`--fuzz=0` 通过 |
| 2 | `0054-x1e-panic-console-lock.patch` | `nwjq/Snapdragon-Hackintosh` `ac967063` (`patches/xnu-x1e/0069-x1e-panic-console-lock.patch`) | APSL-2.0（XNU 补丁） | `panic_active()` 时不等待 `vcputc_lock`，避免其他核心被停住后死锁导致无 panic 文字与不重启；已按 `video_console.c:1232-1247` 人工重生成至 `--fuzz=0` |
| 3 | `0055-x1e-vm-protect-decrypt-err.patch` | `UniXNU/UniXNU` `patches/xnu-12377/vm-apple-protect-decrypt-err.patch` | APSL-2.0（XNU 补丁） | 解密返回 `KERN_MEMORY_ERROR` 时不再陷入 `KERN_ABORTED` 无限重试；`--fuzz=0` 通过 |
| 4 | `0056-x1e-jetsam-wake-guard.patch` | `UniXNU/UniXNU` `patches/xnu-12377/jetsam-thread-wake-guard.patch` | APSL-2.0（XNU 补丁） | 早期启动 `jetsam_threads == NULL` 或槽位 `thread == NULL` 防空指针；`--fuzz=0` 通过 |
| 5 | `0057-x1e-pmap-remove-batch.patch` | `UniXNU/UniXNU` `patches/xnu-12377/arm64-pmap-remove-batch.patch` | APSL-2.0（XNU 补丁） | `arm64` 启用 128-leaf `pmap_remove_options` 分批放锁（rdar://84856940）；`--fuzz=0` 通过 |
| 6 | `0058-x1e-booter-size-accounting.patch` | `UniXNU/UniXNU` `patches/xnu-12377/memwired-booter-size-accounting.patch` | APSL-2.0（XNU 补丁） | `memSizeActual != 0 && memSizeActual < memSize` 时 `ml_get_booter_memory_size()` 返回 0，修复 `zprint` 统计回绕；`--fuzz=0` 通过 |
| 7 | `0059-x1e-commpage-pfz.patch` | `nwjq/Snapdragon-Hackintosh` `75d6e8c3` (`patches/xnu-x1e/0074-x1e-commpage-pfz.patch`) | APSL-2.0（XNU 补丁） | `config/MASTER.arm64.bcm2837` 增加 `config_arm_pfz` 并 `trunc_page(commpage_text_va)`；改配置需整体重编内核，分无/有 `0059` 两版输出；`--fuzz=0` 通过 |
| 8 | `ArmCpuIrqStormGuard.h`（接入 `ArmCpu.cpp`） | 净室重写（参考思路：`UniXNU/ArmCpu` `3c8744fc`） | BSD-2-Clause-Patent | 单轮同一外设 IRQ ≥ 16,384 次写 `GICD_ICENABLER` 屏蔽，总数 > 200,000 次 panic；绝不屏蔽 timer（25/26/27）与 SGI/SPI IPI；保留原 `diagnosePower && ++drained>128` 逻辑 |
