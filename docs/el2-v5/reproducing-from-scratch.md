# 从零复现 EL2 V5（Yoga Slim 7x / 83ED）

本文针对公开分支 `exp/el2-v5` 从干净仓库出发，逐项说明补齐的切换代码、设备树、`tcblaunch.exe` 26100.1 来源、启动菜单、补丁基线、7 步构建顺序以及上机前的关键确认（对应 Issue #161）。

> [!NOTE]
> 文中每条结论均标注来源：`实测`（本机或靶机验证）、`代码`（直接来自源码）、`上游文档`（第三方仓库说明）、`推断`（合理推导，未实测）、`待验证`（尚未在目标机上证实）。

---

## 一、缺失项与对应文件清单

| Issue #161 条目 | 现已补齐的位置 | 说明 |
| --- | --- | --- |
| 1. 切换代码 `el2boot.c`、`el2switch.c` | `tools/stage0-el2/switch/` | 保留 `BSD-3-Clause` 与 `Copyright (c) 2024 Nikita Travkin`；含 `build_el2boot.sh` 与 `build_sltest.sh` |
| 2. `e0a.dtb` 源码与生成方式 | `tools/stage0-el2/dtb/` | `slim7x-el2.dts` + `make_dtb.py` + `build_e0a_dtb.sh` |
| 3. `tcblaunch.exe` 26100.1 来源 | 见本文第二节 | 不分发微软二进制，仅说明提取途径与校验哈希 |
| 4. 正式版 `el2.toml` 完整参数 | `tools/stage0-el2/el2-menu-template.toml` | 启动参数（内核收到 861 B，上限 1023 B）与 `sltest` 菜单项 |
| 5. `patches/xnu-v4` 的 `k8k9` 基线 | `tools/stage0-el2/prepare_v4_tree.sh` | 基线为 `origin/fix/panic-wait-and-user-pac` (`6861d821f5576a82b84aaffbd7c259a099627397`) 去掉 `0038` |
| 6. 不依赖历史产物的从零构建脚本 | `tools/stage0-el2/build_v5_clean.py` | 零依赖 `el2-ios-mirror-r2/stage`、`el2-bt3b-p7a`、`el2-e0a-stage`、`k8k9-stage` |
| 7. `build-efi-m1.sh` 与 `6896c94` | `tools/stage0-el2/build-efi-m1-p7b.sh` | 旧脚本 `build-efi-m1.sh` / `build-efi-m1-p7a.sh` 仅作历史归档，**公开复现不必运行** |

---

## 二、`tcblaunch.exe` 26100.1 来源（不分发微软文件）

- **目标文件**：`tcblaunch.exe` `10.0.26100.1`（884,888 B），SHA-256：
  `885c62b80b14567c7b67aa547fe8bee1a09dc5214bf3f7c995fdcd1d45b76564`（`实测`）。
- **为何只能用早期版本**：`slbounce` 依赖 `tcblaunch.exe` 初始化失败时的错误处理路径；微软在后续版本中移除了这段逻辑（`上游文档`：`TravMurav/slbounce` README）。我们实测过的新版（如 `26100.9711` / `9974`）不能直接使用；`26100.2` 也未在靶机测通 EL2，仅 `26100.1` 实测出现绿条并稳定运行（`实测`）。
- **我们的实测来源**：从另一台出厂未联网更新的 Yoga Slim 7x（`10.0.26100.2`）的 `C:\Windows\WinSxS\*_10.0.26100.1_*\tcblaunch.exe` 提取（`实测`）。
- **推荐获取途径（零风险，不入库）**：
  1. **首选：直接从微软官方公开符号服务器（`msdl.microsoft.com`）下载（`实测`）**
     依据 PE 头索引（`TimeDateStamp=0x85536BB3`、`SizeOfImage=0xF4000`），可一行命令拉取与本地提取版逐字节一致的文件：
     ```bash
     mkdir -p build
     curl -fsSL "https://msdl.microsoft.com/download/symbols/tcblaunch.exe/85536BB3f4000/tcblaunch.exe" -o build/tcblaunch-1.exe
     echo "885c62b80b14567c7b67aa547fe8bee1a09dc5214bf3f7c995fdcd1d45b76564  build/tcblaunch-1.exe" | sha256sum -c -
     ```
     也可以直接给 `tools/stage0-el2/build_v5_clean.py` 加 `--fetch-tcblaunch`，脚本会自动下载到 git 忽略的 `build/tcblaunch-1.exe`（或 `--tcblaunch` 指定路径）并强校验 SHA-256 与文件大小。
  2. **备选（`上游文档` / `推断`）**：从微软官方发布的 **Windows 11 24H2 RTM（26100.1 / 26100.1742 前初版）ARM64 ISO**、**UUP dump** `26100.1` ARM64 基准包，或联想 Yoga Slim 7x 早期出厂恢复镜像的 `install.wim` / `install.swm` 中用 `7z` / `wimlib-imagex` 提取 `Windows\System32\tcblaunch.exe` 或 `Windows\WinSxS\*10.0.26100.1*\tcblaunch.exe`；注意 `26100.1742` 之后已有用户报告失败（`上游文档`），提取后请务必核对上述 SHA-256。
- 请勿将 `tcblaunch.exe` 提交到 git 或公开分发。

---

## 三、`patches/xnu-v4` 基线与补丁关系（`代码` + `实测`）

- **`k8k9` 基线提交**：公开仓库分支 `origin/fix/panic-wait-and-user-pac` 的提交
  `6861d821f5576a82b84aaffbd7c259a099627397`（即 `origin/main` `287888c` 之上的 1 个提交：将 3 处 `asm("...; ...")` 改成 `asm("...\n\t...")`，并新增 `0047-x1e-non-trapping-user-pointer-auth.patch`）。
