#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")/.."
clang++ -std=c++17 -arch arm64 -O2 -DACCELERATE_NEW_LAPACK -fobjc-arc tests/npu-replay.mm -o npu-replay \
    -framework Foundation -framework Accelerate -framework IOSurface -framework IOKit -framework Vision \
    -framework SoundAnalysis -framework CoreML -framework AVFoundation -framework CoreVideo \
    -framework CoreGraphics -framework CoreText
codesign --force --sign - npu-replay
codesign --verify --strict npu-replay
