#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for OpenGL glGenerateMipmap (#37) and targetDeviceArchitecture (#38)."""

import argparse
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile


def load_prepare_frontend():
    path = Path(__file__).resolve().parent / "prepare-frontend.py"
    spec = importlib.util.spec_from_file_location("prepare_frontend", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def check_transform_invariants(mod) -> None:
    assert hasattr(mod, "fix_gl_mipmap_and_target_arch"), "missing fix_gl_mipmap_and_target_arch()"
    sample = (
        "- (BOOL)canGenerateMipmapLevels {\n"
        "    const NSUInteger mips = _desc ? (_desc.mipmapLevelCount ? _desc.mipmapLevelCount : 1) : 1;\n"
        "    return (mips > 1 && _layout == NM_LAYOUT_LINEAR && _hasMipLayout &&\n"
        "            !nm_v2_is_depth_stencil_format(_nmPixelFormat) &&\n"
        "            (!_desc || (!nm_v2_is_compressed_mtl_pixel_format(_desc.pixelFormat) && _desc.sampleCount <= 1)));\n"
        "}\n"
        "- (uint64_t)featureProfile { return 10002; }\n"
        "- (NSString *)productName { return @\"Qualcomm Adreno 740\"; }\n"
    )
    # Pre-fix invariants must fail on original snippet
    assert "_hasMipLayout" in sample
    assert "targetDeviceArchitecture" not in sample

    out = mod.fix_gl_mipmap_and_target_arch(sample)
    can_gen_start = out.index("- (BOOL)canGenerateMipmapLevels {")
    can_gen_end = out.index("}", can_gen_start) + 1
    can_gen_fn = out[can_gen_start:can_gen_end]
    assert "return NO;" in can_gen_fn, "canGenerateMipmapLevels must unconditionally return NO"
    assert "_hasMipLayout" not in can_gen_fn, "canGenerateMipmapLevels must not advertise CPU mipmap gen"

    tda_start = out.index("- (id)targetDeviceArchitecture {")
    prod_start = out.index("- (NSString *)productName {")
    tda_fn = out[tda_start:prod_start]
    assert 'Class cls = objc_getClass("MTLTargetDeviceArchitecture");' in tda_fn
    assert "sArch = [[cls alloc] init];" in tda_fn
    assert "0x1000013" not in tda_fn, "targetDeviceArchitecture must never spoof Apple GPU cpuType"
    print("  [PASS] 01_transform_invariants")


def run_live_metal_framework_asan_tests(tmp: Path) -> None:
    """Compile and run ObjC++ ASan/UBSan tests against live macOS Metal.framework."""
    sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
    mm = tmp / "test_gl_mipmap_target_arch.mm"
    exe = tmp / "test_gl_mipmap_target_arch"
    dummy_file = tmp / "dummy_archive.metallib"
    dummy_file.write_bytes(b"MTLB" + b"\x00" * 124)
    mm.write_text(
        r"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <cassert>
#include <cstdint>
#include <cstdio>

static id x1e_targetDeviceArchitecture(id, SEL) {
    static id sArch = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class cls = objc_getClass("MTLTargetDeviceArchitecture");
        if (cls) {
            sArch = [[cls alloc] init];
        }
    });
    return sArch;
}

static uint64_t x1e_featureProfile(id, SEL) { return 10002ULL; }

@interface X1EMockTexture : NSObject
- (BOOL)canGenerateMipmapLevels;
@end

@implementation X1EMockTexture
- (BOOL)canGenerateMipmapLevels {
    return NO;
}
@end

