#!/usr/bin/env python3
"""Idempotent patcher for G4e Sidecar private UBWC 4.0 scanout in NativeMetal."""
import pathlib
import sys

ROOT = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path.home() / "x1e-native-metal" / "src"

def patch_file(rel: str, replacements: list[tuple[str, str]]) -> None:
    p = ROOT / rel
    txt = p.read_text()
    changed = False
    for old, new in replacements:
        if new in txt:
            continue
        if old not in txt:
            raise RuntimeError(f"{rel}: anchor not found:\n{old[:200]}")
        txt = txt.replace(old, new, 1)
        changed = True
    if changed:
        p.write_text(txt)
        print(f"PATCHED: {rel}")
    else:
        print(f"ALREADY: {rel}")

# 1. rust/backend-xnu-adreno/src/abi.rs
abi_rs = ROOT / "rust/backend-xnu-adreno/src/abi.rs"
abi_txt = abi_rs.read_text()
if "pub const IMPORT_UNCACHED_PROBE: u32 = 256;\n}" in abi_txt:
    params_anchor = (
        "    pub const IMPORT_UNCACHED_PROBE: u32 = 256;\n}",
        "    pub const IMPORT_UNCACHED_PROBE: u32 = 256;\n    // X1E extension (1u << 10), avoiding upstream 128/256\n    pub const SCANOUT_UBWC: u32 = 1024;\n}",
    )
else:
    params_anchor = (
        "    pub const SUBMIT_MANIFEST_FLEX: u32 = 64;\n}",
        "    pub const SUBMIT_MANIFEST_FLEX: u32 = 64;\n    // X1E extension (1u << 10), avoiding upstream 128/256\n    pub const SCANOUT_UBWC: u32 = 1024;\n}",
    )

patch_file("rust/backend-xnu-adreno/src/abi.rs", [
    (
        "    pub const SUBMIT_MANIFEST_FLEX: u32 = 21;\n}",
        "    pub const SUBMIT_MANIFEST_FLEX: u32 = 21;\n    pub const BIND_SCANOUT_UBWC: u32 = 22;\n}",
    ),
    params_anchor,
    (
        "    pub const FLAG_PREEMPTION: u32 = 1 << 2;\n}",
        "    pub const FLAG_PREEMPTION: u32 = 1 << 2;\n    pub const FLAG_SCANOUT_UBWC: u32 = 1 << 3;\n}",
    ),
    (
        "#[repr(C)]\n#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]\npub struct NativeAdrenoAbiSurfaceGenQuery {",
        """#[repr(C)]
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct NativeAdrenoAbiBindScanoutUbwc {
    pub iosurface_id: u32,
    pub width: u32,
    pub height: u32,
    pub pixel_offset: u32,
    pub pixel_stride: u32,
    pub meta_stride: u32,
    pub format: u32,
    pub flags: u32,
    pub bo_handle: u64,
}

const _: () = {
    assert!(size_of::<NativeAdrenoAbiBindScanoutUbwc>() == 40);
};

#[repr(C)]
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct NativeAdrenoAbiSurfaceGenQuery {""",
    ),
    (
        "unsafe impl AbiWirePod for NativeAdrenoAbiSurfaceGenQuery {}",
        "unsafe impl AbiWirePod for NativeAdrenoAbiBindScanoutUbwc {}\nunsafe impl AbiWirePod for NativeAdrenoAbiSurfaceGenQuery {}",
    ),
])

