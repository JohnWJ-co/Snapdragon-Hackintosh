# SPDX-License-Identifier: GPL-2.0-only
"""Host ASan/UBSan regression test for W17 ath12k WMI_START_SCAN_CMDID scan_priority wire bug.

Verifies under ASan/UBSan that ath12k_wmi_send_scan_start_cmd() actually writes cmd->scan_priority
from arg->scan_priority instead of leaving it zero (WMI_SCAN_PRIORITY_VERY_LOW):
  - ATH12K_11D_PREPARING -> WMI_SCAN_PRIORITY_MEDIUM (2)
  - ATH12K_11D_RUNNING   -> WMI_SCAN_PRIORITY_MEDIUM (2)
  - ATH12K_11D_IDLE      -> WMI_SCAN_PRIORITY_LOW (1)

Pass --unpatched to verify that the test FAILS against the unpatched upstream ath12k/wmi.c logic.
"""

import argparse
import importlib.util
import subprocess
import tempfile
from pathlib import Path


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>

typedef uint32_t u32;
typedef uint32_t __le32;
static inline __le32 cpu_to_le32(u32 v) { return v; }

enum ath12k_11d_state {
    ATH12K_11D_IDLE = 0,
    ATH12K_11D_PREPARING = 1,
    ATH12K_11D_RUNNING = 2,
};

enum wmi_scan_priority {
    WMI_SCAN_PRIORITY_VERY_LOW = 0,
    WMI_SCAN_PRIORITY_LOW = 1,
    WMI_SCAN_PRIORITY_MEDIUM = 2,
    WMI_SCAN_PRIORITY_HIGH = 3,
    WMI_SCAN_PRIORITY_VERY_HIGH = 4,
};

struct ath12k {
    enum ath12k_11d_state state_11d;
};

struct ath12k_wmi_scan_req_arg {
    u32 scan_id;
    u32 scan_req_id;
    u32 vdev_id;
    enum wmi_scan_priority scan_priority;
    u32 notify_scan_events;
};

struct wmi_start_scan_cmd {
    __le32 scan_id;
    __le32 scan_req_id;
    __le32 vdev_id;
    __le32 scan_priority;
    __le32 notify_scan_events;
};

static void fill_scan_cmd(struct ath12k *ar,
                          struct ath12k_wmi_scan_req_arg *arg,
                          struct wmi_start_scan_cmd *cmd)
{
	memset(cmd, 0, sizeof(*cmd));
	cmd->scan_id = cpu_to_le32(arg->scan_id);
	cmd->scan_req_id = cpu_to_le32(arg->scan_req_id);
	cmd->vdev_id = cpu_to_le32(arg->vdev_id);
	if (ar->state_11d == ATH12K_11D_PREPARING)
		arg->scan_priority = WMI_SCAN_PRIORITY_MEDIUM;
	else
		arg->scan_priority = WMI_SCAN_PRIORITY_LOW;
	cmd->notify_scan_events = cpu_to_le32(arg->notify_scan_events);
}

int main(void)
{
    struct ath12k ar = {0};
    struct ath12k_wmi_scan_req_arg arg = {
        .scan_id = 0xa001u,
        .scan_req_id = 1u,
        .vdev_id = 0u,
        .scan_priority = WMI_SCAN_PRIORITY_LOW,
        .notify_scan_events = 0x1fu,
    };
    struct wmi_start_scan_cmd cmd;

    ar.state_11d = ATH12K_11D_PREPARING;
    fill_scan_cmd(&ar, &arg, &cmd);
    assert(cmd.scan_priority == WMI_SCAN_PRIORITY_MEDIUM);
    assert(cmd.scan_id == 0xa001u && cmd.notify_scan_events == 0x1fu);

    ar.state_11d = ATH12K_11D_RUNNING;
    fill_scan_cmd(&ar, &arg, &cmd);
    assert(cmd.scan_priority == WMI_SCAN_PRIORITY_MEDIUM);

    ar.state_11d = ATH12K_11D_IDLE;
    fill_scan_cmd(&ar, &arg, &cmd);
    assert(cmd.scan_priority == WMI_SCAN_PRIORITY_LOW);

    return 0;
}
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--unpatched", action="store_true", help="Run against unpatched logic (expected to fail)")
    args = parser.parse_args()

    ath = load_module("ath", Path(__file__).with_name("build-ath12k-objs.py"))
    wmi_mod = load_module("ath12k_wmi_scan_priority", Path(__file__).with_name("ath12k_wmi_scan_priority.py"))

    code = HARNESS if args.unpatched else wmi_mod.patch(HARNESS)
    if not args.unpatched:
        assert wmi_mod.patch(code) == code, "ath12k_wmi_scan_priority.patch is not idempotent"

    with tempfile.TemporaryDirectory() as d:
        binary = Path(d) / "wmi-scan-priority"
        subprocess.run(
            [ath.CLANG, "-std=gnu11", "-Wall", "-Werror", "-fsanitize=address,undefined", "-x", "c", "-", "-o", str(binary)],
            input=code,
            text=True,
            check=True,
        )
        subprocess.run([str(binary)], check=True)

    # If build/ath12k/src/out/ath12k-src/wmi.c exists, verify patch applies cleanly & idempotently.
    wmi_path = ath.SRC / "out/ath12k-src/wmi.c"
    if wmi_path.is_file() and not args.unpatched:
        patched = wmi_mod.patch(wmi_path.read_text())
        assert "cmd->scan_priority = cpu_to_le32(arg->scan_priority);" in patched
        assert wmi_mod.patch(patched) == patched

    print("PASS ath12k WMI_START_SCAN_CMDID scan_priority serialization (PREPARING/RUNNING/IDLE, ASan+UBSan)")


if __name__ == "__main__":
    main()
