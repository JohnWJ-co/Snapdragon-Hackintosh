// SPDX-License-Identifier: MIT
// Host ASan/UBSan PM4 unit tests for hardened interleaved A2D linear row copy
// (VA non-overlap check, 16384-row vertical strip splitting, uint64_t row math)
// and exact-span LRZ invalidation across FILL_BUFFER / COPY_BUFFER / CLEAR_TEXTURE /
// COPY_BUFFER_TO_TEXTURE / COPY_TEXTURE.
//
// Build & run against an isolated patched NativeMetal src tree ($SRC):
//   SDK=$(xcrun --show-sdk-path)
//   xcrun clang++ -std=c++20 -O1 -g -Wall -Wextra -Werror \
//     -fsanitize=address,undefined -fno-sanitize-recover=all \
//     -isysroot "$SDK" -cxx-isystem "$SDK/usr/include/c++/v1" \
//     -I"$SRC/schema/include" -I"$SRC/cpp/pm4-a740/include" \
//     -I"$SRC/cpp/pm4-a740/third_party/mesa-registers" \
//     -I"$SRC/cpp/pm4-a740/third_party/mesa-registers/generated" \
//     -I"$SRC/cpp/pm4-a740/src" \
//     -c tools/stage4-native-metal/test_pm4_a2d_and_lrz.cpp -o /tmp/test_pm4_a2d_and_lrz.o
//   xcrun clang++ -std=c++20 -O1 -g \
//     -fsanitize=address,undefined -fno-sanitize-recover=all \
//     -isysroot "$SDK" -cxx-isystem "$SDK/usr/include/c++/v1" \
//     -I"$SRC/schema/include" -I"$SRC/cpp/pm4-a740/include" \
//     -I"$SRC/cpp/pm4-a740/third_party/mesa-registers" \
//     -I"$SRC/cpp/pm4-a740/third_party/mesa-registers/generated" \
//     -I"$SRC/cpp/pm4-a740/src" \
//     /tmp/test_pm4_a2d_and_lrz.o \
//     "$SRC/cpp/pm4-a740/src/"{descriptors_a740,emitter,gmem_a740,ib_writer,sysmem_3d,ubwc_a740}.cpp \
//     -o /tmp/test_pm4_a2d_and_lrz && /tmp/test_pm4_a2d_and_lrz

#include "native_metal/command_batch.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace {

struct Pkt7Event {
    uint32_t opcode;
    uint32_t event_id;
    uint32_t word_pos;
};

std::vector<Pkt7Event> scan_segment_pkt7(const std::vector<uint32_t> &words,
                                         const NmIbSegmentDesc &seg) {
    std::vector<Pkt7Event> out;
    uint32_t p = seg.word_offset;
    const uint32_t end = seg.word_offset + seg.word_count;
    while (p < end) {
        const uint32_t hdr = words[p];
        const uint32_t ptype = hdr >> 28u;
        if (ptype == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            uint32_t ev = 0u;
            if (op == CP_EVENT_WRITE7 && cnt >= 1u && p + 1u < end) {
                ev = words[p + 1u] & 0xFFu;
            }
            out.push_back(Pkt7Event{op, ev, p});
            p += 1u + cnt;
        } else if (ptype == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            p += 1u + cnt;
        } else {
            assert(false && "unexpected PM4 packet type in IB1 segment");
            break;
        }
    }
    assert(p == end);
    return out;
}

std::vector<std::pair<uint32_t, uint32_t>> scan_segment_reg_writes(const std::vector<uint32_t> &words,
                                                                   const NmIbSegmentDesc &seg) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    uint32_t p = seg.word_offset;
    const uint32_t end = seg.word_offset + seg.word_count;
    while (p < end) {
        const uint32_t hdr = words[p];
        const uint32_t ptype = hdr >> 28u;
        if (ptype == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            if (op == CP_CONTEXT_REG_BUNCH && (cnt % 2u) == 0u) {
                for (uint32_t i = 0; i < cnt; i += 2u) {
                    out.emplace_back(words[p + 1u + i], words[p + 2u + i]);
                }
            }
            p += 1u + cnt;
        } else if (ptype == 4u) {
            const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
            const uint32_t cnt = hdr & 0x7Fu;
            for (uint32_t i = 0; i < cnt; ++i) {
                out.emplace_back(reg + i, words[p + 1u + i]);
            }
            p += 1u + cnt;
        } else {
            assert(false && "unexpected PM4 packet type in IB1 segment");
            break;
        }
    }
    assert(p == end);
    return out;
}

