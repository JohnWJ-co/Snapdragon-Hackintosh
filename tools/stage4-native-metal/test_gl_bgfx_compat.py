#!/usr/bin/env python3
"""Host ASan+UBSan regression test for AppleMetalOpenGLRenderer / bgfx 5 root-cause fixes.

Verifies on an isolated staging directory (never mutating the upstream NativeMetal tree):
  1. MTLPixelFormatRGBX* TPL1 alpha=1 swizzle + writeMask &= 0x7 + DST_ALPHA blend remapping.
  2. Dynamic setColor/Depth/StencilResolveTexture:[yInvert:] + deferred parallel encoder ordering
     under both single-sample-lowered and true 4x HW MSAA modes.
  3. setDepthStencilWriteDisabled: / setSampleMask: / setSampleCoverage: + VFD dirty guard +
     PM4 RB_BLEND_CNTL.SAMPLE_MASK emission via NM_EXT2_FLAG_HAS_SAMPLE_MASK (zero ABI growth).
  4. MTLCompileOptions.additionalCompilerArguments (NSString & NSArray) + uint8_t sourceLanguage ABI.
  5. NMV2Texture -swizzleKey packing + same-block UBWC/TILE6_3/Linear swizzled views.
  6. X1E_PHOTOS_XR=1 photos/frontend.patch applies with 0 fuzz on the generated translation unit.
"""

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def find_native_metal_src() -> Path:
    env_src = os.environ.get("X1E_NATIVE_METAL_SRC")
    if env_src:
        p = Path(env_src).expanduser().resolve()
        if p.is_dir():
            return p
    default = Path.home() / "x1e-native-metal" / "src"
    if default.is_dir():
        return default
    raise SystemExit("NativeMetal source tree not found; set X1E_NATIVE_METAL_SRC")


def find_cargo() -> str:
    for cand in (
        shutil.which("cargo"),
        str(Path.home() / ".rustup/toolchains/nightly-aarch64-apple-darwin/bin/cargo"),
        str(Path.home() / ".cargo/bin/cargo"),
        "/opt/homebrew/bin/cargo",
    ):
        if cand and Path(cand).is_file():
            return cand
    raise SystemExit("cargo not found in PATH or ~/.rustup")


def check_prepared_sources(frontend_mm: Path, pm4_dir: Path) -> None:
    fe = frontend_mm.read_text(encoding="utf-8")
    assert "nm_v2_effective_hw_swizzle(_desc.pixelFormat, _swizzle, hwSwiz)" in fe
    assert "ms.color_write_mask &= 0x7u;" in fe
    assert "if (factor == NM_BLEND_DST_ALPHA) return NM_BLEND_ONE;" in fe
    assert "((NSUInteger (*)(id, SEL))objc_msgSend)(options, srcLangSel)" not in fe
    assert fe.count("((uint8_t (*)(id, SEL))objc_msgSend)(options, srcLangSel)") == 3
    assert "nm_v2_append_additional_compiler_args(options, args);" in fe
    assert "NM_V2_RP_EXT2_HAS_SAMPLE_MASK" in fe
    assert "_hasDeferredDynamicResolve" in fe
    assert "nm_v2_ubwc_formats_compatible(parentFmt, viewFmt)" in fe

    sysmem = (pm4_dir / "sysmem_3d.cpp").read_text(encoding="utf-8")
    assert "NM_EXT2_FLAG_HAS_SAMPLE_MASK" in sysmem
    assert ".sample_mask = hw_sample_mask," in sysmem

    # Verify photos/frontend.patch applies cleanly with zero fuzz.
    patch_file = ROOT / "photos" / "frontend.patch"
    subprocess.run(
        ["git", "apply", "--check", str(patch_file)],
        cwd=frontend_mm.parent,
        check=True,
    )
    print("  [PASS] 01_prepared_sources_and_photos_frontend_patch_0_fuzz")


