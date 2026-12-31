# SPDX-License-Identifier: MIT
"""Run the real session and install scripts against a mock launchd and a scratch root."""
from pathlib import Path
import platform
import plistlib
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1] / 'autostart'
SESSION = (HERE / 'session.sh').read_text()
APPLE = {'com.apple.aned', 'com.apple.aneuserd'}
OURS = {'com.x1e.aned', 'com.x1e.npud'}
MOCK = r'''
jobs=" $jobs "
clock=0
sleep() { clock=$((clock + $1)); }
date() { echo now; }
mktemp() { echo /private/var/run/x1e-npu.test; }
cp() { echo "copy ${1##*/}" >&2; }
rm() { :; }
rmdir() { :; }
sw_vers() { echo "$build"; }
stat() { echo 501; }
sysctl() {
    case $2 in
        debug.x1e_cdsp_pas) [ -n "$pas" ] && echo "$pas" ;;
        kern.hv_support) echo "$el2" ;;
    esac
}
pgrep() {
    case "$*" in
        *Dock) [ "$clock" -ge "$login" ] ;;
        *mediaanalysisd) [ "$media" = 1 ] ;;
    esac
}
fake_boot() { echo "boot at $clock" >&2; [ "$fault" != boot ]; }
fake_stat() { [ "$fault" != offline ] && [[ $jobs == *' com.x1e.npud '* ]] && echo 'npud  : online pid=1 hmx=1 vtcm=8192KB'; }
launchctl() {
    local label=${2#system/}
    [ "$1" != bootstrap ] || { label=${3##*/}; label=${label%.plist}; }
    case $1 in
        print)
            [[ $jobs == *" $label "* ]] || return 113
            if [ "$fault" = crash ] && [ "$label" = com.x1e.aned ]; then echo 'state = waiting'; else echo 'state = running'; fi ;;
        bootout)
            echo "bootout $label" >&2
            [ "$fault" != "stuck $label" ] || return 36
            jobs=${jobs/ $label / } ;;
        bootstrap)
            case $3 in
                /System/Library/LaunchDaemons/*|/private/var/run/x1e-npu.*/*) ;;
                *) echo "UNEXPECTED $3" >&2; return 5 ;;
            esac
            echo "bootstrap $label" >&2
            [ "$fault" != "reject $label" ] || return 5
            jobs="$jobs$label "
            [[ $jobs != *com.x1e.aned* || $jobs != *com.apple.* ]] || echo BOTH >&2 ;;
        kickstart) echo "kickstart $3" >&2 ;;
        *) echo "UNEXPECTED $*" >&2 ;;
    esac
}
trap 'echo "jobs:$jobs"' EXIT
'''