std::vector<uint8_t> build_batch_bytes(const std::vector<NmResourceDescriptor> &resources,
                                       const std::vector<NmCommandRecord> &commands,
                                       const std::vector<NmRelocEntry> &relocs,
                                       const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1u;
    hdr.backend_kind = NM_BACKEND_XNU_ADRENO;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = 1ULL;
    hdr.batch_id = 1ULL;
    hdr.command_count = static_cast<uint32_t>(commands.size());
    hdr.resource_count = static_cast<uint32_t>(resources.size());
    hdr.reloc_count = static_cast<uint32_t>(relocs.size());
    hdr.fence_count = 0u;

    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;

    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;

    hdr.relocs_offset = off;
    hdr.relocs_bytes = hdr.reloc_count * static_cast<uint32_t>(sizeof(NmRelocEntry));
    off += hdr.relocs_bytes;

    hdr.fences_offset = off;
    hdr.fences_bytes = 0u;

    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> buf(off, 0u);
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    if (hdr.commands_bytes > 0) std::memcpy(buf.data() + hdr.commands_offset, commands.data(), hdr.commands_bytes);
    if (hdr.resources_bytes > 0) std::memcpy(buf.data() + hdr.resources_offset, resources.data(), hdr.resources_bytes);
    if (hdr.relocs_bytes > 0) std::memcpy(buf.data() + hdr.relocs_offset, relocs.data(), hdr.relocs_bytes);
    if (hdr.payload_bytes > 0) std::memcpy(buf.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);
    return buf;
}

NmResourceDescriptor make_buf_res(uint64_t id, uint64_t va, uint64_t sz) {
    NmResourceDescriptor r{};
    r.token.id = id;
    r.token.generation = 1u;
    r.token.kind = NM_RES_BUFFER;
    r.gpu_addr.va = va;
    r.gpu_addr.address_space_generation = 1ULL;
    r.gpu_addr.size_bytes = sz;
    r.gpu_addr.align_bytes = 4096u;
    r.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
    r.visibility.cpu_access_mask = 3u;
    r.visibility.gpu_access_mask = 3u;
    return r;
}

nm::pm4::SegmentedBatch emit_a740_batch(const std::vector<uint8_t> &bytes,
                                        NmPm4LrzTracker *lrz = nullptr,
                                        uint32_t max_dw = 16384u) {
    NmPm4EmitConfig cfg{};
    cfg.chip_id = 0x43050c01u; // Snapdragon X Elite Adreno X1-85
    cfg.max_dwords_per_ib = max_dw;
    cfg.lrz_tracker = lrz;
    NmPm4SegmentedResult res{};
    const NmEmitStatus st = nm_pm4_a740_emit_batch_inprocess(bytes.data(), bytes.size(), 1ULL, &cfg, &res);
    if (st != NM_EMIT_OK) {
        std::fprintf(stderr, "emit_a740_batch failed: st=%d\n", static_cast<int>(st));
    }
    assert(st == NM_EMIT_OK);
    assert(res.segment_count > 0u);
    nm::pm4::SegmentedBatch out{};
    out.words.assign(res.words, res.words + res.word_count);
    out.segments.assign(res.segments, res.segments + res.segment_count);
    nm_pm4_a740_result_free(&res);
    return out;
}

