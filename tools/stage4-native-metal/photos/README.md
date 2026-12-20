# 照片的可选 XR 兼容模式

[繁體中文](README.zh-TW.md) · [English](README.en.md)

[问题 #5](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/5) 记录了内屏使用 Color LCD 时，照片在设置 CAMetalLayer 扩展格式时退出的现象。本选项默认关闭。测试环境为 Yoga 83ED、Adreno X1-85 和 26C60 内核构建号。不同内核与用户空间组合应先核对 `sysctl -n kern.osversion`。

## 构建和回退

按[安装文档](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/main/docs/zh-CN/install.md)准备 NativeMetal 与 Mesa。在仓库根目录构建，构建前将 `MAC_HOST` 设为你的 Mac。两次构建会写到同一输出位置，请先另存已有的可用插件。

```bash
X1E_PHOTOS_XR=1 tools/stage4-native-metal/build-bundle-on-mac.sh
```

`X1E_PHOTOS_XR` 和 `X1E_PHOTOS_XR_TRACE` 默认都是 `0`，仅在构建时生效。上面的命令生成关闭 TRACE 的 XR 版。诊断时在同一命令前加 `X1E_PHOTOS_XR_TRACE=1`，恢复正式版时重新构建。插件不会从运行时环境、偏好设置或标记文件读取这两个开关。

构建脚本只对生成的 Objective-C++ 前端应用补丁，无法匹配固定的 v59 输入时会停止。安装前另存当前插件并记录摘要，换包后验签。保存工作后重启图形会话，核对照片和 WindowServer 都加载了新包。回退时恢复先前的备份，或用 `X1E_PHOTOS_XR=0` 重建并安装，再次验签并重启图形会话。

## 适用范围

只有系统照片和 WindowServer 可查询新增的 XR 能力。照片通过 FP16 中间纹理写回 552–555 格式。WindowServer 可自检本地 XR 纹理。对于外部共享的 XR 图面，插件核对格式、布局、写入代次和种子后只允许读取。图面标记用于一致性检查，不提供身份认证。

83ED 是测试机型。运行时检查系统构建号、应用身份与 X1-85 芯片，不根据虚拟机报告的 Mac 型号猜测主板。照片的 Metal 着色器在图库出现前就可能编译，因此该设备在照片进程中使用 Tier 2 参数缓冲区编译选项，不对 OpenCL 或其他应用启用。仅在不带函数常量的 Core Image 名称查询未命中时尝试从原库恢复同名函数。

### 两种 554 写回路径

- **Core Animation 的零平面图面**　[导入检查](Policy.hpp)要求照片从 QuartzCore 导入线性 `w30r` IOSurface，`IOSurfaceGetPlaneCount` 返回 0。纹理须为 `BGR10_XR`（554）、`Managed`、仅 `RenderTarget`，二维、单采样、单层、单级 mipmap，深度为 1。尺寸须与图面一致，[布局检查](Receipt.hpp)还会核对图面 ID、每像素 4 字节、行跨度和分配大小。插件自行创建的纹理不触发此路径。
- **单平面图面**　`&w3r` 的写入由 [Ticket](Ticket.hpp) 管理。若上一笔 Store 仍在队列中，主线程和提交线程会直接拒绝复用整个图面的请求，其他线程最多等待 350 毫秒。异常中断的写入在释放预留前隔离。零平面路径不使用这套票据。

资格随每次纹理导入记录，同批写者合并后必须全部来自合格的 Core Animation 导入。混合写入或 CPU 写入不触发切层。命令缓冲区尾部的零平面 554 写入要走[同步提交路径](frontend.patch)，必须只写 FP16 副本，且不能带有直接访问令牌。正常提交时，先等 GPU 栅栏、写回并发布线性收据，再发出 Scheduled 通知。只有收据复核通过且种子与本次写回一致，才会在释放预留后请求[图库匹配](Gallery.hpp)。这沿用了单平面路径的图层检查，也保留了 WindowServer 的只读限制。

在小端 ARM64 上，[NEON 转换](Packing.hpp)按每组 8 像素处理上述线性图面的解包和打包。解包支持奇地址行，打包时源行起点须为偶地址。未满一组的尾部和不满足对齐要求的行使用标量转换。单平面 554 的合格客户端写回仍使用 NEON 打包。每个 XR 中间图面最多 128 MiB，每个命令缓冲区累计最多保留 128 MiB 的 XR 复制暂存。

### 图层与 HDR

主线程在内屏窗口中检查同设备、同尺寸、唯一可见的 554 图层，要求其不透明、使用 Display P3、开启 `framebufferOnly` 且尚未请求 EDR。匹配后将图层切至 `RGBA16Float` 并关闭 `framebufferOnly`。重新绑定限同一窗口。旧图层仍可见或目标有歧义时不切换。关闭完整 HDR 会撤回插件自己的 EDR 请求，重新开启时会复核窗口、显示器和图层的唯一性。插件不写用户偏好，不改变显示器颜色描述文件。

窗口关闭会清除图库状态。调整大小后须由原图层确认新尺寸，或凭新的有效写回重新匹配。定时检查仍会核对前台状态、显示器、可见性和偏好，稳定的已接管图层不重复扫描整棵图层树。

从侧栏返回图库时，窗口更新或匹配的 FP16 绘制可以提前触发检查。只有主线程能重新确认图层归属并恢复高光。重复通知会合并，过期回调会失效。若同尺寸图层已移除，插件会提前尝试绑定新图层，原有定时重试仍保留。

## 验证

在安装了 macOS 27 SDK 的 Apple 芯片 Mac 上从仓库根目录运行 `bash tools/stage4-native-metal/photos/test.sh`，无需安装插件。ASan 和 UBSan 用例覆盖并发能力查询、写回取消、图层替换、两种 IOSurface 收据、零平面导入条件及像素转换。554 解包测试按字节比较全部 1024 个码值、不同对齐和行填充、尾部以及 2400×1398 图面与标量参考的结果。

TRACE 在每个进程内按原因计数，每个原因每秒最多输出一条事件。照片关闭受观察的图库窗口或正常退出时，若有新事件则输出累计汇总。可在靶机限定时间和子系统查看日志。

```bash
log show --last 3m --style compact --predicate 'subsystem == "com.x1e.photos-xr"'
```

**实测**　在 26C60 上，原路径成功发布了零平面收据，却未触发图库匹配。只调整通知顺序后网格仍空白。增加匹配触发后，在有月、年代表图的临时图库中，屏幕共享可见所有照片、月和年的缩略图。转换测试通过，实机 TRACE 可见 `ca-linear` → `publish-linear` → `match1` → `set-ok` → `gallery-pass`。TRACE 回归与正式版回归各完成 3 次冷启动和 30 次图库往返。

**推断边界**　结果支持缺少图层匹配触发是此次空白的原因。未证实 WindowServer 拒绝导入。实体屏表现和 HDR 色准仍需单独确认。

实机请比较默认版和启用版的 Color LCD 启动、缩略图、反复切换侧栏、单张查看、编辑与返回、同一窗口关闭再开启完整 HDR 及点击响应。保持同一内核、缩放、亮度和偏好。独立的 `layer_formats.m` 进程不具备照片的身份，不能单独验证本路径。性能和像素回归按[基准规范](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/main/docs/zh-CN/benchmarks.md)测量。
