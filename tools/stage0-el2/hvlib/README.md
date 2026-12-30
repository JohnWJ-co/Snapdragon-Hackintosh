# libx1ehv · 净室 `Hypervisor.h` 实现（P7-A）

本目录按苹果公开的 `Hypervisor.framework/Headers/` 接口签名与错误码（`HV_SUCCESS`, `HV_ERROR`, `HV_BUSY`, `HV_BAD_ARGUMENT`, `HV_NO_RESOURCES`, `HV_NO_DEVICE`, `HV_DENIED`, `HV_UNSUPPORTED`），在 `/dev/x1evm` 与自研 EL2 监控器之上净室实现同名库。**不包含任何苹果源码或反汇编内容。**

## 安装
编译和安装步骤见 [reproducing-from-scratch.md](../../../docs/el2-v5/reproducing-from-scratch.md) 第五节第 6 条。应用不用改，也不用重新签名：内核给带 `com.apple.security.hypervisor` 权限的非系统程序加上 `DYLD_FRAMEWORK_PATH=/usr/local/lib/x1ehv`（内核补丁 `0025`）。

## 组成
- `include/Hypervisor/Hypervisor.h`：公开接口声明
- `x1e_hv.c`：`hv_vm_config_*`、`hv_vm_*`、`hv_vcpu_*`、`hv_vcpus_exit`（支持 `-DX1E_FREESTANDING` 静态无 libc 模式和标准 macOS 模式）
- `x1e_hv_gic.c`：`hv_gic_*` 最小 GICv3 分发器/重分发器模拟与 `ICH_LR*` 注入（**不设 `ICH_HCR_EL2.UIE` bit 1**，规避 P1 实测的维护中断风暴）
- `x1e_hv_dump.inc`：只在设了 `X1E_HV_DEBUG` 时使用。客户机关着中断停住超过一秒时，记下各 vCPU 的寄存器和栈，并把客户机内核的可写段存到 `/tmp/x1e_hv_image.bin`
- `x1e_va39_compat.c`、`x1e-orbstack-launch.sh`：系统卷总容量接近或超过 512 GiB 时，OrbStack 会把同样大小的磁盘映像整个映射进来，超出 39 位地址空间。用这个脚本启动它，可以让它看到的容量不超过 64 GiB
- `x1e_exec_shim.c`、`install-orbstack-shim.sh`：内核还不会自动加路径时使用的旧办法，要替换 OrbStack 的主程序。用了内核补丁 `0025` 就不需要
- `hv_linux_boot.c`：仅调用公开 `Hypervisor.h` 接口启动真实 Linux 7.3.8（1 vCPU / 4 vCPU）

## 底层依赖（EL2 监控器与 `/dev/x1evm`）
- `Monitor.S` 新增：
  - `0xC6007847` `VmProtect(vm_id, ipa, pages, prot)`：原地修改 4K Stage-2 L3 PTE 权限位（`S2AP.W`、`XN`）并执行 TLB 失效
  - `0xC6007848` `VmUnregisterVcpu(vm_id, vcpu_pa)`：仅在目标 vCPU `ctrl_running == 0` 时注销其 `VCPUS` 槽位
- `/dev/x1evm` 新增：
  - `X1E_VM_IOC_UNMAP_USER`、`X1E_VM_IOC_PROTECT_USER`、`X1E_VM_IOC_VCPU_REMOVE`、`X1E_VM_IOC_VCPU_EXIT`（关中断检查 `vcpu_cancel` + `machine_signal_idle` 跨核 IPI 踢出）、`X1E_VM_IOC_DESTROY`
  - `debug.x1e_vm_max_per_vm_mib`（默认 `8192`）与 `debug.x1e_vm_max_total_mib`（默认 `14336`）：只限制页表和 vCPU 页，与虚拟机的内存大小无关
- `kern.hv_support`：监控器在运行时为 `1`，从 EL1 启动项进入时为 `0`。应用据此决定能不能开虚拟机。

## 与 Apple `Hypervisor.framework` 的允许差异白名单
1. **页粒度**：仅支持 4 KiB（`HV_IPA_GRANULE_4KB`）。请求 16 KiB 按公开错误码返回 `HV_UNSUPPORTED`。
2. **内存**：`hv_vm_map` 只登记范围，客户机第一次访问某页时才映射，主机内存紧张时可以把页收回（内核补丁 `0026`）。客户机自己空闲的内存不会主动还给主机，要等主机收回或虚拟机关闭。
3. **芯片 ID 寄存器**：`MIDR_EL1`、`ID_AA64PFR0_EL1`、`ID_AA64MMFR0_EL1` 等反映宿主机 X1E80100 实际特性，与 M1 Max 不同。
4. **退出耗时**：QEMU TCG / X1E80100 与 M1 Max 耗时量级不同，不作绝对值等价要求。
5. **最大 IPA 位数**：当前为 39 位（M1 Max 为 40 位）；最大 vCPU 数当前为 16（M1 Max 为 64）。
