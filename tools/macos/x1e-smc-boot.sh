#!/bin/sh
# Post-boot activation of minimal AppleSMC stand-in (B4) after early matching settles.
set -eu

i=0
while [ "$i" -lt 30 ]; do
    if pgrep -x WindowServer >/dev/null 2>&1 &&
       pgrep -x powerd >/dev/null 2>&1 &&
       ioreg -r -c AppleSmartBattery -d 1 | grep -q AppleSmartBattery; then
        break
    fi
    sleep 2
    i=$((i + 1))
done

if [ "$i" -eq 30 ]; then
    echo "Battery services did not become ready" >&2
    exit 1
fi
sleep 5
printf '%s enabling debug.x1e_smc: ' "$(date '+%Y-%m-%d %H:%M:%S')"
/usr/sbin/sysctl -w debug.x1e_smc=1

# Keep macOS PowerLog from polling the SMC stand-in: without SMCMonitorCadence=0,
# PerfPowerServices spins at ~100% of one core (hot CPU, fan stays loud).
POWERLOG_PLIST="/Library/Preferences/com.apple.powerlogd.plist"
if [ "$(/usr/bin/defaults read "$POWERLOG_PLIST" SMCMonitorCadence 2>/dev/null || echo unset)" != "0" ]; then
    /usr/bin/defaults write "$POWERLOG_PLIST" SMCMonitorCadence -int 0
    if /bin/launchctl print system/com.apple.PerfPowerServices >/dev/null 2>&1; then
        /bin/launchctl kickstart -k system/com.apple.PerfPowerServices 2>/dev/null ||
            /usr/bin/killall PerfPowerServices 2>/dev/null || true
    fi
    echo "SMCMonitorCadence=0 written; PerfPowerServices restarted"
fi