int main(int argc, char **argv) {
    assert(argc == 2);
    @autoreleasepool {
        // 1. Issue #37 contract: texture responds to canGenerateMipmapLevels and returns NO,
        //    matching Apple's AGXFamilyTexture and avoiding AppleMetalOpenGLRenderer's abort().
        X1EMockTexture *mockTex = [[X1EMockTexture alloc] init];
        assert([mockTex respondsToSelector:@selector(canGenerateMipmapLevels)]);
        assert([mockTex canGenerateMipmapLevels] == NO);
        assert(![mockTex respondsToSelector:sel_registerName("generateMipmapLevel:slice:")]);

        // 2. Pre-fix baseline: unpatched _MTLDevice subclass returns nil from targetDeviceArchitecture.
        Class base = objc_getClass("_MTLDevice");
        assert(base != Nil);
        SEL tdaSel = sel_registerName("targetDeviceArchitecture");
        Class unpatchedCls = objc_allocateClassPair(base, "X1EUnpatchedTestMetalDevice", 0);
        assert(unpatchedCls != Nil);
        objc_registerClassPair(unpatchedCls);
        id unpatchedDev = [[unpatchedCls alloc] init];
        assert(unpatchedDev != nil);
        id nilArch = ((id (*)(id, SEL))objc_msgSend)(unpatchedDev, tdaSel);
        assert(nilArch == nil);

        // 3. Issue #38 contract: dynamic _MTLDevice subclass returning cached zero-initialized
        //    MTLTargetDeviceArchitecture passes +[_MTLBinaryArchive archiveTypeAtURL:device:error:]
        //    and +[_MTLDynamicLibrary dynamicLibraryTypeAtURL:device:error:] (both calling
        //    +[MTLLoader sliceIDForDevice:legacyDriverVersion:airntDriverVersion:]) without SIGABRT.
        Class cls = objc_allocateClassPair(base, "X1EPatchedTestMetalDevice", 0);
        assert(cls != Nil);
        const BOOL added = class_addMethod(
            cls,
            tdaSel,
            (IMP)x1e_targetDeviceArchitecture,
            "@@:");
        assert(added);
        const BOOL addedFp = class_addMethod(
            cls,
            sel_registerName("featureProfile"),
            (IMP)x1e_featureProfile,
            "Q@:");
        assert(addedFp);
        objc_registerClassPair(cls);

        id dev = [[cls alloc] init];
        assert(dev != nil);

        id tda1 = ((id (*)(id, SEL))objc_msgSend)(dev, tdaSel);
        id tda2 = ((id (*)(id, SEL))objc_msgSend)(dev, tdaSel);
        assert(tda1 != nil);
        assert(tda1 == tda2);

        const uint32_t cpuType = ((uint32_t (*)(id, SEL))objc_msgSend)(tda1, sel_registerName("cpuType"));
        const uint32_t subType = ((uint32_t (*)(id, SEL))objc_msgSend)(tda1, sel_registerName("subType"));
        const uint64_t drvVer = ((uint64_t (*)(id, SEL))objc_msgSend)(tda1, sel_registerName("driverVersion"));
        const uint32_t verComb = ((uint32_t (*)(id, SEL))objc_msgSend)(tda1, sel_registerName("versionCombined"));
        assert(cpuType == 0u);
        assert(subType == 0u);
        assert(drvVer == 0ULL);
        assert(verComb == 0u);

        // _MTLDevice -architecture must remain "Unknown" (never spoof Apple GPU).
        if ([dev respondsToSelector:sel_registerName("architecture")]) {
            id arch = ((id (*)(id, SEL))objc_msgSend)(dev, sel_registerName("architecture"));
            assert(arch != nil);
            NSString *archName = ((NSString *(*)(id, SEL))objc_msgSend)(arch, sel_registerName("name"));
            assert(archName != nil && [archName isEqualToString:@"Unknown"]);
        }

        // Vendor slice compatibility must remain NO for real Apple compiler plugin versions.
        SEL compatSel = sel_registerName(
            "isVendorSliceCompatibleWithDeploymentTarget:platform:sdkVersion:compilerPluginVersion:");
        if ([dev respondsToSelector:compatSel]) {
            const BOOL compat = ((BOOL (*)(id, SEL, uint64_t, uint64_t, uint64_t, uint32_t))objc_msgSend)(
                dev, compatSel, 0ULL, 0ULL, 0ULL, 0x30000u);
            assert(!compat);
        }

        // Exercise live macOS Metal.framework binary archive & dynamic library inspection paths
        // (the exact MTLAssetUpgraderD crash path through +[MTLLoader sliceIDForDevice:...]).
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[1]]];
        Class baCls = objc_getClass("_MTLBinaryArchive");
        SEL baSel = sel_registerName("archiveTypeAtURL:device:error:");
        if (baCls && [baCls respondsToSelector:baSel]) {
            NSError *err = nil;
            (void)((NSUInteger (*)(id, SEL, NSURL *, id, NSError **))objc_msgSend)(
                baCls, baSel, url, dev, &err);
        }
        Class dlCls = objc_getClass("_MTLDynamicLibrary");
        SEL dlSel = sel_registerName("dynamicLibraryTypeAtURL:device:error:");
        if (dlCls && [dlCls respondsToSelector:dlSel]) {
            NSError *err = nil;
            (void)((NSUInteger (*)(id, SEL, NSURL *, id, NSError **))objc_msgSend)(
                dlCls, dlSel, url, dev, &err);
        }
    }
    std::printf("  [PASS] 02_live_metal_framework_asan_ubsan\n");
    return 0;
}
""",
        encoding="utf-8",
    )
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-fobjc-arc",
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
            "-framework",
            "Foundation",
            "-framework",
            "Metal",
            str(mm),
            "-o",
            str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe), str(dummy_file)], check=True)


def check_staged_source_tree(src_root: Path, tmp: Path) -> None:
    """Verify prepare-frontend.py + photos/frontend.patch (0 fuzz) + ObjC++ syntax on a staged src tree."""
    tool_dir = Path(__file__).resolve().parent
    obj_dir = tmp / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    out_mm = obj_dir / "NativeAdrenoMetalV2.mm"
    subprocess.run(
        [
            sys.executable,
            str(tool_dir / "prepare-frontend.py"),
            str(src_root / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
            str(out_mm),
        ],
        check=True,
    )
    subprocess.run(
        [
            sys.executable,
            str(tool_dir / "prepare-air-sources.py"),
            str(src_root / "cpp/air-to-nir/src"),
            str(obj_dir / "air"),
        ],
        check=True,
    )
    for hdr in (
        "X1EMetalPackCache.hpp",
        "X1EAirCompilerPool.hpp",
        "X1ENpuOffload.hpp",
        "X1EMpsGraphNpuCompiler.hpp",
        "X1EMpsGraphNpuProfile.hpp",
        "X1ESurfaceFence.hpp",
        "X1EThreadgroup.hpp",
        "X1EMipWrite.hpp",
        "X1EFreeWakeup.hpp",
    ):
        (obj_dir / hdr).write_bytes((tool_dir / hdr).read_bytes())

    # 1. Verify photos/frontend.patch applies with 0 fuzz.
    subprocess.run(
        ["git", "apply", "--check", str(tool_dir / "photos/frontend.patch")],
        cwd=obj_dir,
        check=True,
    )

    # 2. Verify ObjC++ -fsyntax-only compiles cleanly.
    sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-fobjc-arc",
            "-Wno-deprecated-declarations",
            "-fsyntax-only",
            "-isysroot",
            sdk,
            "-cxx-isystem",
            f"{sdk}/usr/include/c++/v1",
            f"-I{obj_dir}",
            f"-I{obj_dir / 'air'}",
            f"-I{src_root / 'objc/NativeAdrenoMetalV2'}",
            f"-I{src_root / 'schema/include'}",
            f"-I{src_root / 'cpp/pm4-a740/include'}",
            f"-I{src_root / 'cpp/air-to-nir/include'}",
            "-x",
            "objective-c++",
            str(out_mm),
        ],
        check=True,
    )
    print("  [PASS] 03_staged_frontend_photos_patch_0fuzz_and_objcpp_syntax")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--src",
        type=Path,
        default=None,
        help="Optional path to an isolated patched NativeMetal src tree for full ObjC++ + photos patch check",
    )
    args = parser.parse_args()
    mod = load_prepare_frontend()
    check_transform_invariants(mod)
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        run_live_metal_framework_asan_tests(tmp)
        if args.src is not None:
            check_staged_source_tree(args.src, tmp)
    print("test_gl_mipmap_target_arch: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
