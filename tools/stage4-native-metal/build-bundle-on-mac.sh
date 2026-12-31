#!/usr/bin/env bash
# Build arm64e NativeAdrenoMetalV2.bundle (zero Vulkan / zero metal2vulkan / zero libLLVM)
# adapted for Qualcomm Adreno X1-85 (0x43050c01, a7xx_gen2) on an Apple Silicon or Intel x86_64 Mac ($MAC_HOST).
# Uses UniXNU/NativeMetal (MIT base, BSD-2-Clause-Patent backports) + pinned Mesa 85fda3b36405 static compiler archives.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_LOCAL="$ROOT/build/stage4-native-metal"
MAC_HOST="${MAC_HOST:-mac-builder}"  # SSH alias of a Mac (Apple Silicon or Intel x86_64; Xcode, Rust nightly, Homebrew llvm@22 + bison)
mkdir -p "$OUT_LOCAL"

scp -q "$ROOT/tools/stage4-native-metal/"{rust-pac-rewrite.py,prepare-rust-sources.py,prepare-air-sources.py,prepare-pm4-sources.py,prepare-frontend.py,NativeMetal-depth-frontend.patch,X1EAirDigest.hpp,X1EMetalPackCache.hpp,X1EAirCompilerPool.hpp,X1ENpuOffload.hpp,X1EMpsGraphNpuCompiler.hpp,X1EMpsGraphNpuProfile.hpp,X1ESurfaceFence.hpp,X1EThreadgroup.hpp,X1EMipWrite.hpp,X1EFreeWakeup.hpp,LICENSE.NativeMetal} "$MAC_HOST":~/x1e-native-metal/
case "${X1E_PHOTOS_XR_TRACE:-0}" in
  0|1) ;;
  *) echo "X1E_PHOTOS_XR_TRACE must be 0 or 1" >&2; exit 2 ;;
esac
# Optional Photos XR compatibility, off for the normal build.
case "${X1E_PHOTOS_XR:-0}" in
  0) ;;
  1)
    ssh "$MAC_HOST" 'mkdir -p ~/x1e-native-metal/photos'
    scp -q "$ROOT/tools/stage4-native-metal/photos/"{Gallery,Target,Policy,Packing,Ticket,Receipt,Trace}.hpp \
      "$ROOT/tools/stage4-native-metal/photos/frontend.patch" "$MAC_HOST":~/x1e-native-metal/photos/
    ;;
  *) echo "X1E_PHOTOS_XR must be 0 or 1" >&2; exit 2 ;;
esac
ssh "$MAC_HOST" "X1E_PHOTOS_XR=${X1E_PHOTOS_XR:-0} X1E_PHOTOS_XR_TRACE=${X1E_PHOTOS_XR_TRACE:-0} SKIP_RUST=${SKIP_RUST:-0} RUST_OPT_LEVEL=${RUST_OPT_LEVEL:-3} bash -s" <<'REMOTE_EOF'
set -eu
BREW_PREFIX="$(brew --prefix 2>/dev/null || ([ -x /opt/homebrew/bin/brew ] && echo /opt/homebrew || echo /usr/local))"
export PATH="$HOME/x1e-native-metal/venv/bin:$BREW_PREFIX/opt/bison/bin:$BREW_PREFIX/bin:$HOME/.cargo/bin:$PATH"
WORK="$HOME/x1e-native-metal"
SRC="$WORK/src"
MESA_SRC="$WORK/mesa"
MESA_BLD="$WORK/build-mesa-arm64e"
OBJ="$WORK/build-bundle/obj"
BUNDLE="$WORK/build-bundle/NativeAdrenoMetalV2.bundle"
SDK=$(xcrun --sdk macosx --show-sdk-path)
if [ -x "$BREW_PREFIX/opt/llvm@22/bin/llvm-objcopy" ]; then
  OBJCOPY="$BREW_PREFIX/opt/llvm@22/bin/llvm-objcopy"
else
  OBJCOPY="$BREW_PREFIX/opt/llvm/bin/llvm-objcopy"
fi

RUST_STAGE="$WORK/build-rust-src"
if [ "${SKIP_RUST:-0}" != "1" ]; then
  echo "==> [0/5] Staging & compiling Rust arm64e libnative_metal_v2_ffi.a (opt-level=${RUST_OPT_LEVEL:-3})..."
  python3 "$WORK/prepare-rust-sources.py" "$SRC" "$RUST_STAGE"
  (cd "$RUST_STAGE/rust" && RUSTFLAGS="-C opt-level=${RUST_OPT_LEVEL:-3}" cargo +nightly build -p native-metal-v2-ffi --release --target arm64e-apple-darwin -Z build-std=std,panic_unwind)
