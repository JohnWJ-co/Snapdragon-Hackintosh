#!/usr/bin/env bash
# Lay out ~/x1e-native-metal on a Mac (Apple Silicon or Intel x86_64) so build-bundle-on-mac.sh can build
# NativeAdrenoMetalV2.bundle (v59, Geekbench 7 Metal 20,619 / OpenCL 15,427 on the Yoga Slim 7x).
#
#   src/                 UniXNU/NativeMetal f884d7e (MIT) + v59 + compat + patches/NativeMetal-x1e-fix-*.patch (see LICENSE.NativeMetal)
#   mesa/                Mesa 85fda3b36405 (MIT) + patches/mesa-85fda3b-x1e-ir3.patch (ir3 offset / subgroup / preamble fixes)
#                        + patches/mesa-85fda3b-loop-fmad.patch (keep loop fmad on the vector ALU)
#   build-mesa-arm64e/   static arm64e Mesa compiler archives the bundle links against
#   venv/                Python with meson's mako dependency
#
# The v59 and Mesa patches are cumulative: they replace x1e-native-metal-all.patch, x1e-wave1-16-gpu-opt.patch,
# trackA-rt-pass-opt.patch, ui-smoothness-6layer-b1-b4.patch and air-absdiff-and-opencl.patch, which are kept
# only as history in history/.
#
# NativeMetal-x1e-fix-*.patch hold one defect each on top of v59 + compat. They touch separate lines, so they apply in
# any order and one can be left out by deleting its file.
#
# Needs on the Mac: Xcode (macOS 27 SDK), Homebrew python (>= 3.10) meson ninja bison llvm@22, rustup nightly with rust-src.
# Usage: MAC_HOST=<ssh alias of your Mac> tools/stage4-native-metal/prepare-sources-on-mac.sh [--force]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MAC_HOST="${MAC_HOST:-mac-builder}"
FORCE="${1:-}"

WORK_DIR="${X1E_NM_WORK:-x1e-native-metal}"   # relative to the Mac user's home; build-bundle-on-mac.sh expects the default
shopt -s nullglob
FIXES=("$ROOT/tools/stage4-native-metal/patches/"NativeMetal-x1e-fix-*.patch)
ssh "$MAC_HOST" "mkdir -p ~/$WORK_DIR/patches && find ~/$WORK_DIR/patches -name 'NativeMetal-x1e-fix-*.patch' -delete"
scp -q "$ROOT/tools/stage4-native-metal/patches/"{NativeMetal-x1e-v59.patch,NativeMetal-x1e-compat.patch,mesa-85fda3b-x1e-ir3.patch,mesa-85fda3b-loop-fmad.patch} \
  ${FIXES[@]+"${FIXES[@]}"} "$MAC_HOST":"$WORK_DIR"/patches/
ssh "$MAC_HOST" "FORCE=$FORCE WORK_DIR=$WORK_DIR bash -s" <<'REMOTE_EOF'
set -euo pipefail
shopt -s nullglob
WORK="$HOME/$WORK_DIR"
cd "$WORK"
if [ "$FORCE" = --force ]; then rm -rf src mesa build-mesa-arm64e; fi

if [ ! -d src ]; then
  git clone -q https://github.com/UniXNU/NativeMetal.git src
  git -C src checkout -q f884d7ea60213e366d6b3da4d3427ac151b41ad2
  git -C src apply --whitespace=nowarn "$WORK/patches/NativeMetal-x1e-v59.patch"
  git -C src apply --whitespace=nowarn "$WORK/patches/NativeMetal-x1e-compat.patch"
  for fix in "$WORK/patches/"NativeMetal-x1e-fix-*.patch; do
    git -C src apply --whitespace=nowarn "$fix"
  done
fi

# Keep an old source directory intact if it lacks the paired API changes or one of the fixes. Checked as one stream
# because a fix may change a line that compat added.
if ! cat "$WORK/patches/NativeMetal-x1e-compat.patch" "$WORK/patches/"NativeMetal-x1e-fix-*.patch |
    git -C src apply -R --check; then
  echo "Source tree needs a refresh. Save any local changes before preparing again with --force." >&2
  exit 1
fi

