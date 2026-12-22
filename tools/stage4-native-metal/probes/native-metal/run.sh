#!/usr/bin/env bash
# Run on the Apple Silicon builder after a successful NativeMetal bundle build.
set -euo pipefail
probe=$(cd "$(dirname "$0")" && pwd)
WORK=${1:-"$HOME/x1e-native-metal"}
WORK=$(cd "$WORK" && pwd)
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
cd "$scratch"
cp "$probe"/{air-test.cpp,pm-test.cpp,fence.cpp,pso.mm} .
cp "$WORK/X1ESurfaceFence.hpp" "$WORK/X1EThreadgroup.hpp" "$WORK/X1EMipWrite.hpp" .
xcrun clang++ -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "$probe/../threadgroup_layout.cpp" -o layout
./layout
# The standalone AIR probe links the compiler without the Metal frontend.
cat > layout-slot.cpp <<'EOF'
#include "X1EThreadgroup.hpp"
x1e_tg::Request *&x1e_tg::current() {
    static thread_local Request *slot = nullptr;
    return slot;
}
EOF
SRC="$WORK/src"
MESA_SRC="$WORK/mesa"
MESA_BLD="$WORK/build-mesa-arm64e"
OBJ="$WORK/build-bundle/obj"
BUNDLE="$WORK/build-bundle/NativeAdrenoMetalV2.bundle"
SDK=$(xcrun --sdk macosx --show-sdk-path)
COMMON_FLAGS=(
  -target arm64e-apple-macos27.0
  -isysroot "$SDK"
  -O2 -g -fPIC -fstack-protector-strong
)

AIR_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c++20 -DNM_AIR_HAS_MESA=1 -DNDEBUG -DHAVE_FUNC_ATTRIBUTE_PACKED=1
  -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0
  -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1
  -I"$SRC/cpp/air-to-nir/include"
  -I"$SRC/cpp/air-to-nir/src"
  -isystem "$MESA_SRC/include"
  -isystem "$MESA_SRC/src"
  -isystem "$MESA_SRC/src/compiler"
  -isystem "$MESA_SRC/src/compiler/nir"
  -isystem "$MESA_SRC/src/freedreno"
  -isystem "$MESA_SRC/src/freedreno/common"
  -isystem "$MESA_SRC/src/freedreno/ir3"
  -isystem "$MESA_BLD/src"
  -isystem "$MESA_BLD/src/compiler"
  -isystem "$MESA_BLD/src/compiler/nir"
  -isystem "$MESA_BLD/src/freedreno"
  -isystem "$MESA_BLD/src/freedreno/common"
  -isystem "$MESA_BLD/src/freedreno/ir3"
  -isystem "$MESA_BLD/src/freedreno/isa"
  -isystem "$MESA_BLD/src/util"
)
PM4_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c++20 -DNDEBUG
  -I"$SRC/schema/include"
  -I"$SRC/cpp/pm4-a740/include"
  -I"$SRC/cpp/pm4-a740/third_party/mesa-registers"
  -I"$SRC/cpp/pm4-a740/third_party/mesa-registers/generated"
  -I"$SRC/cpp/pm4-a740/src"
)
xcrun clang++ -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all fence.cpp -o fence
./fence
X1E_FENCE_COALESCE=0 ./fence
xcrun clang++ -std=c++20 -fobjc-arc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all pso.mm -framework Foundation -o pso
./pso
X1E_PSO_LRU=0 ./pso
xcrun clang++ "${PM4_FLAGS[@]}" -UNDEBUG pm-test.cpp "$OBJ"/pm4_*.o -o pm
./pm
xcrun clang++ "${PM4_FLAGS[@]}" -UNDEBUG -I"$SRC/cpp/pm4-a740/tests" "$probe/blit.cpp" "$OBJ"/pm4_*.o -o blit
./blit
NATIVE_METAL_DISABLE_FAST_SYNC=1 ./blit
xcrun clang++ "${AIR_FLAGS[@]}" -UNDEBUG -I"$SRC/cpp/air-to-nir/tests" air-test.cpp layout-slot.cpp "$OBJ"/air_*.o \
  "$MESA_BLD/src/freedreno/ir3/libfreedreno_ir3.a" \
  "$MESA_BLD/src/freedreno/isa/libir3encode.a" \
  "$MESA_BLD/src/freedreno/isa/libir3decode.a" \
  "$MESA_BLD/src/compiler/isaspec/libisaspec.a" \
  "$MESA_BLD/src/freedreno/common/libfreedreno_common.a" \
  "$MESA_BLD/src/compiler/nir/libnir.a" \
  "$MESA_BLD/src/compiler/libcompiler.a" \
  "$MESA_BLD/src/util/libmesa_util.a" \
  "$MESA_BLD/src/c11/impl/libmesa_util_c11.a" \
  "$MESA_BLD/src/util/libmesa_util_simd.a" \
  "$MESA_BLD/src/util/blake3/libblake3.a" \
  -framework Foundation -lz -o air
./air
