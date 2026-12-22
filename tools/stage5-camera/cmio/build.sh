#!/usr/bin/env bash
# C5: cross-compile the CMIO camera extension and its installer app -> build/stage5-camera/X1E Camera Extension.app
# Signing happens on the target (codesign is there): sign the extension and its containing app separately.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
SRC="$ROOT/tools/stage5-camera/cmio"
SDK="${MACOS_SDK:-$HOME/Documents/Github/xnulinux-dvm/toolchains/sdks/MacOSX26.1.sdk}"
OUT="$ROOT/build/stage5-camera"
APP="$OUT/X1E Camera Extension.app"
EXT_ID=com.x1e.camera.sysext.Extension
EXT="$APP/Contents/Library/SystemExtensions/$EXT_ID.systemextension"
VERSION="${C5_VERSION:-2}"
# registerassistantservice: the Mach service name must start with one of the extension's App Groups (measured, 27.3)
APP_GROUP=com.x1e.camera
# launchd runs CMIO extensions under the system "cmioextension" sandbox profile whatever the entitlements say (measured);
# temporary-exception.sbpl is not honoured there (deny sysctl-write). Kept for the record; C5_SANDBOX=false changes nothing.
SANDBOX="${C5_SANDBOX:-true}"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$EXT/Contents/MacOS"
CC=(/usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" -fuse-ld=lld -O2 -Wall -Wextra -Werror -fobjc-arc)
"${CC[@]}" -framework Foundation -framework SystemExtensions -o "$APP/Contents/MacOS/X1ECameraInstaller" "$SRC/installer.m"
# Keep device and stream identities stable across local rebuilds.
ids="$OUT/camera-ids.h"
if [[ ! -s "$ids" ]]; then
  python3 - "$ids" <<'PYTHON'
import sys
import uuid
with open(sys.argv[1], 'x') as output:
    for name in ('DEVICE', 'STREAM'):
        print(f'#define X1E_CAMERA_{name} "{uuid.uuid4()}"', file=output)
PYTHON
fi
"${CC[@]}" -include "$ids" -Wno-unused-parameter -framework Foundation -framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
  -framework Accelerate -I"$ROOT/tools/stage5-camera" -o "$EXT/Contents/MacOS/$EXT_ID" "$SRC/X1ECameraExtension.m"

cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>com.x1e.camera.sysext</string>
  <key>CFBundleName</key><string>X1E Camera Extension</string>
  <key>CFBundleExecutable</key><string>X1ECameraInstaller</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>0.$VERSION</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>15.0</string>
  <key>LSUIElement</key><true/>
</dict></plist>
EOF
cat > "$EXT/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>$EXT_ID</string>
  <key>CFBundleName</key><string>X1E Camera</string>
  <key>CFBundleDisplayName</key><string>X1E Camera</string>
  <key>CFBundleExecutable</key><string>$EXT_ID</string>
  <key>CFBundlePackageType</key><string>SYSX</string>
  <key>CFBundleShortVersionString</key><string>0.$VERSION</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>15.0</string>
  <key>NSSystemExtensionUsageDescription</key><string>X1E front camera (OV02C10)</string>
  <key>CMIOExtension</key><dict>
    <key>CMIOExtensionMachServiceName</key><string>$APP_GROUP.service</string>
  </dict>
</dict></plist>
EOF
cat > "$OUT/c5-host.entitlements" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>com.apple.developer.system-extension.install</key><true/>
</dict></plist>
EOF
# The CMIO extension runs sandboxed; the kext interface is sysctl, which the app sandbox does not open by itself.
# The SBPL exception (honoured because AMFI is off on this machine) allows the two sysctls and the Mach service name.
cat > "$OUT/c5-ext.entitlements" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>com.apple.security.app-sandbox</key><$SANDBOX/>
  <key>com.apple.security.application-groups</key><array><string>$APP_GROUP</string></array>
  <key>com.apple.security.temporary-exception.sbpl</key><array>
    <string>(allow sysctl-read sysctl-write (sysctl-name-prefix "debug.x1e_camera"))</string>
    <string>(allow mach-register (global-name "$APP_GROUP.service"))</string>
  </array>
</dict></plist>
EOF
file "$APP/Contents/MacOS/X1ECameraInstaller" "$EXT/Contents/MacOS/$EXT_ID"
echo "built $APP"