- 注意：`0004-gop-minimal.patch` 对 `6861d82` 可零 fuzz 干净应用；若误用 `origin/main` (`287888c`)，Hunk #37 会失败。
- **去掉 `0038`**：构建基线时需从 `patches/xnu-x1e/series` 中移除 `0038-x1e-s2idle-system-sleep.patch`（`prepare_v4_tree.sh` 已自动处理）。
- **`0001` 与 `0017/0018/0022/0023/0024` 的关系**：
  - `0001-xnu-el2-v4.patch` 已经包含 `0048`（`nullfs`）、`0049`（`GPA/APA` PAuth/FPAC）、`0050`（快速 timebase）、`0051`（批量 refmod 清理）、`0052`（大匿名 `mmap` 自然对齐）对 XNU 源码的全部改动。
  - `0017` / `0018` / `0022` / `0023` / `0024` 只是 `build/xnu-v4/patches/xnu-x1e/0048..0052` 的归档补丁文件，**切勿再次应用到 `xnu/` 源码树**。
- **`0020` / `0021` 目标目录**：这两份补丁对应 `tools/stage1-kc/native-gpu/X1ESurfaceFence.h` 与 `tools/stage1-kc/native-gpu/test_scanout_fences.cpp`（不在 `native-display/` 下）。
- **`0049`**：在上述补丁之外另加，改 `X1EAdrenoService.cpp`，要在 `0019` 之后应用，脚本会自动处理。中间的编号留给其它 PR。
- **`0050`**：显存在后台归还，改 `X1EAdrenoCp.cpp` 和 `X1EAdrenoService.cpp`，要在 `0049` 之后应用，脚本会自动处理。

---

## 四、从干净仓库开始的 7 步构建顺序

假设你已经按主线 `docs/zh-CN/install.md` 准备好了：
- 本机唯一的 `config/machine.env`（由 `tools/gen-identity.py` 与 `sudo tools/detect-disk-layout.py --write` 生成）；
- `macOS-DroidVM` 环境（`DVM_DIR`，默认 `~/Documents/Github/xnulinux-dvm`）；
- 能从原来的启动项（EL1）正常进入桌面的 macOS 27.3 系统盘，已按 `docs/zh-CN/install.md` 装好显卡插件、Wi-Fi、蓝牙等组件。EL2 用的是同一套系统盘，这些组件不用重装；
- 自行从 macOS 27.3（26C60）IPSW 提取并构建的 `build/26C60/kc-26C60-vma2.bin` 与 `trustcache`；
- `build/IONetworkingFamily-188/`（Apple 开源 APSL-2.0 头文件）；
- 本地 `/lib/firmware/qcom/`、`/lib/firmware/ath12k/WCN7850/hw2.0/`、`/lib/firmware/qca/` 固件；
- 已提取并校验哈希的 `tcblaunch-1.exe`。

### 第 1 步：拉取参考仓库与基线分支

```bash
git fetch origin fix/panic-wait-and-user-pac
bash tools/fetch-refs.sh
# EL2 监控器补丁依赖 UniXNU/DarwinBoot 的 28bf7ae（fetch-refs.sh 默认锁在 5243c68）
git -C refs/UniXNU_DarwinBoot fetch --depth=1 origin 28bf7aead2e1aa5db8433c58db5d3c9bad8bc71d
```

### 第 2 步：编译 `sltest.efi` 与 `el2boot.efi`

```bash
FETCH_SLBOUNCE=1 bash tools/stage0-el2/switch/build_sltest.sh
bash tools/stage0-el2/switch/build_el2boot.sh
```

> [!TIP]
> **避坑提示（`实测`）**：配合新版 `gnu-efi` 时，必须使用 `crt0-efi-aarch64-local.o` 与 `elf_aarch64_efi_local.lds` 才能生成带 PE/COFF 文件头的 EFI 应用；`slbounce` 原版 `Makefile` 生成的 `sltest.efi` 没有 PE 头会被固件拒绝加载。本分支提供的两个脚本已自动优先选用 `-local`，并在产出后校验 `MZ` / `PE\0\0` / `0xAA64` / Subsystem `10`。

### 第 3 步：生成 `e0a.dtb`

```bash
# 方式 A：自动检测本机内核 DTS/DTB，或显式传入原厂 Linux DTB（推荐）
bash tools/stage0-el2/dtb/build_e0a_dtb.sh \
  --base-dtb /path/to/x1e80100-lenovo-yoga-slim7x.dtb \
  --output build/el2-e0a/e0a.dtb

# 方式 B：用 Linux 内核源码/头文件树预处理 slim7x-el2.dts（逐字节复现原实验 ebde4127...）
bash tools/stage0-el2/dtb/build_e0a_dtb.sh \
  --kernel-dts-dir /usr/lib/modules/$(uname -r)/build/arch/arm64/boot/dts/qcom \
  --output build/el2-e0a/e0a.dtb
```

`el2boot.efi` 在切换前会检查 DTB 中 `qcom,adreno` 节点的 `zap-shader` 子节点是否为 `status = "disabled"`（`代码`），`make_dtb.py` 会保留该标记并精简其余节点（80/1504 节点、12 CPU、38 段保留内存）。

### 第 4 步：编译 EL2 监控器 `darwinboot-el2-m1-p7b.efi`

只需运行 `build-efi-m1-p7b.sh`（先确保已跑过一次 `tools/build-unixnu-efi.sh` 准备好 `build/edk2-env/mu_basecore`）：

```bash
bash tools/stage0-el2/build-efi-m1-p7b.sh
```

历史脚本 `build-efi-m1.sh`（引用内部提交 `6896c94`）和 `build-efi-m1-p7a.sh` **不必运行**。

### 第 5 步：重建干净的 `build/xnu-v4/` 源码树

```bash
bash tools/stage0-el2/prepare_v4_tree.sh
```

该脚本自动从 `6861d82`（去掉 `0038`）生成 `xnu` 与 `platform` 树，并严格以 `--fuzz=0` 应用 `patches/xnu-v4/` 的全部补丁。`0025`–`0027` 是之后对 `/dev/x1evm` 的改动，每个文件一项功能。`0028` 让内存不足时的处理与 Mac 一致，见第五节第 5 条。

`0031` 以后的补丁是 USB-C、外接屏、电池、USB4、雷电 3 和声音的驱动，默认不应用；需要时加 `USBC=1`，见第五节第 7 条。

第 6 步还要用到 Wi-Fi 驱动的源码，在新下载的仓库里要先准备一次（会下载固定版本的 Linux 等源码；已有 `build/ath12k/src` 时跳过。`USBC=1` 的驱动要用到其中的睡眠和隔空投送补丁，这个目录是以前准备的，就加 `--force` 重新准备）：

