#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Offline macOS test. Arguments are local system .espresso.net paths.
set -euo pipefail
umask 077
cd "$(dirname "$0")/.."
scratch=$(mktemp -d "${TMPDIR:-/tmp}/aned.XXXXXXXX")
mkdir -p "$scratch"/{cache,tools/cdsp-npu/{ane_system,ane_bridge,tests},tools/stage1-kc/native-cdsp}
cp ../stage1-kc/native-cdsp/X1ECdspAbi.h "$scratch/tools/stage1-kc/native-cdsp/"
cp x1e_npu.h npu_graph.h "$scratch/tools/cdsp-npu/"
cp tests/test_aned_cache.mm "$scratch/tools/cdsp-npu/tests/"
# ANED_DEVICE=1 builds a probe for the machine with the NPU: it uses the running x1e-npud, reads surfaces the way the service
# does, and keeps its files in ANED_ROOT there. Point X1E_CDSPRPC_PATH at the installed libcdsprpc.dylib.
export ANED_TEST_ROOT=${ANED_ROOT:-$scratch/cache}
for src in ane_system/x1e_aned.mm ane_bridge/*.hpp ane_bridge/x1e_ane_stats.h; do
    perl -pe 's{/(?:private/)?var/(?:db/x1e-ane|run|firmware)|/usr/local}{$ENV{ANED_TEST_ROOT}}g;
              if ($ENV{ANED_FORCE_BNNS} && $ARGV =~ /x1e_aned[.]mm$/) {
                  s/auto cp = x1e_ane::compile_cpu_mil_from_url\(url, nullptr, -1, true\);/auto cp = std::make_shared<x1e_ane::CpuMilProgram>(); cp->fail_reason = "offline BNNS comparison";/;
              }
              if ($ENV{ANED_CROSS} && $ARGV =~ /X1EAne(?:BnnsMil|EspressoCpu)/) {
                  s/IOSurfaceLookup/offline_lookup/g;
                  s/dsp_query_iosurface_size/offline_query/g;
                  s/dsp_read_iosurface_bytes/offline_read/g;
                  s/dsp_write_iosurface_bytes/offline_write/g;
              }
              if ($ENV{ANED_DEVICE}) {
                  s/IOSurfaceLookup/device_lookup/g;
              } else {
                  s/x1e_ane::prepare_plan_on_dsp\(prog->npu_plan\)/false/g;
              }' "$src" > "$scratch/tools/cdsp-npu/$src"
done
cd "$scratch/tools/cdsp-npu"
flags=()
if [[ ${TSAN:-0} == 1 ]]; then flags=(-fsanitize=thread -g); fi
if [[ ${ANED_CROSS:-0} == 1 ]]; then flags+=(-DX1E_ANED_MOCK_SURFACES); fi
if [[ ${ANED_DEVICE:-0} == 1 ]]; then flags+=(-DX1E_ANED_DEVICE); fi
clang++ -arch arm64 -std=c++17 -O1 -DACCELERATE_NEW_LAPACK -DX1E_ANED_OFFLINE -fobjc-arc \
    ${flags[@]+"${flags[@]}"} tests/test_aned_cache.mm -framework Foundation -framework IOSurface \
    -framework IOKit -framework CoreFoundation -framework Accelerate -o probe
# ANED_CLIENT=1 probe <net> [configuration] is run once per network, in a process of its own.
if [[ ${ANED_BUILD_ONLY:-0} == 1 ]]; then echo "$PWD/probe"; exit; fi
./probe "$@"
