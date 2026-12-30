# SPDX-License-Identifier: MIT
"""Run the real launch wrappers with shell functions replacing all hardware I/O."""
from pathlib import Path
import subprocess
import unittest

BOOT = 'x1e-cdsp-npu-boot.sh'
NPUD = 'x1e-npud-launch.sh'
SCRIPT = (Path(__file__).resolve().parents[1] / 'boot.sh').read_text()
MANAGE_BOOT = Path(__file__).resolve().parents[1] / 'manage-boot.sh'
RUNTIME_SH = Path(__file__).resolve().parents[1] / 'runtime.sh'
MOCK = r'''
clock=0
sleep() { clock=$((clock + $1)); }
pgrep() { [ "$clock" -ge 2 ]; }
sysctl() {
    case "$1 $2" in
        '-w '*)
            echo "write $2 at $clock" >&2
            [ "$2" != "$reject" ] || return 1
            case $2 in
                debug.x1e_cdsp_irq=1) irq=1 ;;
                debug.x1e_cdsp_coherent=1) coherent=1 ;;
            esac ;;
        '-n debug.x1e_vpu_status')
            [ "$clock" -ge "$ready" ] && [ "$clock" -lt "$stop" ] || return 1
            echo "st=20 err=0 cb=72 sysErr=$err rst=0" ;;
        '-n debug.x1e_cdsp_fw') echo 1 ;;
        '-n debug.x1e_cdsp_pas')
            if [ "$clock" -ge "$change" ]; then echo 7; else echo "$pas"; fi ;;
        '-n debug.x1e_cdsp_stats')
            echo "stage=11 glinkUp=$link poller=1 rootPdStage=$root calls=0" ;;
        '-n debug.x1e_cdsp_irq') echo "$irq" ;;
        '-n debug.x1e_cdsp_coherent') echo "$coherent" ;;
        *) return 1 ;;
    esac
}
'''


class BootTest(unittest.TestCase):
    def invoke(self, job=BOOT, success=False, **kwargs):
        env = dict(ready=4, stop=900, change=900, err=0, pas=0, link=1, root=5,
                   irq=0, coherent=0, reject='')
        env.update(kwargs)
        program = SCRIPT.replace('exec /usr/local/bin/x1e-npud', 'echo launched; exit 0')
        result = subprocess.run(['/bin/sh', '-c', MOCK + program, job],
                                env={k: str(v) for k, v in env.items()},
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode == 0, success, result.stderr)
        self.assertEqual('launched' in result.stdout, success and job == NPUD)
        return [line for line in result.stderr.splitlines() if line.startswith('write ')]

    def test_cold_boot(self):
        self.assertEqual(self.invoke(success=True), [
            'write debug.x1e_cdsp_fw=1 at 63', 'write debug.x1e_cdsp_pas=2 at 63',
            'write debug.x1e_cdsp_irq=1 at 63', 'write debug.x1e_cdsp_coherent=1 at 63'])
        self.assertEqual(self.invoke(ready=77, success=True)[1],
                         'write debug.x1e_cdsp_pas=2 at 80')

    def test_no_pas_replay(self):
        for pas in ('', 1, 7, 10, -1):
            self.assertFalse(self.invoke(pas=pas))
        self.assertFalse(self.invoke(change=62))
        self.assertFalse(self.invoke(success=True, pas=11, irq=1, coherent=1))
        self.assertEqual(len(self.invoke(reject='debug.x1e_cdsp_pas=2')), 2)

    def test_video_timeout_or_loss(self):
        self.assertFalse(self.invoke(ready=151))
        self.assertFalse(self.invoke(err=1))
        self.assertFalse(self.invoke(stop=62))

    def test_transport_and_npud(self):
        for key in ('root', 'link'):
            self.assertFalse(self.invoke(pas=11, **{key: 0}))
        for key in ('root', 'link', 'irq', 'coherent'):
            inputs = dict(irq=1, coherent=1)
            inputs[key] = 0
            self.assertFalse(self.invoke(NPUD, **inputs))
        self.assertFalse(self.invoke(NPUD, success=True, irq=1, coherent=1))


class ManageBootTest(unittest.TestCase):
    def _check_script_build_version_guard(self, script_path):
        result = subprocess.run(['/bin/bash', '-n', str(script_path)],
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)
        text = script_path.read_text()
        self.assertNotIn('== 26C60', text)
        self.assertIn('supported_build_version', text)

        lines = text.splitlines()
        start = next(i for i, ln in enumerate(lines) if ln.startswith('supported_build_version()'))
        end = next(i for i in range(start + 1, len(lines)) if lines[i].strip() == '}')
        fn_def = '\n'.join(lines[start:end + 1])

        for accepted in ('26C60', '26C62', '26C63', '26C100a', '26C0'):
            res = subprocess.run(
                ['/bin/bash', '-c', f'{fn_def}\nsupported_build_version "$1"', '_', accepted],
                capture_output=True, text=True, timeout=5)
            self.assertEqual(res.returncode, 0, f'{script_path.name}: expected {accepted} to be accepted')

        for rejected in ('26B60', '26D10', '25E240', '26C', '26Cfoo', '', '27C62'):
            res = subprocess.run(
                ['/bin/bash', '-c', f'{fn_def}\nsupported_build_version "$1"', '_', rejected],
                capture_output=True, text=True, timeout=5)
            self.assertNotEqual(res.returncode, 0, f'{script_path.name}: expected {rejected!r} to be rejected')

    def test_manage_boot_build_version_family(self):
        self._check_script_build_version_guard(MANAGE_BOOT)

    def test_runtime_sh_build_version_family(self):
        self._check_script_build_version_guard(RUNTIME_SH)


if __name__ == '__main__':
    unittest.main()
