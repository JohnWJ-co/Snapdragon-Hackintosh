#!/bin/bash
# Clean-room launcher for OrbStack on X1E80100 EL2 macOS using libx1ehv.
# Preserves the untouched Apple Developer ID signature of /Applications/OrbStack.app.
set -euo pipefail

X1E_HV_ROOT="${X1E_HV_ROOT:-/usr/local/lib/x1ehv}"
X1E_STATFS_MAX_GIB="${X1E_STATFS_MAX_GIB:-64}"

if [ ! -f "$X1E_HV_ROOT/Hypervisor.framework/Versions/A/Hypervisor" ]; then
  echo "error: clean-room Hypervisor.framework not found under $X1E_HV_ROOT" >&2
  exit 1
fi

export DYLD_FRAMEWORK_PATH="$X1E_HV_ROOT"
if [ -f "$X1E_HV_ROOT/libx1e_va39_compat.dylib" ]; then
  export DYLD_INSERT_LIBRARIES="$X1E_HV_ROOT/libx1e_va39_compat.dylib"
  export X1E_STATFS_MAX_GIB
fi

exec /Applications/OrbStack.app/Contents/MacOS/OrbStack "$@"
