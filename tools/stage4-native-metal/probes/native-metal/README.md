# Native Metal compatibility checks

These checks target the Yoga v59 ABI. The source preparation script applies the Native Metal compatibility patch on top of the original pinned checkout and the v59 patch. Use a fresh build directory or back up local changes before running the documented source refresh. Rebuild Rust as well as the bundle because the kernel and compiler must agree on the scanout flag and shared imports.

## Sources and scope

The compiler and command emission changes are adapted from [UniXNU/NativeMetal #81](https://github.com/UniXNU/NativeMetal/pull/81), merged at [db624fa](https://github.com/UniXNU/NativeMetal/commit/db624fa171b0a414a6fd400b20a479749941d123).

- Preserve full Metal library function names and clamp dynamic Tier-2 resource indices to the null slot. Restore graphics bindless descriptors when an IB continues in a fresh segment. Keep the existing X1E turbo mode gate when selecting A740 feedback ordering.
- Widen runtime FP16 division and reciprocal chains on pre-A8xx targets that flush subnormals to zero. Constant-divisor folds stay in FP16. Change the AIR cache revision so old compiler results cannot mask the fix.
- Include indirect argument buffer support and single-view VFX lowering. The pinned heap allocator already selects tiled or linear storage for compute-only textures. It has no compute-only UBWC path to disable.
- Adapt the event ordering and pipeline cache work from [ade6b0b](https://github.com/UniXNU/NativeMetal/commit/ade6b0b5820aabe697ad81b0746578d591b462ae). Retain the Yoga cache capacities, the callback executor policy and the existing submission/wait split. The local changes also defer allocation of infrequently used command-buffer arrays and share successful same-buffer surface fence waits between the callback and completion workers.

See [LICENSE.NativeMetal](../../LICENSE.NativeMetal) for the upstream backport terms. The bundle carries the same notice in its Resources directory.

## Threadgroup layouts and blit readback

The frontend keeps the fixed stride for layouts that fit. For multi-slot kernels that exceed the 4 KiB stride or waste too much space on padding, it specializes a pipeline for the active lengths in declaration order. The total allocation still has a 32 KiB limit. The layout is included in the specialization key. The compiler and frontend share a scoped request only during synchronous compilation.

On the A740 path, a segment with a blit now publishes resolve and UCHE writes before its fence. The packet probe checks both fast-sync settings, a split after the copy, a preceding barrier and an A750 control.

## Running

After a normal bundle build, run these commands from the repository root on the Apple Silicon builder. If the repository is on another machine, copy the complete tools/stage4-native-metal directory first so the sibling probes and header are present.

```sh
cd tools/stage4-native-metal/probes/native-metal
bash run.sh "$HOME/x1e-native-metal"
```

The test script links against the actual arm64e AIR and PM4 objects in the build directory. It exercises synthetic VFX modules, 365- and 1024-byte names, Tier-2 descriptor bounds, runtime and constant FP16 division, a null texture descriptor and graphics descriptor restoration across an IB split. The fence and pipeline-cache host tests run under AddressSanitizer and UndefinedBehaviorSanitizer with both the default and opt-out settings.

The host checks above do not submit GPU work. To exercise Metal, compile and run the separate probe on the target machine with the updated bundle loaded. From the same directory, run the following commands.

```sh
work=$(mktemp -d)
xcrun clang++ -O2 -std=c++17 -fobjc-arc ../threadgroup_memory.mm -framework Metal -framework Foundation -o "$work/tg"
"$work/tg"
```

The probe validates six dispatches, including swapped allocation lengths, the 32 KiB boundary and a return to the ordinary layout.

Run the separate pixel regression and performance suite on the target machine. Rebuild with `X1E_PHOTOS_XR=1` for the optional Photos compatibility configuration.

For isolated comparisons, each switch is read by a newly launched process. Set `X1E_FENCE_COALESCE=0` to wait separately on the same GPU fence, `X1E_PSO_LRU=0` for whole-cache eviction, `X1E_EVENT_ORDER=0` for the previous event behavior, or `NM_AIR_NO_WIDEN_F16_DIV=1` for native FP16 division. The last option uses a different compiler cache revision.
