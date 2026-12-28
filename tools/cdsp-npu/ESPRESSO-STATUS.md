# Espresso 编译器进度（EL1 路线，2026-12-28 暂停）

项目转向 EL2，这里停在“照片相关网络大部分能上 NPU，精度和速度还没收尾”的状态。
**本分支未装机，也没有跑完整回归，不要当成可发布版本。** 机器上装的是 npu7（见 be81bbd）。

## 已测（83ED，26C60）

- 280 个系统网络只编译：178 个能生成 NPU 计划（之前 22 个）；7 个苹果自己的引擎也加载失败。
- 照片相关 114 个在真机上与处理器结果逐个比对：64 个通过，15 个不通过，其余暂不支持。
- `test_compare.cpp` 通过。

不通过的网络由服务的精度门槛拦下，留在处理器上算，不会给出错误结果。

## 已定位、未修

1. **平均池化边缘计数**（已测）：`average_count_exclude_padding = 0` 时应固定除以核面积，编译器没有读这个字段，
   固件总按有效像素数计算。单层误差从 0.4% 跳到 13.6%，影响 detector_print_mixed26 和 sn3 系列。
   3×3、步长 1 可改用权重全为 1/9 的 DWCONV3；其他尺寸先 PAD 补零再池化。
2. **3×3 池化很慢**：detector_print_mixed26 在 NPU 上 1493–1656 ms，处理器约 28 ms（已测）。
   固件里除 2×2 和全局平均外都走标量的 `x1e_op_pool_scalar`（读代码），推断它就是主因，尚未用逐运算计时确认。
3. **卷积误差逐层累积**（已测）：单层约 0.05%–0.4%，深层网络累积到 1%–7%。
   还没分清是网络本身放大还是固件卷积精度不足；`LAYERS_OWN=1` 就是为此加的，还没运行过。
4. **3 个网络执行报错**：flow_estimation_2 和两个 VisualLookUp 的 assets_58x，原因未查；`X1E_ANE_LOG=1` 可看固件返回码。

## 还不支持

general_slice、conv3d、tile、stack_nd、space_to_depth、l2_normalize、einsum、instance norm、对数、部分 reduce、动态权重卷积。

## 恢复时先做

1. 用 `tests/espresso-layers.mm` 跑单层误差和逐运算计时，修上面四项。
2. 跑完整回归：离线闭环、`run-host.sh`、分段与 TSan 测试、34 项重放、全量真机普查。
3. 比较每个网络在 NPU 和处理器上的耗时，更慢的留在处理器。

## 工具

- `tests/espresso-plan.mm`：从标准输入读网络路径，只编译不运行，打印不支持的原因。
- `tests/espresso-layers.mm <网络> [显示门槛] [输入倍率]`：把中间结果都声明成输出，逐层比较 NPU 与处理器。
  逐运算计时和 `LAYERS_OWN=1`（单层自身误差）已能编译，还没在真机上运行过。

编译：`clang++ -std=c++17 -O1 -fobjc-arc -DACCELERATE_NEW_LAPACK -I../ane_bridge -I.. 文件 -o 输出 -framework Foundation
-framework IOSurface -framework CoreVideo -framework Accelerate -framework IOKit`；
真机运行要设 `X1E_CDSPRPC_PATH=/usr/local/lib/libcdsprpc.dylib`。
