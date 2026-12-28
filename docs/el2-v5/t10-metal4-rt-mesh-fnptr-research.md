# T10 离线预研：Metal 四项进阶能力（纯研究，不改 `supports*`）

> 日期：2026-12-28 | 状态：离线预研完成（**严守红线**：未修改任何 `supports*` 属性上报为 `YES`）

## 1. 函数指针与 `visible_function_table`（`代码`）

- 现状发现：`refs/UniXNU_NativeMetal/cpp/air-to-nir/` **已包含** `NM_AIR_BIND_VISIBLE_FN_TABLE`、`air_metadata.cpp` 对 `air.visible_function_table` 的解析与 `air_cache.cpp` 哈希键排序（见 `air_to_nir_cabi.h:107,164,212` 与 `air_to_nir.cpp:1670,2237`）。
- 建议的 **3 个最小探针**（后续在 M1 Max 上出参考图与基线，再于靶机 `NativeAdrenoMetalV2.bundle` 对比）：
  1. `fnptr_static_vft`：单个计算内核通过 `visible_function_table<float(float)>` 在两个纯函数之间按缓冲索引分发，校验 1024 元素结果。
  2. `fnptr_render_fs`：片段着色器绑定 4 槽位 `visible_function_table`，在渲染通道内按像素坐标选槽输出颜色，与 M1 Max 像素比对（`tol=0`）。
  3. `fnptr_linked_intersection_stub`：创建带 `MTLLinkedFunctions` 的管线，测试缺失槽位/重绑定/跨命令缓冲区缓存命中是否崩溃或串用。
- 风险：`visible_function_table` 在 Adreno A7xx/X1-85 上若未实现间接调用（`switch` 降级内联），多态大表会导致着色器指令暴涨或寄存器溢出（需限表长并设 fallback）。

## 2. 光线追踪（MIT Turnip / Freedreno 最小路径调研）

- 架构对照：Qualcomm Adreno 740 / X1-85 硬件支持光线相交加速指令（`ray_intersection` / BVH 遍历硬件单元），Mesa Turnip（MIT 许可）已支持 `VK_KHR_ray_query` / `VK_KHR_acceleration_structure` 软件/硬件混合管线。
- 最小可行路径（**未编码、不上机**）：
  1. 仅先实现 `ray_query`（计算内核内联 BVH 相交，不引入完整 Ray Tracing Pipeline 状态对象与 SBT）；
  2. 以 **MIT 许可的 Mesa Turnip `tu_acceleration_structure` 布局思路**为参考（保留 MIT 版权头），先在主机/M1 Max 验证 AABB/三角形 BVH 构建与 SAH 正确性；
  3. 在 Metal 前端把 `MTLAccelerationStructure` 描述符映射到独立 GPU VA 缓冲，仅当 `ray_query` + `linked_functions` 探针在靶机全零错通过后，才考虑将 `supportsRaytracing` 改为 `YES`。
- 阻塞前置：T7 Metal 修复（已过）、PR 104 生命周期语义、T6 零 SMC 抢占（已过，长时 BVH/光追内核必须可抢占以免冻结 WindowServer）。

## 3. MTL4（Metal 4）与网格着色器（Mesh Shader）应用依赖与回退调研

| 特性 | 常见 macOS 应用/框架使用情况（`推断` / `上游文档`） | 没有时是否自动回退旧接口 | 是否值得近期投入 |
| --- | --- | --- | --- |
| **Metal 4 (`MTL4*`)** | macOS 26/27 新引入的命令分配器/参数表 API；目前绝大多数存量 App（浏览器、Electron、办公、Affinity、Blender、Geekbench 7）仍走 Metal 3；少量 Apple 演示/新游戏试点 | 是（当前应用普遍检测 `respondsToSelector:` / 系统能力并回退 Metal 3） | **暂缓**：ROI 低，优先稳固 Metal 3（如 PR 104/122/135、T8 重模糊优化） |
| **Mesh Shader（`supportsMeshShaders` / `MTLMeshRenderPipelineDescriptor`）** | 主要集中在少数 AAA 移植游戏（如 Nanite 类几何管线）和 3D 渲染器新版分支；桌面合成、浏览器、视频剪辑、Geekbench 均不依赖 | 多数引擎在 `supportsMeshShaders == NO` 时自动退回 Vertex/Index 渲染管线 | **暂缓**：依赖 Turnip `VK_EXT_mesh_shader` 与任务/网格共享内存语义，验证成本高 |

## 4. 关键红线复申

- **`supports*` 只有在对应探针在靶机 100% 零错通过后才能改为 `YES`**。提前上报会导致应用走进未实现路径，轻则黑块、重则崩溃。
- 当前优先级仍低于 T11（稳定性补丁）、T12（DSP 接管）、T13（EL2 外屏/USB4）与 T14（EL2 NPU）。
