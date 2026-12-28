# Steps E1a, E1b and E2. Runs on the lab target's Windows. Adds \EFI\UniXNU\EL2B\ and one menu entry, then arms ONE boot.
# The test menu starts the check by itself after the timeout; restore puts the old menu back.
# BootOrder, kernels and firmware partitions are left alone. It never restarts the machine.
#   -Mode control : EL1 run with the same files, proves that the package and the screen output work
#   -Mode el2     : the EL2 run
#   -Mode restore : put the previous menu back (test files stay, unused)
param(
    [Parameter(Mandatory)][ValidateSet('control','el2','restore')][string]$Mode,
    [int]$DiskNumber = 0,
    [int]$PartitionNumber = 0,
    [long]$ExpectedOffset = 0,
    [long]$ExpectedSize = 0,
    [string]$ExpectedLabel = ''
)
if ($PartitionNumber -le 0 -or $ExpectedOffset -le 0 -or $ExpectedSize -le 0 -or !$ExpectedLabel) {
    throw 'Pass -DiskNumber, -PartitionNumber, -ExpectedOffset, -ExpectedSize and -ExpectedLabel explicitly for your lab ESP'
}
$ErrorActionPreference = 'Stop'
$stage = 'C:\x1e-el2-e1a'
$arm = $Mode -ne 'restore'
function Read-Hash($p) { (Get-FileHash -Algorithm SHA256 -LiteralPath $p).Hash.ToLower() }
function Read-Firmware { $c = (bcdedit /enum firmware) -join "`n"; if ($LASTEXITCODE -ne 0) { throw 'Cannot read firmware entries' }; $c }

$hashes = @{}
foreach ($line in Get-Content "$stage\manifest.txt") {
    $hash, $file = $line -split '\s+', 2
    if ($file -notmatch '^[a-z0-9.-]+$' -or (Read-Hash "$stage\$file") -ne $hash) { throw "Staging mismatch $file" }
    $hashes[$file] = $hash
}
$part = Get-Partition -DiskNumber $DiskNumber -PartitionNumber $PartitionNumber
if ($part.Offset -ne $ExpectedOffset -or $part.Size -ne $ExpectedSize -or $part.Type -ne 'System') { throw 'Unexpected lab ESP' }
$before = Read-Firmware
$entries = @()
foreach ($block in ($before -split "`n\s*`n")) {
    if ($block -match '\\EFI\\UniXNU\\' -and $block -match '(\{[0-9a-f-]{36}\})') { $entries += $Matches[1] }
}
if ($entries.Count -ne 1) { throw 'Expected one UniXNU boot entry' }
if ($arm -and $before -match '(?im)^bootsequence\s+') { throw 'A one-time start is already pending' }
if ($arm) { $before | Out-File -Encoding utf8 "$stage\firmware-before-$Mode.txt" }

$mounted = $false
try {
    if ($part.DriveLetter) { $drive = $part.DriveLetter }
    else {
        if (Test-Path 'S:\') { throw 'S: is busy' }
        $part | Add-PartitionAccessPath -AccessPath 'S:\'; $mounted = $true; $drive = 'S'
    }
    $vol = Get-Volume -DriveLetter $drive
    if ($vol.FileSystemLabel -ne $ExpectedLabel -or $vol.FileSystem -ne 'FAT32') { throw 'Not the expected lab volume' }
    if ($vol.SizeRemaining -lt 200MB) { throw 'Not enough space' }
    $root = "${drive}:\EFI\UniXNU"; $config = "$root\unixnu.toml"
    $now = Read-Hash $config
    if ($now -notin @($hashes['live.toml'], $hashes['control.toml'], $hashes['el2.toml'])) { throw "Menu was changed by someone else: $now" }
    if ($arm) {
        $backup = "$root\menu-$($hashes['live.toml']).bak"
        if (!(Test-Path $backup)) { Copy-Item "$stage\live.toml" $backup }
        if ((Read-Hash $backup) -ne $hashes['live.toml']) { throw 'Bad menu backup' }
        New-Item -ItemType Directory -Force "$root\EL2B" | Out-Null
        foreach ($f in $hashes.Keys | Where-Object { $_ -notlike '*.toml' } | Sort-Object) {
            $to = "$root\EL2B\$f"
            if (!(Test-Path $to) -or (Read-Hash $to) -ne $hashes[$f]) { Copy-Item "$stage\$f" $to -Force }
            if ((Read-Hash $to) -ne $hashes[$f]) { throw "Copy mismatch $f" }
        }
    }
    $want = if ($arm) { "$Mode.toml" } else { 'live.toml' }
    try {
        Copy-Item "$stage\$want" $config -Force
        if ((Read-Hash $config) -ne $hashes[$want]) { throw 'Menu mismatch' }
    } catch { Copy-Item "$stage\live.toml" $config -Force; throw }
    Write-Output "MENU=$want"
} finally { if ($mounted) { $part | Remove-PartitionAccessPath -AccessPath 'S:\' } }

if ($arm) {
    bcdedit /set '{fwbootmgr}' bootsequence $entries[0] | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'Failed to arm the one-shot boot' }
    $after = Read-Firmware
    if ($after -notmatch ('(?im)^bootsequence\s+' + [regex]::Escape($entries[0]))) { throw 'One-shot boot not visible' }
    if (($after -replace '(?im)^bootsequence[^\n]*\n', '') -ne $before) { throw 'Firmware list changed unexpectedly' }
    Write-Output 'ONESHOT_VERIFIED (not rebooted)'
}
