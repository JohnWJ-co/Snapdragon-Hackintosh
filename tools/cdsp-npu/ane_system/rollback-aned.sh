#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One-click rollback from x1e-aned back to stock Apple com.apple.aned / com.apple.aneuserd.
set -euo pipefail

PLIST_DST="/Library/LaunchDaemons/com.x1e.aned.plist"
DISABLED_DB="/private/var/db/com.apple.xpc.launchd/disabled.plist"
DISABLED_BAK="/private/var/db/x1e-ane-backup-disabled.plist"

sudo launchctl bootout system/com.x1e.aned 2>/dev/null || true
if sudo launchctl print system/com.x1e.aned >/dev/null 2>&1; then
    echo 'x1e-aned is still loaded. Stop it before restoring the Apple services.' >&2
    exit 1
fi
sudo rm -f "$PLIST_DST"
sudo launchctl enable system/com.apple.aned
sudo launchctl enable system/com.apple.aneuserd

if [ -f "$DISABLED_BAK" ]; then
    echo "Backup exists at $DISABLED_BAK (left intact; stock services re-enabled)."
fi
sudo launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.aned.plist 2>/dev/null || true
sudo launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.aneuserd.plist 2>/dev/null || true
