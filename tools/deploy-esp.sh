#!/usr/bin/env bash
# Copy UniXNU + DarwinBoot + the kernel collection onto the ESP from Linux on the Yoga, and arm a one-shot BootNext.
# It never touches BootOrder, firmware partitions, or files outside <ESP>/EFI/UniXNU/ (which it backs up first).
#
#   sudo tools/deploy-esp.sh [--esp /boot] [--no-bootnext] [--kc-profile legacy|26C60|26C60-control]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
EFI_OUT="$ROOT/build/efi"
KC_OUT="$EFI_OUT"
ESP=""
BOOTNEXT=1
while [ $# -gt 0 ]; do
  case "$1" in
    --kc-profile)
      case "$2" in
        legacy) KC_OUT="$EFI_OUT" ;;
        26C60|26C60-control) KC_OUT="$ROOT/build/xnu-x1e/$2/efi" ;;
        *) echo "Unknown KC profile: $2" >&2; exit 2 ;;
      esac
      shift 2 ;;
    --esp) ESP="$2"; shift 2 ;;
    --no-bootnext) BOOTNEXT=0; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
[ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
if [ -z "$ESP" ]; then
  for c in /boot /efi /boot/efi; do
    if mountpoint -q "$c" && [ "$(findmnt -no FSTYPE "$c")" = vfat ] && [ -d "$c/EFI" ]; then ESP="$c"; break; fi
  done
fi
[ -n "$ESP" ] && [ -d "$ESP/EFI" ] || { echo "ESP not found; pass --esp <mountpoint>" >&2; exit 1; }

DST="$ESP/EFI/UniXNU"
payloads=(kc-x1e.macho kc-x1e.macho.adt kc-x1e.macho.trustcache)
if [[ -f "$KC_OUT/kc-x1e.macho.gpuaddon" || "$KC_OUT" != "$EFI_OUT" ]]; then
  payloads+=(kc-x1e.macho.gpuaddon)
fi
sources=("$EFI_OUT/UniXNU.efi" "$EFI_OUT/DarwinBoot.efi" "${payloads[@]/#/$KC_OUT/}")
for f in "${sources[@]}"; do
  [ -s "$f" ] || { echo "missing or empty $f (build it first)" >&2; exit 1; }
done
python3 "$ROOT/tools/check-bootargs-len.py" "$ROOT/config/unixnu.toml"
TOTAL=$(du -cb "${sources[@]}" | tail -1 | cut -f1)
FREE=$(( $(stat -f -c '%a*%S' "$ESP") ))
echo "ESP $ESP: need $((TOTAL / 1048576)) MiB, free $((FREE / 1048576)) MiB"
[ "$FREE" -gt $((TOTAL + 8 * 1048576)) ] || { echo "not enough space on the ESP" >&2; exit 1; }

if [ -d "$DST" ]; then
  BK="$ROOT/build/esp-backup/UniXNU-$(date +%Y%m%d-%H%M%S)"
  mkdir -p "$BK"; cp -a "$DST/." "$BK/"; echo "backed up $DST -> $BK"
fi
mkdir -p "$DST/Drivers" "$DST/Payloads"
install -m 644 "$EFI_OUT/UniXNU.efi" "$DST/UniXNU.efi"
install -m 644 "$EFI_OUT/DarwinBoot.efi" "$DST/Drivers/DarwinBoot.efi"
for f in "${payloads[@]}"; do
  install -m 644 "$KC_OUT/$f" "$DST/Payloads/$f"
done
install -m 644 "$ROOT/config/unixnu.toml" "$DST/unixnu.toml"
sync
targets=("$DST/UniXNU.efi" "$DST/Drivers/DarwinBoot.efi" "${payloads[@]/#/$DST/Payloads/}")
for i in "${!sources[@]}"; do
  src_hash=$(sha256sum < "${sources[i]}")
  dst_hash=$(sha256sum < "${targets[i]}")
  [[ "$src_hash" == "$dst_hash" ]] || { echo "SHA-256 mismatch: ${targets[i]}" >&2; exit 1; }
done
echo "SHA-256 verified"

[ "$BOOTNEXT" = 1 ] || exit 0
command -v efibootmgr >/dev/null || { echo "install efibootmgr to arm BootNext" >&2; exit 1; }
NUM=$(efibootmgr -v | awk 'tolower($0) ~ /\\efi\\unixnu\\unixnu.efi/ {sub(/^Boot/, "", $1); sub(/\*.*/, "", $1); print $1; exit}')
if [ -z "$NUM" ]; then
  SRC=$(findmnt -no SOURCE "$ESP")
  DISK="/dev/$(lsblk -no PKNAME "$SRC")"
  PART=$(cat "/sys/class/block/$(basename "$SRC")/partition")
  # --create-only: add the entry WITHOUT putting it into BootOrder
  efibootmgr --create-only --disk "$DISK" --part "$PART" --label "UniXNU (macOS)" --loader '\EFI\UniXNU\UniXNU.efi' >/dev/null
  NUM=$(efibootmgr -v | awk 'tolower($0) ~ /\\efi\\unixnu\\unixnu.efi/ {sub(/^Boot/, "", $1); sub(/\*.*/, "", $1); print $1; exit}')
fi
efibootmgr --bootnext "$NUM" >/dev/null
echo "BootNext=$NUM (one shot). BootOrder unchanged: $(efibootmgr | awk '/^BootOrder/ {print $2}')"
echo "Reboot to start macOS; the next boot after that returns to your normal OS."
