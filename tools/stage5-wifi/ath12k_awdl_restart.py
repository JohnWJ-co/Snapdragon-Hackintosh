# SPDX-License-Identifier: GPL-2.0-only
"""W15：在独立的 Ath12kWifi 组件内，固件恢复期间暂停 AWDL 操作。

2026-12-21 实测：Wi-Fi 固件崩溃后，CRASH_FLUSH / RECOVERY 在固件就绪时即清除，而 mac80211 还没把接口重新加回驱动；
AWDL 此时建 vdev 会超时（-110）并再次触发固件重启，随后 remain_on_channel 用到 ahvif->vif == NULL 而内核 panic。
"""


def patch(s):
    if "W15 (X1E board build)" in s:
        return s

    def rep(old, new, count=1):
        nonlocal s
        if s.count(old) != count:
            raise ValueError("unexpected ath12k mac.c layout at " + old.splitlines()[0])
        s = s.replace(old, new)

    rep("int ath12k_mac_op_remain_on_channel(struct ieee80211_hw *hw,\n",
        "/* W15 (X1E board build): true only when the firmware is up and mac80211 has finished reconfiguring */\n"
        "static bool ath12k_awdl_hw_usable(struct ath12k_hw *ah)\n{\n"
        "\tstruct ath12k *ar = ah ? ath12k_ah_to_ar(ah, 0) : NULL;\n\n"
        "\treturn ar && ar->ab && READ_ONCE(ah->state) == ATH12K_HW_STATE_ON &&\n"
        "\t       !test_bit(ATH12K_FLAG_RECOVERY, &ar->ab->dev_flags) &&\n"
        "\t       !test_bit(ATH12K_FLAG_CRASH_FLUSH, &ar->ab->dev_flags);\n}\n\n"
        "int ath12k_mac_op_remain_on_channel(struct ieee80211_hw *hw,\n")
    i = s.index("int ath12k_mac_op_remain_on_channel(struct ieee80211_hw *hw,\n")
    mark = "\tlockdep_assert_wiphy(hw->wiphy);\n"
    j = s.index(mark, i)
    if j - i >= 700:
        raise ValueError("unexpected remain_on_channel entry")
    j += len(mark)
    s = s[:j] + "\n\tif (!ath12k_awdl_hw_usable(ah) || !ahvif->vif)\n\t\treturn -ESHUTDOWN;\n" + s[j:]

    # monitor vdev：固件重启后旧 vdev 已不存在，只清本地状态，不再发命令
    rep("\thw = ath12k_ar_to_hw(ar);\n\twiphy_lock(hw->wiphy);\n\tswitch (mode) {\n",
        "\thw = ath12k_ar_to_hw(ar);\n\twiphy_lock(hw->wiphy);\n"
        "\tif (!ath12k_awdl_hw_usable(ar->ah)) {\n"
        "\t\tath12k_awdl_mon_vdev = -1;\n\t\tath12k_awdl_mon_freq = 0;\n"
        "\t\twiphy_unlock(hw->wiphy);\n\t\treturn -ESHUTDOWN;\n\t}\n"
        "\tswitch (mode) {\n")
    # 数据面 vdev：拿到 wiphy 锁后再判断（重建过程持有同一把锁）
    i = s.index("static int ath12k_awdl_dp_sync_vdev(void *hw_ctx, const u8 self_mac[6],\n")
    mark = "\twiphy_lock(hw->wiphy);\n"
    j = s.index(mark, i) + len(mark)
    s = s[:j] + ("\tif (!ath12k_awdl_hw_usable(ar->ah)) {\n\t\tif (g_awdl_dp.vdev_id >= 0)\n"
                 "\t\t\tath12k_awdl_dp_teardown_locked(ar);\n"
                 "\t\twiphy_unlock(hw->wiphy);\n\t\treturn -ESHUTDOWN;\n\t}\n") + s[j:]
    # 重启流程已把计数与位图清零时，不再重复扣减
    old = ("\tar->allocated_vdev_map &= ~(1LL << vdev_id);\n\tab->free_vdev_map |= 1LL << vdev_id;\n"
           "\tab->free_vdev_stats_id_map &= ~(1LL << arvif->vdev_stats_id);\n\tar->num_created_vdevs--;\n\n"
           "\tRCU_INIT_POINTER(ahvif->link[0], NULL);\n\tahvif->links_map = 0;\n\tkfree(g_awdl_dp.vif);\n")
    rep(old, "\tif (ar->allocated_vdev_map & (1LL << vdev_id)) {\n"
             "\t\tar->allocated_vdev_map &= ~(1LL << vdev_id);\n\t\tab->free_vdev_map |= 1LL << vdev_id;\n"
             "\t\tab->free_vdev_stats_id_map &= ~(1LL << arvif->vdev_stats_id);\n\t\tar->num_created_vdevs--;\n\t}\n\n"
             + old.split("\n\n", 1)[1])
    return s