NmPm4LrzTracker make_adjacent_heap_lrz_tracker(uint64_t d16_va0, uint64_t d16_va1,
                                               uint64_t d32_va0, uint64_t d32_va1) {
    NmPm4LrzTracker tracker{};
    tracker.slot_bytes = 0x40000u;
    for (uint32_t i = 0u; i < NM_PM4_LRZ_MAX_SLOTS; ++i) {
        tracker.slots[i].lrz_buf_va = 0x70000000ULL + static_cast<uint64_t>(i) * 0x40000ULL;
    }
    tracker.slots[0].depth_va = d16_va0;
    tracker.slots[0].width = 512u;
    tracker.slots[0].height = 512u;
    tracker.slots[0].pixel_format = NM_FMT_DEPTH16_UNORM;
    tracker.slots[0].valid = 1u;

    tracker.slots[1].depth_va = d16_va1;
    tracker.slots[1].width = 512u;
    tracker.slots[1].height = 512u;
    tracker.slots[1].pixel_format = NM_FMT_DEPTH16_UNORM;
    tracker.slots[1].valid = 1u;

    tracker.slots[2].depth_va = d32_va0;
    tracker.slots[2].width = 512u;
    tracker.slots[2].height = 512u;
    tracker.slots[2].pixel_format = NM_FMT_DEPTH32_FLOAT;
    tracker.slots[2].valid = 1u;

    tracker.slots[3].depth_va = d32_va1;
    tracker.slots[3].width = 512u;
    tracker.slots[3].height = 512u;
    tracker.slots[3].pixel_format = NM_FMT_DEPTH32_FLOAT;
    tracker.slots[3].valid = 1u;
    return tracker;
}

