/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * x1e_nvme_pm_policy.h — NVMe Identify Controller Power State (PSD) 洁净室纯 C 选择策略。
 * 供 X1ENVMeBlock 在系统休眠前自动选出安全低功耗态（如 SK hynix BC901 PS3/PS4，约 2-5 mW），
 * 同时支持主机端 clang ASan/UBSan 单元测试。
 */
#ifndef X1E_NVME_PM_POLICY_H
#define X1E_NVME_PM_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_NVME_IDENTIFY_BYTES     4096u
#define X1E_NVME_NPSS_OFFSET        263u
#define X1E_NVME_PSD_TABLE_OFFSET   2048u
#define X1E_NVME_PSD_ENTRY_BYTES    32u
#define X1E_NVME_MAX_PS             32u
#define X1E_NVME_DEFAULT_MAX_LAT_US 100000u /* 100 ms 上限，确保开盖 < 1.5 s 瞬醒 */

struct x1e_nvme_ps_choice {
    uint8_t  npss;        /* Identify Controller NPSS (0-based 最大 PS 编号) */
    uint8_t  sleep_ps;    /* 选定的睡眠目标 PS (0 表示无合适低功耗态) */
    uint8_t  non_op;      /* 目标 PS 是否为非操作态 (NOPS=1) */
    uint32_t enlat_us;    /* 目标 PS 进入延迟 (us) */
    uint32_t exlat_us;    /* 目标 PS 退出延迟 (us) */
    uint16_t max_power_mw;/* 粗略最大功耗 (mW，便于日志打印) */
};

static inline uint16_t
x1e_nvme_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
x1e_nvme_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/*
 * 从 4096 字节 Identify Controller 缓冲区解析电源状态表并选出最佳安全睡眠态：
 *   1. 优先选择 NOPS=1（非操作低功耗态）且 enlat/exlat <= max_lat_us 的最深 PS；
 *   2. 若无满足条件的 NOPS 态，退而选择 exlat <= max_lat_us 的最深非零操作态；
 *   3. 若仅支持 PS0 或输入无效，返回 sleep_ps=0。
 */
static inline struct x1e_nvme_ps_choice
x1e_nvme_pick_sleep_ps(const uint8_t *id_ctrl, size_t id_len, uint32_t max_lat_us)
{
    struct x1e_nvme_ps_choice out = { 0u, 0u, 0u, 0u, 0u, 0u };
    if (!id_ctrl || id_len < X1E_NVME_IDENTIFY_BYTES) {
        return out;
    }
    if (max_lat_us == 0u) {
        max_lat_us = X1E_NVME_DEFAULT_MAX_LAT_US;
    }
    uint8_t npss = id_ctrl[X1E_NVME_NPSS_OFFSET];
    if (npss >= X1E_NVME_MAX_PS) {
        npss = (uint8_t)(X1E_NVME_MAX_PS - 1u);
    }
    out.npss = npss;

    uint8_t best_nops = 0u;
    uint32_t best_nops_en = 0u, best_nops_ex = 0u;
    uint16_t best_nops_mw = 0u;

    uint8_t best_op = 0u;
    uint32_t best_op_en = 0u, best_op_ex = 0u;
    uint16_t best_op_mw = 0u;

    for (uint8_t ps = 1u; ps <= npss; ps++) {
        const uint8_t *e = id_ctrl + X1E_NVME_PSD_TABLE_OFFSET + (size_t)ps * X1E_NVME_PSD_ENTRY_BYTES;
        const uint16_t mp_raw = x1e_nvme_le16(e + 0u);
        const uint8_t  flags  = e[3u];
        const bool     mps    = (flags & 0x01u) != 0u; /* 0: 0.01 W (10 mW), 1: 0.0001 W (0.1 mW) */
        const bool     nops   = (flags & 0x02u) != 0u;
        const uint32_t enlat  = x1e_nvme_le32(e + 4u);  /* NVMe 规范 PSD Bytes 4..7: ENLAT */
        const uint32_t exlat  = x1e_nvme_le32(e + 8u);  /* NVMe 规范 PSD Bytes 8..11: EXLAT */

        if (enlat > max_lat_us || exlat > max_lat_us) {
            continue;
        }
        /* 跳过全零未填充表项 */
        if (mp_raw == 0u && enlat == 0u && exlat == 0u && !nops) {
            continue;
        }
        const uint32_t mw32 = mps ? ((uint32_t)mp_raw + 5u) / 10u : (uint32_t)mp_raw * 10u;
        const uint16_t mw = (mw32 > 65535u) ? 65535u : (uint16_t)mw32;
        if (nops) {
            best_nops = ps;
            best_nops_en = enlat;
            best_nops_ex = exlat;
            best_nops_mw = mw;
        } else {
            best_op = ps;
            best_op_en = enlat;
            best_op_ex = exlat;
            best_op_mw = mw;
        }
    }

    if (best_nops != 0u) {
        out.sleep_ps = best_nops;
        out.non_op = 1u;
        out.enlat_us = best_nops_en;
        out.exlat_us = best_nops_ex;
        out.max_power_mw = best_nops_mw;
    } else if (best_op != 0u) {
        out.sleep_ps = best_op;
        out.non_op = 0u;
        out.enlat_us = best_op_en;
        out.exlat_us = best_op_ex;
        out.max_power_mw = best_op_mw;
    }
    return out;
}

#ifdef __cplusplus
}
#endif

#endif /* X1E_NVME_PM_POLICY_H */
