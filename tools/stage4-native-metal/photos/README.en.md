# Optional XR compatibility for Photos

[简体中文](README.md) · [繁體中文](README.zh-TW.md)

[Issue #5](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/5) reports that Photos exits when setting an extended CAMetalLayer format on the built-in display with Color LCD. This option is off by default. The test platform uses the Yoga 83ED, Adreno X1-85 and kernel build 26C60. On systems with a different kernel and user space, check `sysctl -n kern.osversion` first.

## Build and rollback

Prepare NativeMetal and Mesa using the [installation guide](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/main/docs/en/install.md). Set `MAC_HOST` to your Mac and build from the repository root. Save a separate copy of the working bundle before rebuilding because both configurations use the same output path.

```bash
X1E_PHOTOS_XR=1 tools/stage4-native-metal/build-bundle-on-mac.sh
```

Both `X1E_PHOTOS_XR` and `X1E_PHOTOS_XR_TRACE` default to `0` and take effect only at build time. The command above builds XR with tracing disabled. For diagnostics, prefix it with `X1E_PHOTOS_XR_TRACE=1`. Rebuild without tracing for normal use. The plugin never reads these switches from the runtime environment, preferences or marker files.

The build script patches only the generated Objective-C++ frontend. It stops if the patch no longer matches the pinned v59 inputs. Back up the installed bundle and record its digest before replacing it. Verify the new signature, save your work and restart the graphical session. Confirm that Photos and WindowServer both load the new bundle. To roll back, restore the saved bundle or rebuild and install with `X1E_PHOTOS_XR=0`. Verify the signature again and restart the graphical session.

## Scope

Only system Photos and WindowServer gain the XR capability query. Photos uses FP16 intermediate textures to write formats 552–555. WindowServer can test its own XR textures. External shared XR surfaces are read-only and require matching format, layout, write generation and seed. Surface metadata provides consistency checks without authenticating the sender.

83ED is the test model. Runtime checks cover the kernel build, process identity and X1-85 chip. The synthetic Mac model is not used to identify the board. The renderer can compile Metal shaders before the gallery appears, so the Photos process on that device uses the Tier 2 argument-buffer compilation option across stages. The override excludes OpenCL and other applications. Only a missing Core Image name in a lookup without function constants can trigger an exact-name fallback in the original library.

### Two ways to store format 554

- **Zero-plane Core Animation surfaces.** [Import checks](Policy.hpp) require a QuartzCore call in Photos that imports a linear `w30r` IOSurface with `IOSurfaceGetPlaneCount` equal to zero. The texture must be 2D `BGR10_XR` (554), `Managed`, with only `RenderTarget` usage, one sample, one array layer, one mip level and depth one. Dimensions must match the surface. [Layout checks](Receipt.hpp) also verify the surface ID, four bytes per pixel, row stride and allocation size. Textures created internally by the plugin cannot trigger this path.
- **Single-plane surfaces.** [Ticket](Ticket.hpp) governs writes to `&w3r`. If a previous Store is still queued, main and submit threads reject conflicting full-frame reuse immediately. Other threads may wait up to 350 ms. Aborted writes are quarantined before reservations are released. The zero-plane path has no such ticket.

Eligibility belongs to the imported texture. Every writer in the merged batch must qualify as a Core Animation import. A mixed batch or CPU write cannot trigger a layer change. For linear 554 writes at the end of a command buffer, [synchronous writeback](frontend.patch) requires write-only access to the FP16 shadow and no direct access tokens. On success, the plugin waits for the GPU fence, writes back and publishes a linear receipt before sending Scheduled notifications. Only a verified receipt with the current write’s seed can trigger a [gallery scan](Gallery.hpp) after reservations are released. The same layer checks apply to both paths. WindowServer retains read-only access.

On little-endian ARM64, [NEON conversion](Packing.hpp) unpacks and packs eligible linear surfaces in groups of eight pixels. Unpacking supports odd row addresses. Packing requires an even source row address. Scalar conversion handles all tails and odd-addressed packing inputs. Eligible single-plane 554 client stores still use NEON packing. Each XR intermediate surface is capped at 128 MiB. Each command buffer can retain at most 128 MiB of XR copy staging in total.

### Layers and HDR

On the main thread, the plugin looks for a unique visible 554 layer in a window on the built-in display with the same device and drawable size. The layer must be opaque, use Display P3 and have `framebufferOnly` enabled with no existing EDR request. A match switches the layer to `RGBA16Float` and disables `framebufferOnly`. Rebinding requires the same window. A visible previous layer or an ambiguous match prevents the switch. Turning Full HDR off withdraws the plugin’s EDR request. Turning it back on triggers another check of the window, display and layer uniqueness. The plugin does not write preferences or change the display color profile.

Closing the window clears the gallery state. After resizing, the original layer can confirm its new dimensions or a new validated store can trigger matching. Periodic checks still verify foreground state, display, visibility and preferences. An unchanged layer that already owns the request skips the full layer-tree scan.

When returning to the library from the sidebar, a window update or a matching FP16 draw can trigger an earlier check. Only the main thread can revalidate layer ownership and restore EDR. Duplicate notifications coalesce and stale callbacks expire. If the previous layer has detached, the plugin tries a same-size replacement early and keeps the original timed retries.

## Validation

Run `bash tools/stage4-native-metal/photos/test.sh` from the repository root on an Apple Silicon Mac with the macOS 27 SDK. No plugin installation is required. ASan and UBSan tests cover concurrent first queries, cancelled writes, layer replacement, both IOSurface receipt types, zero-plane import eligibility and pixel conversion. The 554 unpack tests compare output byte for byte against the scalar reference across all 1024 code values, varying alignment, row padding, tails and a 2400×1398 surface.

TRACE counts events per process and logs each reason at most once per second. When the observed gallery window closes or Photos quits normally, it logs cumulative totals if new events occurred. On the target, limit the query to the relevant interval and subsystem.

```bash
log show --last 3m --style compact --predicate 'subsystem == "com.x1e.photos-xr"'
```

**Measured on 26C60.** The original path published zero-plane receipts without triggering a gallery scan. Changing notification order alone left the grid blank. Triggering the scan restored thumbnails over Screen Sharing in All Photos, Months and Years in a temporary library with representative monthly and yearly assets. Conversion tests passed. The device trace shows `ca-linear` → `publish-linear` → `match1` → `set-ok` → `gallery-pass`. The trace build and release build each passed three cold starts and 30 round trips between Library and Collections.

**Interpretation.** The evidence points to the missing gallery scan as the cause of this blank grid. A rejected WindowServer import remains unproven. The physical panel and HDR color accuracy require separate confirmation.

On the target, compare default and opt-in builds for Color LCD launch, thumbnails, repeated sidebar navigation, individual photos, editing and returning, toggling Full HDR off and back on in one window, and click response. Keep kernel, scaling, brightness and preferences fixed. The standalone `layer_formats.m` process does not have the Photos identity, so it cannot validate this path on its own. Follow the [benchmark protocol](https://github.com/sqlsec/Snapdragon-Hackintosh/blob/main/docs/en/benchmarks.md) for performance and pixel regression.
