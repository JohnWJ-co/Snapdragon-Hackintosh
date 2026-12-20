// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU/NativeMetal db624fa (see ../../LICENSE.NativeMetal).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "native_metal/command_batch.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

int main(){
    // NM-2 & NM-3 regression tests: valid Mesa Turnip null texture descriptor + SP_GFX_BINDLESS_BASE[0..7]
    // restoration across continuation segment splits.
    {
        uint32_t null_desc[16]{};
        assert(nm_a740_pack_null_texture_descriptor(nullptr) == NM_EMIT_ERR_INVALID_ARGUMENT);
        assert(nm_a740_pack_null_texture_descriptor(null_desc) == NM_EMIT_OK);
        assert(null_desc[0] ==
               (A6XX_TEX_MEMOBJ_0_TILE_MODE(TILE6_LINEAR) |
                A6XX_TEX_MEMOBJ_0_SWAP(WZYX) |
                A6XX_TEX_MEMOBJ_0_FMT(FMT6_8_8_8_8_UNORM) |
                A6XX_TEX_MEMOBJ_0_MIPLVLS(0) |
                A6XX_TEX_MEMOBJ_0_SWIZ_X(A6XX_TEX_ZERO) |
                A6XX_TEX_MEMOBJ_0_SWIZ_Y(A6XX_TEX_ZERO) |
                A6XX_TEX_MEMOBJ_0_SWIZ_Z(A6XX_TEX_ZERO) |
                A6XX_TEX_MEMOBJ_0_SWIZ_W(A6XX_TEX_ZERO)));
        assert(null_desc[1] == 0u);
        assert(null_desc[2] == A6XX_TEX_MEMOBJ_2_TYPE(A6XX_TEX_BUFFER));
        for (uint32_t k = 3u; k < 16u; ++k) {
            assert(null_desc[k] == 0u);
        }

        nm::pm4::IbLimits lim{};
        lim.max_dwords_per_ib = 768u;
        lim.max_bo_refs_per_ib = 32u;
        lim.max_relocs_per_ib = 64u;
        lim.max_segments = 4u;
        lim.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64u, 2u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        const uint64_t t2_tex_va = 0x10004000ULL;
        const uint64_t t2_smp_va = 0x10008000ULL;
        const NmResourceToken tok_tex{901u, 1u, NM_RES_DESCRIPTOR_POOL, 0u};
        const NmResourceToken tok_smp{902u, 1u, NM_RES_DESCRIPTOR_POOL, 0u};
        assert(w.add_bo_ref(tok_tex) == NM_EMIT_OK);
        assert(w.add_bo_ref(tok_smp) == NM_EMIT_OK);
        assert(nm::pm4::emit_graphics_bindless(w, 2u, t2_tex_va, true) == NM_EMIT_OK);
        assert(nm::pm4::emit_graphics_bindless(w, 3u, t2_smp_va, true) == NM_EMIT_OK);
        w.set_graphics_bindless(2u, t2_tex_va, tok_tex);
        w.set_graphics_bindless(3u, t2_smp_va, tok_smp);
        // Force a legal pass-boundary split into segment 1 (is_continuation = true).
        assert(w.prepare_segment_for_pass(700u, 2u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        assert(w.segment_count() == 2u);
        nm::pm4::SegmentedBatch sb{};
        assert(w.finish(sb) == NM_EMIT_OK);
        assert(sb.segments.size() == 2u);
        assert((sb.segments[1].flags & NM_IB_SEG_REQUIRES_STATE_RESTORE) != 0u);
        const std::vector<uint32_t> seg1(
            sb.words.begin() + sb.segments[1].word_offset,
            sb.words.begin() + sb.segments[1].word_offset + sb.segments[1].word_count);
        const auto exp2 = __SP_GFX_BINDLESS_BASE_DESCRIPTOR<A7XX>(
            2u, {.desc_size = BINDLESS_DESCRIPTOR_64B, .qword = t2_tex_va});
        const auto exp3 = __SP_GFX_BINDLESS_BASE_DESCRIPTOR<A7XX>(
            3u, {.desc_size = BINDLESS_DESCRIPTOR_64B, .qword = t2_smp_va});
        auto findLastReg = [](const std::vector<uint32_t> &words, uint32_t target, uint32_t *out) -> bool {
            bool found = false;
            for (size_t i = 0; i < words.size();) {
                const uint32_t hdr = words[i];
                const uint32_t type = hdr >> 28u;
                if (type == 4u) {
                    const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
                    const uint32_t cnt = hdr & 0x7Fu;
                    for (uint32_t k = 0; k < cnt && i + 1u + k < words.size(); ++k) {
                        if (reg + k == target) { *out = words[i + 1u + k]; found = true; }
                    }
                    i += 1u + cnt;
                } else if (type == 7u) {
                    i += 1u + (hdr & 0x7FFFu);
                } else {
                    break;
                }
            }
            return found;
        };
        uint32_t lo2 = 0u, hi2 = 0u, lo3 = 0u, hi3 = 0u;
        assert(findLastReg(seg1, exp2.reg, &lo2) && findLastReg(seg1, exp2.reg + 1u, &hi2));
        assert(findLastReg(seg1, exp3.reg, &lo3) && findLastReg(seg1, exp3.reg + 1u, &hi3));
        assert((static_cast<uint64_t>(lo2) | (static_cast<uint64_t>(hi2) << 32u)) == exp2.value);
        assert((static_cast<uint64_t>(lo3) | (static_cast<uint64_t>(hi3) << 32u)) == exp3.value);
        puts("PASS null texture and SP_GFX_BINDLESS_BASE split restore");
    }
}