def run_pm4_sample_mask_asan_test(tmp: Path, src: Path, pm4_dir: Path, sdk: str) -> list[str]:
    schema_inc = src / "schema/include"
    pm4_inc = src / "cpp/pm4-a740/include"
    pm4_base = src / "cpp/pm4-a740/src"
    mesa_inc = src / "cpp/pm4-a740/third_party/mesa-registers"
    mesa_gen = mesa_inc / "generated"

    pm4_objs: list[str] = []
    for fname in (
        "descriptors_a740.cpp",
        "emitter.cpp",
        "gmem_a740.cpp",
        "ib_writer.cpp",
        "sysmem_3d.cpp",
        "ubwc_a740.cpp",
    ):
        unit = pm4_dir / fname if (pm4_dir / fname).is_file() else pm4_base / fname
        obj = tmp / f"pm4_{fname[:-4]}.o"
        subprocess.run(
            [
                "xcrun",
                "clang++",
                "-std=c++20",
                "-O1",
                "-g",
                "-Wno-unused-variable",
                "-fsanitize=address,undefined",
                "-fno-sanitize-recover=all",
                "-fno-omit-frame-pointer",
                "-isysroot",
                sdk,
                "-cxx-isystem",
                f"{sdk}/usr/include/c++/v1",
                f"-I{schema_inc}",
                f"-I{pm4_inc}",
                f"-I{mesa_inc}",
                f"-I{mesa_gen}",
                f"-I{pm4_base}",
                "-c",
                str(unit),
                "-o",
                str(obj),
            ],
            check=True,
        )
        pm4_objs.append(str(obj))

    test_cpp = tmp / "test_pm4_sample_mask.cpp"
    test_cpp.write_text(
        r"""// SPDX-License-Identifier: MIT
#include "native_metal/command_batch.h"
#include "pm4_a740/pm4_a740_cabi.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#ifndef NM_EXT2_FLAG_HAS_SAMPLE_MASK
#define NM_EXT2_FLAG_HAS_SAMPLE_MASK (1u << 12)
#endif

static std::vector<std::pair<uint32_t, uint32_t>> scan_reg_writes(
    const std::vector<uint32_t> &words, const NmIbSegmentDesc &seg) {
    constexpr uint32_t kCpContextRegBunch = 0x5Cu;
    std::vector<std::pair<uint32_t, uint32_t>> out;
    const uint32_t end = seg.word_offset + seg.word_count;
    uint32_t i = seg.word_offset;
    while (i < end) {
        const uint32_t hdr = words[i];
        const uint32_t ptype = hdr >> 28u;
        if (ptype == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            const uint32_t base = (hdr >> 8u) & 0x3FFFFu;
            assert(i + 1u + cnt <= end);
            for (uint32_t k = 0u; k < cnt; ++k) {
                out.emplace_back(base + k, words[i + 1u + k]);
            }
            i += 1u + cnt;
        } else if (ptype == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            assert(i + 1u + cnt <= end);
            if (op == kCpContextRegBunch && (cnt % 2u) == 0u) {
                for (uint32_t k = 0u; k < cnt; k += 2u) {
                    out.emplace_back(words[i + 1u + k], words[i + 2u + k]);
                }
            }
            i += 1u + cnt;
        } else {
            assert(false && "unexpected PM4 packet type");
        }
    }
    return out;
}

static std::vector<uint8_t> build_batch_bytes(
    const std::vector<NmResourceDescriptor> &resources,
    const std::vector<NmCommandRecord> &cmds,
    const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(hdr);
    hdr.feature_bits = 1u;
    hdr.backend_kind = NM_BACKEND_XNU_ADRENO;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = 1ULL;
    hdr.batch_id = 1ULL;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.resource_count = static_cast<uint32_t>(resources.size());
    hdr.reloc_count = 0u;
    hdr.fence_count = 0u;

    uint32_t off = sizeof(hdr);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;
    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;
    hdr.relocs_offset = off;
    hdr.relocs_bytes = 0u;
    hdr.fences_offset = off;
    hdr.fences_bytes = 0u;
    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> out(hdr.total_bytes, 0u);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (hdr.commands_bytes > 0u) {
        std::memcpy(out.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
    }
    if (hdr.resources_bytes > 0u) {
        std::memcpy(out.data() + hdr.resources_offset, resources.data(), hdr.resources_bytes);
    }
    if (hdr.payload_bytes > 0u) {
        std::memcpy(out.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);
    }
    return out;
}

int main() {
    static_assert(sizeof(NmRenderPipelineExt2Payload) == 64,
                  "NmRenderPipelineExt2Payload ABI size must remain unchanged");
    constexpr uint32_t kRegRbBlendCntl = 0x8865u;
    auto mk_res = [](uint64_t id, uint16_t kind, uint64_t va, uint64_t sz,
                     uint16_t fmt, uint16_t lay, uint32_t w, uint32_t h, uint32_t stride) {
        NmResourceDescriptor r{};
        r.token.id = id;
        r.token.generation = 1;
        r.token.kind = kind;
        r.gpu_addr.va = va;
        r.gpu_addr.size_bytes = sz;
        r.gpu_addr.align_bytes = 4096u;
        r.gpu_addr.address_space_generation = 1ULL;
        r.width = w;
        r.height = h;
        r.stride_bytes = stride;
        r.pixel_format = fmt;
        r.layout = lay;
        return r;
    };
    auto append_pod = [](std::vector<uint8_t> &buf, const auto &pod) {
        const auto *p = reinterpret_cast<const uint8_t *>(&pod);
        buf.insert(buf.end(), p, p + sizeof(pod));
    };
    auto check_case = [&](uint32_t ext2_flags, uint32_t reserved0, uint16_t expected_mask) {
        std::vector<NmResourceDescriptor> resources = {
            mk_res(1, NM_RES_TEXTURE_2D, 0x10000000ULL, 64u * 64u * 4u,
                   NM_FMT_BGRA8_UNORM, NM_LAYOUT_LINEAR, 64, 64, 256),
            mk_res(2, NM_RES_BUFFER, 0x10100000ULL, 4096u, NM_FMT_NONE, NM_LAYOUT_LINEAR, 4096, 1, 4096),
            mk_res(3, NM_RES_BUFFER, 0x10200000ULL, 4096u, NM_FMT_NONE, NM_LAYOUT_LINEAR, 4096, 1, 4096),
        };
        std::vector<uint8_t> payload;
        std::vector<NmCommandRecord> cmds;

        NmRenderPassBeginPayload rp{};
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.render_width = 64;
        rp.render_height = 64;
        rp.sample_count = 1;
        rp.color_count = 1;
        rp.colors[0].va = resources[0].gpu_addr.va;
        rp.colors[0].size_bytes = resources[0].gpu_addr.size_bytes;
        rp.colors[0].width = 64;
        rp.colors[0].height = 64;
        rp.colors[0].stride_bytes = 256;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1;

        NmCommandRecord begin{};
        begin.opcode = NM_CMD_BEGIN_PASS;
        begin.pass_id = 1;
        begin.payload_offset = static_cast<uint32_t>(payload.size());
        begin.payload_bytes = sizeof(rp);
        begin.inline_args[0] = 1;
        begin.inline_args[1] = NM_RENDER_MODE_SYSMEM;
        begin.resource_start = 0;
        begin.resource_count = 1;
        append_pod(payload, rp);
        cmds.push_back(begin);

        NmRenderPipelinePayload pso{};
        pso.vs_va = resources[1].gpu_addr.va;
        pso.vs_instrlen = 1;
        pso.vs_full_regs = 2;
        pso.fs_va = resources[2].gpu_addr.va;
        pso.fs_instrlen = 1;
        pso.fs_full_regs = 2;
        pso.vpc_stride = 4;
        pso.vs_out_count = 1;
        pso.vfd_vertex_regid = 0xFCu;
        pso.vfd_instance_regid = 0xFCu;
        pso.ps_ij_persp_pixel_regid = 0xFCu;
        pso.ps_output_regid = 0u;
        pso.sample_count = 1;
        pso.color_write_mask = 0xFu;
        pso.mrt0_format = NM_FMT_BGRA8_UNORM;

        NmRenderPipelineMrtExtPayload mrt{};
        mrt.mrt_count = 1;
        mrt.fs_depth_regid = 0xFCu;
        mrt.fs_smask_regid = 0xFCu;
        mrt.mrts[0].pixel_format = NM_FMT_BGRA8_UNORM;
        mrt.mrts[0].color_write_mask = 0xFu;
        mrt.mrts[0].ps_output_regid = 0u;

        NmRenderPipelineLinkageExtPayload link{};
        link.layer_loc = 255u;
        link.viewport_loc = 255u;
        link.primid_loc = 255u;
        link.viewid_loc = 255u;
        link.fs_face_regid = 0xFCu;
        link.fs_sample_id_regid = 0xFCu;
        link.fs_sample_mask_in_regid = 0xFCu;
        link.fs_coord_xy_regid = 0xFCu;
        link.fs_coord_zw_regid = 0xFCu;
        link.fs_stencilref_regid = 0xFCu;
        for (int i = 0; i < 7; ++i) link.fs_ij_regid[i] = 0xFCu;

        NmRenderPipelineExt2Payload ext2{};
        ext2.clip_dist_03_loc = 255u;
        ext2.clip_dist_47_loc = 255u;
        ext2.ext2_flags = ext2_flags;
        ext2.reserved0 = reserved0;

        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.pass_id = 1;
        bind.payload_offset = static_cast<uint32_t>(payload.size());
        bind.payload_bytes = sizeof(pso) + sizeof(mrt) + sizeof(link) + sizeof(ext2);
        append_pod(payload, pso);
        append_pod(payload, mrt);
        append_pod(payload, link);
        append_pod(payload, ext2);
        cmds.push_back(bind);

        NmCommandRecord draw{};
        draw.opcode = NM_CMD_DRAW_PRIMITIVES;
        draw.pass_id = 1;
        draw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        draw.inline_args[1] = (3ULL << 32);
        draw.inline_args[2] = 1ULL;
        cmds.push_back(draw);

        NmCommandRecord endp{};
        endp.opcode = NM_CMD_END_PASS;
        endp.pass_id = 1;
        endp.inline_args[0] = 1;
        cmds.push_back(endp);

        const auto batch = build_batch_bytes(resources, cmds, payload);
        NmPm4EmitConfig cfg{};
        cfg.chip_id = 0x43050c01u;
        cfg.max_dwords_per_ib = 65536u;
        NmPm4SegmentedResult res{};
        const NmEmitStatus st =
            nm_pm4_a740_emit_batch_inprocess(batch.data(), batch.size(), 1ULL, &cfg, &res);
        assert(st == NM_EMIT_OK && res.segment_count >= 1u);
        std::vector<uint32_t> words(res.words, res.words + res.word_count);
        bool saw_blend = false;
        uint32_t blend_val = 0u;
        for (uint32_t s = 0u; s < res.segment_count; ++s) {
            for (const auto &rw : scan_reg_writes(words, res.segments[s])) {
                if (rw.first == kRegRbBlendCntl) {
                    saw_blend = true;
                    blend_val = rw.second;
                }
            }
        }
        nm_pm4_a740_result_free(&res);
        assert(saw_blend);
        assert(((blend_val >> 16u) & 0xFFFFu) == expected_mask);
    };

    check_case(0u, 0u, 0xFFFFu);
    check_case(NM_EXT2_FLAG_HAS_SAMPLE_MASK, 0x0005u, 0x0005u);
    check_case(NM_EXT2_FLAG_HAS_SAMPLE_MASK, 0x0000u, 0x0000u);
    std::printf("  [PASS] 02_pm4_rb_blend_cntl_sample_mask_asan_ubsan\n");
    return 0;
}
""",
        encoding="utf-8",
    )
    pm4_exe = tmp / "test_pm4_sample_mask"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer",
            "-isysroot",
            sdk,
            "-cxx-isystem",
            f"{sdk}/usr/include/c++/v1",
            f"-I{schema_inc}",
            f"-I{pm4_inc}",
            str(test_cpp),
            *pm4_objs,
            "-o",
            str(pm4_exe),
        ],
        check=True,
    )
    subprocess.run([str(pm4_exe)], check=True)
    return pm4_objs


