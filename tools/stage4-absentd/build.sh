#!/usr/bin/env bash
# 构建或交叉编译 x1e-absentd（arm64，macOS 15+ ABI），产物 build/stage4-absentd/x1e-absentd。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/build/stage4-absentd"
mkdir -p "$OUT"

if [[ "$(uname -s)" == "Darwin" ]]; then
  SDK="${MACOS_SDK:-$(xcrun --sdk macosx --show-sdk-path)}"
  /usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" -Os -Wall -Wextra -Werror -fblocks \
    -framework CoreFoundation -o "$OUT/x1e-absentd" "$ROOT/tools/stage4-absentd/absentd.c"
  codesign --force --sign - --timestamp=none "$OUT/x1e-absentd"
else
  SDK="${MACOS_SDK:-$HOME/Documents/Github/xnulinux-dvm/toolchains/sdks/MacOSX26.1.sdk}"
  /usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" -fuse-ld=lld -Os -Wall -Wextra -Werror -fblocks \
    -framework CoreFoundation -o "$OUT/x1e-absentd" "$ROOT/tools/stage4-absentd/absentd.c"
fi
file "$OUT/x1e-absentd"
