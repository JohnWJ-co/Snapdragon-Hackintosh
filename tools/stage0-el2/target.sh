#!/bin/bash
# Drives steps E1a, E1b and E2 on the lab target from this Linux host, over SSH to its Windows.
#   status              read only: menu, free space, pending one-shot, battery
#   push                copy the staged files to C:\x1e-el2-e1a        (writes to C:)
#   control|el2|restore run deploy-e1a.ps1 with that mode              (writes to the lab ESP)
#   off                 full shutdown, so that the next start is a cold one
# Everything except status needs the user's go-ahead, with the user next to the machine.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); STAGE=$HERE/../../build/el2-e1a-stage
IP="${WIN_IP:?set WIN_IP (target Windows IP)}"
WIN_USER="${WIN_USER:-Administrator}"
KEY="${X1E_LAB_KEY:-$HOME/.ssh/id_ed25519}"
O=(-i "$KEY" -o IdentitiesOnly=yes -o ConnectTimeout=8 -o BatchMode=yes)
ps() { local c; c=$(iconv -f utf-8 -t utf-16le | base64 -w0); ssh "${O[@]}" "$WIN_USER@$IP" "powershell -NoProfile -EncodedCommand $c" 2>&1 | iconv -f gbk -t utf-8 -c; }
case "${1:-}" in
status) ps <<'PS'
$ProgressPreference = 'SilentlyContinue'
$p = Get-Partition -DiskNumber 0 -PartitionNumber 4
$d = @($p.AccessPaths | ? { $_ -like '\\?\Volume*' })[0] + 'EFI\UniXNU\'
$s = [IO.File]::Open($d + 'unixnu.toml', 'Open', 'Read', 'ReadWrite'); $h = [Security.Cryptography.SHA256]::Create().ComputeHash($s); $s.Close()
'menu ' + (($h | % { $_.ToString('x2') }) -join '')
if ([IO.Directory]::Exists($d + 'EL2B')) { 'EL2B ' + (([IO.Directory]::GetFiles($d + 'EL2B') | % { [IO.Path]::GetFileName($_) }) -join ' ') } else { 'EL2B not there' }
"ESP free $([int]((Get-Volume -Partition $p).SizeRemaining / 1MB)) MB"
"one-shot pending: " + (((bcdedit /enum firmware) -join "`n") -match '(?im)^bootsequence\s+')
$b = Get-CimInstance Win32_Battery; "battery $($b.EstimatedChargeRemaining)%, on mains: $($b.BatteryStatus -eq 2)"
"windows up since $((Get-CimInstance Win32_OperatingSystem).LastBootUpTime)"
PS
    echo "menus here:"; grep toml "$STAGE/manifest.txt" ;;
push)
    (cd "$STAGE" && sha256sum -c --quiet manifest.txt)
    echo "New-Item -ItemType Directory -Force 'C:\\x1e-el2-e1a' | Out-Null" | ps
    scp "${O[@]}" "$STAGE"/* "$HERE/deploy-e1a.ps1" "$WIN_USER@$IP:C:/x1e-el2-e1a/"
    ps <<'PS'
foreach ($l in Get-Content C:\x1e-el2-e1a\manifest.txt) { $h, $f = $l -split '\s+', 2; if ((Get-FileHash "C:\x1e-el2-e1a\$f").Hash.ToLower() -ne $h) { "BAD $f"; exit 1 } }; 'all files match'
PS
    ;;
control|el2|restore) echo "powershell -NoProfile -ExecutionPolicy Bypass -File C:\\x1e-el2-e1a\\deploy-e1a.ps1 -Mode $1" | ps ;;
off) echo "shutdown /s /t 5" | ps ;;
*) sed -n '2,8p' "$0"; exit 2 ;;
esac