# 2. rust/backend-xnu-adreno/src/lib.rs
patch_file("rust/backend-xnu-adreno/src/lib.rs", [
    (
        "    NativeAdrenoAbiSubmitManifest, NativeAdrenoAbiSubmitManifestFlexHdr, NativeAdrenoAbiSubmitReply,",
        "    NativeAdrenoAbiBindScanoutUbwc, NativeAdrenoAbiSubmitManifest, NativeAdrenoAbiSubmitManifestFlexHdr,\n    NativeAdrenoAbiSubmitReply,",
    ),
    (
        """    pub fn peek_status_page_retired(ptr: usize) -> Option<(u32, u32, u32, u32)> {""",
        """    /// Lock-free check of `FLAG_SCANOUT_UBWC` from the RO shared status page.
    pub fn peek_status_page_scanout_ubwc(ptr: usize) -> bool {
        if ptr == 0 {
            return false;
        }
        let Some(s) = Self::read_shared_status_raw(ptr as *const NativeAdrenoSharedStatus) else {
            return false;
        };
        (s.flags & status_page::FLAG_POISONED) == 0
            && (s.flags & status_page::FLAG_SCANOUT_UBWC) != 0
    }

    pub fn scanout_ubwc_enabled(&self) -> bool {
        if (self.params.flags & params_flags::SCANOUT_UBWC) == 0 {
            return false;
        }
        self.status_page
            .map(|p| Self::peek_status_page_scanout_ubwc(p.0 as usize))
            .unwrap_or(false)
    }

    pub fn bind_scanout_ubwc(
        &mut self,
        token: Option<NmResourceToken>,
        iosurface_id: u32,
        width: u32,
        height: u32,
        pixel_offset: u32,
        pixel_stride: u32,
        meta_stride: u32,
    ) -> Result<(), XnuAdrenoError> {
        if (self.params.flags & params_flags::SCANOUT_UBWC) == 0 {
            return Err(XnuAdrenoError::UnsupportedMethod(method::BIND_SCANOUT_UBWC));
        }
        if iosurface_id == 0 {
            return Err(XnuAdrenoError::InvalidArgument("iosurface_id must be nonzero"));
        }
        let bo_handle = match token {
            Some(tok) => {
                let bo = self.bos.get(&tok.id).ok_or(XnuAdrenoError::InvalidBoHandle)?;
                if bo.is_imported || bo.handle == 0 {
                    return Err(XnuAdrenoError::InvalidBoHandle);
                }
                bo.handle
            }
            None => 0u64,
        };
        let req = NativeAdrenoAbiBindScanoutUbwc {
            iosurface_id,
            width,
            height,
            pixel_offset,
            pixel_stride,
            meta_stride,
            format: 0,
            flags: 0,
            bo_handle,
        };
        self.transport
            .call_tunnel(method::BIND_SCANOUT_UBWC, as_bytes(&req), &mut [])?;
        Ok(())
    }

    pub fn peek_status_page_retired(ptr: usize) -> Option<(u32, u32, u32, u32)> {""",
    ),
])

# 3. rust/native-metal-v2-ffi/src/lib.rs
patch_file("rust/native-metal-v2-ffi/src/lib.rs", [
    (
        """#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_reset_ubwc_flags(""",
        """#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_scanout_ubwc_enabled(dev: *mut NmV2Device) -> u32 {
    if dev.is_null() {
        return 0;
    }
    #[cfg(all(target_os = "macos", not(test), not(feature = "host-mock")))]
    {
        let dev_ref = unsafe { &*dev };
        if let Some(ptr) = dev_ref.status_page_ptr {
            return if XnuAdrenoBackend::<ActiveTransport>::peek_status_page_scanout_ubwc(ptr) {
                1
            } else {
                0
            };
        }
    }
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_bind_scanout_ubwc(
    dev: *mut NmV2Device,
    token_id: u64,
    token_gen: u32,
    token_kind: u16,
    token_flags: u16,
    iosurface_id: u32,
    width: u32,
    height: u32,
    pixel_offset: u32,
    pixel_stride: u32,
    meta_stride: u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || iosurface_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let dev_ref = unsafe { &*dev };
        let mut g = match dev_ref.inner.lock() {
            Ok(g) => g,
            Err(_) => return NM_V2_ERR_BACKEND,
        };
        let tok_opt = if token_id == 0 {
            None
        } else {
            let tok = NmResourceToken {
                id: token_id,
                generation: token_gen,
                kind: token_kind,
                flags: token_flags,
            };
            let Ok(_) = g.registry.get_live(tok) else {
                g.last_error = format!("bind_scanout_ubwc: unknown token {}", token_id);
                return NM_V2_ERR_INVALID_ARG;
            };
            Some(g.root_bo_token(tok))
        };
        match g.backend.bind_scanout_ubwc(
            tok_opt,
            iosurface_id,
            width,
            height,
            pixel_offset,
            pixel_stride,
            meta_stride,
        ) {
            Ok(()) => NM_V2_OK,
            Err(e) => {
                g.last_error = format!("bind_scanout_ubwc(sid={}) failed: {:?}", iosurface_id, e);
                NM_V2_ERR_BACKEND
            }
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_reset_ubwc_flags(""",
    ),
])

