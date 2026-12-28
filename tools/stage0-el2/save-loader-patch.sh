#!/bin/bash
# Writes the edits in build/el2-efi/v1/b back to patches/efi/el2/0003-monitor.patch. build/el2-efi/v1/a is the loader with 0001 and 0002 only.
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); cd "$R/build/el2-efi/v1"
{ diff -urN a b || [ $? = 1 ]; } | sed -E 's/^(---|\+\+\+) ([^\t]+)\t.*/\1 \2/; /^diff -urN/d' > "$R/patches/efi/el2/0003-monitor.patch"
wc -l "$R/patches/efi/el2/0003-monitor.patch"
