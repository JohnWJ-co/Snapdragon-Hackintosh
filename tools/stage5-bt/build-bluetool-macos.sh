#!/usr/bin/env bash
# Build or cross-compile x1e-bluetool (arm64, macOS 15+ ABI) -> build/stage5-bt/x1e-bluetool
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/build/stage5-bt"
mkdir -p "$OUT"

if [[ "$(uname -s)" == "Darwin" ]]; then
  SDK="${MACOS_SDK:-$(xcrun --sdk macosx --show-sdk-path)}"
  /usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" -Os -Wall -Wextra -Werror -fblocks \
    -o "$OUT/x1e-bluetool" "$ROOT/tools/stage5-bt/x1e-bluetool.c"
  codesign --force --sign - --timestamp=none "$OUT/x1e-bluetool"
else
  SDK="${MACOS_SDK:-$HOME/Documents/Github/xnulinux-dvm/toolchains/sdks/MacOSX26.1.sdk}"
  /usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" -fuse-ld=lld -Os -Wall -Wextra -Werror -fblocks \
    -o "$OUT/x1e-bluetool" "$ROOT/tools/stage5-bt/x1e-bluetool.c"
fi
file "$OUT/x1e-bluetool"