# 4. objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h
patch_file("objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h", [
    (
        "uint16_t nm_v2_map_mtl_pixel_format(uint64_t mtl_fmt);",
        """uint16_t nm_v2_map_mtl_pixel_format(uint64_t mtl_fmt);
uint32_t nm_v2_device_scanout_ubwc_enabled(NmV2Device *dev);
int32_t nm_v2_resource_bind_scanout_ubwc(NmV2Device *dev,
                                         uint64_t token_id, uint32_t token_gen,
                                         uint16_t token_kind, uint16_t token_flags,
                                         uint32_t iosurface_id,
                                         uint32_t width, uint32_t height,
                                         uint32_t pixel_offset, uint32_t pixel_stride,
                                         uint32_t meta_stride);""",
    ),
])

# 5. objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm
patch_file("objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm", [
    (
        "@interface NMV2IoSurfaceRoot : NSObject {",
        """// G4e: Sidecar GPU-owned UBWC 4.0 root BO bound to a WindowServer 2944x1840 BGRA IOSurfaceID.
@interface NMV2ScanoutUbwcRoot : NSObject {
@public
    NMV2BackendBox *_backendBox;
    NmV2ResourceInfo _res;
    uint32_t _iosurfaceId;
    uint32_t _width;
    uint32_t _height;
    uint32_t _pixelOffset;
    uint32_t _pixelStride;
    uint32_t _metaStride;
    uint64_t _totalBytes;
    std::atomic<uint32_t> _refCount;
    uint64_t _lastUsedSeq;
    BOOL _bound;
}
@end

@implementation NMV2ScanoutUbwcRoot
- (void)dealloc {
    NmV2Device *dev = _backendBox ? _backendBox->_dev : nullptr;
    if (dev && _bound && _iosurfaceId != 0) {
        (void)nm_v2_resource_bind_scanout_ubwc(dev, 0ULL, 0u, 0u, 0u, _iosurfaceId,
                                               _width, _height, _pixelOffset, _pixelStride, _metaStride);
        _bound = NO;
    }
    if (dev && _res.token_id != 0) {
        nm_v2_resource_destroy(dev, _res.token_id, _res.token_generation,
                               _res.token_kind, _res.token_flags);
        _res.token_id = 0;
    }
}
@end

@interface NMV2IoSurfaceRoot : NSObject {""",
    ),
    (
        "    NSMutableArray<NMV2IoSurfaceRoot *> *_idleIoSurfaceLru;",
        "    NSMutableArray<NMV2IoSurfaceRoot *> *_idleIoSurfaceLru;\n    NMV2Lock _scanoutUbwcLock;\n    NSMutableArray<NMV2ScanoutUbwcRoot *> *_scanoutUbwcRoots;\n    uint64_t _scanoutUbwcSeq;",
    ),
    (
        "    _idleIoSurfaceLru = [[NSMutableArray alloc] init];",
        "    _idleIoSurfaceLru = [[NSMutableArray alloc] init];\n    _scanoutUbwcRoots = [[NSMutableArray alloc] init];\n    _scanoutUbwcSeq = 0ULL;",
    ),
    (
        "    _idleIoSurfaceLru = nil;",
        "    _idleIoSurfaceLru = nil;\n    _scanoutUbwcRoots = nil;",
    ),
    (
        "    NMV2IoSurfaceRoot *_iosurfaceRoot; // Live refcounted direct IOSurface root BO holder",
        "    NMV2IoSurfaceRoot *_iosurfaceRoot; // Live refcounted direct IOSurface root BO holder\n    NMV2ScanoutUbwcRoot *_scanoutUbwcRoot; // G4e: Sidecar GPU-owned UBWC 4.0 root BO",
    ),
    (
        "    if (_iosurfaceRoot) {\n        NMV2DeviceState *st = nm_v2_state(_device);\n        if (st) {\n            [st _releaseIoSurfaceRoot:_iosurfaceRoot];\n        }\n        _iosurfaceRoot = nil;\n    }",
        """    if (_scanoutUbwcRoot) {
        _scanoutUbwcRoot->_refCount.fetch_sub(1u, std::memory_order_acq_rel);
        _scanoutUbwcRoot = nil;
    }
    if (_iosurfaceRoot) {
        NMV2DeviceState *st = nm_v2_state(_device);
        if (st) {
            [st _releaseIoSurfaceRoot:_iosurfaceRoot];
        }
        _iosurfaceRoot = nil;
    }""",
    ),
    (
        "    // ========================================================================\n    // FAST PATH: 100% Zero-Copy Direct Import (completely untouched when all",
        """    // ========================================================================
    // G4e SIDECAR UBWC 4.0 SCANOUT PATH (WindowServer 2944x1840 BGRA main framebuffers)
    // ========================================================================
    {
        static BOOL sDisableScanoutUbwc = NO;
        static dispatch_once_t sDisableScanoutUbwcOnce;
        dispatch_once(&sDisableScanoutUbwcOnce, ^{
            const char *e1 = getenv("NATIVE_METAL_DISABLE_UBWC");
            const char *e2 = getenv("NATIVE_METAL_DISABLE_SCANOUT_UBWC");
            sDisableScanoutUbwc = (e1 && e1[0] == '1') || (e2 && e2[0] == '1');
        });
        if (!sDisableScanoutUbwc && nm_v2_is_window_server_proc() &&
            !p0NeedsShadow && !p1NeedsShadow &&
            surfId != 0u && plane == 0u && planeCount <= 1u && !bindBiPlanarYCbCr &&
            desc.width == 2944u && desc.height == 1840u &&
            IOSurfaceGetWidth(iosurface) == 2944u && IOSurfaceGetHeight(iosurface) == 1840u &&
            surfFourCC == 0x42475241u /* 'BGRA' */ &&
            (fmt == NM_FMT_BGRA8_UNORM || fmt == NM_FMT_BGRA8_UNORM_SRGB)) {
            const BOOL kernelUbwcOn = (nm_v2_device_scanout_ubwc_enabled(st->_dev) != 0u);
            NMV2ScanoutUbwcRoot *sidecarRoot = nil;
            NSMutableArray<NMV2ScanoutUbwcRoot *> *evictList = nil;
            if (!kernelUbwcOn) {
                NMV2_LOCK_RAW(st->_scanoutUbwcLock) {
                    if (st->_scanoutUbwcRoots.count > 0) {
                        for (NSInteger i = (NSInteger)st->_scanoutUbwcRoots.count - 1; i >= 0; --i) {
                            NMV2ScanoutUbwcRoot *r = st->_scanoutUbwcRoots[(NSUInteger)i];
                            if (r->_refCount.load(std::memory_order_acquire) == 0u) {
                                if (!evictList) evictList = [[NSMutableArray alloc] init];
                                [evictList addObject:r];
                                [st->_scanoutUbwcRoots removeObjectAtIndex:(NSUInteger)i];
                            }
                        }
                    }
                }
                evictList = nil; // ARC releases outside lock
            } else {
                NMV2_LOCK_RAW(st->_scanoutUbwcLock) {
                    for (NMV2ScanoutUbwcRoot *r in st->_scanoutUbwcRoots) {
                        if (r->_iosurfaceId == surfId) {
                            r->_refCount.fetch_add(1u, std::memory_order_acq_rel);
                            r->_lastUsedSeq = ++st->_scanoutUbwcSeq;
                            sidecarRoot = r;
                            break;
                        }
                    }
                }
                const BOOL canAllocSidecar = (sidecarRoot == nil) &&
                    !nm_v2_is_strict_ro_texture_usage(desc.usage) &&
                    (desc.usage == MTLTextureUsageUnknown || (desc.usage & MTLTextureUsageRenderTarget) != 0);
                if (canAllocSidecar) {
                    NmA740Ubwc4Layout ubwc{};
                    if (nm_a740_compute_ubwc4_layout(2944u, 1840u, NM_FMT_BGRA8_UNORM, 1u, 1u, 1u, &ubwc) == NM_EMIT_OK &&
                        ubwc.total_bo_bytes == 21757952ULL &&
                        ubwc.pixel_offset == 0x16000ULL &&
                        ubwc.pixel_pitch == 0x2E00u &&
                        ubwc.flag_pitch == 0xC0u) {
                        NmV2ResourceInfo rootInfo{};
                        int32_t arc = nm_v2_resource_alloc_with_layout(
                            st->_dev, NM_RES_TEXTURE_2D, ubwc.total_bo_bytes, 4096u,
                            NM_FMT_BGRA8_UNORM, NM_LAYOUT_UBWC_4, 2944u, 1840u, ubwc.pixel_pitch, 0ULL, &rootInfo);
                        if (arc != NM_V2_OK) {
                            [st _reclaimGpuMemoryForAllocFailure];
                            rootInfo = NmV2ResourceInfo{};
                            arc = nm_v2_resource_alloc_with_layout(
                                st->_dev, NM_RES_TEXTURE_2D, ubwc.total_bo_bytes, 4096u,
                                NM_FMT_BGRA8_UNORM, NM_LAYOUT_UBWC_4, 2944u, 1840u, ubwc.pixel_pitch, 0ULL, &rootInfo);
                        }
                        if (arc == NM_V2_OK && rootInfo.token_id != 0) {
                            const int32_t brc = nm_v2_resource_bind_scanout_ubwc(
                                st->_dev, rootInfo.token_id, rootInfo.token_generation,
                                rootInfo.token_kind, rootInfo.token_flags,
                                surfId, 2944u, 1840u,
                                (uint32_t)ubwc.pixel_offset, ubwc.pixel_pitch, ubwc.flag_pitch);
                            if (brc == NM_V2_OK) {
                                NMV2ScanoutUbwcRoot *nr = [[NMV2ScanoutUbwcRoot alloc] init];
                                nr->_backendBox = st->_backendBox;
                                nr->_res = rootInfo;
                                nr->_iosurfaceId = surfId;
                                nr->_width = 2944u;
                                nr->_height = 1840u;
                                nr->_pixelOffset = (uint32_t)ubwc.pixel_offset;
                                nr->_pixelStride = ubwc.pixel_pitch;
                                nr->_metaStride = ubwc.flag_pitch;
                                nr->_totalBytes = ubwc.total_bo_bytes;
                                nr->_refCount.store(1u, std::memory_order_release);
                                nr->_bound = YES;
                                NMV2_LOCK_RAW(st->_scanoutUbwcLock) {
                                    // Re-check in case another thread raced on the same surfId
                                    for (NMV2ScanoutUbwcRoot *ex in st->_scanoutUbwcRoots) {
                                        if (ex->_iosurfaceId == surfId) {
                                            ex->_refCount.fetch_add(1u, std::memory_order_acq_rel);
                                            ex->_lastUsedSeq = ++st->_scanoutUbwcSeq;
                                            sidecarRoot = ex;
                                            break;
                                        }
                                    }
                                    if (!sidecarRoot) {
                                        nr->_lastUsedSeq = ++st->_scanoutUbwcSeq;
                                        [st->_scanoutUbwcRoots addObject:nr];
                                        sidecarRoot = nr;
                                        while (st->_scanoutUbwcRoots.count > 8u) {
                                            NSInteger victim = -1;
                                            uint64_t oldest = UINT64_MAX;
                                            for (NSUInteger i = 0; i < st->_scanoutUbwcRoots.count; ++i) {
                                                NMV2ScanoutUbwcRoot *c = st->_scanoutUbwcRoots[i];
                                                if (c != sidecarRoot &&
                                                    c->_refCount.load(std::memory_order_acquire) == 0u &&
                                                    c->_lastUsedSeq < oldest) {
                                                    oldest = c->_lastUsedSeq;
                                                    victim = (NSInteger)i;
                                                }
                                            }
                                            if (victim < 0) break;
                                            if (!evictList) evictList = [[NSMutableArray alloc] init];
                                            [evictList addObject:st->_scanoutUbwcRoots[(NSUInteger)victim]];
                                            [st->_scanoutUbwcRoots removeObjectAtIndex:(NSUInteger)victim];
                                        }
                                    }
                                }
                                if (sidecarRoot != nr) {
                                    // Lost race: release nr outside lock (without unbinding surfId!)
                                    nr->_bound = NO;
                                    nr = nil;
                                }
                                evictList = nil;
                            } else {
                                nm_v2_resource_destroy(st->_dev, rootInfo.token_id, rootInfo.token_generation,
                                                       rootInfo.token_kind, rootInfo.token_flags);
                            }
                        }
                    }
                }
                if (sidecarRoot) {
                    NmV2ResourceInfo viewInfo{};
                    const int32_t vrc = nm_v2_resource_create_view_with_layout(
                        st->_dev, sidecarRoot->_res.token_id, sidecarRoot->_res.token_generation,
                        sidecarRoot->_res.token_kind, sidecarRoot->_res.token_flags,
                        NM_RES_TEXTURE_VIEW, NM_LAYOUT_UBWC_4,
                        0ULL, sidecarRoot->_res.size_bytes,
                        fmt, 2944u, 1840u, sidecarRoot->_pixelStride, &viewInfo);
                    if (vrc == NM_V2_OK && viewInfo.token_id != 0) {
                        NMV2Texture *tex = [[NMV2Texture alloc] init];
                        tex->_device = (id<MTLDevice>)self;
                        tex->_backendBox = st->_backendBox;
                        tex->_res = viewInfo;
                        tex->_scanoutUbwcRoot = sidecarRoot;
                        tex->_desc = [desc copy];
                        CFRetain(iosurface);
                        tex->_iosurface = iosurface;
                        tex->_iosurfacePlane = plane;
                        tex->_bytesPerRow = sidecarRoot->_pixelStride;
                        tex->_bytesPerImage = (NSUInteger)sidecarRoot->_res.size_bytes;
                        tex->_bufferOffset = 0;
                        tex->_nmPixelFormat = fmt;
                        tex->_layout = NM_LAYOUT_UBWC_4;
                        tex->_hwSampleCount = 1u;
                        tex->_gpuReadOnly = NO;
                        nm_v2_init_swizzle_from_channels(desc.swizzle, tex->_swizzle);
                        return tex;
                    }
                    nm_v2_oslog_err("G4e scanout UBWC view failed: sid=%u fmt=%u vrc=%d", surfId, (unsigned)fmt, vrc);
                    sidecarRoot->_refCount.fetch_sub(1u, std::memory_order_acq_rel);
                    sidecarRoot = nil;
                }
            }
        }
    }

    // ========================================================================
    // FAST PATH: 100% Zero-Copy Direct Import (completely untouched when all""",
    ),
])