def run_objc_e2e_asan_test(
    tmp: Path, src: Path, frontend_mm: Path, pm4_objs: list[str], sdk: str
) -> None:
    cargo = find_cargo()
    target_dir = Path(os.environ.get("X1E_CARGO_TARGET_DIR", str(tmp / "cargo-target")))
    env = os.environ.copy()
    env["PATH"] = f"{Path(cargo).parent}:{env.get('PATH', '')}"
    subprocess.run(
        [
            cargo,
            "build",
            "--manifest-path",
            str(src / "Cargo.toml"),
            "-p",
            "native-metal-v2-ffi",
            "--features",
            "host-mock",
            "--target-dir",
            str(target_dir),
        ],
        env=env,
        check=True,
    )
    ffi_a = target_dir / "debug/libnative_metal_v2_ffi.a"
    assert ffi_a.is_file(), f"missing {ffi_a}"

    harness_mm = tmp / "test_gl_bgfx_e2e.mm"
    harness_mm.write_text(
        r"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

@interface NSObject (NMV2GlBgfxTest)
- (uint32_t)swizzleKey;
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level atIndex:(NSUInteger)index;
- (void)setColorResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level yInvert:(BOOL)yInvert atIndex:(NSUInteger)index;
- (void)setDepthResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level;
- (void)setDepthResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level yInvert:(BOOL)yInvert;
- (void)setStencilResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level;
- (void)setStencilResolveTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)depthPlane level:(NSUInteger)level yInvert:(BOOL)yInvert;
- (void)setDepthStencilWriteDisabled:(BOOL)disabled;
- (void)setSampleMask:(NSUInteger)mask;
- (void)setSampleCoverage:(float)coverage;
- (void)setSampleCoverageInvert:(BOOL)invert;
- (void)setSampleCoverage:(float)coverage invert:(BOOL)invert;
- (void)setAdditionalCompilerArguments:(id)args;
@end

