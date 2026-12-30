#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Apple Silicon host with the macOS 27 SDK. No driver installation required.
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d "${TMPDIR:-/tmp}/photos-xr.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
SDK="$(xcrun --sdk macosx --show-sdk-path)"
cxx_inc=()
if [[ -d "$SDK/usr/include/c++/v1" ]]; then
    cxx_inc=(-cxx-isystem "$SDK/usr/include/c++/v1")
fi
flags=(-isysroot "$SDK" "${cxx_inc[@]}" -std=c++20 -O2 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all)
frameworks=(-framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics -framework QuartzCore -framework AppKit)
xcrun clang++ "${flags[@]}" test_pixels.cpp -o "$work/pixels"
"$work/pixels"
for test in gallery store; do
    xcrun clang++ "${flags[@]}" -fobjc-arc -Wno-deprecated-declarations \
        "test_$test.mm" "${frameworks[@]}" -o "$work/$test"
    "$work/$test"
done