if [ ! -d mesa ]; then
  git clone -q --filter=blob:none https://gitlab.freedesktop.org/mesa/mesa.git mesa
  git -C mesa checkout -q 85fda3b36405bcaea8bffc64aa4f2651dc90770d
  git -C mesa apply --whitespace=nowarn "$WORK/patches/mesa-85fda3b-x1e-ir3.patch"
  git -C mesa apply --whitespace=nowarn "$WORK/patches/mesa-85fda3b-loop-fmad.patch"
fi

if ! git -C mesa apply -R --check "$WORK/patches/mesa-85fda3b-loop-fmad.patch"; then
  echo "Mesa needs the loop-fmad patch. Save local changes before preparing again with --force." >&2
  exit 1
fi

BREW_PREFIX="$(brew --prefix 2>/dev/null || ([ -x /opt/homebrew/bin/brew ] && echo /opt/homebrew || echo /usr/local))"

if [ ! -x venv/bin/python3 ]; then
  # Mesa's meson.build needs Python >= 3.10; macOS's /usr/bin/python3 is 3.9, so use Homebrew's.
  "$BREW_PREFIX/bin/python3" -m venv venv
  venv/bin/pip install -q mako pyyaml packaging
fi

export PATH="$WORK/venv/bin:$BREW_PREFIX/opt/bison/bin:$BREW_PREFIX/bin:$PATH"
if [ ! -f build-mesa-arm64e/build.ninja ]; then
  SDK=$(xcrun --sdk macosx --show-sdk-path)
  MESON_ARGS=(
    -Dbuildtype=release -Dplatforms= -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dglx=disabled -Degl=disabled
    -Dopengl=true -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dshared-llvm=disabled -Dfreedreno-kmds=
    -Dtools=freedreno -Dxmlconfig=disabled -Dzstd=disabled -Dexpat=disabled -Dlibunwind=disabled -Dvalgrind=disabled
  )
  if [ "$(uname -m)" = "x86_64" ]; then
    cat > "$WORK/mesa-cross.ini" <<CROSS_EOF
[binaries]
c = ['xcrun', 'clang']
cpp = ['xcrun', 'clang++']
objc = ['xcrun', 'clang']
objcpp = ['xcrun', 'clang++']
ar = ['xcrun', 'ar']
strip = ['xcrun', 'strip']
python = '$WORK/venv/bin/python3'
python3 = '$WORK/venv/bin/python3'

[built-in options]
c_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '$SDK']
cpp_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '$SDK']
objc_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '$SDK']
objcpp_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '$SDK']
c_link_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '$SDK']
cpp_link_args = ['-target', 'arm64e-apple-macos27.0', '-isysroot', '$SDK']

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64e'
endian = 'little'
CROSS_EOF
    CC="xcrun clang" CXX="xcrun clang++" \
    meson setup build-mesa-arm64e mesa --cross-file "$WORK/mesa-cross.ini" "${MESON_ARGS[@]}"
  else
    printf "[binaries]\npython = '%s'\npython3 = '%s'\n" "$WORK/venv/bin/python3" "$WORK/venv/bin/python3" > "$WORK/mesa-native.ini"
    CC="xcrun clang" CXX="xcrun clang++" \
    CFLAGS="-target arm64e-apple-macos27.0 -isysroot $SDK" CXXFLAGS="-target arm64e-apple-macos27.0 -isysroot $SDK" \
    LDFLAGS="-target arm64e-apple-macos27.0 -isysroot $SDK" \
    meson setup build-mesa-arm64e mesa --native-file "$WORK/mesa-native.ini" "${MESON_ARGS[@]}"
  fi
fi
ninja -C build-mesa-arm64e \
  src/c11/impl/libmesa_util_c11.a src/compiler/isaspec/libisaspec.a src/compiler/libcompiler.a \
  src/compiler/nir/libnir.a src/freedreno/common/libfreedreno_common.a src/freedreno/ir3/libfreedreno_ir3.a \
  src/freedreno/isa/libir3decode.a src/freedreno/isa/libir3encode.a src/util/blake3/libblake3.a \
  src/util/libmesa_util.a src/util/libmesa_util_simd.a
echo "~/$WORK_DIR ready: NativeMetal f884d7e + v59 + compat + fixes, Mesa 85fda3b + ir3 fixes"
REMOTE_EOF