extern "C" id<MTLDevice> nm_v2_create_host_test_device(void);
extern "C" uint16_t nm_v2_host_test_texture_layout(id<MTLTexture> tex);
extern "C" uint32_t nm_v2_host_test_texture_hw_sample_count(id<MTLTexture> tex);
extern "C" BOOL nm_v2_host_test_texture_pack_a740_desc(id<MTLTexture> tex, uint32_t outDwords[16]);
extern "C" NSString *nm_v2_host_test_msl_compile_args(MTLCompileOptions *options, NSString *__autoreleasing *outCacheKeyArgs);
extern "C" BOOL nm_v2_host_test_verify_sample_mask_vbuf_dirty(id<MTLRenderCommandEncoder> encObj);
extern "C" int nm_v2_host_test_yflip_format_class(uint64_t mtlPixelFormat);

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = nm_v2_create_host_test_device();
        assert(dev != nil);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        assert(q != nil);

        auto decodeSwizX = [](const uint32_t d[16]) -> uint32_t { return (d[0] >> 4u) & 7u; };
        auto decodeSwizY = [](const uint32_t d[16]) -> uint32_t { return (d[0] >> 7u) & 7u; };
        auto decodeSwizZ = [](const uint32_t d[16]) -> uint32_t { return (d[0] >> 10u) & 7u; };
        auto decodeSwizW = [](const uint32_t d[16]) -> uint32_t { return (d[0] >> 13u) & 7u; };

        // 1. MTLPixelFormatRGBX* (300..304 / 313..315 / 323..325): hardware TPL1 alpha=1 while swizzleKey stays AGX-exact.
        {
            const uint64_t rgbxFmts[] = {300, 301, 302, 303, 304, 313, 314, 315, 323, 324, 325};
            for (uint64_t rf : rgbxFmts) {
                @autoreleasepool {
                    MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)rf
                                                                                                  width:32
                                                                                                 height:32
                                                                                              mipmapped:NO];
                    rd.storageMode = MTLStorageModePrivate;
                    rd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                    id<MTLTexture> rt = [dev newTextureWithDescriptor:rd];
                    assert(rt != nil);
                    assert([(id)rt swizzleKey] == 0x05040302u);
                    uint32_t dw[16]{};
                    assert(nm_v2_host_test_texture_pack_a740_desc(rt, dw));
                    assert(decodeSwizX(dw) == 0u && decodeSwizY(dw) == 1u && decodeSwizZ(dw) == 2u);
                    assert(decodeSwizW(dw) == 5u); // NM_A740_SWIZ_ONE
                }
            }
            MTLTextureDescriptor *rdSw = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)300
                                                                                            width:32
                                                                                           height:32
                                                                                        mipmapped:NO];
            rdSw.storageMode = MTLStorageModePrivate;
            rdSw.swizzle = MTLTextureSwizzleChannelsMake(
                MTLTextureSwizzleAlpha, MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleZero);
            id<MTLTexture> rtSw = [dev newTextureWithDescriptor:rdSw];
            assert(rtSw != nil);
            uint32_t dwSw[16]{};
            assert(nm_v2_host_test_texture_pack_a740_desc(rtSw, dwSw));
            assert(decodeSwizX(dwSw) == 5u && decodeSwizY(dwSw) == 0u && decodeSwizZ(dwSw) == 1u && decodeSwizW(dwSw) == 4u);

            MTLTextureDescriptor *rgbaD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                             width:32
                                                                                            height:32
                                                                                         mipmapped:NO];
            rgbaD.storageMode = MTLStorageModePrivate;
            id<MTLTexture> rgbaT = [dev newTextureWithDescriptor:rgbaD];
            uint32_t dwRgba[16]{};
            assert(nm_v2_host_test_texture_pack_a740_desc(rgbaT, dwRgba));
            assert(decodeSwizW(dwRgba) == 3u); // NM_A740_SWIZ_ALPHA
        }

        // 2. swizzleKey packing & same-block UBWC / TILE6_3 / Linear swizzled views.
        {
            MTLTextureDescriptor *r8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                           width:64
                                                                                          height:64
                                                                                       mipmapped:NO];
            r8d.storageMode = MTLStorageModePrivate;
            r8d.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> r8t = [dev newTextureWithDescriptor:r8d];
            assert(r8t != nil && [(id)r8t swizzleKey] == 0x05040302u);
            id<MTLTexture> lumV = [r8t newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(0, 1)
                                                             swizzle:MTLTextureSwizzleChannelsMake(
                                                                 MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                                 MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
            assert(lumV != nil && [(id)lumV swizzleKey] == 0x01020202u);
            uint32_t ldw[16]{};
            assert(nm_v2_host_test_texture_pack_a740_desc(lumV, ldw));
            assert(decodeSwizX(ldw) == 0u && decodeSwizY(ldw) == 0u && decodeSwizZ(ldw) == 0u && decodeSwizW(ldw) == 5u);

            id<MTLTexture> alpV = [r8t newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(0, 1)
                                                             swizzle:MTLTextureSwizzleChannelsMake(
                                                                 MTLTextureSwizzleZero, MTLTextureSwizzleZero,
                                                                 MTLTextureSwizzleZero, MTLTextureSwizzleRed)];
            assert(alpV != nil && [(id)alpV swizzleKey] == 0x02000000u);

            // RG8Unorm UBWC_4: same-block GL_LUMINANCE_ALPHA succeeds, cross-block R16Unorm rejected.
            MTLTextureDescriptor *rg8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                            width:64
                                                                                           height:64
                                                                                        mipmapped:NO];
            rg8d.storageMode = MTLStorageModePrivate;
            rg8d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> rg8t = [dev newTextureWithDescriptor:rg8d];
            assert(rg8t != nil && nm_v2_host_test_texture_layout(rg8t) == 1u);
            id<MTLTexture> laV = [rg8t newTextureViewWithPixelFormat:MTLPixelFormatRG8Unorm
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(0, 1)
                                                             swizzle:MTLTextureSwizzleChannelsMake(
                                                                 MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                                 MTLTextureSwizzleRed, MTLTextureSwizzleGreen)];
            assert(laV != nil && [(id)laV swizzleKey] == 0x03020202u);
            id<MTLTexture> badCrossUbwc = [rg8t newTextureViewWithPixelFormat:MTLPixelFormatR16Unorm
                                                                  textureType:MTLTextureType2D
                                                                       levels:NSMakeRange(0, 1)
                                                                       slices:NSMakeRange(0, 1)
                                                                      swizzle:MTLTextureSwizzleChannelsDefault];
            assert(badCrossUbwc == nil);

            // Heap TILE6_3 swizzled view.
            MTLHeapDescriptor *hd = [[MTLHeapDescriptor alloc] init];
            hd.size = 256u * 1024u;
            hd.storageMode = MTLStorageModePrivate;
            id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
            assert(heap != nil);
            MTLTextureDescriptor *hr8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                            width:64
                                                                                           height:64
                                                                                        mipmapped:NO];
            hr8d.storageMode = MTLStorageModePrivate;
            hr8d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> hr8t = [heap newTextureWithDescriptor:hr8d];
            assert(hr8t != nil && nm_v2_host_test_texture_layout(hr8t) == 3u);
            id<MTLTexture> hr8v = [hr8t newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm
                                                          textureType:MTLTextureType2D
                                                               levels:NSMakeRange(0, 1)
                                                               slices:NSMakeRange(0, 1)
                                                              swizzle:MTLTextureSwizzleChannelsMake(
                                                                  MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                                  MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
            assert(hr8v != nil && [(id)hr8v swizzleKey] == 0x01020202u);
        }

        // 3. Dynamic resolve textures (Color/Depth/Stencil, yInvert=NO/YES, MSAA 4x, Parallel encoder ordering)
        //    + setDepthStencilWriteDisabled / setSampleMask / setSampleCoverage + VFD dirty check.
        {
            MTLTextureDescriptor *c1d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:16
                                                                                          height:16
                                                                                       mipmapped:NO];
            c1d.storageMode = MTLStorageModePrivate;
            c1d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> cSrc = [dev newTextureWithDescriptor:c1d];
            id<MTLTexture> cDst = [dev newTextureWithDescriptor:c1d];

            MTLTextureDescriptor *ds1d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                            width:16
                                                                                           height:16
                                                                                        mipmapped:NO];
            ds1d.storageMode = MTLStorageModePrivate;
            ds1d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> dsSrc = [dev newTextureWithDescriptor:ds1d];
            id<MTLTexture> dsDst = [dev newTextureWithDescriptor:ds1d];

            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = cSrc;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
            rp.depthAttachment.texture = dsSrc;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionUnknown;
            rp.stencilAttachment.texture = dsSrc;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionUnknown;

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            assert(enc != nil);
            assert(nm_v2_host_test_verify_sample_mask_vbuf_dirty(enc));
            [(id)enc setDepthStencilWriteDisabled:YES];
            [(id)enc setSampleMask:0x5u];
            [(id)enc setSampleCoverage:0.5f];
            [(id)enc setSampleCoverageInvert:YES];
            [(id)enc setSampleCoverage:1.0f invert:NO];
            [(id)enc setColorResolveTexture:cDst slice:0 depthPlane:0 level:0 yInvert:YES atIndex:0];
            [(id)enc setDepthResolveTexture:dsDst slice:0 depthPlane:0 level:0 yInvert:YES];
            [(id)enc setStencilResolveTexture:dsDst slice:0 depthPlane:0 level:0 yInvert:YES];
            [enc setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
            [enc setDepthStoreAction:MTLStoreActionMultisampleResolve];
            [enc setStencilStoreAction:MTLStoreActionMultisampleResolve];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);

            // Parallel encoder P1-3 ordering: MultisampleResolve in descriptor with nil resolveTexture,
            // sub-encoder dynamically registers resolve target before final store actions apply.
            MTLRenderPassDescriptor *prp = [MTLRenderPassDescriptor renderPassDescriptor];
            prp.colorAttachments[0].texture = cSrc;
            prp.colorAttachments[0].loadAction = MTLLoadActionClear;
            prp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            id<MTLCommandBuffer> pcb = [q commandBuffer];
            id<MTLParallelRenderCommandEncoder> penc = [pcb parallelRenderCommandEncoderWithDescriptor:prp];
            assert(penc != nil);
            id<MTLRenderCommandEncoder> sub = [penc renderCommandEncoder];
            assert(sub != nil);
            [(id)sub setDepthStencilWriteDisabled:YES];
            [(id)sub setSampleMask:0x3u];
            [(id)sub setColorResolveTexture:cDst slice:0 depthPlane:0 level:0 yInvert:YES atIndex:0];
            [sub endEncoding];
            [penc endEncoding];
            [pcb commit];
            [pcb waitUntilCompleted];
            assert(pcb.status == MTLCommandBufferStatusCompleted && pcb.error == nil);

            // 4x MSAA dynamic yInvert color resolve (covers HW MSAA tmp1x two-stage resolve when NATIVE_METAL_SINGLE_SAMPLE=0).
            MTLTextureDescriptor *ms4d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                            width:16
                                                                                           height:16
                                                                                        mipmapped:NO];
            ms4d.textureType = MTLTextureType2DMultisample;
            ms4d.sampleCount = 4;
            ms4d.storageMode = MTLStorageModePrivate;
            ms4d.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> ms4Src = [dev newTextureWithDescriptor:ms4d];
            assert(ms4Src != nil);
            MTLRenderPassDescriptor *mrp = [MTLRenderPassDescriptor renderPassDescriptor];
            mrp.colorAttachments[0].texture = ms4Src;
            mrp.colorAttachments[0].loadAction = MTLLoadActionClear;
            mrp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
            id<MTLCommandBuffer> mcb = [q commandBuffer];
            id<MTLRenderCommandEncoder> menc = [mcb renderCommandEncoderWithDescriptor:mrp];
            assert(menc != nil);
            [(id)menc setColorResolveTexture:cDst slice:0 depthPlane:0 level:0 yInvert:YES atIndex:0];
            [menc setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
            [menc endEncoding];
            [mcb commit];
            [mcb waitUntilCompleted];
            assert(mcb.status == MTLCommandBufferStatusCompleted && mcb.error == nil);
        }

        // 4. additionalCompilerArguments passthrough (NSString & NSArray) + yFlip format classification.
        {
            MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
            [(id)opts setAdditionalCompilerArguments:@"  -fmetal-enable-fast-math -DGL_COMPAT=1  "];
            NSString *ck = nil;
            NSString *args = nm_v2_host_test_msl_compile_args(opts, &ck);
            assert(args != nil && [args containsString:@"-fmetal-enable-fast-math -DGL_COMPAT=1"]);
            assert(ck != nil && [ck containsString:@"-fmetal-enable-fast-math -DGL_COMPAT=1"]);

            assert(nm_v2_host_test_yflip_format_class(MTLPixelFormatBGRA8Unorm) == 0);
            assert(nm_v2_host_test_yflip_format_class(MTLPixelFormatRGBA8Uint) == 1);
            assert(nm_v2_host_test_yflip_format_class(MTLPixelFormatRGBA16Sint) == 2);
            assert(nm_v2_host_test_yflip_format_class(MTLPixelFormatDepth32Float_Stencil8) == -1);
        }
    }
    const char *ss = std::getenv("NATIVE_METAL_SINGLE_SAMPLE");
    std::printf("  [PASS] 03_gl_bgfx_objc_e2e_asan_ubsan (NATIVE_METAL_SINGLE_SAMPLE=%s)\n",
                ss ? ss : "default");
    return 0;
}
""",
        encoding="utf-8",
    )

    e2e_exe = tmp / "test_gl_bgfx_e2e"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-O1",
            "-g",
            "-fobjc-arc",
            "-Wno-deprecated-declarations",
            "-DNM_V2_HOST_TEST=1",
            "-DNM_V2_NO_AIR_COMPILER=1",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer",
            "-isysroot",
            sdk,
            "-cxx-isystem",
            f"{sdk}/usr/include/c++/v1",
            f"-I{ROOT}",
            f"-I{frontend_mm.parent}",
            f"-I{src / 'objc/NativeAdrenoMetalV2'}",
            f"-I{src / 'schema/include'}",
            f"-I{src / 'cpp/pm4-a740/include'}",
            f"-I{src / 'cpp/air-to-nir/include'}",
            str(frontend_mm),
            str(harness_mm),
            *pm4_objs,
            str(ffi_a),
            "-lz",
            "-lobjc",
            "-framework",
            "Foundation",
            "-framework",
            "Metal",
            "-framework",
            "IOSurface",
            "-framework",
            "IOKit",
            "-framework",
            "CoreVideo",
            f"-F{sdk}/System/Library/PrivateFrameworks",
            "-framework",
            "IOGPU",
            "-o",
            str(e2e_exe),
        ],
        check=True,
    )
    subprocess.run([str(e2e_exe)], check=True)
    hw_msaa_env = os.environ.copy()
    hw_msaa_env["NATIVE_METAL_SINGLE_SAMPLE"] = "0"
    subprocess.run([str(e2e_exe)], check=True, env=hw_msaa_env)


def main() -> None:
    src = find_native_metal_src()
    sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="nm-gl-bgfx-test-") as td:
        tmp = Path(td)
        out_fe = tmp / "fe"
        out_pm4 = tmp / "pm4"
        out_fe.mkdir()
        out_pm4.mkdir()
        frontend_mm = out_fe / "NativeAdrenoMetalV2.mm"
        subprocess.run(
            [
                sys.executable,
                str(ROOT / "prepare-frontend.py"),
                str(src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
                str(frontend_mm),
            ],
            check=True,
        )
        subprocess.run(
            [
                sys.executable,
                str(ROOT / "prepare-pm4-sources.py"),
                str(src / "cpp/pm4-a740/src"),
                str(out_pm4),
            ],
            check=True,
        )
        check_prepared_sources(frontend_mm, out_pm4)
        pm4_objs = run_pm4_sample_mask_asan_test(tmp, src, out_pm4, sdk)
        run_objc_e2e_asan_test(tmp, src, frontend_mm, pm4_objs, sdk)
    print("ALL_GL_BGFX_COMPAT_TESTS_PASSED")


if __name__ == "__main__":
    main()