void test_interleaved_a2d_va_overlap_and_16384_strip() {
    auto run_b2t = [](uint64_t buf_va, uint32_t buf_bpr, uint64_t tex_va, uint32_t tex_bpr,
                      uint32_t tex_w, uint32_t tex_h, uint32_t copy_w, uint32_t copy_h,
                      uint16_t fmt = NM_FMT_BGRA8_UNORM) {
        NmBufferTextureCopyPayload cp{};
        cp.buf_va = buf_va;
        cp.tex_va = tex_va;
        cp.tex_size_bytes = static_cast<uint64_t>(tex_bpr) * tex_h;
        cp.buf_bytes_per_row = buf_bpr;
        cp.tex_bytes_per_row = tex_bpr;
        cp.tex_width = tex_w;
        cp.tex_height = tex_h;
        cp.copy_width = copy_w;
        cp.copy_height = copy_h;
        cp.pixel_format = fmt;
        cp.tex_layout = NM_LAYOUT_LINEAR;

        std::vector<uint8_t> payload(sizeof(cp));
        std::memcpy(payload.data(), &cp, sizeof(cp));
        NmCommandRecord cmd{};
        cmd.opcode = NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE;
        cmd.payload_offset = 0u;
        cmd.payload_bytes = static_cast<uint32_t>(sizeof(cp));
        return emit_a740_batch(build_batch_bytes({}, {cmd}, {}, payload));
    };

    // 1a: Non-overlapping 2808x1580 BGRA8 (pitch=11232 -> 2 groups) and 2804x1580 (pitch=11216 -> 4 groups).
    {
        const auto batch2 = run_b2t(0x61000000ULL, 11232u, 0x64000000ULL, 11264u,
                                    2808u, 1580u, 2808u, 1580u);
        size_t blits2 = 0u, m2m2 = 0u;
        for (const auto &p : scan_segment_pkt7(batch2.words, batch2.segments.back())) {
            if (p.opcode == CP_BLIT) ++blits2;
            if (p.opcode == CP_MEM_TO_MEM) ++m2m2;
        }
        assert(blits2 == 2u && m2m2 == 0u);

        const auto batch4 = run_b2t(0x61000000ULL, 11216u, 0x64000000ULL, 11264u,
                                    2804u, 1580u, 2804u, 1580u);
        size_t blits4 = 0u, m2m4 = 0u;
        for (const auto &p : scan_segment_pkt7(batch4.words, batch4.segments.back())) {
            if (p.opcode == CP_BLIT) ++blits4;
            if (p.opcode == CP_MEM_TO_MEM) ++m2m4;
        }
        assert(blits4 == 4u && m2m4 == 0u);
    }

    // 1b: VA-overlapping linear B2T (>512B) MUST fall back to ordered CP_MEM_TO_MEM (0 CP_BLIT).
    {
        const auto batch = run_b2t(0x62000004ULL, 132u, 0x62000040ULL, 132u,
                                   33u, 8u, 33u, 8u);
        size_t blits = 0u, m2m = 0u;
        for (const auto &p : scan_segment_pkt7(batch.words, batch.segments.back())) {
            if (p.opcode == CP_BLIT) ++blits;
            if (p.opcode == CP_MEM_TO_MEM) ++m2m;
        }
        assert(blits == 0u && m2m > 0u);
    }

    // 1c: groups==1, rows==20000 (>16384) MUST split into 2 vertical A2D strips with every
    //     GRAS_A2D_DEST_BR.y <= 16383 and upper reserved bits [31:30] == 0.
    {
        const auto batch = run_b2t(0x63000004ULL, 64u, 0x68000000ULL, 64u,
                                   16u, 20000u, 16u, 20000u);
        size_t blits = 0u;
        for (const auto &p : scan_segment_pkt7(batch.words, batch.segments.back())) {
            if (p.opcode == CP_BLIT) ++blits;
        }
        assert(blits == 2u);
        const uint32_t br_reg = static_cast<uint32_t>(GRAS_A2D_DEST_BR(A7XX, .x = 0, .y = 0).reg);
        std::vector<uint32_t> br_ys;
        for (const auto &rw : scan_segment_reg_writes(batch.words, batch.segments.back())) {
            if (rw.first == br_reg) {
                const uint32_t y = (rw.second >> 16u) & 0x3FFFu;
                assert(((rw.second >> 30u) & 0x3u) == 0u);
                assert(y <= 16383u);
                br_ys.push_back(y);
            }
        }
        assert(br_ys.size() == 2u);
        assert(br_ys[0] == 16383u && br_ys[1] == (20000u - 16384u - 1u));
    }

    // 1d: Small copy <= 512B (32B x 4 = 128B) stays on ordered CP_MEM_TO_MEM.
    {
        const auto batch = run_b2t(0x69000004ULL, 36u, 0x6a000000ULL, 64u,
                                   8u, 4u, 8u, 4u);
        size_t blits = 0u, mcp = 0u, m2m = 0u;
        for (const auto &p : scan_segment_pkt7(batch.words, batch.segments.back())) {
            if (p.opcode == CP_BLIT) ++blits;
            if (p.opcode == CP_MEMCPY) ++mcp;
            if (p.opcode == CP_MEM_TO_MEM) ++m2m;
        }
        assert(blits == 0u && mcp == 0u && m2m > 0u);
    }

    // 1e: Adjacent touching non-overlapping spans (src ends right where dst starts) stay on A2D.
    {
        const uint64_t src_va = 0x6b000004ULL;
        const uint64_t span = 7ULL * 132ULL + 132ULL; // 8 rows * 132B = 1056B
        const uint64_t dst_va = src_va + span;        // immediately touching, non-overlapping
        const auto batch = run_b2t(src_va, 132u, dst_va, 132u, 33u, 8u, 33u, 8u);
        size_t blits = 0u, m2m = 0u;
        for (const auto &p : scan_segment_pkt7(batch.words, batch.segments.back())) {
            if (p.opcode == CP_BLIT) ++blits;
            if (p.opcode == CP_MEM_TO_MEM) ++m2m;
        }
        assert(blits > 0u && m2m == 0u);
    }
    std::printf("  [PASS] 01_interleaved_a2d_va_overlap_and_16384_vertical_strips\n");
}