```bash
bash tools/stage5-wifi/prepare-ath12k.sh
```

### 第 6 步：运行 `build_v5_clean.py` 生成 89 成员内核集合与 stage

```bash
# 先做前置依赖与菜单干跑校验（可选 --fetch-tcblaunch 自动从微软官方符号服务器拉取并校验 SHA-256）
python3 tools/stage0-el2/build_v5_clean.py \
  --fetch-tcblaunch \
  --check

# 正式构建（完全不依赖任何历史 el2-* / k8k9-stage 目录）
python3 tools/stage0-el2/build_v5_clean.py \
  --fetch-tcblaunch \
  --trustcache /path/to/kc-x1e.macho.trustcache
```

如需保留你现有的 `unixnu.toml` 并插入 `el2-v5` 菜单项，可追加 `--live-menu /path/to/your/unixnu.toml`（默认不修改原 `default`，加 `--set-default` 才会切换默认项）。如只想做只读 NVMe 试探，可追加 `--readonly-nvme`。

信任缓存用你平时启动同一套系统盘的那一份。按 `docs/zh-CN/install.md` 第 6.2 节改过 `MenuBarAgent`（灵动岛）的，必须用当时带 `--extra` 生成的文件，否则改过的程序不能运行。

环境变量 `X1E_KC_GROUPS` 可以再加入苹果自己的几组模块，默认一个都不加：`USB`（U 盘）、`DMG`（磁盘映像）、`NET`（SMB 和 NFS）、`SER`（DriverKit 串口；缺了它，外接磁盘不会出现在用户态）。例：`X1E_KC_GROUPS=USB,DMG,NET,SER`（`实测`）。脚本最后用 `check_kc_overlap.py` 核对各成员的地址没有重叠；重叠的内核能启动，但会随机死机（`实测`）。

### 第 7 步：解释正式版 `el2.toml` 与哈希 `331447f5…`

- `331447f5ad17b95aab95cffb85aadcd0dbc50f758c761aa71fb180c84277627e` 是作者实验机 161 项 `live.toml` 插入 `bt3b-el2` 后的整文件 SHA-256（`实测`），你在另一台机器上复现时**不需要也无法核对这个整文件哈希**。
- 关键启动参数已完整固化在 `tools/stage0-el2/el2-menu-template.toml`（内核收到 861 B，上限 1023 B）。上限只算 ` - ` 后面交给内核的部分，前面几个文件路径由 `el2boot.efi` 和 DarwinBoot 取走，不计入（`代码`）。
- `x1e-touch-native=2` 让触摸屏成为原生多指设备并绑定内屏；没有它，手指只能当鼠标用（`实测`）。自己写菜单时别漏。

---

## 五、上机前常见确认

### 1. 能否整套放在 U 盘启动，不写内置 ESP？

