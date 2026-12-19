# 在 Yoga 上复测 Hexagon NPU

**简体中文** · [繁體中文](../zh-TW/npu.md) · [English](../en/npu.md)

适用范围为 Yoga Slim 7x 83ED、32 GB、macOS 27.3 (26C60)。先建立可回退的 [macOS 环境](install.md)。在备用机上使用受信任的管理员账户。以下为依据源码整理的实验流程，整套公开版本仍需实机复测。除特别说明，命令从同一提交的仓库根目录运行，遇错即停。

## 实测基线和限制

[12 月 18 日实测](benchmarks.md#dec18) 来自多次构建。记录每次的提交、工具链、固件版本、模块摘要和输入，避免把不同构建的峰值拼成一次结果。

| 负载 | 实测对照 → 实验 | 如何解读 |
| --- | --- | --- |
| 中英文实况文本 | 832.50 → 630.00 ms | K1 → K1B，热态中位数。两边已启用 IRQ 和硬件一致性，包含 CPU 和 NPU 的端到端耗时 |
| Geekbench 7.1 Metal | 20,931 → 22,418（+7.10%） | 早期 16 MiB 外部缓冲区上限版本，一对联网成绩 |
| Geekbench 7.1 Metal | 20,733 → 22,402（+8.05%） | 动态选路版本，一对联网成绩。超分辨率热态 25.75 → 10.41 ms |
| 人脸跟踪 | 约 21.6 ms | 后续 VTCM 分块版本的 DSP 耗时。含传输的热态最好约 23.1 ms，仍可能选择 GPU |

此分支使用后续动态选路和分块代码。K1B 当时使用摘要以 `207d7d97` 开头的 DSP 模块，原始图片未随仓库分发。下面能复测方法和正确性，无法保证相同分数。纯 GPU 最高分 20,999 属于另一轮测试。

## 1. Linux 编译与离线验证

按[安装指南](install.md)第 6.1、7 节使用本分支的 `26C60` 内核与驱动。先备份 ESP 和 GPT，只用一次性 BootNext，保留 Windows 和 Linux 回退项。不要写固件分区。默认 `legacy` 缺少此驱动。以下命令只生成本地文件。需要带 Hexagon 后端的 Clang、LLD、LLVM 工具、C++17、ASan、UBSan 和支持 v73 的 QEMU。

```bash
git rev-parse HEAD
bash tools/cdsp-npu/build.sh
llvm-readelf -lW build/cdsp-npu/libx1e_npu_skel.so
sha256sum build/cdsp-npu/libx1e_npu_skel.so
bash tools/cdsp-npu/tests/run-host.sh
bash tools/cdsp-npu/tests/run-dwconv3-qemu.sh
```

本次 Linux 实测使用 Clang 23.1.7、QEMU 11.1.3。两个 LOAD 段不重叠，模块 SHA-256 为 `5cd0c4ecb362420888a0d9aed492438cb92965db72056d55cfa6227b4d1c56fe`。CDSP 主机测试、30 项输出比对和 103 项卷积测试通过。其他工具链的摘要可能不同。模拟器无法验证硬件时序或 macOS 权限。

## 2. 在 Apple 芯片 Mac 上编译和签名

使用 Xcode 和 macOS 27 SDK。构建脚本对 arm64 组件做本地临时签名，用 [entitlements](../../tools/cdsp-npu/ane_system/x1e-aned.entitlements) 签名 `x1e-aned`。只用于项目开发环境。签名校验成功并不表示系统允许私有权限。若系统拒绝，请停止并按第 6 节回退。

```bash
bash tools/cdsp-npu/build.sh
cd build/cdsp-npu
for f in libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text; do
  codesign --verify --strict "$f" || exit 1
done
codesign -d --entitlements :- x1e-aned
otool -L x1e-npud
shasum -a 256 libcdsprpc.dylib x1e-npud x1e-aned x1e-ane-stat live-text
cd ../..
```

检查 `com.apple.ane.iokit-user-access` 为真，库路径为 `/usr/local/lib/libcdsprpc.dylib`。将这五个文件和 Linux 编译的 `libx1e_npu_skel.so` 放进 Yoga 的 macOS 仓库 `build/cdsp-npu/`，保留可执行权限并核对摘要。内核、运行库、服务、DSP 模块和 Metal 插件要成套使用。

## 3. 在 Yoga 的 macOS 启动 CDSP

仅使用本机 83ED 配套固件。把 `qccdsp8380.mbn`、`cdsp_dtbs.elf` 和完整 `dsp/` 目录（含 `fastrpc_shell_unsigned_3` 和依赖库）从自己的驱动包复制到下列目录。不要混用通用固件或上传这些文件。备份系统和原有服务配置。旧版用户先按原版流程回退，确认没有自动启动的 npud 或 aned，两个 Apple 服务原本均启用。

```bash
fw=/private/var/firmware/qcom/x1e80100/LENOVO/83ED
ls -l "$fw/qccdsp8380.mbn" "$fw/cdsp_dtbs.elf" "$fw/dsp/fastrpc_shell_unsigned_3"
sw_vers -buildVersion
sysctl debug.x1e_cdsp_pas debug.x1e_cdsp_fw debug.x1e_cdsp_stats
sudo bash tools/cdsp-npu/runtime.sh install
```

[部署脚本](../../tools/cdsp-npu/runtime.sh)备份六个目标文件至 `/private/var/db/x1e-npu-runtime.previous`，安装两份相同的 DSP 模块、RPC 库、两个服务程序和统计工具。以下命令用于新启动且 PAS 为 0 的机器。若已是 11，先核对固件模式为 1 并跳过前两条。其他阶段停下检查 `debug.x1e_cdsp_pas_status`，不要循环重试。

```bash
sudo sysctl debug.x1e_cdsp_fw=1
sudo sysctl debug.x1e_cdsp_pas=2
sysctl debug.x1e_cdsp_pas_status debug.x1e_cdsp_stats
```

等待 `stage=11 glinkUp=1`、`rootPdStage=5` 和 `activeNpu=0`。在终端 A 启用本轮 IRQ 和硬件一致性优化并启动唯一的前台服务。只在本机型测试这两个开关。保持终端打开，直至完成回退。

```bash
sudo sysctl debug.x1e_cdsp_irq=1
sudo sysctl debug.x1e_cdsp_coherent=1
sudo /usr/local/bin/x1e-npud
```

在终端 B 执行 `/usr/local/bin/x1e-ane-stat`，确认 `online`、`hmx=1`、`vtcm=8192KB`。此分支把套接字移到 `/var/run/x1e-npud.sock`，权限为 `root:admin 0660`。仅在隔离测试机运行。若模块加载失败，核对两份模块摘要、DSP 依赖库和 `miss` 字段。不要反复启动服务，UserPD 槽位有限。

## 4. 实况文本对照

使用 Python 3 和图形登录会话。首次在对照环境生成一次样张和参考文本，人工核对后保留这两个文件。后续使用完全相同的输入和参考文本，避免重复生成。也可换成自己有权使用的图片。参考文本和日志留在本机。

```bash
b=build/cdsp-npu
"$b/live-text" --sample "$b/sample.png"
"$b/live-text" "$b/sample.png" 1 "$b/reference.txt"
cat "$b/reference.txt"
```

接下来的安装会停用系统 `com.apple.aned` 和 `com.apple.aneuserd`，由 `com.x1e.aned` 接管。该更改跨重启生效，前台 npud 不会自动启动。**重启或关闭终端 A 之前先回退 ANE 服务。** 只测 Metal 时可跳过本节。

```bash
bash tools/cdsp-npu/ane_system/install-aned.sh
sudo launchctl print system/com.x1e.aned | grep 'state = running'
/usr/local/bin/x1e-ane-stat
python3 tools/cdsp-npu/tests/measure.py live build/cdsp-npu/sample.png build/cdsp-npu/reference.txt
sudo tail -20 /var/db/x1e-ane/gate_status.tsv
/usr/local/bin/x1e-ane-stat
```

首次运行时 CPU 与 NPU 对照，符合精度条件的模型才会进入 `PROMOTED_NPU`。检查检测和识别所用宽度的记录，以及 `x1e-aned` 调用和 `exec_graph` 增量。`DEMOTED_CPU` 表示回退。仅有计数增长不能证明所有模型都使用了 NPU。若服务退出，查看 `/var/log/x1e-aned.log` 并回退。

每组预热 3 次、计时 30 次，再开 5 个独立进程各测一次。分别报告两个中位数，新进程不等于清空系统缓存。识别结果逐字节不同、无文本、服务重启或调用错误均判失败。K1B 的对照需要保存的 K1 构建。只有当前构建时，可分别关闭和开启上述两个 sysctl 做内核对照，记录为 IRQ 与一致性实验。

## 5. Metal 协同和性能验证

先按第 6 节第一步恢复 Apple 服务，关闭其他 NPU 客户端。按[安装指南](install.md)第 8 节准备好 Mac 构建机的 SSH 别名、Xcode、Rust nightly 和 Mesa 工具链。下列命令在 Linux 维护机执行，替换两个 SSH 目标。安装前保留可用的旧插件和安全启动项，记下脚本输出的备份路径。

```bash
export MAC_HOST=mac-builder
bash tools/stage4-native-metal/prepare-sources-on-mac.sh
bash tools/stage4-native-metal/build-bundle-on-mac.sh
TARGET=user@yoga.local bash tools/macos/install-native-metal.sh
```

安装脚本会签名并校验插件。用新进程确认插件已加载。若需重启，先完成第 6 节的服务回退，再用一次性启动项进入原生 GPU 桌面，重复第 3 节的初始化，已安装的运行库无需重复安装。

先在参考 Mac 和 Yoga 上分别编译像素测试。参考 Mac 仅运行第一条测试，将输出目录复制到 Yoga 的相同位置。Yoga 运行循环，每轮都用新目录。

```bash
clang -O2 -fobjc-arc tools/stage4-native-metal/probes/pixel_regression.m \
  -framework Foundation -framework AppKit -framework CoreImage -framework QuartzCore \
  -framework Metal -framework IOSurface -framework CoreGraphics -o build/cdsp-npu/pixels
# Mac
build/cdsp-npu/pixels build/pixels-ref
# Yoga
test "$(find build/pixels-ref -name '*.rgba8' | wc -l)" -eq 21 || exit 1
for mode in 0 1; do
  NM_V2_NPU_OFFLOAD=$mode build/cdsp-npu/pixels "build/pixels-$mode" || exit 1
  python3 tools/stage4-native-metal/probes/compare_pixels.py build/pixels-ref "build/pixels-$mode" || exit 1
done
```

确认两组均为 21/21，再按[基准规范](benchmarks.md)接电、保持电量超过 80%、90 Hz、静置 5 分钟。使用同版本 Geekbench 7.1，确认允许其联网提交成绩。用实际的 arm64 可执行文件路径。脚本会交替测三对，保留每次输出并计算中位数。每次指定新的日志目录。

```bash
gb='/Applications/Geekbench 7.app/Contents/Resources/geekbench_aarch64'
python3 tools/cdsp-npu/tests/measure.py metal "$gb" build/metal-ab
grep -hE 'VERIFY GRAPH|ROUTE GRAPH|GPU Score' build/metal-ab/*.log
sysctl debug.x1e_cdsp_stats
```

`NM_V2_NPU_OFFLOAD` 默认为 0。脚本只对测试进程切换 0/1，启用统计和首帧 DualCheck。同一张图应先出现 `VERIFY ... PASS` 再出现 `ROUTE ... -> NPU`。默认要求热态 NPU 耗时不超过 GPU 的 95%。校验失败或提速不足时回到 GPU，曾观察到背景虚化回退。脚本拒绝无有效路由或对照组出现图调用的结果。核对 `invErr` 和 GPU 重置没有增加，记录原始成绩、链接和温度。单项耗时、总分和纯 GPU 成绩分开报告。

## 6. 按相反顺序回退

1. 停止测试。若切换过 ANE，在终端 B 执行下面的命令。确认两个 Apple 服务已重新启用且 `com.x1e.aned` 不再加载。若安装中断也应检查。保留原始配置备份。

```bash
bash tools/cdsp-npu/ane_system/rollback-aned.sh
sudo launchctl print-disabled system | grep -E 'apple.ane|x1e.aned'
```

2. 退出使用实验插件的进程。若换过插件，在 Yoga 上把 `bak` 替换为本次安装时打印的完整备份路径。先验证备份，然后保留实验版并恢复旧版。如果原先没有插件，使用安全启动项并仅移走本次新增的插件。

```bash
dst=/Library/GPUBundles/NativeAdrenoMetalV2.bundle
bak="/Library/GPUBundles/.NativeAdrenoMetalV2.bundle.bak-YYYYMMDD-HHMMSS"
sudo codesign --verify --strict "$bak" &&
  sudo mv "$dst" "$dst.test-$(date +%s)" &&
  sudo mv "$bak" "$dst" &&
  sudo touch /Library/GPUBundles/NativeAdrenoMetal.publish
```

3. 在终端 A 按 Ctrl+C。确认 npud 已退出、`activeNpu=0`，然后恢复初始开关（下例为默认值）和运行库。脚本只移除原先不存在的目标文件，并保留带时间戳的备份。若无法进入桌面，使用已备份的正常系统或安全启动项恢复。重新启动以清除本轮 CDSP 状态，按安装指南回退内核，保持 BootOrder 不变。

```bash
sysctl debug.x1e_cdsp_stats
sudo sysctl debug.x1e_cdsp_irq=0
sudo sysctl debug.x1e_cdsp_coherent=0
sudo bash tools/cdsp-npu/runtime.sh restore
```