class SessionTest(unittest.TestCase):
    def run_session(self, *args, rc=0, jobs=APPLE, **kwargs):
        env = dict(build='26C60', pas=0, el2=1, login=0, media=0, fault='')
        env.update(kwargs)
        program = SESSION.replace('/bin/sh "$dir/x1e-cdsp-npu-boot.sh"', 'fake_boot')
        program = program.replace('/usr/local/bin/x1e-ane-stat', 'fake_stat')
        program = program.replace('/private/var/db/x1e-ane-disabled', '/nonexistent')
        result = subprocess.run(['/bin/bash', '-c', MOCK + program, 'session.sh', *args],
                                env={'jobs': ' '.join(sorted(jobs)), **{k: str(v) for k, v in env.items()}},
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, rc, result.stdout + result.stderr)
        for word in ('BOTH', 'UNEXPECTED'):
            self.assertNotIn(word, result.stderr)
        left = result.stdout.rsplit('jobs:', 1)[1].split()
        self.assertEqual(len(left), len(set(left)))
        return set(left), result.stderr.splitlines()

    def test_up(self):
        jobs, log = self.run_session('up', login=40, media=1)
        self.assertEqual(jobs, OURS)
        self.assertEqual(log, ['boot at 40', 'copy com.x1e.npud.plist', 'bootstrap com.x1e.npud', 'bootout com.apple.aneuserd',
                               'bootout com.apple.aned', 'copy com.x1e.aned.plist',
                               'bootstrap com.x1e.aned',
                               'kickstart gui/501/com.apple.mediaanalysisd'])
        self.assertEqual(self.run_session('up', 'el2')[0], OURS)

    def test_skip_changes_nothing(self):
        for kwargs in (dict(pas=''), dict(build='26D10'), dict(build='26B60')):
            self.assertEqual(self.run_session('up', **kwargs), (APPLE, []))
        self.assertEqual(self.run_session('up', 'el2', el2=0), (APPLE, []))

    def test_refuse_changes_nothing(self):
        self.assertEqual(self.run_session('up', rc=1, jobs=OURS), (OURS, []))
        self.assertEqual(self.run_session('up', rc=1, jobs={'com.apple.aned'}), ({'com.apple.aned'}, []))
        self.assertEqual(self.run_session('up', rc=1, fault='boot'), (APPLE, ['boot at 0']))

    def test_failure_restores(self):
        for fault in ('offline', 'crash', 'reject com.x1e.npud', 'reject com.x1e.aned',
                      'stuck com.apple.aned', 'stuck com.apple.aneuserd'):
            with self.subTest(fault):
                self.assertEqual(self.run_session('up', rc=1, fault=fault)[0], APPLE)

    def test_down(self):
        self.assertEqual(self.run_session('down', jobs=OURS)[0], APPLE)
        self.assertEqual(self.run_session('down'), (APPLE, []))
        # The Mach names are still taken, so the stock services must stay out.
        self.assertEqual(self.run_session('down', rc=1, jobs=OURS, fault='stuck com.x1e.aned')[0], OURS)


@unittest.skipUnless(platform.system() == 'Darwin', 'needs plutil')
class InstallTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for name in ('usr/local/bin/x1e-npud', 'usr/local/bin/x1e-ane-stat', 'usr/local/libexec/x1e-aned'):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch(mode=0o755)
        (self.root / 'Library/LaunchDaemons').mkdir(parents=True)
        self.before = self.files()

    def files(self):
        return sorted(str(p.relative_to(self.root)) for p in self.root.rglob('*'))

    def call(self, *args, success=True):
        result = subprocess.run(['/bin/bash', str(HERE / 'autostart.sh'), *args],
                                env={'X1E_NPU_TEST_ROOT': str(self.root)},
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)

    def arguments(self):
        with open(self.root / 'Library/LaunchDaemons/org.x1e.npu.plist', 'rb') as f:
            return plistlib.load(f)['ProgramArguments']

    def test_install_and_restore(self):
        self.call('install')
        self.assertEqual(self.arguments()[1:], ['/usr/local/libexec/x1e-npu/session.sh', 'up'])
        installed = self.files()
        self.assertEqual(len(installed), len(self.before) + 6)
        self.call('install', success=False)
        self.assertEqual(self.files(), installed)
        self.call('restore')
        self.assertEqual(self.files(), self.before)
        self.call('install', '--el2-only')
        self.assertEqual(self.arguments()[2:], ['up', 'el2'])

    def test_refuse(self):
        for args in ((), ('bogus',), ('install', '--bogus'), ('stop', '--el2-only'), ('install', '--el2-only', 'x')):
            self.call(*args, success=False)
        (self.root / 'usr/local/libexec/x1e-aned').unlink()
        self.call('install', success=False)
        (self.root / 'usr/local/libexec/x1e-aned').touch(mode=0o755)
        (self.root / 'Library/LaunchDaemons/com.x1e.aned.plist').touch()
        before = self.files()
        self.call('install', success=False)
        self.assertEqual(self.files(), before)

    def test_failed_install_leaves_nothing(self):
        daemons = self.root / 'Library/LaunchDaemons'
        daemons.chmod(0o555)
        self.addCleanup(daemons.chmod, 0o755)
        self.call('install', success=False)
        self.assertEqual(self.files(), self.before)


if __name__ == '__main__':
    unittest.main()
