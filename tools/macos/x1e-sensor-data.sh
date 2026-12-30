#!/bin/sh
# Data for the light sensor (automatic brightness), taken from the Windows of the same machine. Vendor files: do not commit or share them.
#
#   x1e-sensor-data.sh prepare /Volumes/Windows ~/x1e-sensors     read Windows, write the data to a new folder
#   sudo x1e-sensor-data.sh install ~/x1e-sensors                 put it next to the ADSP firmware; restart afterwards
#   sudo x1e-sensor-data.sh undo                                  move it aside again
#
# D=<folder> uses another target, to rehearse without root.
set -eu
T=${D:-/private/var/firmware/qcom/x1e80100/LENOVO/83ED}
PARTS="sensors persist persist-list"
die() { echo "FAILED: $1" >&2; exit 1; }
usage() { sed -n '4,8s/^# \{0,1\}//p' "$0" >&2; exit 2; }

prepare() {
  R="$1/Windows/System32"; O=$2
  [ -d "$R" ] || die "no Windows at $1"
  [ ! -e "$O" ] || die "$O exists"
  # Windows keeps older versions of a driver; the newest folder is the one in use.
  C=$(ls -dt "$R"/DriverStore/FileRepository/qcsensorsconfigcrd8380.inf_arm64_*/json.lst 2>/dev/null | head -1)
  [ -n "$C" ] || die "no qcsensorsconfigcrd8380 driver with a json.lst in $R"
  P="$R/drivers/DriverData/Qualcomm/fastRPC/persist"
  [ -n "$(ls -A "$P/sensors/registry/registry" 2>/dev/null)" ] || die "no sensor registry in $P. Windows writes it: start Windows once, then try again"

  mkdir "$O" "$O/data"; cd "$O/data"
  cp -R "$(dirname "$C")" sensors; cp -R "$P" persist
  chmod -R u+w sensors persist
  [ -z "$(find sensors persist -type l)" ] || die "unexpected links in the Windows folders"

  # The DSP takes a carriage return as part of a file name, so text files must end their lines with LF only.
  find sensors persist -type f ! -name '*.pb' ! -name '*.cat' ! -name '*.bin' -exec \
    perl -e 'for my $f (@ARGV) { open(my $i, "<:raw", $f) or die "$f: $!"; local $/; my $s = <$i> // ""; close $i;
      next if $s =~ /\0/ or $s !~ s/\r\n/\n/g; open(my $o, ">:raw", $f) or die "$f: $!"; print $o $s; close($o) or die "$f: $!"; }' {} +

  # The kernel reads the names in a folder from a list.
  (cd persist && find . -type d) | while IFS= read -r d; do
    mkdir -p "persist-list/$d"; ls -A "persist/$d" > "persist-list/$d/.dirlist"
  done
  find $PARTS -type f -print0 | LC_ALL=C sort -z | xargs -0 shasum -a 256 > ../data.sum
  echo "OK: $(wc -l < ../data.sum | tr -d ' ') files in $O, from $(basename "$(dirname "$C")")"
}

root() { [ -n "${D:-}" ] || [ "$(id -u)" = 0 ] || die "run with sudo"; [ -d "$T" ] || die "no $T: install the ADSP firmware first"; }

install_data() {
  root; I=$(cd "$1" && pwd)
  (cd "$I/data" && shasum -a 256 -c "$I/data.sum" >/dev/null) || die "$I/data differs from data.sum"
  for d in $PARTS; do [ ! -e "$T/$d" ] || die "$T/$d exists; run undo first"; done
  N="$T/.sensors-new-$$"; mkdir "$N"; cp -R "$I/data/." "$N/"
  (cd "$N" && shasum -a 256 -c "$I/data.sum" >/dev/null) || die "bad copy in $N"
  find "$N" -type d -exec chmod 755 {} +; find "$N" -type f -exec chmod 644 {} +
  [ -n "${D:-}" ] || chown -R root:wheel "$N"
  for d in $PARTS; do mv "$N/$d" "$T/$d"; done
  rmdir "$N"; echo "OK: installed in $T. Restart to use it"
}

undo() {
  root; B="$T/.sensors-removed-$(date +%Y%m%d-%H%M%S)"; mkdir "$B"
  for d in $PARTS; do [ ! -d "$T/$d" ] || mv "$T/$d" "$B/$d"; done
  echo "OK: moved to $B"
}

case "${1:-}" in
  prepare) [ $# = 3 ] || usage; prepare "$2" "$3" ;;
  install) [ $# = 2 ] || usage; install_data "$2" ;;
  undo) undo ;;
  *) usage ;;
esac