fi

rm -rf "$WORK/build-bundle"
mkdir -p "$OBJ" "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

COMMON_FLAGS=(
  -target arm64e-apple-macos27.0
  -isysroot "$SDK"
  -O2 -g -fPIC -fstack-protector-strong
)
CXX_INCLUDE_FLAGS=()
if [[ -d "$SDK/usr/include/c++/v1" ]]; then
  CXX_INCLUDE_FLAGS=(-cxx-isystem "$SDK/usr/include/c++/v1")
fi

echo "==> [1/5] Compiling air-to-nir (arm64e, NM_AIR_HAS_MESA=1, X1-85 enabled)..."
python3 "$WORK/prepare-air-sources.py" "$SRC/cpp/air-to-nir/src" "$OBJ/air"
python3 "$WORK/prepare-frontend.py" "$SRC/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm" "$OBJ/NativeAdrenoMetalV2.mm"
# The frontend half of patches/NativeMetal-x1e-fix-depth-mips.patch; the two go together.
(cd "$OBJ" && git apply --whitespace=nowarn "$WORK/NativeMetal-depth-frontend.patch")
cp "$WORK/X1EAirDigest.hpp" "$OBJ/air/"
cp "$WORK/"{X1EMetalPackCache,X1EAirCompilerPool,X1ENpuOffload,X1EMpsGraphNpuCompiler,X1EMpsGraphNpuProfile,X1ESurfaceFence,X1EThreadgroup,X1EMipWrite,X1EFreeWakeup}.hpp "$OBJ/"
PHOTOS_LDFLAGS=()
if [ "${X1E_PHOTOS_XR:-0}" = 1 ]; then
  mkdir -p "$OBJ/photos"
  cp "$WORK/photos/"{Gallery,Target,Policy,Packing,Ticket,Receipt,Trace}.hpp "$OBJ/photos/"
  # Apply only to the generated translation unit, never to the pinned source tree.
  (cd "$OBJ" && git apply --check "$WORK/photos/frontend.patch" && git apply "$WORK/photos/frontend.patch")
  PHOTOS_LDFLAGS=(-framework CoreGraphics -framework CoreVideo)
fi
compile_pids=()
AIR_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c++20 -DNM_AIR_HAS_MESA=1 -DNDEBUG -DHAVE_FUNC_ATTRIBUTE_PACKED=1
  -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0
  -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1
  -I"$OBJ/air"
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
for f in air_cache.cpp air_metadata.cpp air_to_nir.cpp air_to_nir_cabi.cpp bitcode_reader.cpp ir3_pipeline.cpp mtlb_parser.cpp; do
  unit="$SRC/cpp/air-to-nir/src/$f"
  if [[ -f "$OBJ/air/$f" ]]; then unit="$OBJ/air/$f"; fi
  xcrun clang++ "${COMMON_FLAGS[@]}" ${CXX_INCLUDE_FLAGS[@]+"${CXX_INCLUDE_FLAGS[@]}"} "${AIR_FLAGS[@]:${#COMMON_FLAGS[@]}}" -c "$unit" -o "$OBJ/air_${f%.cpp}.o" &
  compile_pids+=("$!")
done

echo "==> [2/5] Compiling pm4-a740 (arm64e)..."
python3 "$WORK/prepare-pm4-sources.py" "$SRC/cpp/pm4-a740/src" "$OBJ/pm4"
PM4_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c++20 -DNDEBUG
  -I"$SRC/schema/include"
  -I"$SRC/cpp/pm4-a740/include"
  -I"$SRC/cpp/pm4-a740/third_party/mesa-registers"
  -I"$SRC/cpp/pm4-a740/third_party/mesa-registers/generated"
  -I"$SRC/cpp/pm4-a740/src"
)
for f in descriptors_a740.cpp emitter.cpp gmem_a740.cpp ib_writer.cpp sysmem_3d.cpp ubwc_a740.cpp; do
  unit="$SRC/cpp/pm4-a740/src/$f"
  if [[ -f "$OBJ/pm4/$f" ]]; then unit="$OBJ/pm4/$f"; fi
  xcrun clang++ "${COMMON_FLAGS[@]}" ${CXX_INCLUDE_FLAGS[@]+"${CXX_INCLUDE_FLAGS[@]}"} "${PM4_FLAGS[@]:${#COMMON_FLAGS[@]}}" -c "$unit" -o "$OBJ/pm4_${f%.cpp}.o" &
  compile_pids+=("$!")
done