void test_lrz_exact_span_and_all_blit_writes() {
    // 512x512 D16_UNORM exact TILE6_3 depth span = 512 KiB (0x80000).
    // 512x512 D32_FLOAT exact TILE6_3 depth span = 1 MiB (0x100000).
    // A blanket * 8ULL span (2 MiB) would spuriously clobber adjacent MTLHeap neighbors!
    const uint64_t d16_va0 = 0x50000000ULL;
    const uint64_t d16_va1 = d16_va0 + 0x80000ULL;
    const uint64_t d32_va0 = 0x51000000ULL;
    const uint64_t d32_va1 = d32_va0 + 0x100000ULL;

    // 2a: NM_CMD_BLIT_FILL_BUFFER (both small <512B CP_MEM_WRITE and large >=512B A2D)
    //     invalidates target slots 1 & 3 while sparing immediately preceding neighbors 0 & 2.
    {
        auto tracker = make_adjacent_heap_lrz_tracker(d16_va0, d16_va1, d32_va0, d32_va1);
        const std::vector<NmResourceDescriptor> res = {
            make_buf_res(1, d16_va1, 0x80000ULL),
            make_buf_res(2, d32_va1, 0x100000ULL),
        };
        NmCommandRecord f_small{};
        f_small.opcode = NM_CMD_BLIT_FILL_BUFFER;
        f_small.inline_args[0] = d16_va1;
        f_small.inline_args[1] = 64ULL;
        f_small.inline_args[2] = 0x3F800000ULL;
        NmCommandRecord f_large{};
        f_large.opcode = NM_CMD_BLIT_FILL_BUFFER;
        f_large.inline_args[0] = d32_va1;
        f_large.inline_args[1] = 4096ULL;
        f_large.inline_args[2] = 0x00000000ULL;
        (void)emit_a740_batch(build_batch_bytes(res, {f_small, f_large}, {}, {}), &tracker);
        assert(tracker.slots[0].valid == 1u);
        assert(tracker.slots[1].valid == 0u);
        assert(tracker.slots[2].valid == 1u);
        assert(tracker.slots[3].valid == 0u);
    }

    // 2b: NM_CMD_BLIT_COPY_BUFFER invalidates slots 1 & 3 while sparing adjacent neighbors 0 & 2.
    {
        auto tracker = make_adjacent_heap_lrz_tracker(d16_va0, d16_va1, d32_va0, d32_va1);
        const std::vector<NmResourceDescriptor> res = {
            make_buf_res(1, 0x60000000ULL, 4096ULL),
        };
        NmCommandRecord c1{};
        c1.opcode = NM_CMD_BLIT_COPY_BUFFER;
        c1.inline_args[0] = res[0].gpu_addr.va;
        c1.inline_args[1] = d16_va1;
        c1.inline_args[2] = 64ULL;
        NmCommandRecord c2{};
        c2.opcode = NM_CMD_BLIT_COPY_BUFFER;
        c2.inline_args[0] = res[0].gpu_addr.va;
        c2.inline_args[1] = d32_va1;
        c2.inline_args[2] = 64ULL;
        (void)emit_a740_batch(build_batch_bytes(res, {c1, c2}, {}, {}), &tracker);
        assert(tracker.slots[0].valid == 1u);
        assert(tracker.slots[1].valid == 0u);
        assert(tracker.slots[2].valid == 1u);
        assert(tracker.slots[3].valid == 0u);
    }

    // 2c: NM_CMD_BLIT_CLEAR_TEXTURE invalidates slot 1 while sparing adjacent neighbor slot 0.
    {
        auto tracker = make_adjacent_heap_lrz_tracker(d16_va0, d16_va1, d32_va0, d32_va1);
        NmCommandRecord clr{};
        clr.opcode = NM_CMD_BLIT_CLEAR_TEXTURE;
        clr.inline_args[0] = d16_va1;
        clr.inline_args[1] = 64ULL | (64ULL << 32); // width=64, height=64
        clr.inline_args[2] = 256ULL | (static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) << 32) |
                             (static_cast<uint64_t>(NM_LAYOUT_LINEAR) << 48);
        clr.inline_args[3] = 0ULL;
        clr.inline_args[4] = 0ULL;
        (void)emit_a740_batch(build_batch_bytes({}, {clr}, {}, {}), &tracker);
        assert(tracker.slots[0].valid == 1u);
        assert(tracker.slots[1].valid == 0u);
        assert(tracker.slots[2].valid == 1u);
        assert(tracker.slots[3].valid == 1u);
    }

    // 2d: NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE and NM_CMD_BLIT_COPY_TEXTURE invalidate targets 1 & 3
    //     while sparing adjacent MTLHeap neighbors 0 & 2.
    {
        auto tracker = make_adjacent_heap_lrz_tracker(d16_va0, d16_va1, d32_va0, d32_va1);
        NmBufferTextureCopyPayload cp{};
        cp.buf_va = 0x60000000ULL;
        cp.tex_va = d16_va1;
        cp.tex_size_bytes = 0x4000ULL;
        cp.buf_bytes_per_row = 256u;
        cp.tex_bytes_per_row = 256u;
        cp.tex_width = 64u;
        cp.tex_height = 64u;
        cp.copy_width = 64u;
        cp.copy_height = 64u;
        cp.pixel_format = NM_FMT_BGRA8_UNORM;
        cp.tex_layout = NM_LAYOUT_LINEAR;
        std::vector<uint8_t> payload(sizeof(cp));
        std::memcpy(payload.data(), &cp, sizeof(cp));

        NmCommandRecord b2t{};
        b2t.opcode = NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE;
        b2t.payload_offset = 0u;
        b2t.payload_bytes = static_cast<uint32_t>(sizeof(cp));

        NmCommandRecord ct{};
        ct.opcode = NM_CMD_BLIT_COPY_TEXTURE;
        ct.inline_args[0] = 0x60100000ULL;
        ct.inline_args[1] = d32_va1;
        ct.inline_args[2] = 64ULL | (64ULL << 32);
        ct.inline_args[3] = 256ULL | (256ULL << 32);
        ct.inline_args[4] = static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) |
                            (static_cast<uint64_t>(NM_FMT_BGRA8_UNORM) << 16) |
                            (static_cast<uint64_t>(NM_LAYOUT_LINEAR) << 32) |
                            (static_cast<uint64_t>(NM_LAYOUT_LINEAR) << 48);
        (void)emit_a740_batch(build_batch_bytes({}, {b2t, ct}, {}, payload), &tracker);
        assert(tracker.slots[0].valid == 1u);
        assert(tracker.slots[1].valid == 0u);
        assert(tracker.slots[2].valid == 1u);
        assert(tracker.slots[3].valid == 0u);
    }

    // 2e: Render pass LOAD with mismatched dimensions (256x256 vs 512x512) invalidates slot 2
    //     while sparing unrelated slot 0.
    {
        auto tracker = make_adjacent_heap_lrz_tracker(d16_va0, d16_va1, d32_va0, d32_va1);
        NmRenderPassBeginPayload rp{};
        rp.render_width = 256u;
        rp.render_height = 256u;
        rp.sample_count = 1u;
        rp.color_count = 1u;
        rp.colors[0].va = 0x52000000ULL;
        rp.colors[0].width = 256u;
        rp.colors[0].height = 256u;
        rp.colors[0].stride_bytes = 1024u;
        rp.colors[0].size_bytes = 1024ULL * 256ULL;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        rp.has_depth_stencil = 1u;
        rp.depth_stencil.va = d32_va0;
        rp.depth_stencil.size_bytes = 0x100000ULL;
        rp.depth_stencil.width = 512u;
        rp.depth_stencil.height = 512u;
        rp.depth_stencil.stride_bytes = 2048u;
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_LOAD;
        rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
        std::vector<uint8_t> payload(sizeof(rp));
        std::memcpy(payload.data(), &rp, sizeof(rp));

        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.inline_args[0] = 1ULL;
        bp.payload_offset = 0u;
        bp.payload_bytes = static_cast<uint32_t>(sizeof(rp));
        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.inline_args[0] = 1ULL;
        (void)emit_a740_batch(build_batch_bytes({}, {bp, ep}, {}, payload), &tracker);
        assert(tracker.slots[2].valid == 0u);
        assert(tracker.slots[0].valid == 1u);
    }
    std::printf("  [PASS] 02_lrz_exact_span_and_all_five_blit_write_opcodes\n");
}

} // namespace

int main() {
    test_interleaved_a2d_va_overlap_and_16384_strip();
    test_lrz_exact_span_and_all_blit_writes();
    std::printf("ALL PM4 A2D AND LRZ HARDENING TESTS PASSED!\n");
    return 0;
}