- **代码层结论**：可以（`代码`）。`UniXNU` 会优先读取自身所在卷（`Self->DeviceHandle`）上的 `\EFI\UniXNU\unixnu.toml`；`el2boot.efi` 和 `darwinboot-el2.efi` 同样基于各自的 `LoadedImage->DeviceHandle` 打开 `tcblaunch-1.exe`、`darwinboot-el2.efi` 和 `xnu-el2.macho`。
- **实机状态**：在 Yoga Slim 7x (83ED) 上从 U 盘冷启整套 EL2 仍为 **`待验证`**（我们此前的实验是放在内置实验 ESP 的独立目录 `\EFI\UniXNU\EL2B\`）。
- **建议 U 盘（FAT32）目录布局**：
  ```text
  \EFI\BOOT\BOOTAA64.EFI              # UniXNU.efi
  \EFI\UniXNU\unixnu.toml             # 使用 build/el2-v5-clean/stage/unixnu-usb.toml
  \EFI\UniXNU\EL2B\sltest.efi
  \EFI\UniXNU\EL2B\el2boot.efi
  \EFI\UniXNU\EL2B\e0a.dtb
  \EFI\UniXNU\EL2B\tcblaunch-1.exe
  \EFI\UniXNU\EL2B\darwinboot-el2.efi
  \EFI\UniXNU\EL2B\xnu-el2.macho
  \EFI\UniXNU\EL2B\xnu-el2.macho.adt
  \EFI\UniXNU\EL2B\xnu-el2.macho.trustcache
  \EFI\UniXNU\EL2B\xnu-el2.macho.gpuaddon
  ```
- **不要**在 `unixnu.toml` 中挂 `[[driver]] DarwinBoot.efi` 或全局 `slbounce.efi`。

### 2. 第一次上机先跑 `sltest.efi` 看绿线是否合适？

- **是，这是最推荐的第一步**（`实测`）。它不写磁盘、不进 macOS、不改固件变量。
- 若顶部出现绿色横条并停住，证明你的 BIOS 版本、`tcblaunch-1.exe` 和切换链路均能成功进入 EL2（画绿条前会读写 `SCTLR_EL2`，EL1 下会直接异常）。观察后长按电源键约 10 秒关机。
- 务必使用 `tools/stage0-el2/switch/build_sltest.sh` 编译并确认通过 PE/COFF 校验。

### 3. EL2 内核会读写现有 macOS 分区吗？能否和 EL1 共用系统盘？

- **会读写**（`实测`）：`el2-cpugpu-r1` / `ios-mirror-r2` 正式包默认使用带安全 LBA 白名单的 `X1ENVMeBlock`（与主线一致，挂载同一套 APFS 系统盘进行正常读写）。`build_v5_clean.py` 已改为强制读取你本机的 `config/machine.env` LBA，**绝不要使用别人机器的 LBA**。
- 如果你想第一次进 EL2 时完全不写 APFS 分区，可以在 `build_v5_clean.py` 加 `--readonly-nvme`（只适用于早期最小只读探针/RAM 盘场景，桌面系统启动需要 APFS 可写）。
- **与 EL1 来回切换的已知注意事项**（`实测`）：
  1. 进 EL2 桌面后需在 5 分钟内执行 `sudo sysctl -w debug.x1e_boot_wdog=0` 撤防看门狗，否则 `x1e-boot-wdog=300` 会自动重启。
  2. 保持 `lp-sip0=2050`，切勿设为 `0`（会导致 `disabled.plist` 被清空并触发 `watchdogd` 重启）。
  3. 禁止加载全局 `slbounce.efi` 驱动，防止影响 EL1 日常启动项。
  4. 若 EL2 实验异常或卡死，建议长按电源键**彻底关机再冷启**，避免残留硬件状态影响下次启动。
  5. 内核侧的 EL2 状态差异（`el2-v5` 为 `X1E_V4_ALLOW_DPU=1`、`X1E_V4_ALLOW_PERF=1`、`X1E_V4_MINIMAL_GOP=1`）会随不同启动项自然切换，目前我们在测试机上通过一次性 `BootNext`/菜单项与 EL1 日常 macOS 27.3 及 Windows 11 共存切换正常（`实测`）。

### 4. 无 Gunyah 时各外设当前状态（`实测` / `离线`）

| 外设 / 功能 | 当前 EL2 状态 | 说明 |
| --- | --- | --- |
| 充电（物理供电） | 硬件自身供电（`实测`） | 接电源可正常充放电；80% 充电上限在 `--usbc` 内核上未测 |
| 电池电量百分比 | `--usbc` 内核可用（`实测`） | 接管切换前就在运行的 ADSP 固件，UEFI 留下的精简版也行。默认内核编译了 `X1E_V4_MINIMAL_GOP=1`，没有电池驱动 |
| 板载扬声器 / 麦克风 | 扬声器：`--usbc` 内核加完整版 ADSP 固件可用（`实测`）；麦克风未测 | 见第 7 条 |
| 蓝牙音频 / USB 外设 | 可用（`实测`） | 蓝牙走纯 MMIO GENI UART + WCN7850，USB xHCI 已适配 SMMU，不受无 Gunyah 影响 |
| USB-C 外接屏（4K DP） | `--usbc` 内核可用（`实测`） | 3840x2160@60；三个 USB-C 口的 U 盘和扩展坞正反面都正常 |
| USB4 / 雷电 3 | 雷电 3 硬盘盒：`--usbc` 内核加完整版 ADSP 固件可用（`实测`）；USB4 设备未测 | 开机前就插着的盒子可能要重插一次 |

### 5. 内存不够时怎么处理？（`0028`，需要一个 VM 卷）

- **之前**（`代码`）：内核按 iOS 的方式配置（`CONFIG_JETSAM`、`CONFIG_FREEZE`），内存紧张时会直接结束进程；压缩池的大小只按启动早期可见的约 8 GB 内存计算，交换文件最多 5 个。
- **现在**（`代码`）：去掉这两项配置，改用 macOS 的顺序：先压缩，再写交换文件。压缩池有单独的地址区间，大小按全部内存计算，交换文件最多 100 个，内容加密。
- **交换文件需要 VM 卷**。系统所在的 APFS 容器里没有 VM 卷时，先查出容器编号，再新建一个（只在容器内加一个卷，不改分区表）：

  ```bash
  diskutil apfs list
  sudo diskutil apfs addVolume disk2 APFS VM -role V -nomount   # disk2 换成自己的容器
  ```

- **开机挂载**。Mac 上由 `apfs_boot_util` 挂载 VM 卷，但磁盘接口报告为 `Virtual Interface` 时它会跳过，所以改由一个启动服务挂载：

  ```bash
  sudo install -d -o root -g wheel /usr/local/libexec
  sudo install -o root -g wheel -m 755 tools/macos/x1e-mount-vm /usr/local/libexec/
  sudo install -o root -g wheel -m 644 tools/macos/org.x1e.vm-volume.plist /Library/LaunchDaemons/
  sudo launchctl bootstrap system /Library/LaunchDaemons/org.x1e.vm-volume.plist
  mount | grep /System/Volumes/VM
  ```

  回退：删除这两个文件并重启。
- **不要把 `X1ENVMeBlock` 的接口改成 `PCI-Express`**（`实测`）：APFS 会要求系统卷通过签名认证，根文件系统挂载失败（`failed to find named root snapshot: Need authenticator (81)`），机器随后自行重启。
- **结果**（`实测`，83ED，32 GB）：测试程序写入并读回约 18.5 GiB 数据，内核先压缩，之后交换文件增长到 2 GB，读回的数据没有错误，`/Applications` 下正在运行的应用没有被结束。没有跑性能测试。

### 6. 虚拟机的内存有上限吗？（`0029`，需要监控器补丁 `0008`）

- **之前**（`实测`）：监控器要求每台虚拟机的 stage 2 页表放在一整块连续内存里，运行后不能追加。内核只在开机时留出一份，第二台虚拟机要临时去找，找不够就报 `HV_NO_RESOURCES`。例如先开 Windows 虚拟机，再开 OrbStack 会失败（`memory map: no resources`）。
- **现在**（`代码`）：页表随虚拟机实际用到的内存增长，每次加 256 KiB，不要求连续。监控器用完页表内存时返回 `-4`，内核用 `0xC6007849` 逐页补给它。虚拟机占用的内存只受物理内存和交换空间限制。
- `debug.x1e_vm_max_per_vm_mib` 和 `debug.x1e_vm_max_total_mib` 只限制页表和 vCPU 页，与虚拟机的内存大小无关。
- 后来补给的页不在监控器的重叠检查范围内。它们由内核从自己的内存里分配，不会属于任何进程，而虚拟机只能得到进程的内存。
- **虚拟机软件要用的库**（`实测`）：苹果的 `Hypervisor.framework` 不能在这里使用，要换成 `tools/stage0-el2/hvlib/`。在任意一台装有 Xcode 命令行工具的 Mac 上编译，再传到 Yoga：

  ```bash
  bash tools/stage0-el2/hvlib/build-framework-macos.sh build/x1ehv
  tar -C build -cf - x1ehv | ssh user@<Yoga 的 IP> 'tar -C /tmp -xf -'
  ```

  在 Yoga 的终端里安装，先退出所有虚拟机软件：

  ```bash
  sudo install -d -o root -g wheel /usr/local/lib
  [ -e /usr/local/lib/x1ehv ] && sudo mv /usr/local/lib/x1ehv /usr/local/lib/x1ehv-old
  sudo cp -R /tmp/x1ehv /usr/local/lib/x1ehv
  sudo chown -R root:wheel /usr/local/lib/x1ehv
  sysctl -n kern.hv_support     # 从 EL2 启动项进入时应为 1
  ```

  之后照常打开 VMPal、OrbStack、MuMu，不用改应用。回退：删除 `/usr/local/lib/x1ehv`。从 EL1 启动项进入时，内核不会用到它。
- **两个补丁要一起用**：新内核配旧监控器时，创建虚拟机会失败；旧内核配新监控器应当可用（`代码`，未测）。
- **结果**（QEMU，`离线`）：三台虚拟机同时运行，每台的内存是物理内存的 4 倍、各 4 个 vCPU，数据没有错误（`dmtest`，`dm-press=9`）；改动前第一台就被拒绝。
- **结果**（真机，`实测`，83ED，32 GB）：VMPal 的 Windows、OrbStack（Debian 和一个容器）、三个 MuMu 虚拟机同时运行，内存压力为正常级别，没有用到交换文件。没有跑性能测试。

### 7. 怎样启用 USB-C、外接屏、电池、雷电 3、声音、视频硬解、自动亮度和摄像头？（`0031`–`0048`、`0051`–`0054`）

**先装好 EL1 的组件**：EL2 与 EL1 共用同一套系统盘，下面这些在 `docs/zh-CN/install.md` 里都有装法，已装过就不用重装。

| 功能 | 系统里要有 |
| --- | --- |
| 声音 | `/private/var/firmware/qcom/x1e80100/LENOVO/83ED/` 里的固件，`/Library/Audio/Plug-Ins/HAL/X1EAudio.driver` |
| 外接屏 | `x1e-dp0d` 和 `org.x1e.dp0.plist`，`x1e-display-ready.sh` 和 `org.x1e.display-ready.plist` |
| 充电上限 | `x1e-smc-boot.sh` 和 `com.x1e.smc-enable.plist` |
| 视频硬解 | 固件 `qcvss8380.mbn`，**配套的新版** `x1e-vt-encoderd`，见下面“视频硬解” |
| 自动亮度 | 传感器数据，见下面“自动亮度” |
| 摄像头 | 相机扩展，见 `docs/zh-CN/install.md` 的“摄像头” |

**编译**：驱动补丁要用单独的源码树，默认构建不受影响。USB4 微码要从你自己的 Windows 驱动里提取，不要提交。

```bash
tools/usb4/extract-uc-fw.sh /只读挂载的Windows/Windows/System32/drivers/QcUsb4Filter8380.sys
USBC=1 V4_DIR=$PWD/build/xnu-v4-usbc bash tools/stage0-el2/prepare_v4_tree.sh
X1E_KC_GROUPS=USB,DMG,NET,SER python3 tools/stage0-el2/build_v5_clean.py --usbc \
  --v4-dir build/xnu-v4-usbc --out-dir build/el2-v5-usbc --trustcache /path/to/kc-x1e.macho.trustcache