echo "==> [3/5] Compiling RustPacBoundary.c & NativeAdrenoMetalV2.mm (arm64e)..."
xcrun clang "${COMMON_FLAGS[@]}" -std=c11 -c "$SRC/objc/NativeAdrenoMetalV2/RustPacBoundary.c" -o "$OBJ/RustPacBoundary.o" &
compile_pids+=("$!")
xcrun clang++ "${COMMON_FLAGS[@]}" ${CXX_INCLUDE_FLAGS[@]+"${CXX_INCLUDE_FLAGS[@]}"} -std=c++20 -DX1E_PHOTOS_XR_TRACE="${X1E_PHOTOS_XR_TRACE:-0}" -fobjc-arc -Wno-deprecated-declarations \
  -I"$OBJ" \
  -I"$OBJ/air" \
  -I"$SRC/objc/NativeAdrenoMetalV2" \
  -I"$SRC/schema/include" \
  -I"$SRC/cpp/pm4-a740/include" \
  -I"$SRC/cpp/air-to-nir/include" \
  -c -x objective-c++ "$OBJ/NativeAdrenoMetalV2.mm" -o "$OBJ/NativeAdrenoMetalV2.o" &
compile_pids+=("$!")
failed=0
for pid in "${compile_pids[@]}"; do
  wait "$pid" || failed=1
done
if [ "$failed" != 0 ]; then exit 1; fi

echo "==> [4/5] Applying PAC symbol renames to arm64e libnative_metal_v2_ffi.a..."
RUST_FFI_LIB="$RUST_STAGE/target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
if [ ! -f "$RUST_FFI_LIB" ]; then
  RUST_FFI_LIB="$SRC/target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
fi
"$OBJCOPY" \
  --redefine-sym=_pthread_create=_nmb_pac_pthread_create \
  --redefine-sym=__tlv_atexit=_nmb_pac_tlv_atexit \
  --redefine-sym=_atexit=_nmb_pac_atexit \
  --redefine-sym=___cxa_atexit=_nmb_pac_cxa_atexit \
  --redefine-sym=__dyld_register_func_for_add_image=_nmb_pac_dyld_register_func_for_add_image \
  --redefine-sym=__Unwind_Backtrace=_nmb_pac_Unwind_Backtrace \
  --redefine-sym=_dlsym=_nmb_pac_dlsym \
  "$RUST_FFI_LIB" \
  "$OBJ/libnative_metal_v2_ffi_pac.a"

echo "==> [5/5] Linking arm64e NativeAdrenoMetalV2.bundle..."
EXE="$BUNDLE/Contents/MacOS/NativeAdrenoMetalV2"
MAP="$WORK/build-bundle/NativeAdrenoMetalV2.map"
xcrun clang++ "${COMMON_FLAGS[@]}" -bundle \
  "$OBJ"/NativeAdrenoMetalV2.o \
  "$OBJ"/RustPacBoundary.o \
  "$OBJ"/air_*.o \
  "$OBJ"/pm4_*.o \
  "$OBJ/libnative_metal_v2_ffi_pac.a" \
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
  -Wl,-map,"$MAP" \
  -Wl,-dead_strip \
  -lz -lobjc ${PHOTOS_LDFLAGS[@]+"${PHOTOS_LDFLAGS[@]}"} \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit \
  -F"$SDK/System/Library/PrivateFrameworks" -framework IOGPU \
  -o "$EXE"

python3 "$WORK/rust-pac-rewrite.py" "$EXE" "$MAP" libnative_metal_v2_ffi_pac.a
strip -x "$EXE"

cat > "$BUNDLE/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key><string>org.x1e.NativeAdrenoMetalV2</string>
  <key>CFBundleExecutable</key><string>NativeAdrenoMetalV2</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>CFBundleShortVersionString</key><string>1</string>
  <key>NSPrincipalClass</key><string>NativeAdrenoMetalDevice</string>
  <key>LSMinimumSystemVersion</key><string>27.0</string>
</dict>
</plist>
PLIST

cp "$WORK/LICENSE.NativeMetal" "$BUNDLE/Contents/Resources/"
codesign --force --sign - --pagesize 4096 --identifier org.x1e.NativeAdrenoMetalV2 "$BUNDLE"
codesign --verify --strict "$BUNDLE"
echo "=== otool -L (verifying ZERO Vulkan/Turnip/LLVM deps) ==="
otool -L "$EXE"
file "$EXE"
ls -lh "$EXE"
REMOTE_EOF

rm -rf "$OUT_LOCAL/NativeAdrenoMetalV2.bundle"
scp -rq "$MAC_HOST":~/x1e-native-metal/build-bundle/NativeAdrenoMetalV2.bundle "$OUT_LOCAL/"
echo "PULLED_BUNDLE_OK: $OUT_LOCAL/NativeAdrenoMetalV2.bundle"
