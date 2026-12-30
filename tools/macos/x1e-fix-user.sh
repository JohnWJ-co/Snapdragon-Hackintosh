#!/bin/bash
# Give a new local account a working password on a Mac without a SEP, and skip the first-login assistant that never returns there.
# usage: sudo bash tools/macos/x1e-fix-user.sh NAME [REFERENCE_USER]
# REFERENCE_USER is an account that has logged in before, by default the one that runs sudo. Its Setup Assistant state is copied.
set -u; umask 077
U=${1:-}; R=${2:-${SUDO_USER:-}}
no(){ echo; echo "✗ $*"; echo FIXUSER_FAILED; exit 1; }
[ "$(id -u)" = 0 ] || no "需要用 sudo 运行"
[[ "$U" =~ ^[a-z_][a-z0-9_.-]*$ ]] && [ -n "$R" ] && [ "$U" != "$R" ] || no "用户名不对"
N=$(dscl . -read "/Users/$U" UniqueID 2>/dev/null | awk '{print $2}'); [ "${N:-0}" -gt 501 ] || no "没有找到这个新账户"
H=/Users/$U; [ "$(dscl . -read "/Users/$U" NFSHomeDirectory | awk '{print $2}')" = "$H" ] && [ -d "$H" ] && [ ! -L "$H" ] || no "个人目录不对"
has(){ dscl . -read "/Users/$U" dsAttrTypeNative:ShadowHashData 2>/dev/null | grep -q 62706c69; }   # "bpli"
if has; then echo "现状：账户里有密码数据，将用新密码替换"; else echo "现状：账户里没有密码数据（这就是登录失败的原因）"; fi
RP=/Users/$R/Library/Preferences/com.apple.SetupAssistant.plist; [ -f "$RP" ] || no "缺少参考设置"
T=$(mktemp -d /var/root/x1e-user.XXXXXX) || no "无法建立临时目录"; trap 'rm -rf "$T"' EXIT
B=/var/root/x1e-user-backup-$U-$(date +%Y%m%d-%H%M%S); mkdir "$B" || no "无法建立备份"
dscl -raw . -read "/Users/$U" > "$B/record.txt" 2>&1; cp -p "$H"/Library/Preferences/com.apple.{SetupAssistant,loginwindow}.plist "$B/" 2>/dev/null
echo; echo "为账户 $U 设置登录密码（只用英文字母、数字、符号，至少 4 位；输入时不显示）"
while :; do
  IFS= read -r -s -p "新密码: " P || no "已取消"; echo; IFS= read -r -s -p "再输一次: " Q || no "已取消"; echo
  if [ "$P" != "$Q" ]; then echo "两次不一样，请重来"; continue; fi
  if [ "${#P}" -lt 4 ] || printf %s "$P" | LC_ALL=C grep -q '[^ -~]'; then echo "太短，或含有中文等字符，请重来"; continue; fi
  break
done
cat > "$T/h.pl" <<'PERL'
#!/usr/bin/perl
# stdin: password (one line). argv[0]: optional salt in hex (tests only). Writes the ShadowHashData plist (XML) to stdout.
use strict; use warnings; use Digest::SHA qw(hmac_sha512); use MIME::Base64;
my $pw = <STDIN>; chomp $pw; my ($salt, $it) = ('', 45000);
if (@ARGV) { $salt = pack('H*', $ARGV[0]); }
else { open(my $r, '<:raw', '/dev/urandom') or die; read($r, $salt, 32) == 32 or die; }
my $out = '';
for my $i (1, 2) {
    my $u = hmac_sha512($salt . pack('N', $i), $pw); my $t = $u;
    for (2 .. $it) { $u = hmac_sha512($u, $pw); $t ^= $u; }
    $out .= $t;
}
my ($e, $s) = (encode_base64($out, ''), encode_base64($salt, ''));
print qq(<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n<plist version="1.0"><dict><key>SALTED-SHA512-PBKDF2</key><dict><key>entropy</key><data>$e</data><key>iterations</key><integer>$it</integer><key>salt</key><data>$s</data></dict></dict></plist>\n);
PERL
printf '%s\n' "$P" | /usr/bin/perl "$T/h.pl" > "$T/shadow.plist" && plutil -convert binary1 "$T/shadow.plist" || no "计算密码记录失败"
P=; Q=
undo(){ dscl . -delete "/Users/$U" dsAttrTypeNative:ShadowHashData; } 2>/dev/null
DB=/private/var/db/dslocal/nodes/Default/users/$U.plist
direct(){ # write the record file itself, then let opendirectoryd read it again
  cp -p "$DB" "$B/dslocal.plist" && cp "$DB" "$T/u.plist" || return 1
  plutil -remove ShadowHashData "$T/u.plist" >/dev/null 2>&1
  plutil -insert ShadowHashData -array "$T/u.plist" && plutil -insert ShadowHashData.0 -data "$(base64 < "$T/shadow.plist" | tr -d '\n')" "$T/u.plist" && plutil -convert binary1 "$T/u.plist" || return 1
  cat "$T/u.plist" > "$DB" || return 1
  killall opendirectoryd; for i in 1 2 3 4 5 6 7 8 9 10; do sleep 1; has && return 0; done; return 1; }
dscl . -delete "/Users/$U" dsAttrTypeNative:ShadowHashData 2>/dev/null
{ echo '0x0A 0x5C 0x3A 0x2C dsRecTypeStandard:Users 2 dsAttrTypeStandard:RecordName externalbinary:dsAttrTypeNative:ShadowHashData'; echo "$U:$T/shadow.plist"; } > "$T/import"
dscl . -create "/Users/$U" AuthenticationAuthority ';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>' && dscl . -create "/Users/$U" Password '********' || { undo; no "写入账户设置失败，已还原"; }
dsimport "$T/import" /Local/Default M; echo "写入方式 1 返回 $?"
if ! has; then echo "方式 1 没有写进去，改用方式 2"; direct || { undo; no "两种写入方式都没有成功，已还原"; }; fi
echo "密码数据已写入"
echo; echo "验证：请再输入一次刚才的新密码"
ok=0; for i in 1 2 3; do if dscl . -authonly "$U"; then ok=1; break; fi; echo "没有通过，再试一次 ($i/3)"; done
[ $ok = 1 ] || { undo; no "密码验证没有通过，已还原"; }
L=$H/Library/Preferences; mkdir -p "$L"
cp "$RP" "$L/com.apple.SetupAssistant.plist"
[ -f "$L/com.apple.loginwindow.plist" ] || plutil -create binary1 "$L/com.apple.loginwindow.plist"
plutil -replace MiniBuddyLaunch -bool false "$L/com.apple.loginwindow.plist" || no "密码已可用，但首次登录设置没有写好，请先不要登录"
: > "$H/.skipbuddy"
chown "$N:20" "$H/Library" "$L" "$L"/com.apple.{SetupAssistant,loginwindow}.plist "$H/.skipbuddy"; chmod 600 "$L"/com.apple.{SetupAssistant,loginwindow}.plist
dseditgroup -o checkmember -m "$U" admin
echo; echo "✓ $U 的密码已生效，可以登录"; echo FIXUSER_OK
