#!/bin/bash
# Writes the kernel changes back to patches/xnu-el2 and patches/drivers-el2, and proves that they rebuild both trees.
# usage: save-kernel-patches.sh        Reads build/xnu-el2 (EL2 kernel), build/xnu-el1c (EL1 control) and build/xnu-el1m (EL1 on our monitor); changes nothing there.
#   control = clean source + 0002-checks + drivers-el2/0001-checks          EL2 = control + 0001-native-el2 + drivers-el2/0002-native-el2
#   V1 = control + 0003-monitor + drivers-el2/0003-monitor
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd); B=$R/build/xnu-el2/build/xnu-x1e; C=$R/build/xnu-el1c/build/xnu-x1e; X=$R/patches/xnu-el2; D=$R/patches/drivers-el2
mkdir -p "$X" "$D"
git -C "$B/xnu" add -A -N .
git -C "$B/xnu" diff --no-ext-diff --src-prefix=a/ --dst-prefix=b/ -- osfmk/arm64 > "$X/0001-native-el2.patch"
git -C "$B/xnu" diff --no-ext-diff --src-prefix=a/ --dst-prefix=b/ -- . ':!osfmk/arm64' > "$X/0002-checks.patch"
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
mkdir -p "$t/x" "$t/a/ArmCpu" "$t/b/ArmCpu" "$t/p"; git -C "$B/platform" show HEAD:ArmCpu/ArmCpu.cpp > "$t/a/ArmCpu/ArmCpu.cpp"
part() { cp "$1" "$t/b/ArmCpu/ArmCpu.cpp"; (cd "$t" && diff -u --label a/ArmCpu/ArmCpu.cpp --label b/ArmCpu/ArmCpu.cpp a/ArmCpu/ArmCpu.cpp b/ArmCpu/ArmCpu.cpp || [ $? = 1 ]) > "$2"; cp "$1" "$t/a/ArmCpu/ArmCpu.cpp"; }
part "$C/platform/ArmCpu/ArmCpu.cpp" "$D/0001-checks.patch"; part "$B/platform/ArmCpu/ArmCpu.cpp" "$D/0002-native-el2.patch"
git -C "$B/xnu" archive HEAD osfmk pexpert bsd config iokit/Kernel | tar x -C "$t/x"; git -C "$B/platform" archive HEAD | tar x -C "$t/p"
patch -s -p1 -d "$t/x" < "$X/0002-checks.patch"; patch -s -p1 -d "$t/p" < "$D/0001-checks.patch"
diff -r "$t/x/osfmk" "$C/xnu/osfmk" && diff -r "$t/x/pexpert" "$C/xnu/pexpert" && diff -r "$t/x/bsd" "$C/xnu/bsd" && diff -r "$t/x/config" "$C/xnu/config" && diff -r "$t/x/iokit/Kernel" "$C/xnu/iokit/Kernel" && diff "$t/p/ArmCpu/ArmCpu.cpp" "$C/platform/ArmCpu/ArmCpu.cpp"
patch -s -p1 -d "$t/x" < "$X/0001-native-el2.patch"; patch -s -p1 -d "$t/p" < "$D/0002-native-el2.patch"
diff -r "$t/x/osfmk" "$B/xnu/osfmk" && diff -r "$t/x/pexpert" "$B/xnu/pexpert" && diff -r "$t/x/bsd" "$B/xnu/bsd" && diff -r "$t/x/config" "$B/xnu/config" && diff -r "$t/x/iokit/Kernel" "$B/xnu/iokit/Kernel" && diff "$t/p/ArmCpu/ArmCpu.cpp" "$B/platform/ArmCpu/ArmCpu.cpp"
M=$R/build/xnu-el1m/build/xnu-x1e
one() { (cd "$t" && mkdir -p m/a m/b && cp "$1" m/a/f && cp "$2" m/b/f && { diff -u --label "a/$3" --label "b/$3" m/a/f m/b/f || [ $? = 1 ]; }) > "$4"; }
mkdir "$t/n" && for w in a:"$C" b:"$M"; do mkdir "$t/n/${w%%:*}" && ln -s "${w#*:}/xnu/osfmk" "${w#*:}/xnu/pexpert" "${w#*:}/xnu/bsd" "$t/n/${w%%:*}/"; done
(cd "$t/n" && { diff -urN a/osfmk/ b/osfmk/ ; diff -urN a/pexpert/ b/pexpert/; diff -urN a/bsd/ b/bsd/; } | sed -E 's/^(---|\+\+\+) ([^\t]+)\t.*/\1 \2/; /^diff -urN/d; s#//#/#') > "$X/0003-monitor.patch" || true
one "$C/platform/ArmCpu/ArmCpu.cpp" "$M/platform/ArmCpu/ArmCpu.cpp" ArmCpu/ArmCpu.cpp "$D/0003-monitor.patch"
for d in config iokit/Kernel; do diff -rq "$C/xnu/$d" "$M/xnu/$d"; done
cp -r "$C/xnu/osfmk" "$C/xnu/pexpert" "$C/xnu/bsd" "$t/m/" && patch -s -p1 -d "$t/m" < "$X/0003-monitor.patch" && diff -rq "$t/m/osfmk" "$M/xnu/osfmk" && diff -rq "$t/m/pexpert" "$M/xnu/pexpert" && diff -rq "$t/m/bsd" "$M/xnu/bsd"
rm -f "$D/ArmCpu.patch"; wc -l "$X"/*.patch "$D"/*.patch; echo "patches rebuild both trees"