```

先加 `--check` 运行可以只检查缺什么。结果在 `build/el2-v5-usbc/stage/`：除 `unixnu-usb.toml` 和 `manifest.txt` 以外，全部（含 `adsp` 文件夹）复制到 U 盘的 `\EFI\UniXNU\EL2B\`，`unixnu-usb.toml` 改名为 `\EFI\UniXNU\unixnu.toml`。菜单默认停在 `sltest`，确认过绿线之后选第二项进桌面。

**完整版 ADSP 固件**：UEFI 留下的是精简版，只有电池、USB 和 DisplayPort 通知（`实测`）。雷电和声音需要完整版，而切到 EL2 之后 TrustZone 不再启动 ADSP（`代码`），所以由 `el2boot.efi` 在切换前启动。`--usbc` 已经处理好下面几件事，自己写菜单时照做：

1. `\EFI\UniXNU\EL2B\adsp\` 里放 `adsp_dtbs.elf` 和 `qcadsp8380.mbn`，来自 Linux 的 `/lib/firmware/qcom/x1e80100/LENOVO/83ED/`（与真机所用的逐字节相同，`实测`）。这是联想和高通的文件，不要提交。
2. 菜单项的 `args` 里，在 `el2boot.efi` 后面加 `adsp=\\EFI\\UniXNU\\EL2B\\adsp`。不加就和以前一样，雷电和声音不可用。
3. 启动参数末尾加 `x1e-backlight=1 x1e-ext=2 x1e-usb4=7 x1e-dp-auto=3`。缺了 `x1e-backlight=1`，内屏会被当成外接屏，菜单栏高度不对，灵动岛也不在中间（`实测`）。内核收到的参数不能超过 1023 字节，所以去掉了 `x1e-bt-irq=1 x1e-bt-vsc-shim=1 x1e-bt-coex=1`，它们都是默认值（`代码`）。

启动时屏幕右边缘会逐个显示色块，第 7 块表示结果：绿色是完整版，黄色是仍在用精简版，红色是两个都没有运行。准备阶段失败时会保留精简版并继续启动。

**开机自动打开声音**（EL1 也适用）。在 Yoga 上的仓库目录里运行，或者先把这两个文件传过去：

```bash
sudo install -d -o root -g wheel /usr/local/libexec
sudo install -o root -g wheel -m 755 tools/macos/x1e-audio-boot.sh /usr/local/libexec/
sudo install -o root -g wheel -m 644 tools/macos/org.x1e.audio-boot.plist /Library/LaunchDaemons/
sudo launchctl bootstrap system /Library/LaunchDaemons/org.x1e.audio-boot.plist
```

日志在 `/var/log/x1e-audio-boot.log`。回退：删除这两个文件并重启。

**视频硬解**（`0046`–`0048`、`0051`）：

1. 固件 `qcvss8380.mbn` 放在 `/private/var/firmware/qcom/x1e80100/LENOVO/83ED/`，与声音固件同一个目录。来自 Linux 的 `/lib/firmware/qcom/x1e80100/LENOVO/83ED/`（与真机所用的逐字节相同，`实测`）。不要提交。
2. `x1e-vt-encoderd` 要从 `USBC=1` 生成的源码树编译。`0046` 改了它和内核之间的接口，用仓库根目录里的旧源码编译出来的不能配这个内核。在任意一台装有 Xcode 命令行工具的 Mac 上：

   ```bash
   cd build/xnu-v4-usbc/tools/stage1-kc/native-video/daemon
   F="-std=c++20 -fobjc-arc -O2 -I.. -I. -framework Foundation -framework IOKit -framework CoreMedia -framework CoreVideo -framework VideoToolbox"
   clang++ -arch arm64 -arch arm64e $F x1e_vt_encoderd.mm -o x1e-vt-encoderd
   codesign --force --sign - x1e-vt-encoderd
   ```

   把 `x1e-vt-encoderd` 和同目录的 `com.x1e.vt-encoderd.plist` 传到 Yoga，在那里安装，然后重启：

   ```bash
   sudo install -d -o root -g wheel /usr/local/libexec
   sudo install -o root -g wheel -m 755 x1e-vt-encoderd /usr/local/libexec/
   sudo install -o root -g wheel -m 644 com.x1e.vt-encoderd.plist /Library/LaunchDaemons/
   ```

   它与 EL1 内核共用。新版配没有这些改动的 EL1 内核没有测过，安装前先留一份旧版：`sudo cp -p /usr/local/libexec/x1e-vt-encoderd /usr/local/libexec/x1e-vt-encoderd.old`。
3. 检查：`sysctl -n debug.x1e_vpu_status`。正常是 `st=20 err=0`，播放时 `dec=` 增加；停播几秒后显示 `OFF until the next session`，这是空闲断电。启动失败时，末尾的 `no start: …` 列出要一起反馈的寄存器。
4. `0051` 只改 `x1e-vt-encoderd`，不用重编内核。AV1 里有不显示、只供参考的画面。用 FFmpeg 解封装的播放器把它们单独送进来，并要求每次都得到一张图；没有图就会重启解码，之后一直黑屏或转圈（`实测`）。`0051` 给这种画面补一个“显示已有画面”的标记，让每次都有输出。

视频硬解为什么不走 TrustZone（`实测` + `上游文档`）：X1E 上 TrustZone 只验签，给视频处理器映射固件、解除复位的是 Gunyah。EL2 下没有 Gunyah，按 EL1 的方式启动时每个调用都返回 0，但处理器始终没有应答（`实测`）。所以 `0047` 由驱动自己装入固件，用 SMMU 流 `0x1942` 映射到地址 0，设好固件的地址范围，再解除复位。Linux 的提交 “arm64: dts: qcom: x1-el2: Disable IRIS for now” 说明了这一点。全程没有安全调用。

**自动亮度**（`0052`、`0053`）：

1. 光线传感器由完整版 ADSP 固件管理，它要读一套配置和校准数据。这套数据在你自己的 Windows 里，是厂商文件，**不要提交，也不要分享**。先进过一次 Windows，数据才会齐全。
2. 在 Yoga 上只读挂载 Windows 分区，然后整理、安装，再重启：

   ```bash
   sh tools/macos/x1e-sensor-data.sh prepare /Volumes/Windows ~/x1e-sensors
   sudo sh tools/macos/x1e-sensor-data.sh install ~/x1e-sensors
   ```

   回退：`sudo sh tools/macos/x1e-sensor-data.sh undo`，再重启。
3. **不要手工复制**（`实测`）。Windows 的文本文件以 CRLF 换行，ADSP 会把多出来的回车当成目录名的一部分，结果一个传感器都找不到。脚本会改成 LF，并生成内核列目录要用的 `persist-list`。
4. 重启约一分钟后，在“系统设置 → 显示器”打开“自动调节亮度”。没有这一项时按顺序检查：

   ```bash
   sysctl -n debug.x1e_fastrpc_status   # st=5 run=1 err=0
   sysctl -n debug.x1e_als_status       # src=tcs3701_hw，盖住传感器时 lux 变小
   hidutil list --matching '{"PrimaryUsagePage":32,"PrimaryUsage":65}'   # Services 和 Devices 各有一行
   ```

   只有 `Devices` 没有 `Services`，说明内核没有登记 `X1EAmbientLightService`（`实测`）：传感器有读数，但 macOS 认为没有光线传感器，不显示开关。`build_v5_clean.py` 现在会检查这一条。

**摄像头**（`0053`、`0054`）：编译时加 `--camera-linux <Linux 源码目录>`，菜单里会自动加上 `x1e-camera=3`。只从中读取 `drivers/media/i2c/ov02c10.c` 和 `drivers/media/platform/qcom/camss/camss-csiphy-3ph-1-0.c` 的寄存器表，生成的文件只留在编译目录里。不加这个参数，内核里就没有摄像头驱动。室内光线下约 15 帧/秒，103 帧没有迟到（`实测`），光线好时为 30 帧/秒（EL1 `实测`）；测试用的相机扩展是 #148 的版本。

**为什么要查全部 SMMU 登记位**（`实测`）：没有 Gunyah 时，APPS SMMU 有 154 个登记位，ADSP 的那一条在第 145 位。只查前 128 个就会给同一个流再登记一条，ADSP 的每次访问都会出错，占掉两个核心，整机掉帧。传感器和摄像头原来遇到超过 128 个就拒绝启动，现在共用 `X1EStreamRoute.h`：查全部登记位，已有的条目如果还覆盖别的设备就不动它，新条目只放在 128 以下（`代码`，主机测试 `test_stream_route.cpp`）。

**检查**：

```bash
sysctl -n debug.x1e_typec_status debug.x1e_usb4_status debug.x1e_audio_status
sysctl -n debug.x1e_usb4_history   # 每个口最近的插拔、建链和恢复记录
ioreg -l -w0 | grep X1EAdspLink
```

**已知问题**：

- 开机前就插着的雷电盒能认出来，但链路可能建不起来，要重插一次（`实测`）。`0045` 会先复位重定时器，再不行就让固件重新连接该口（`待验证`）。
- 链路刚接通就断开时，macOS 会弹出“初始化磁盘”。只点“忽略”，**不要点“初始化”**，稍等硬盘会重新出现（`实测`）。`0045` 等链路稳定一秒后才发布硬盘（`待验证`）。
- 不要在 EL2 上运行 `spindump`，它曾让机器崩溃重启（`实测`，出现在 ADSP 出错占满核心时，之后没有再试）。
- 睡眠默认关闭，见第 8 条。
- 自动亮度和摄像头没有测过的：睡眠前后、长时间通话。
- 视频硬解没有测过的：硬件编码、睡眠、长时间播放。4K 10 位 HEVC 在 60 帧播放时，300 帧里有几帧晚到 50 毫秒以上（`实测`），原因未查。
- 从没有视频驱动的内核启动时，旧版 `x1e-vt-encoderd` 每秒写一行日志，并且不断重新启动（`实测`）；新版会安静等待。

**回退**：在启动菜单里选原来的启动项，磁盘上没有别的改动。

### 8. 怎样启用合盖睡眠？（`0055`–`0059`）

编译方法与第 7 条相同，不用另加选项。睡眠默认关闭，在菜单项的 `args` 末尾加 `x1e-sleep=1` 才启用。内核收到的参数不能超过 1023 字节。**同时去掉 `x1e-boot-wdog=300`**：它与睡眠一起用没有测过。

第一次请先保存文件，在机器旁边试；万一醒不来，长按电源键关机，再选原来的启动项。

| 补丁 | 内容 |
| --- | --- |
| `0055` | 内核：其他核心停住，主核等待开盖、电源键、键盘或触控板；睡眠期间由硬件看门狗保护（30 秒，每 5 秒喂一次） |
| `0056` | 驱动：睡前停下、醒后恢复；嵌入式控制器通知（呼吸灯）、USB 保持连接、Wi-Fi 屏蔽唤醒风暴 |
| `0057` | USB 设备挂到控制器的电源层级下，睡眠前按顺序挂起 |
| `0058` | 内核：核心不再空等，而是进入固件的保持状态，最深为 `0x0200c354`；开盖由 PDC 中断唤醒 |
| `0059` | 驱动：声音、蓝牙、显卡、屏幕、硬盘、网卡、USB、视频各自让出时钟和供电 |

**耗电**（`实测`，离电、合盖，按电量计算，误差约 0.5 W）：

| 内核 | 状态 | 平均耗电 |
| --- | --- | --- |
| 只到 `0058` | 插着 U 盘和扩展坞，27 分钟 | 10–11 W |
| 全部 | 插着 U 盘和扩展坞，32 分钟 | 4.2–4.7 W |
| 全部 | 不插设备，10 分钟 | 约 1.7 W |

**检查**：

```bash
sysctl -n machdep.x1e_sleep        # aborts=0，last_reason=lid(3) 是开盖唤醒
sysctl -n machdep.x1e_sleep_deep   # system= 是进入最深状态的次数，ms= 是睡眠总毫秒数
sysctl debug.x1e_sleep_max=20      # 测试用：每次睡 20 秒自动醒；设 0 恢复
```

`x1e-sleep-deep=0` 退回只用 `0055` 的浅睡，`x1e-sleep-parts=0` 让各部件不断电；这两个只用来排查问题。`machdep.x1e_sleep_deep` 里的 `cxsd`、`aosd`、`ddr` 一直是 0（`实测`），说明整个芯片和内存还没有进入最低功耗，Linux 在 EL2 下能更低。

**睡眠时降低 RPMh 供电和总线投票没有用**（`实测`）：#29 在 EL1 上这样做。EL2 上不插设备各睡 10 分钟，降低时用掉 350 和 280 mWh，不降低时 290 mWh，差别在误差内，所以没有加入。

**没有测过**：`x1e-boot-wdog` 与睡眠一起用；视频播放中合盖；插着雷电盒或开着虚拟机时合盖（虚拟机运行时睡眠只在 QEMU 里通过）；整夜睡眠；其他机型。

### 9. 隔空投送要设置什么？（`0061`–`0064`）

编译方法与第 7 条相同（`USBC=1`），`build/ath12k/src` 是以前准备的要加 `--force` 重新准备。菜单模板里的 `x1e-awdl-dp=4 x1e-awdl-dpbulk=24` 保留，其余默认启用。

路由器广播的国家码与所在地不符时，两边会守在不同的信道，要等几十秒才能互相看到（`实测`：路由器广播 `US`，而周围的苹果设备用信道 149 和 6）。这时在 `args` 末尾加 `x1e-awdl-cc=CN`，或所在地的国家码。`args` 总长仍要小于 1023 字节。

| 补丁 | 内容 |
| --- | --- |
| `0061` | #120 的 EL2 版：快速发现设备、以链路速度传大文件、蓝牙多组广播 |
| `0062` | `en0` 在 5 GHz 时，2.4 GHz 射频守在信道 6；搜索或通信期间再加上 5 GHz 时隙。`x1e-awdl-resident=0` 关闭 |
| `0063` | `awdl0` 随无线电源保持接通，不再每次开关窗口都让系统清空 Bonjour 缓存；蓝牙广播内容变了就上报，不再只按地址去重 |
| `0064` | 搜索或通信期间，系统的全信道扫描用已有结果回答，最长 2 分钟；指定网络名的扫描照常进行 |

**打开窗口后多久看到对方**（`实测`，Yoga Slim 7x 与 M4 MacBook，`en0` 在信道 149，时间取自 `sharingd` 日志）：

| 内核 | Yoga 找到第一台设备 | MacBook 显示 Yoga |
| --- | --- | --- |
| 只到 `0061` | 0.8–3.9 秒（11 次） | 0.3–5.6 秒（6 次） |
| 加 `0062`、`0063` | 0.4–1.5 秒（7 次） | 4 次 1.4–2.7 秒，1 次 14.5 秒 |
| 全部 | 约 0.25 秒（3 次） | 0.4–2.2 秒（6 次） |

14.5 秒那次正好遇到系统连续两次全信道扫描，共约 16 秒。加上 `0064` 后又遇到同一个程序的扫描请求，三次都在约 0.5 秒时用已有结果回答，没有占用射频。“开始搜索时结束正在进行的扫描”只在主机测试里验证过，真机上没有遇到。

**检查**：

```bash
sysctl -b debug.x1e_wifi_awdl_stats   # 投送窗口打开时，resident: 一行应有 up=1
```

**代价和没有测过的**：投送期间 Wi-Fi 列表可能最多晚 2 分钟更新。`en0` 就在 AWDL 用的 5 GHz 信道上时，搜索期间网络延迟会间歇升高。没有测过：睡眠后投送、`en0` 在其他 5 GHz 信道、与 iPhone 互传、长时间运行、其他机型。

### 10. NPU 怎样启动？（`0065`、`0066`）

NPU 是另一颗 DSP（CDSP）。UEFI 不启动它，切到 EL2 之后 TrustZone 也不再启动它，所以和声音 DSP 一样，由 `el2boot.efi` 在切换前启动，内核只接管已经在运行的固件，不发安全调用。

**编译**：在第 7 条的命令后面加 `--npu <目录>`，目录里放 `cdsp_dtbs.elf` 和 `qccdsp8380.mbn`。用你自己 Windows 里的版本，EL1 装过 NPU 的话，它们在 `/private/var/firmware/qcom/x1e80100/LENOVO/83ED/`。这是联想和高通的文件，不要提交。不加 `--npu`，内核里没有 NPU 驱动，菜单也不变。

`--npu` 做四件事：编入 `X1ECdspNpu` 驱动；把两个固件放进 `adsp` 文件夹；菜单里的 `adsp=` 换成 `dsp=`，表示两颗 DSP 都启动；在 `.adt` 里加 `ane` 节点。没有这个节点，苹果的编译器不认识引擎型号，日志里是 “ANECompiler does not support the … architecture”，模型一个也用不了。

| 部分 | 做什么 |
| --- | --- |
| `switch/cdsp_start.h` | UEFI 阶段验证并载入固件；切换前供电、启动，等它报告就绪。任何一步失败都关掉 NPU，照常进系统 |
| `X1ECdspStream.h` | 固件自己的内存流 `0x0c00` 改成直通，清掉 Gunyah 留给 `0x0c01`–`0x0c3f` 的登记，否则后来的用户进程会撞上重复登记。有登记同时覆盖别的设备时不动任何东西 |
| `X1ECdspPas.h` | 找到就绪标志后打开消息通道，交还 CX、XO 供电。MXC 不交还：屏幕和视频处理器也靠它 |
| 流登记锁 | 视频、声音、摄像头、NPU 找空闲登记时互斥，避免同时占用同一项 |

启动时第 8 个位置的色块（第 6、7 块下面，前面有一排小白条）表示 NPU：绿色是在运行，红色是没有启动。

**检查**：驱动不会自动接管，进桌面后手动执行：

```bash
sudo sysctl debug.x1e_cdsp_pas=2        # 接管，成功后读出来是 11
sysctl -n debug.x1e_cdsp_pas_status     # class=OK glinkUp=1，stream=1 表示 0x0c00 已直通
```

通道打开超时后不能再试，要重启（`LINK_USED`）。

接管后用 EL1 的 `x1e-npud` 和 `x1e_npu_bench` 就能计算，两者不用改。接管成功后驱动会打开 `debug.x1e_cdsp_irq` 和 `debug.x1e_cdsp_coherent`，速度才和 EL1 相同。启动参数 `x1e-cdsp-irq=0`、`x1e-cdsp-coherent=0` 可以让它们保持关闭。

`x1e-npud` 建好第一个计算进程后，驱动才登记 `ANEDriver`、`H11ANEIn`，并把 `debug.x1e_ane_chipid` 设为 1（`0066` 允许驱动写它）。系统从这时起能看到神经网络引擎。没有启动 NPU 时系统看不到它，不会反复尝试。

**实测**（83ED，插电，每种设置各一次开机中的一轮测试）：

| `x1e_npu_bench` | EL1（开关打开） | EL2，开关关闭 | EL2，开关打开 |
| --- | --- | --- | --- |
| `GEMM_FP16` 1024³（f=0） | 1.05 ms | 2.68 ms | 1.15 ms |
| `HMX_GEMM_FP16_PREPACK` 1024³ | 1.25 ms | 2.68 ms | 1.09 ms |
| `EXEC_GRAPH_8LAYER_VTCM` 512³ | 1.14 ms | 1.80 ms | 0.98 ms |
| `HMX_GEMM_W8A8` 1024³ | 111.65 ms | 114.82 ms | 111.78 ms |

各项误差与 EL1 相同，1024³ 连续 50 次全对，共 13138 次调用 0 次出错。NPU 计算的同时硬解三段视频（H.264、HEVC 10 位、4K AV1 10 位，共 900 帧），画面校验值不变。

**系统使用 NPU**：启动 `x1e-npud`，再用 `x1e-aned` 代替苹果的 `aned`、`aneuserd`，做法和 EL1 相同。实测（83ED，实况文本，两张测试图）：没有 NPU 时识别不出文字，现在与 EL1 的结果逐字节一致，中位 490–500 ms（EL1 约 516 ms），0 次出错；同时硬解三段视频，画面校验值不变。

上面的计算和识别结果，用的是 [JohnWJ-co 的 `npu/enable` 分支](https://github.com/JohnWJ-co/Snapdragon-Hackintosh/tree/npu/enable/tools/cdsp-npu)编出来的 `libx1e_npu_skel.so`、`x1e-npud`、`x1e-aned`（`be81bbd`），不是本仓库 `tools/cdsp-npu` 的版本。本仓库的版本没有在 EL2 上测过。EL1 实测它做 1024³ 时会让 NPU 停止响应，要重启才恢复，原因是矩阵指令的读取跨过了 VTCM 的 4 MB 分界，`npu/enable` 里已修。

**合盖睡眠**：实测 1 次（83ED，插电，`x1e-sleep=1`，合盖 8 分 6 秒）。服务不用重启，醒来后识别结果、视频校验值和 `x1e_npu_bench` 的速度都与睡前相同，累计 2255 次调用 0 次出错。

**没有测过的**：计算进行中合盖、多次合盖、用电池时合盖、功耗、长时间运行和开机自动启动。
