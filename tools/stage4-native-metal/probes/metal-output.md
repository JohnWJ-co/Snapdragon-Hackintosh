# Metal output probes · 渲染输出测试 · 算繪輸出測試

## 简体中文

在 macOS 上进入本目录，按下方命令编译。先测主线，再测候选构建，每组启动三个独立进程。

- `layers` 在一个命令缓冲区内从单层切换到两个 32 层的 RGB10A2 目标。SYSMEM 快路径现在会在复用渲染状态时更新最大层号。两个目标的 `bad_voxels` 和 `bad_planes` 都应为零。
- `surface_order` 测量共享表面写入与紧随其后的空通知之间的时序。Metal 允许调度回调早于 GPU 完成，因此默认只报告 `early`。仅在验证补丁的额外顺序保证时传入 `--require-visible`。完成回调中的旧像素和回调乱序始终算失败。
- 驱动在自己的串行回调队列上等前一笔写入，可能延迟后续回调。它不判断回调实际用途。显式呈现、事件、分段提交、自定义回调队列与实时执行器不走该路径。等待失败时记录错误并继续派发，无法保证像素可见。可对单个进程设置 `NATIVE_METAL_SURFACE_CALLBACK=0` 做对照，或设置 `NATIVE_METAL_SURFACE_TRACE=1` 记录等待结果。
- `submission_wait` 让 scheduled handler 等待提交调用方释放信号量，50 ms 超时以避免死锁。内部 `commitAndWaitUntilSubmitted` 现在只等提交，公开的 `waitUntilScheduled` 仍等调度回调结束。测试同时检查回调顺序和完成后的写入。只对修补版加 `--require-submit`，超时次数比绝对计时更有意义。

## 繁體中文

在 macOS 進入本目錄，按下方指令編譯。先測主線，再測候選版本，每組啟動三個獨立的行程。

- `layers` 在同一個命令緩衝區內從單層切換到兩個 32 層的 RGB10A2 目標。SYSMEM 快速路徑現在會在重用算繪狀態時更新最大層號。兩個目標的 `bad_voxels` 和 `bad_planes` 都應為零。
- `surface_order` 量測共用表面寫入與緊接著的空通知之間的時序。Metal 允許排程回呼早於 GPU 完成，因此預設只記錄 `early`。僅在驗證修補程式的額外順序保證時傳入 `--require-visible`。完成回呼中的舊像素與回呼順序錯誤一律視為失敗。
- 驅動程式在自己的序列回呼佇列上等前一筆寫入，可能延遲後續回呼。它不判斷回呼實際用途。明確要求呈現、事件、分段提交、自訂回呼佇列與即時執行器不走這條路徑。等候失敗時記錄錯誤並繼續派發，無法保證像素可見。可對單一行程設定 `NATIVE_METAL_SURFACE_CALLBACK=0` 做對照，或設定 `NATIVE_METAL_SURFACE_TRACE=1` 記錄等候結果。
- `submission_wait` 讓排程回呼等候提交端釋放號誌，50 ms 後逾時以避免死結。內部 `commitAndWaitUntilSubmitted` 現在只等提交，公開的 `waitUntilScheduled` 仍等排程回呼結束。測試也檢查回呼順序和完成後的寫入。僅對修補版加 `--require-submit`，重點是逾時次數。

## English

Build in this directory on macOS. Run each probe in three separate processes on main, then repeat with the candidate.

- `layers` switches from a single layer to two 32-layer RGB10A2 targets in one command buffer. The SYSMEM fast path refreshes the maximum layer index when reusing render state. Both targets should report zero bad voxels and zero bad planes.
- `surface_order` samples an IOSurface after a write followed by an empty notification buffer. Metal permits scheduled handlers to run before GPU completion, so the default test reports early reads as a timing observation. Use `--require-visible` only to check the additional ordering on the patched driver. Stale reads at completion and callback ordering errors always fail.
- Waiting for the preceding write on the driver's serial callback queue may delay later callbacks. The driver cannot infer the handler's intent. Explicit presents, events, split submissions, custom callback queues and real-time executors are excluded. On wait failure the driver logs the error and delivers the callback without a visibility guarantee. Set `NATIVE_METAL_SURFACE_CALLBACK=0` per process for comparison or `NATIVE_METAL_SURFACE_TRACE=1` to log waits.
- `submission_wait` makes a scheduled handler wait for a signal from the submitting thread. A 50 ms timeout breaks the dependency. The internal `commitAndWaitUntilSubmitted` now waits for submission only. Public `waitUntilScheduled` still waits for the scheduled handlers. The probe checks callback order and the completed write. Use `--require-submit` on the patched driver. Timeout counts are more useful here than elapsed time.

```sh
xcrun clang++ -O2 -std=c++17 -fobjc-arc -framework Metal -framework Foundation sysmem_layer_chain.mm -o /tmp/layers
xcrun clang++ -O2 -std=c++17 -fobjc-arc -framework Metal -framework Foundation -framework IOSurface surface_callback_order.mm -o /tmp/surface_order
xcrun clang++ -O2 -std=c++17 -fobjc-arc -framework Metal -framework Foundation submission_wait.mm -o /tmp/submission_wait
for i in 1 2 3; do /tmp/layers; /tmp/surface_order; /tmp/submission_wait; done

# Patched driver only
/tmp/submission_wait --require-submit
/tmp/surface_order --require-visible
NATIVE_METAL_SURFACE_CALLBACK=0 /tmp/surface_order
```
