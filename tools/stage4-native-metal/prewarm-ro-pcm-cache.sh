#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Pre-seed the read-only shared Clang PCM module cache for NativeAdrenoMetalV2 on macOS.
# Sandboxed renderers (e.g. Chromium GPU / WebKit.GPU) cannot write Clang PCM files to
# their temporary directory; prewarming
#   /Library/GPUBundles/NativeAdrenoMetal.cache/msl-modules-<kern.osversion>
# eliminates repeated metal_stdlib header reparsing on cold MSL compiles.
#
# Usage (on the target macOS machine):
#   sudo tools/stage4-native-metal/prewarm-ro-pcm-cache.sh
set -euo pipefail

if [ "$(uname -s)" != "Darwin" ]; then
  echo "prewarm-ro-pcm-cache.sh must be run on macOS." >&2
  exit 1
fi
if [ "$(id -u)" -ne 0 ]; then
  echo "Run with sudo so permissions (root:wheel 0755/0644) can be applied." >&2
  exit 1
fi

OSVER="$(sysctl -n kern.osversion)"
if [ -z "$OSVER" ]; then
  echo "Failed to query kern.osversion." >&2
  exit 1
fi

DST="/Library/GPUBundles/NativeAdrenoMetal.cache/msl-modules-$OSVER"

STAGE="$(mktemp -d /tmp/x1e-prewarm-pcm.XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/air"

cat > "$STAGE/prewarm.mm" <<'OBJC'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <string>

static std::string sanitizeComponent(const char *s) {
    std::string out;
    if (!s) return "unknown";
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p) {
        const unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? std::string("unknown") : out;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2 || !argv[1][0]) {
            std::fprintf(stderr, "Usage: prewarm <kern.osversion>\n");
            return 2;
        }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            std::fprintf(stderr, "No Metal device available\n");
            return 1;
        }
        NSString *src =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void x1e_pcm_seed(device float *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {\n"
             "    out[tid] = sin(float(tid)) + cos(float(tid));\n"
             "}\n";
        const MTLLanguageVersion versions[] = {
            (MTLLanguageVersion)0,
            MTLLanguageVersion3_0,
            MTLLanguageVersion3_1,
            MTLLanguageVersion3_2,
        };
        int okCount = 0;
        for (MTLLanguageVersion ver : versions) {
            for (int fm = 0; fm <= 1; ++fm) {
                for (int inv = 0; inv <= 1; ++inv) {
                    MTLCompileOptions *opt = [[MTLCompileOptions alloc] init];
                    if (ver != (MTLLanguageVersion)0) opt.languageVersion = ver;
                    opt.fastMathEnabled = (fm != 0);
                    opt.preserveInvariance = (inv != 0);
                    NSError *err = nil;
                    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opt error:&err];
                    if (lib) ++okCount;
                }
            }
        }
        // NativeAdrenoMetalV2 resolves writable PCM under NSTemporaryDirectory()
        // (confstr _CS_DARWIN_USER_TEMP_DIR on macOS, which ignores $TMPDIR).
        NSString *tmpDir = NSTemporaryDirectory();
        const std::string leaf = "nm-v2-msl-modules-" + sanitizeComponent(argv[1]);
        NSString *pcmDir = [tmpDir stringByAppendingPathComponent:
            [NSString stringWithUTF8String:leaf.c_str()]];
        std::printf("prewarmed_variants=%d\n", okCount);
        std::printf("pcm_root=%s\n", pcmDir.fileSystemRepresentation ?: "");
        return okCount > 0 ? 0 : 1;
    }
}
OBJC

clang++ -std=c++17 -O2 -fobjc-arc -Wno-deprecated-declarations \
  -framework Foundation -framework Metal \
  "$STAGE/prewarm.mm" -o "$STAGE/prewarm"

PREWARM_OUT="$(
  NATIVE_METAL_CACHE_DIR="$STAGE/air" \
  NATIVE_METAL_DISABLE_RO_PCM=1 \
    "$STAGE/prewarm" "$OSVER"
)"
printf '%s\n' "$PREWARM_OUT"

SRC_PCM="$(printf '%s\n' "$PREWARM_OUT" | sed -n 's/^pcm_root=//p' | tail -n 1)"
if [ -z "$SRC_PCM" ] || [ ! -d "$SRC_PCM" ]; then
  echo "Expected generated PCM directory not found: ${SRC_PCM:-<empty>}" >&2
  exit 1
fi

SRC_CNT="$(find "$SRC_PCM" -type f -name '*.pcm' | wc -l | tr -d ' ')"
if [ "$SRC_CNT" -eq 0 ]; then
  echo "No .pcm files generated in $SRC_PCM" >&2
  exit 1
fi

mkdir -p "$DST"
cp -R "$SRC_PCM/." "$DST/"
chown -R root:wheel "$DST"
find "$DST" -type d -exec chmod 755 {} +
find "$DST" -type f -exec chmod 644 {} +

PCM_CNT="$(find "$DST" -type f -name '*.pcm' | wc -l | tr -d ' ')"
PCM_SZ="$(du -sh "$DST" | awk '{print $1}')"
echo "RO-PCM cache seeded: dst=$DST osver=$OSVER pcm_files=$PCM_CNT size=$PCM_SZ"
