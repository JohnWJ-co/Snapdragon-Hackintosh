# SPDX-License-Identifier: GPL-2.0-only
"""W17: Serialize cmd->scan_priority in ath12k_wmi_send_scan_start_cmd().

Upstream Linux ath12k/wmi.c assigns arg->scan_priority (MEDIUM when ar->state_11d ==
ATH12K_11D_PREPARING, else LOW) but omits `cmd->scan_priority = cpu_to_le32(arg->scan_priority);`.
Because the WMI skb is zero-initialized, WMI_START_SCAN_CMDID is always sent with priority 0
(WMI_SCAN_PRIORITY_VERY_LOW), causing WCN7850 firmware's background 11D scan (started right after
WMI_START_SCAN_CMDID in ath12k_mac_initiate_hw_scan) to preempt every unassociated 1-channel or
3-channel host scan for ~7.20 s.
"""


def patch(s):
    if "W17 (X1E board build)" in s:
        return s

    old = (
        "\tif (ar->state_11d == ATH12K_11D_PREPARING)\n"
        "\t\targ->scan_priority = WMI_SCAN_PRIORITY_MEDIUM;\n"
        "\telse\n"
        "\t\targ->scan_priority = WMI_SCAN_PRIORITY_LOW;\n"
        "\tcmd->notify_scan_events = cpu_to_le32(arg->notify_scan_events);\n"
    )
    if s.count(old) != 1:
        raise ValueError("unexpected ath12k wmi.c scan_priority layout")

    new = (
        "\t/* W17 (X1E board build): write scan_priority to WMI_START_SCAN_CMDID and keep\n"
        "\t * MEDIUM priority while 11D scan is preparing or running so unassociated scans\n"
        "\t * are not preempted for ~7.2 s by the background 11D full-band scan. */\n"
        "\tif (ar->state_11d != ATH12K_11D_IDLE)\n"
        "\t\targ->scan_priority = WMI_SCAN_PRIORITY_MEDIUM;\n"
        "\telse\n"
        "\t\targ->scan_priority = WMI_SCAN_PRIORITY_LOW;\n"
        "\tcmd->scan_priority = cpu_to_le32(arg->scan_priority);\n"
        "\tcmd->notify_scan_events = cpu_to_le32(arg->notify_scan_events);\n"
    )
    return s.replace(old, new, 1)
