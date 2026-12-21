// SPDX-License-Identifier: MIT AND BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Adapted from UniXNU/NativeMetal db624fa (see ../../LICENSE.NativeMetal).

// Reuse the pinned ModBuilder fixture with four adapted NativeMetal regression cases.
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/bitcode_reader.hpp"
#include "air_to_nir/mtlb_parser.hpp"

#include "X1EMipWrite.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#ifdef NM_AIR_HAS_MESA
#include "air_to_nir_internal.hpp"
#endif

using namespace nm::air;

namespace {

struct ModBuilder {
    AirModule mod;

    ModBuilder() {
        mod.target_triple = "air64_v28-apple-macosx26.0.0";
    }

    uint32_t add_type(AirType t) {
        const uint32_t id = static_cast<uint32_t>(mod.types.size());
        mod.types.push_back(std::move(t));
        return id;
    }
    uint32_t t_void() { AirType t; t.kind = TypeKind::Void; return add_type(t); }
    uint32_t t_int(uint32_t bits) { AirType t; t.kind = TypeKind::Integer; t.bit_width = bits; return add_type(t); }
    uint32_t t_half() { AirType t; t.kind = TypeKind::Half; return add_type(t); }
    uint32_t t_float() { AirType t; t.kind = TypeKind::Float; return add_type(t); }
    uint32_t t_vec(uint32_t elem, uint64_t n) { AirType t; t.kind = TypeKind::Vector; t.elem_type = elem; t.count = n; return add_type(t); }
    uint32_t t_arr(uint32_t elem, uint64_t n) { AirType t; t.kind = TypeKind::Array; t.elem_type = elem; t.count = n; return add_type(t); }
    uint32_t t_ptr(uint32_t elem, uint32_t as = 0) { AirType t; t.kind = TypeKind::Pointer; t.elem_type = elem; t.addr_space = as; return add_type(t); }
    uint32_t t_struct(std::vector<uint32_t> fields, const std::string &name = "") {
        AirType t; t.kind = TypeKind::Struct; t.fields = std::move(fields); t.name = name; return add_type(t);
    }
    uint32_t t_opaque(const std::string &name) { AirType t; t.kind = TypeKind::Opaque; t.name = name; return add_type(t); }
    uint32_t t_fn(uint32_t ret, std::vector<uint32_t> params) {
        AirType t; t.kind = TypeKind::Function; t.elem_type = ret; t.fields = std::move(params); return add_type(t);
    }

    uint32_t add_const_int(uint32_t tid, uint64_t val) {
        AirConstant c;
        c.kind = ValueKind::ConstInt;
        c.type_id = tid;
        c.int_val = val;
        const uint32_t cidx = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstInt, tid, cidx});
        return vid;
    }

    uint32_t add_const_float(uint32_t tid, float fval) {
        uint32_t bits = 0;
        std::memcpy(&bits, &fval, 4);
        AirConstant c;
        c.kind = ValueKind::ConstFloat;
        c.type_id = tid;
        c.int_val = bits;
        const uint32_t cidx = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstFloat, tid, cidx});
        return vid;
    }

    uint32_t add_const_half_bits(uint32_t tid, uint16_t hbits) {
        AirConstant c;
        c.kind = ValueKind::ConstFloat;
        c.type_id = tid;
        c.int_val = hbits;
        const uint32_t cidx = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstFloat, tid, cidx});
        return vid;
    }

    uint32_t add_const_null(uint32_t tid) {
        AirConstant c;
        c.kind = ValueKind::ConstNull;
        c.type_id = tid;
        const uint32_t cidx = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstNull, tid, cidx});
        return vid;
    }

    uint32_t add_const_undef(uint32_t tid) {
        AirConstant c;
        c.kind = ValueKind::ConstUndef;
        c.type_id = tid;
        const uint32_t cidx = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstUndef, tid, cidx});
        return vid;
    }

    uint32_t add_const_agg(uint32_t tid, std::vector<uint32_t> elem_vids) {
        AirConstant c;
        c.kind = ValueKind::ConstAggregate;
        c.type_id = tid;
        c.elems = std::move(elem_vids);
        const uint32_t cidx = static_cast<uint32_t>(mod.constants.size());
        mod.constants.push_back(std::move(c));
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        mod.values.push_back(AirValueRef{ValueKind::ConstAggregate, tid, cidx});
        return vid;
    }

    uint32_t add_global(const std::string &name, uint32_t val_tid, uint32_t addr_space, uint32_t init_vid_plus1 = 0) {
        const uint32_t p_tid = t_ptr(val_tid, addr_space);
        const uint32_t gidx = static_cast<uint32_t>(mod.globals.size());
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        AirGlobalVar gv;
        gv.name = name;
        gv.value_id = vid;
        gv.value_type_id = val_tid;
        gv.ptr_type_id = p_tid;
        gv.addr_space = addr_space;
        gv.is_const = (addr_space == 2);
        gv.init_val_id = init_vid_plus1;
        mod.globals.push_back(std::move(gv));
        mod.values.push_back(AirValueRef{ValueKind::GlobalVar, p_tid, gidx});
        return vid;
    }

    uint32_t add_func(const std::string &name, uint32_t fn_tid, bool is_decl) {
        const uint32_t p_tid = t_ptr(fn_tid, 0);
        const uint32_t fidx = static_cast<uint32_t>(mod.functions.size());
        const uint32_t vid = static_cast<uint32_t>(mod.values.size());
        AirFunction fn;
        fn.name = name;
        fn.value_id = vid;
        fn.func_type_id = fn_tid;
        fn.ptr_type_id = p_tid;
        fn.is_declaration = is_decl;
        mod.functions.push_back(std::move(fn));
        mod.values.push_back(AirValueRef{ValueKind::Function, p_tid, fidx});
        return fidx;
    }

    // Call AFTER all module-level functions & constants are added so local_value_base is fixed!
    void begin_func_body(uint32_t fidx, uint32_t num_blocks) {
        AirFunction &fn = mod.functions[fidx];
        fn.is_declaration = false;
        fn.local_value_base = static_cast<uint32_t>(mod.values.size());
        const auto &params = mod.types[fn.func_type_id].fields;
        for (size_t i = 0; i < params.size(); ++i) {
            const uint32_t vid = fn.local_value_base + static_cast<uint32_t>(fn.local_values.size());
            fn.local_values.push_back(AirValueRef{ValueKind::Argument, params[i], static_cast<uint32_t>(i)});
            fn.inst_locs.push_back({0, 0});
            fn.arg_value_ids.push_back(vid);
            fn.arg_type_ids.push_back(params[i]);
        }
        fn.blocks.resize(num_blocks);
        for (uint32_t bi = 0; bi < num_blocks; ++bi) fn.blocks[bi].index = bi;
    }

    uint32_t emit(uint32_t fidx, uint32_t bb, AirInst inst, bool has_result = true) {
        AirFunction &fn = mod.functions[fidx];
        const uint32_t inst_idx = static_cast<uint32_t>(fn.blocks[bb].insts.size());
        if (has_result) {
            const uint32_t loc_idx = static_cast<uint32_t>(fn.local_values.size());
            const uint32_t vid = fn.local_value_base + loc_idx;
            inst.value_id = vid;
            fn.local_values.push_back(AirValueRef{ValueKind::Instruction, inst.type_id, loc_idx});
            fn.inst_locs.push_back({bb, inst_idx});
        } else {
            inst.value_id = 0;
        }
        fn.blocks[bb].insts.push_back(std::move(inst));
        return fn.blocks[bb].insts.back().value_id;
    }
};

AirArgMeta make_buf_arg(uint32_t idx, uint32_t loc, uint32_t as, uint32_t buf_sz = 0, uint32_t elem_sz = 4) {
    AirArgMeta a;
    a.arg_index = idx;
    a.kind = AirArgKind::Buffer;
    a.location_index = loc;
    a.has_location_index = true;
    a.address_space = as;
    a.access = 3;
    a.type_size = elem_sz;
    a.buffer_size = buf_sz;
    return a;
}

AirArgMeta make_sys_arg(uint32_t idx, AirArgKind kind) {
    AirArgMeta a;
    a.arg_index = idx;
    a.kind = kind;
    return a;
}

} // namespace

static bool test_v35_amplification_and_vfx_weather_fixes(ir3_compiler *ir3) {
    // Part A: parse_air_metadata + Vertex lowering for air.amplification_id (ushort) and
    // air.amplification_count (uint), verifying single-view constants 0 and 1.
    {
        ModBuilder mb;
        const uint32_t ti16 = mb.t_int(16);
        const uint32_t ti32 = mb.t_int(32);
        const uint32_t tf32 = mb.t_float();
        const uint32_t tv4f32 = mb.t_vec(tf32, 4);
        const uint32_t fn_t = mb.t_fn(tv4f32, {ti32, ti16, ti32});
        const uint32_t fidx = mb.add_func("v35_amp_meta_vs", fn_t, false);

        const uint32_t c0 = mb.add_const_int(ti32, 0);
        const uint32_t c1 = mb.add_const_int(ti32, 1);
        const uint32_t c2 = mb.add_const_int(ti32, 2);
        const uint32_t c3 = mb.add_const_int(ti32, 3);
        const uint32_t cf0 = mb.add_const_float(tf32, 0.0);
        const uint32_t cf1 = mb.add_const_float(tf32, 1.0);
        const uint32_t uvec = mb.add_const_undef(tv4f32);

        mb.begin_func_body(fidx, 1);
        const auto &args = mb.mod.functions[fidx].arg_value_ids;
        // x = float(vid) + float(uint(amp_id)), y = float(amp_count), z = 0.0, w = 1.0
        AirInst zext{}; zext.kind = InstKind::Cast; zext.opcode = 1; zext.type_id = ti32; zext.operands = {args[1]};
        const uint32_t amp_u32 = mb.emit(fidx, 0, zext);
        AirInst add{}; add.kind = InstKind::BinOp; add.opcode = 0; add.type_id = ti32; add.operands = {args[0], amp_u32};
        const uint32_t sum = mb.emit(fidx, 0, add);
        AirInst fx{}; fx.kind = InstKind::Cast; fx.opcode = 6; fx.type_id = tf32; fx.operands = {sum};
        const uint32_t vx = mb.emit(fidx, 0, fx);
        AirInst fy{}; fy.kind = InstKind::Cast; fy.opcode = 6; fy.type_id = tf32; fy.operands = {args[2]};
        const uint32_t vy = mb.emit(fidx, 0, fy);
        auto ins = [&](uint32_t vec, uint32_t val, uint32_t idx_v) {
            AirInst ie{}; ie.kind = InstKind::InsertElement; ie.type_id = tv4f32; ie.operands = {vec, val, idx_v};
            return mb.emit(fidx, 0, ie);
        };
        uint32_t pos = ins(uvec, vx, c0);
        pos = ins(pos, vy, c1);
        pos = ins(pos, cf0, c2);
        pos = ins(pos, cf1, c3);
        AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv4f32; ret.operands = {pos};
        mb.emit(fidx, 0, ret, false);

        auto add_md_str = [&](const std::string &s) -> uint32_t {
            if (mb.mod.metadata.empty()) mb.mod.metadata.push_back(AirMetadata{});
            AirMetadata m{}; m.kind = MdKind::String; m.str = s;
            mb.mod.metadata.push_back(std::move(m));
            return static_cast<uint32_t>(mb.mod.metadata.size() - 1);
        };
        auto add_md_val = [&](uint32_t vid) -> uint32_t {
            if (mb.mod.metadata.empty()) mb.mod.metadata.push_back(AirMetadata{});
            AirMetadata m{}; m.kind = MdKind::Value; m.val_id = vid;
            mb.mod.metadata.push_back(std::move(m));
            return static_cast<uint32_t>(mb.mod.metadata.size() - 1);
        };
        auto add_md_node = [&](std::initializer_list<uint32_t> ops) -> uint32_t {
            if (mb.mod.metadata.empty()) mb.mod.metadata.push_back(AirMetadata{});
            AirMetadata m{}; m.kind = MdKind::Node; m.operands.assign(ops.begin(), ops.end());
            mb.mod.metadata.push_back(std::move(m));
            return static_cast<uint32_t>(mb.mod.metadata.size() - 1);
        };

        const uint32_t fn_vid = mb.mod.functions[fidx].value_id;
        const uint32_t md_pos = add_md_node({
            add_md_str("air.position"),
            add_md_str("air.arg_type_name"), add_md_str("float4"),
            add_md_str("air.arg_name"), add_md_str("position"),
        });
        const uint32_t md_vid = add_md_node({
            add_md_val(c0), add_md_str("air.vertex_id"),
            add_md_str("air.arg_type_name"), add_md_str("uint"),
            add_md_str("air.arg_name"), add_md_str("vid"),
        });
        const uint32_t md_aid = add_md_node({
            add_md_val(c1), add_md_str("air.amplification_id"),
            add_md_str("air.arg_type_name"), add_md_str("ushort"),
            add_md_str("air.arg_name"), add_md_str("amp_id"),
        });
        const uint32_t md_acnt = add_md_node({
            add_md_val(c2), add_md_str("air.amplification_count"),
            add_md_str("air.arg_type_name"), add_md_str("uint"),
            add_md_str("air.arg_name"), add_md_str("amp_count"),
        });
        const uint32_t md_outs = add_md_node({md_pos});
        const uint32_t md_ins = add_md_node({md_vid, md_aid, md_acnt});
        const uint32_t md_entry = add_md_node({add_md_val(fn_vid), md_outs, md_ins});
        mb.mod.named_metadata["air.vertex"] = {md_entry};

        std::string merr;
        if (!parse_air_metadata(mb.mod, merr) || mb.mod.entries.size() != 1u ||
            mb.mod.entries[0].inputs.size() != 3u ||
            mb.mod.entries[0].inputs[0].kind != AirArgKind::VertexId ||
            mb.mod.entries[0].inputs[1].kind != AirArgKind::AmplificationId ||
            mb.mod.entries[0].inputs[2].kind != AirArgKind::AmplificationCount) {
            std::fprintf(stderr, "[FAIL] v35 amplification parse_air_metadata mismatch: err=%s\n", merr.c_str());
            return false;
        }

        LoweringOptions opts{};
        opts.capture_nir = true;
        LoweringResult res = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, mb.mod.entries[0], opts);
        if (res.status != NM_AIR_OK || res.ir3_bytes.empty()) {
            std::fprintf(stderr, "[FAIL] v35 amplification VS compile failed: st=%d err=%s\n",
                         res.status, res.error_detail.c_str());
            return false;
        }
        // Verify constant folding: amp_count (1) -> 1.0f (0x3f800000) and no iadd remains after amp_id=0 fold.
        if (res.nir_text.find("0x3f800000") == std::string::npos ||
            res.nir_text.find("iadd") != std::string::npos) {
            std::fprintf(stderr, "[FAIL] v35 expected amp_id=0 and amp_count=1 to fold cleanly in NIR:\n%s\n",
                         res.nir_text.c_str());
            return false;
        }
    }

    // Part B: uint AmplificationId + ushort AmplificationCount in VS & FS, plus Compute stage rejection.
    {
        auto build_amp_shader = [&](AirStage stage, const char *name, AirArgKind k0, AirArgKind k1,
                                    uint32_t bw0, uint32_t bw1) -> LoweringResult {
            ModBuilder mb;
            const uint32_t t0 = mb.t_int(bw0);
            const uint32_t t1 = mb.t_int(bw1);
            const uint32_t ti32 = mb.t_int(32);
            const uint32_t tf32 = mb.t_float();
            const uint32_t tv4f32 = mb.t_vec(tf32, 4);
            const uint32_t tv = mb.t_void();
            const uint32_t tp_i32 = mb.t_ptr(ti32, 1);

            const bool is_cs = (stage == AirStage::Compute);
            const uint32_t fn_t = is_cs ? mb.t_fn(tv, {tp_i32, t0, t1}) : mb.t_fn(tv4f32, {t0, t1});
            const uint32_t fidx = mb.add_func(name, fn_t, false);
            const uint32_t c0 = mb.add_const_int(ti32, 0);
            const uint32_t c1 = mb.add_const_int(ti32, 1);
            const uint32_t c2 = mb.add_const_int(ti32, 2);
            const uint32_t c3 = mb.add_const_int(ti32, 3);
            const uint32_t cf1 = mb.add_const_float(tf32, 1.0);
            const uint32_t uvec = mb.add_const_undef(tv4f32);

            mb.begin_func_body(fidx, 1);
            const auto &args = mb.mod.functions[fidx].arg_value_ids;
            const uint32_t a0 = is_cs ? args[1] : args[0];
            const uint32_t a1 = is_cs ? args[2] : args[1];
            uint32_t v0 = a0;
            if (bw0 < 32u) {
                AirInst z{}; z.kind = InstKind::Cast; z.opcode = 1; z.type_id = ti32; z.operands = {a0};
                v0 = mb.emit(fidx, 0, z);
            }
            uint32_t v1 = a1;
            if (bw1 < 32u) {
                AirInst z{}; z.kind = InstKind::Cast; z.opcode = 1; z.type_id = ti32; z.operands = {a1};
                v1 = mb.emit(fidx, 0, z);
            }
            if (is_cs) {
                AirInst add{}; add.kind = InstKind::BinOp; add.opcode = 0; add.type_id = ti32; add.operands = {v0, v1};
                const uint32_t sv = mb.emit(fidx, 0, add);
                AirInst st{}; st.kind = InstKind::Store; st.type_id = tv; st.operands = {args[0], sv};
                mb.emit(fidx, 0, st, false);
                AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv;
                mb.emit(fidx, 0, ret, false);
            } else {
                AirInst f0{}; f0.kind = InstKind::Cast; f0.opcode = 6; f0.type_id = tf32; f0.operands = {v0};
                const uint32_t fv0 = mb.emit(fidx, 0, f0);
                AirInst f1{}; f1.kind = InstKind::Cast; f1.opcode = 6; f1.type_id = tf32; f1.operands = {v1};
                const uint32_t fv1 = mb.emit(fidx, 0, f1);
                auto ins = [&](uint32_t vec, uint32_t val, uint32_t idx_v) {
                    AirInst ie{}; ie.kind = InstKind::InsertElement; ie.type_id = tv4f32; ie.operands = {vec, val, idx_v};
                    return mb.emit(fidx, 0, ie);
                };
                uint32_t outv = ins(uvec, fv0, c0);
                outv = ins(outv, fv1, c1);
                outv = ins(outv, fv0, c2);
                outv = ins(outv, cf1, c3);
                AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv4f32; ret.operands = {outv};
                mb.emit(fidx, 0, ret, false);
            }

            AirEntryPointMeta ep{};
            ep.stage = stage;
            ep.func_val_id = mb.mod.functions[fidx].value_id;
            ep.func_name = name;
            if (is_cs) {
                ep.inputs = {make_buf_arg(0, 0, 1, 0, 4), make_sys_arg(1, k0), make_sys_arg(2, k1)};
            } else {
                ep.inputs = {make_sys_arg(0, k0), make_sys_arg(1, k1)};
                AirOutputMeta om{};
                om.struct_elem_index = 0;
                om.kind = (stage == AirStage::Vertex) ? AirOutputKind::Position : AirOutputKind::RenderTarget;
                om.rt_index = 0;
                om.type_name = "float4";
                ep.outputs = {om};
            }
            LoweringOptions opts{};
            return compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
        };

        auto vs_res = build_amp_shader(AirStage::Vertex, "v35_amp_u32_u16_vs",
                                       AirArgKind::AmplificationId, AirArgKind::AmplificationCount, 32, 16);
        if (vs_res.status != NM_AIR_OK || vs_res.ir3_bytes.empty()) {
            std::fprintf(stderr, "[FAIL] v35 VS uint amp_id + ushort amp_count failed: st=%d err=%s\n",
                         vs_res.status, vs_res.error_detail.c_str());
            return false;
        }
        auto fs_res = build_amp_shader(AirStage::Fragment, "v35_amp_u16_u32_fs",
                                       AirArgKind::AmplificationId, AirArgKind::AmplificationCount, 16, 32);
        if (fs_res.status != NM_AIR_OK || fs_res.ir3_bytes.empty()) {
            std::fprintf(stderr, "[FAIL] v35 FS ushort amp_id + uint amp_count failed: st=%d err=%s\n",
                         fs_res.status, fs_res.error_detail.c_str());
            return false;
        }
        auto cs_aid = build_amp_shader(AirStage::Compute, "v35_amp_id_cs",
                                       AirArgKind::AmplificationId, AirArgKind::ThreadIndexInThreadgroup, 32, 32);
        if (cs_aid.status != NM_AIR_ERR_UNSUPPORTED_STAGE) {
            std::fprintf(stderr, "[FAIL] v35 expected NM_AIR_ERR_UNSUPPORTED_STAGE for CS AmplificationId, got %d\n",
                         cs_aid.status);
            return false;
        }
        auto cs_acnt = build_amp_shader(AirStage::Compute, "v35_amp_cnt_cs",
                                        AirArgKind::AmplificationCount, AirArgKind::ThreadIndexInThreadgroup, 32, 32);
        if (cs_acnt.status != NM_AIR_ERR_UNSUPPORTED_STAGE) {
            std::fprintf(stderr, "[FAIL] v35 expected NM_AIR_ERR_UNSUPPORTED_STAGE for CS AmplificationCount, got %d\n",
                         cs_acnt.status);
            return false;
        }
    }

    // Part C: VS & FS optional DeviceBuffer == nullptr check via get_ssbo_size / resinfo.b
    // (VFX custom_mesh_vert arg 23 `colors` & quad_texture2d_depth_to_grey `zMinMax`), plus
    // Contract-7 guard rejecting VS ConstantBuffer (UBO) null comparison.
    {
        auto run_null_buf_cmp = [&](AirStage stage, uint32_t addr_space, uint32_t buf_sz,
                                    uint32_t loc, bool fs_set1, uint32_t cmp_op) -> LoweringResult {
            ModBuilder mb;
            const uint32_t ti1 = mb.t_int(1);
            const uint32_t ti32 = mb.t_int(32);
            const uint32_t tf32 = mb.t_float();
            const uint32_t tv4f32 = mb.t_vec(tf32, 4);
            const uint32_t tp_v4 = mb.t_ptr(tv4f32, addr_space);
            const uint32_t fn_t = mb.t_fn(tv4f32, {tp_v4});
            const uint32_t fidx = mb.add_func(stage == AirStage::Vertex ? "v35_null_buf_vs" : "v35_null_buf_fs", fn_t, false);

            const uint32_t cnull = mb.add_const_null(tp_v4);
            const uint32_t c_def = mb.add_const_null(tv4f32);
            const uint32_t c0 = mb.add_const_int(ti32, 0);

            mb.begin_func_body(fidx, 4);
            const uint32_t pbuf = mb.mod.functions[fidx].arg_value_ids[0];
            // BB0: cmp = icmp eq/ne pbuf, null; br cmp, BB1, BB2
            AirInst cmp{}; cmp.kind = InstKind::Cmp; cmp.opcode = cmp_op; cmp.type_id = ti1; cmp.operands = {pbuf, cnull};
            const uint32_t is_null = mb.emit(fidx, 0, cmp);
            AirInst br0{}; br0.kind = InstKind::Br; br0.br_is_cond = true; br0.br_cond_val = is_null;
            br0.br_true_bb = (cmp_op == 32u) ? 1u : 2u;
            br0.br_false_bb = (cmp_op == 32u) ? 2u : 1u;
            mb.emit(fidx, 0, br0, false);

            // BB1 (null): br BB3
            AirInst br1{}; br1.kind = InstKind::Br; br1.br_is_cond = false; br1.br_true_bb = 3u;
            mb.emit(fidx, 1, br1, false);

            // BB2 (non-null): load *pbuf; br BB3
            AirInst gp{}; gp.kind = InstKind::Gep; gp.type_id = tp_v4; gp.aux_type_id = tv4f32; gp.operands = {pbuf, c0};
            const uint32_t ep_v = mb.emit(fidx, 2, gp);
            AirInst ld{}; ld.kind = InstKind::Load; ld.type_id = tv4f32; ld.operands = {ep_v}; ld.alignment = 16;
            const uint32_t lv = mb.emit(fidx, 2, ld);
            AirInst br2{}; br2.kind = InstKind::Br; br2.br_is_cond = false; br2.br_true_bb = 3u;
            mb.emit(fidx, 2, br2, false);

            // BB3 (merge): phi [c_def, BB1], [lv, BB2]; ret
            AirInst phi{}; phi.kind = InstKind::Phi; phi.type_id = tv4f32; phi.phi = {{c_def, 1u}, {lv, 2u}};
            const uint32_t outv = mb.emit(fidx, 3, phi);
            AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv4f32; ret.operands = {outv};
            mb.emit(fidx, 3, ret, false);

            AirEntryPointMeta ep{};
            ep.stage = stage;
            ep.func_val_id = mb.mod.functions[fidx].value_id;
            ep.func_name = mb.mod.functions[fidx].name;
            AirArgMeta b0 = make_buf_arg(0, loc, addr_space, buf_sz, 16);
            b0.access = NM_AIR_ACCESS_READ;
            ep.inputs = {b0};
            AirOutputMeta om{};
            om.struct_elem_index = 0;
            om.kind = (stage == AirStage::Vertex) ? AirOutputKind::Position : AirOutputKind::RenderTarget;
            om.rt_index = 0;
            om.type_name = "float4";
            ep.outputs = {om};

            LoweringOptions opts{};
            opts.fs_desc_set_1 = fs_set1;
            opts.capture_nir = true;
            opts.capture_disasm = true;
            return compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
        };

        auto vs_dev = run_null_buf_cmp(AirStage::Vertex, 1u, 0u, 5u, false, 32u);
        if (vs_dev.status != NM_AIR_OK || vs_dev.ir3_bytes.empty() ||
            vs_dev.disasm_text.find("resinfo.b") == std::string::npos ||
            vs_dev.disasm_text.find("base0") == std::string::npos) {
            std::fprintf(stderr, "[FAIL] v35 VS DeviceBuffer null check failed: st=%d err=%s\n%s\n",
                         vs_dev.status, vs_dev.error_detail.c_str(), vs_dev.disasm_text.c_str());
            return false;
        }
        auto fs_dev = run_null_buf_cmp(AirStage::Fragment, 1u, 0u, 0u, true, 33u);
        if (fs_dev.status != NM_AIR_OK || fs_dev.ir3_bytes.empty() ||
            fs_dev.disasm_text.find("resinfo.b") == std::string::npos ||
            fs_dev.disasm_text.find("base1") == std::string::npos) {
            std::fprintf(stderr, "[FAIL] v35 FS DeviceBuffer null check failed: st=%d err=%s\n%s\n",
                         fs_dev.status, fs_dev.error_detail.c_str(), fs_dev.disasm_text.c_str());
            return false;
        }
        // ConstantBuffer (UBO, as=2, size=64) must NOT misuse resinfo.b on UBO descriptor!
        auto vs_ubo = run_null_buf_cmp(AirStage::Vertex, 2u, 64u, 1u, false, 32u);
        if (vs_ubo.status == NM_AIR_OK) {
            std::fprintf(stderr, "[FAIL] v35 expected VS ConstantBuffer null check to fail closed\n");
            return false;
        }
    }

    // Part D: air.atomic.{global,local}.cmpxchg.weak.i32 with pointer expected_ptr
    // (VFX particle_compute_bounding_box_simd): loads *expected, runs CAS, stores old back to
    // *expected, returns old (i32) or ok (i1), and marks DeviceBuffer binding writable!
    {
        auto run_cas_test = [&](bool is_local, bool ret_i1) -> bool {
            ModBuilder mb;
            const uint32_t tv = mb.t_void();
            const uint32_t ti1 = mb.t_int(1);
            const uint32_t ti32 = mb.t_int(32);
            const uint32_t tp_atomic = mb.t_ptr(ti32, is_local ? 3u : 1u);
            const uint32_t tp_local = mb.t_ptr(ti32, 0u);
            const uint32_t tp_out = mb.t_ptr(ti32, 1u);
            const uint32_t cas_ret_t = ret_i1 ? ti1 : ti32;
            const uint32_t cas_fn_t = mb.t_fn(cas_ret_t, {tp_atomic, tp_local, ti32, ti32, ti32, ti32, ti32, ti1});
            const uint32_t fn_cas = mb.add_func(
                is_local ? "air.atomic.local.cmpxchg.weak.i32" : "air.atomic.global.cmpxchg.weak.i32",
                cas_fn_t, true);
            const uint32_t main_t = mb.t_fn(tv, {tp_atomic, tp_out});
            const uint32_t fidx = mb.add_func(is_local ? "v35_cas_local_cs" : "v35_cas_global_cs", main_t, false);

            const uint32_t c0 = mb.add_const_int(ti32, 0);
            const uint32_t c2 = mb.add_const_int(ti32, 2);
            const uint32_t c7 = mb.add_const_int(ti32, 7);
            const uint32_t c9 = mb.add_const_int(ti32, 9);
            const uint32_t cfalse = mb.add_const_int(ti1, 0);

            mb.begin_func_body(fidx, 1);
            const auto &args = mb.mod.functions[fidx].arg_value_ids;
            AirInst al{}; al.kind = InstKind::Alloca; al.type_id = tp_local; al.aux_type_id = ti32; al.alignment = 4;
            const uint32_t exp_slot = mb.emit(fidx, 0, al);
            AirInst st_exp{}; st_exp.kind = InstKind::Store; st_exp.type_id = tv; st_exp.operands = {exp_slot, c7}; st_exp.alignment = 4;
            mb.emit(fidx, 0, st_exp, false);
            AirInst call{}; call.kind = InstKind::Call; call.type_id = cas_ret_t;
            call.callee_val_id = mb.mod.functions[fn_cas].value_id;
            call.operands = {args[0], exp_slot, c9, c0, c0, c2, c0, cfalse};
            const uint32_t rv = mb.emit(fidx, 0, call);
            uint32_t rv32 = rv;
            if (ret_i1) {
                AirInst z{}; z.kind = InstKind::Cast; z.opcode = 1; z.type_id = ti32; z.operands = {rv};
                rv32 = mb.emit(fidx, 0, z);
            }
            AirInst ld_exp{}; ld_exp.kind = InstKind::Load; ld_exp.type_id = ti32; ld_exp.operands = {exp_slot}; ld_exp.alignment = 4;
            const uint32_t updated_exp = mb.emit(fidx, 0, ld_exp);
            AirInst sum{}; sum.kind = InstKind::BinOp; sum.opcode = 0; sum.type_id = ti32; sum.operands = {rv32, updated_exp};
            const uint32_t outv = mb.emit(fidx, 0, sum);
            AirInst st_out{}; st_out.kind = InstKind::Store; st_out.type_id = tv; st_out.operands = {args[1], outv}; st_out.alignment = 4;
            mb.emit(fidx, 0, st_out, false);
            AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv;
            mb.emit(fidx, 0, ret, false);

            AirEntryPointMeta ep{};
            ep.stage = AirStage::Compute;
            ep.func_val_id = mb.mod.functions[fidx].value_id;
            ep.func_name = mb.mod.functions[fidx].name;
            AirArgMeta b0 = make_buf_arg(0, 0, is_local ? 3u : 1u, is_local ? 64u : 0u, 4);
            if (!is_local) b0.access = NM_AIR_ACCESS_READ; // Verify atomic promotes binding to WRITE!
            ep.inputs = {b0, make_buf_arg(1, 1, 1, 0, 4)};

            LoweringOptions opts{};
            opts.capture_disasm = true;
            LoweringResult res = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
            if (res.status != NM_AIR_OK || res.ir3_bytes.empty() ||
                res.disasm_text.find("cmpxchg") == std::string::npos) {
                std::fprintf(stderr, "[FAIL] v35 cmpxchg(local=%d,i1=%d) failed: st=%d err=%s\n%s\n",
                             (int)is_local, (int)ret_i1, res.status, res.error_detail.c_str(),
                             res.disasm_text.c_str());
                return false;
            }
            if (!is_local) {
                bool slot0_writable = false;
                for (const auto &b : res.meta.bindings) {
                    if (b.kind == NM_AIR_BIND_BUFFER_DEVICE && b.metal_index == 0u &&
                        (b.access & NM_AIR_ACCESS_WRITE) != 0u) {
                        slot0_writable = true;
                    }
                }
                if (!slot0_writable) {
                    std::fprintf(stderr, "[FAIL] v35 global cmpxchg did not promote slot 0 binding to WRITE\n");
                    return false;
                }
            }
            return true;
        };
        if (!run_cas_test(false, false) || !run_cas_test(true, true)) return false;
    }

    std::printf("[PASS] v35 amplification_id/count + VS/FS DeviceBuffer null check + ptr-expected cmpxchg synthetic tests green\n");
    return true;
}


bool test_v119_metallib_list_functions_long_names() {
    auto push_u16 = [](std::vector<uint8_t> &v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xFFu));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    };
    auto push_u32 = [](std::vector<uint8_t> &v, uint32_t x) {
        for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
    };
    std::vector<uint8_t> mod;
    push_u32(mod, 0x0b17c0deu);
    push_u32(mod, 0u);
    push_u32(mod, 20u);
    push_u32(mod, 12u);
    push_u32(mod, 0u);
    push_u32(mod, 0xdec04342u);
    for (uint32_t i = 4; i < 12; ++i) mod.push_back(static_cast<uint8_t>(0x30u + i));
    uint8_t sha[32];
    sha256_bytes(mod.data(), mod.size(), sha);

    const std::string ci_hdr_361 =
        "ci_affine_clampRect_clamp_to_alpha_linear_to_srgb_swizzle_rgb1_colormatrix_"
        "ipt_from_hue_chroma_hdr_luma_hue_chroma_scale_by_ratio_ipt_to_hue_chroma_"
        "colormatrix_premul_headroomToneMap_unpremul_colormatrix_hdr_volume_clip_"
        "hdr_luma_hue_chroma_ratio_ipt_to_hue_chroma_colormatrix_ipt_to_hue_chroma_"
        "colormatrix_premul_headroomToneMap_unpremul_colormatrix_hdr_volume_clip";
    const std::string long_1024 = std::string("ci_long_") + std::string(1016, 'x');
    const std::string short_fn = "ci_short";
    if (ci_hdr_361.size() <= 255u || long_1024.size() != 1024u) {
        std::fprintf(stderr, "[FAIL] v119 test name length invariant failed\n");
        return false;
    }

    const std::vector<std::pair<std::string, uint8_t>> specs = {
        {ci_hdr_361, static_cast<uint8_t>(NM_AIR_STAGE_COMPUTE)},
        {long_1024, static_cast<uint8_t>(NM_AIR_STAGE_FRAGMENT)},
        {short_fn, static_cast<uint8_t>(NM_AIR_STAGE_VERTEX)},
    };
    std::vector<uint8_t> fn_sec;
    push_u32(fn_sec, static_cast<uint32_t>(specs.size()));
    const size_t list_start = fn_sec.size();
    for (const auto &[nm_raw, stg] : specs) {
        std::vector<uint8_t> body;
        auto add_tag = [&](const char tag[4], const void *p, uint16_t len) {
            body.insert(body.end(), tag, tag + 4);
            push_u16(body, len);
            const auto *bp = static_cast<const uint8_t *>(p);
            body.insert(body.end(), bp, bp + len);
        };
        std::string nm = nm_raw;
        nm.push_back('\0');
        add_tag("NAME", nm.data(), static_cast<uint16_t>(nm.size()));
        add_tag("TYPE", &stg, 1);
        add_tag("HASH", sha, 32);
        uint8_t offt[24] = {};
        add_tag("OFFT", offt, 24);
        uint8_t mdb[8] = {};
        const uint64_t msz = mod.size();
        for (int i = 0; i < 8; ++i) mdb[i] = static_cast<uint8_t>((msz >> (i * 8)) & 0xFFu);
        add_tag("MDSZ", mdb, 8);
        body.insert(body.end(), {'E', 'N', 'D', 'T'});
        push_u32(fn_sec, static_cast<uint32_t>(4u + body.size()));
        fn_sec.insert(fn_sec.end(), body.begin(), body.end());
    }
    const size_t fn_list_len = fn_sec.size() - list_start;

    std::vector<uint8_t> mtlb(88u, 0u);
    const uint64_t fn_off = 88u;
    const uint64_t bc_off = fn_off + fn_sec.size();
    const uint64_t total_sz = bc_off + mod.size();
    std::memcpy(mtlb.data(), "MTLB", 4);
    mtlb[6] = 2; mtlb[8] = 6;
    auto put_u64 = [&](size_t at, uint64_t x) {
        for (int i = 0; i < 8; ++i) mtlb[at + i] = static_cast<uint8_t>((x >> (i * 8)) & 0xFFu);
    };
    put_u64(16, total_sz);
    put_u64(24, fn_off);
    put_u64(32, fn_list_len);
    put_u64(72, bc_off);
    put_u64(80, mod.size());
    mtlb.insert(mtlb.end(), fn_sec.begin(), fn_sec.end());
    mtlb.insert(mtlb.end(), mod.begin(), mod.end());

    NmAirFunctionDesc *funcs = nullptr;
    uint32_t count = 0;
    const NmAirStatus st = nm_air_metallib_list_functions(mtlb.data(), mtlb.size(), 1, &funcs, &count);
    if (st != NM_AIR_OK || !funcs || count != 3u) {
        std::fprintf(stderr, "[FAIL] v119 nm_air_metallib_list_functions failed st=%d count=%u\n", (int)st, count);
        nm_air_metallib_free_functions(funcs);
        return false;
    }
    bool ok = true;
    for (uint32_t i = 0; i < count; ++i) {
        if (!funcs[i].name || specs[i].first != funcs[i].name ||
            funcs[i].stage != specs[i].second ||
            funcs[i].bitcode_size != 12u ||
            std::memcmp(funcs[i].sha256, sha, 32) != 0) {
            std::fprintf(stderr, "[FAIL] v119 desc[%u] mismatch: got_len=%zu want_len=%zu stage=%u\n",
                         i, funcs[i].name ? std::strlen(funcs[i].name) : 0u, specs[i].first.size(), funcs[i].stage);
            ok = false;
        }
    }

    // Verify cache key computation works with the full >255-byte names and distinguishes them.
    NmAirCompileRequest req0{}, req1{};
    req0.metallib_bytes = mtlb.data();
    req0.metallib_size = mtlb.size();
    req0.function_name = funcs[0].name;
    req1.metallib_bytes = mtlb.data();
    req1.metallib_size = mtlb.size();
    req1.function_name = funcs[1].name;
    NmAirCacheKey k0{}, k1{};
    if (nm_air_cache_compute_key(NM_AIR_CHIP_ADRENO_740, &req0, &k0) != NM_AIR_OK ||
        nm_air_cache_compute_key(NM_AIR_CHIP_ADRENO_740, &req1, &k1) != NM_AIR_OK ||
        std::memcmp(k0.bytes, k1.bytes, sizeof(k0.bytes)) == 0) {
        std::fprintf(stderr, "[FAIL] v119 cache key failed for long function names\n");
        ok = false;
    }

    nm_air_metallib_free_functions(funcs);
    if (ok) {
        std::printf("[PASS] v119 nm_air_metallib_list_functions preserves >255-byte names (%zuB, 1024B) without truncation\n",
                    ci_hdr_361.size());
    }
    return ok;
}


static bool test_v39_tier2_bindless_slot_bounds_clamp(ir3_compiler *ir3) {
    // Verify that dynamic Tier-2 texture (desc_set=2, 65536 slots) and sampler (desc_set=3,
    // 4096 slots) handles loaded from an argument buffer are bounds-checked in full 64-bit
    // (hi == 0 && lo < limit) and folded to reserved safe null slot 0 when out of bounds.
    ModBuilder mb;
    const uint32_t ti1 = mb.t_int(1);
    const uint32_t ti32 = mb.t_int(32);
    const uint32_t tf32 = mb.t_float();
    const uint32_t tf2 = mb.t_vec(tf32, 2);
    const uint32_t tf4 = mb.t_vec(tf32, 4);
    const uint32_t t_tex_op = mb.t_opaque("metal.texture2d");
    const uint32_t t_smp_op = mb.t_opaque("metal.sampler");
    const uint32_t tp_tex = mb.t_ptr(t_tex_op, 1);
    const uint32_t tp_smp = mb.t_ptr(t_smp_op, 2);
    const uint32_t ts_ab = mb.t_struct({tp_tex, tp_tex, tp_smp, tp_smp, ti32}, "Tier2ClampAb");
    const uint32_t tp_ab = mb.t_ptr(ts_ab, 2);
    const uint32_t tp_tex_in_ab = mb.t_ptr(tp_tex, 2);
    const uint32_t tp_smp_in_ab = mb.t_ptr(tp_smp, 2);
    const uint32_t tp_i32_in_ab = mb.t_ptr(ti32, 2);

    const uint32_t main_t = mb.t_fn(tf4, {tp_ab, tf2});
    const uint32_t sample_fn_t = mb.t_fn(tf4, {tp_tex, tp_smp, tf2, ti1, ti32, ti32, ti1, tf32, tf32, ti32});
    const uint32_t fidx = mb.add_func("v39_tier2_bindless_clamp_fs", main_t, false);
    const uint32_t f_sample = mb.add_func("air.sample_texture_2d.v4f32", sample_fn_t, true);

    const uint32_t c0_i1 = mb.add_const_int(ti1, 0);
    const uint32_t c0_i32 = mb.add_const_int(ti32, 0);
    const uint32_t c1_i32 = mb.add_const_int(ti32, 1);
    const uint32_t c2_i32 = mb.add_const_int(ti32, 2);
    const uint32_t c3_i32 = mb.add_const_int(ti32, 3);
    const uint32_t c4_i32 = mb.add_const_int(ti32, 4);
    const uint32_t c0_f32 = mb.add_const_float(tf32, 0.0f);

    mb.begin_func_body(fidx, 1);
    const auto &args = mb.mod.functions[fidx].arg_value_ids;

    auto load_field = [&](uint32_t f_idx_c, uint32_t ptr_ty, uint32_t val_ty) -> uint32_t {
        AirInst g{}; g.kind = InstKind::Gep; g.type_id = ptr_ty;
        g.aux_type_id = ts_ab; g.operands = {args[0], c0_i32, f_idx_c};
        const uint32_t p = mb.emit(fidx, 0, g);
        AirInst l{}; l.kind = InstKind::Load; l.type_id = val_ty; l.operands = {p};
        return mb.emit(fidx, 0, l);
    };
    const uint32_t v_tex0 = load_field(c0_i32, tp_tex_in_ab, tp_tex);
    const uint32_t v_tex1 = load_field(c1_i32, tp_tex_in_ab, tp_tex);
    const uint32_t v_smp0 = load_field(c2_i32, tp_smp_in_ab, tp_smp);
    const uint32_t v_smp1 = load_field(c3_i32, tp_smp_in_ab, tp_smp);
    const uint32_t v_pick = load_field(c4_i32, tp_i32_in_ab, ti32);

    // Dynamic select prevents v322 static argbuf tex/smp promotion, keeping both on base2/base3.
    AirInst cmp_p{}; cmp_p.kind = InstKind::Cmp; cmp_p.opcode = 32; cmp_p.type_id = ti1;
    cmp_p.operands = {v_pick, c0_i32};
    const uint32_t v_is0 = mb.emit(fidx, 0, cmp_p);
    AirInst sel_t{}; sel_t.kind = InstKind::Select; sel_t.type_id = tp_tex;
    sel_t.operands = {v_is0, v_tex0, v_tex1};
    const uint32_t v_tex = mb.emit(fidx, 0, sel_t);
    AirInst sel_s{}; sel_s.kind = InstKind::Select; sel_s.type_id = tp_smp;
    sel_s.operands = {v_is0, v_smp0, v_smp1};
    const uint32_t v_smp = mb.emit(fidx, 0, sel_s);

    AirInst csam{}; csam.kind = InstKind::Call; csam.type_id = tf4;
    csam.callee_val_id = mb.mod.functions[f_sample].value_id;
    csam.operands = {v_tex, v_smp, args[1], c0_i1, c0_i32, c0_i32, c0_i1, c0_f32, c0_f32, c0_i32};
    const uint32_t v_sam = mb.emit(fidx, 0, csam);

    AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tf4; ret.operands = {v_sam};
    mb.emit(fidx, 0, ret, false);

    AirArgMeta ab{};
    ab.arg_index = 0;
    ab.location_index = 2;
    ab.kind = AirArgKind::ArgumentBuffer;
    ab.address_space = 2;
    ab.buffer_size = 40;
    ab.access = NM_AIR_ACCESS_READ;
    ab.arg_name = "mat";
    AirArgBufField f0{}; f0.byte_offset = 0;  f0.byte_size = 8; f0.location_index = 0; f0.kind = AirArgKind::Texture;
    AirArgBufField f1{}; f1.byte_offset = 8;  f1.byte_size = 8; f1.location_index = 1; f1.kind = AirArgKind::Texture;
    AirArgBufField f2{}; f2.byte_offset = 16; f2.byte_size = 8; f2.location_index = 2; f2.kind = AirArgKind::Sampler;
    AirArgBufField f3{}; f3.byte_offset = 24; f3.byte_size = 8; f3.location_index = 3; f3.kind = AirArgKind::Sampler;
    AirArgBufField f4{}; f4.byte_offset = 32; f4.byte_size = 4; f4.location_index = 4; f4.kind = AirArgKind::Unknown;
    ab.argbuf_fields = {f0, f1, f2, f3, f4};

    AirArgMeta fin{};
    fin.arg_index = 1;
    fin.kind = AirArgKind::FragmentInput;
    fin.interp = AirInterpMode::Smooth;
    fin.stage_io_tag = "user(uv)";

    AirEntryPointMeta ep{};
    ep.stage = AirStage::Fragment;
    ep.func_val_id = mb.mod.functions[fidx].value_id;
    ep.func_name = "v39_tier2_bindless_clamp_fs";
    ep.inputs = {ab, fin};
    AirOutputMeta o0{}; o0.kind = AirOutputKind::RenderTarget; o0.rt_index = 0; o0.type_name = "float4";
    ep.outputs = {o0};

    LoweringOptions opts{};
    opts.tier2_argbuf = true;
    opts.fs_desc_set_1 = true;
    opts.capture_nir = true;
    opts.capture_disasm = true;
    LoweringResult res = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
    const bool has_tex_clamp = (res.nir_text.find("0x00010000") != std::string::npos ||
                                res.nir_text.find("65536") != std::string::npos);
    const bool has_smp_clamp = (res.nir_text.find("0x00001000") != std::string::npos ||
                                res.nir_text.find("4096") != std::string::npos);
    const bool has_base2_sam = (res.disasm_text.find("sam.s2en") != std::string::npos &&
                                res.disasm_text.find("base2") != std::string::npos);
    if (res.status != NM_AIR_OK || res.ir3_bytes.empty() || !has_tex_clamp || !has_smp_clamp || !has_base2_sam) {
        std::fprintf(stderr,
                     "[FAIL] v39 tier2 bindless slot bounds clamp failed: st=%d err=%s tex_clamp=%d smp_clamp=%d base2_sam=%d\nNIR:\n%s\nIR3:\n%s\n",
                     res.status, res.error_detail.c_str(), (int)has_tex_clamp, (int)has_smp_clamp, (int)has_base2_sam,
                     res.nir_text.c_str(), res.disasm_text.c_str());
        return false;
    }
    std::printf("[PASS] v39 tier2 bindless slot bounds clamp (desc_set=2 < 65536, desc_set=3 < 4096 -> safe null slot 0)\n");
    return true;
}


static bool test_v118_fp16_ftz_div_widening(ir3_compiler *ir3) {
    // Part 1: Reproduce WeatherUI RainDropsNotMoving FP16 FTZ division underflow:
    //   scale = (age < 0.1h) ? 0.0001h : 0.7h;
    //   outer = (R + 0.08h) * scale;
    //   inner = (R + 0.04h) * scale;
    //   t     = clamp((d - outer) / (inner - outer), 0.0h, 1.0h);
    // On Adreno gen < 8 (FP16 FTZ), 0.14h * 0.0001h and 0.10h * 0.0001h flush to +0.0h, turning
    // inner - outer = -4e-6h into +0.0h and rcp(+0.0h) into +inf (saturating t to 1.0 across
    // the entire grid cell). Verify widen_fp16_div_for_ftz promotes the division and its
    // producer arithmetic chain to FP32 (0 `rcp hr`, >= 1 `rcp r`), while NM_AIR_NO_WIDEN_F16_DIV=1
    // restores the legacy `rcp hr` path and changes the cache revision tag.
    {
        ModBuilder mb;
        const uint32_t tv = mb.t_void();
        const uint32_t ti1 = mb.t_int(1);
        const uint32_t ti32 = mb.t_int(32);
        const uint32_t tf16 = mb.t_half();
        const uint32_t tp_f16 = mb.t_ptr(tf16, 1);
        const uint32_t clamp_t = mb.t_fn(tf16, {tf16, tf16, tf16});
        const uint32_t clamp_f = mb.add_func("air.clamp.f16", clamp_t, true);
        const uint32_t main_t = mb.t_fn(tv, {tp_f16, tp_f16, ti32});
        const uint32_t fidx = mb.add_func("v118_fp16_ftz_smoothstep_cs", main_t, false);

        const uint32_t c0 = mb.add_const_int(ti32, 0);
        const uint32_t c1 = mb.add_const_int(ti32, 1);
        const uint32_t c2 = mb.add_const_int(ti32, 2);
        const uint32_t h_zero   = mb.add_const_half_bits(tf16, 0x0000u); // 0.0h
        const uint32_t h_one    = mb.add_const_half_bits(tf16, 0x3c00u); // 1.0h
        const uint32_t h_0p1    = mb.add_const_half_bits(tf16, 0x2e66u); // 0.1h
        const uint32_t h_0p0001 = mb.add_const_half_bits(tf16, 0x068eu); // 0.0001h
        const uint32_t h_0p7    = mb.add_const_half_bits(tf16, 0x399au); // 0.7h
        const uint32_t h_0p08   = mb.add_const_half_bits(tf16, 0x2d1fu); // 0.08h
        const uint32_t h_0p04   = mb.add_const_half_bits(tf16, 0x291fu); // 0.04h

        mb.begin_func_body(fidx, 1);
        const auto &args = mb.mod.functions[fidx].arg_value_ids;
        auto load_in = [&](uint32_t idx_c) -> uint32_t {
            AirInst off{}; off.kind = InstKind::BinOp; off.type_id = ti32; off.opcode = 0; off.operands = {args[2], idx_c};
            const uint32_t i = mb.emit(fidx, 0, off);
            AirInst g{}; g.kind = InstKind::Gep; g.type_id = tp_f16; g.aux_type_id = tf16; g.operands = {args[0], i};
            const uint32_t p = mb.emit(fidx, 0, g);
            AirInst l{}; l.kind = InstKind::Load; l.type_id = tf16; l.operands = {p}; l.alignment = 2;
            return mb.emit(fidx, 0, l);
        };
        const uint32_t age = load_in(c0);
        const uint32_t rad = load_in(c1);
        const uint32_t dist = load_in(c2);

        AirInst lt{}; lt.kind = InstKind::Cmp; lt.type_id = ti1; lt.opcode = 4; lt.operands = {age, h_0p1};
        const uint32_t is_small = mb.emit(fidx, 0, lt);
        AirInst sel{}; sel.kind = InstKind::Select; sel.type_id = tf16; sel.operands = {is_small, h_0p0001, h_0p7};
        const uint32_t scale = mb.emit(fidx, 0, sel);

        AirInst a_out{}; a_out.kind = InstKind::BinOp; a_out.type_id = tf16; a_out.opcode = 0; a_out.operands = {rad, h_0p08};
        const uint32_t r_out = mb.emit(fidx, 0, a_out);
        AirInst m_out{}; m_out.kind = InstKind::BinOp; m_out.type_id = tf16; m_out.opcode = 2; m_out.operands = {r_out, scale};
        const uint32_t outer = mb.emit(fidx, 0, m_out);

        AirInst a_in{}; a_in.kind = InstKind::BinOp; a_in.type_id = tf16; a_in.opcode = 0; a_in.operands = {rad, h_0p04};
        const uint32_t r_in = mb.emit(fidx, 0, a_in);
        AirInst m_in{}; m_in.kind = InstKind::BinOp; m_in.type_id = tf16; m_in.opcode = 2; m_in.operands = {r_in, scale};
        const uint32_t inner = mb.emit(fidx, 0, m_in);

        AirInst sub_n{}; sub_n.kind = InstKind::BinOp; sub_n.type_id = tf16; sub_n.opcode = 1; sub_n.operands = {dist, outer};
        const uint32_t num = mb.emit(fidx, 0, sub_n);
        AirInst sub_d{}; sub_d.kind = InstKind::BinOp; sub_d.type_id = tf16; sub_d.opcode = 1; sub_d.operands = {inner, outer};
        const uint32_t den = mb.emit(fidx, 0, sub_d);
        AirInst div{}; div.kind = InstKind::BinOp; div.type_id = tf16; div.opcode = 4; div.operands = {num, den};
        const uint32_t q = mb.emit(fidx, 0, div);

        AirInst cl{}; cl.kind = InstKind::Call; cl.type_id = tf16; cl.callee_val_id = mb.mod.functions[clamp_f].value_id;
        cl.operands = {q, h_zero, h_one};
        const uint32_t sat = mb.emit(fidx, 0, cl);

        AirInst go{}; go.kind = InstKind::Gep; go.type_id = tp_f16; go.aux_type_id = tf16; go.operands = {args[1], args[2]};
        const uint32_t po = mb.emit(fidx, 0, go);
        AirInst st{}; st.kind = InstKind::Store; st.type_id = tv; st.operands = {po, sat}; st.alignment = 2;
        mb.emit(fidx, 0, st, false);
        AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv;
        mb.emit(fidx, 0, ret, false);

        AirEntryPointMeta ep{};
        ep.stage = AirStage::Compute;
        ep.func_val_id = mb.mod.functions[fidx].value_id;
        ep.func_name = "v118_fp16_ftz_smoothstep_cs";
        ep.reqd_workgroup_size[0] = 64; ep.reqd_workgroup_size[1] = 1; ep.reqd_workgroup_size[2] = 1;
        ep.inputs = {
            make_buf_arg(0, 0, 1, 0, 2),
            make_buf_arg(1, 1, 1, 0, 2),
            make_sys_arg(2, AirArgKind::ThreadPosInGrid),
        };
        LoweringOptions opts{};
        opts.allow_fp16 = true;
        opts.bindless = true;
        opts.capture_disasm = true;

        unsetenv("NM_AIR_NO_WIDEN_F16_DIV");
        LoweringResult res_on = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
        if (res_on.status != NM_AIR_OK || res_on.disasm_text.empty() ||
            res_on.disasm_text.find("rcp hr") != std::string::npos ||
            res_on.disasm_text.find("rcp r") == std::string::npos) {
            std::fprintf(stderr, "[FAIL] v118 part1 expected FP32 rcp r and zero rcp hr: st=%d err=%s\n%s\n",
                         res_on.status, res_on.error_detail.c_str(), res_on.disasm_text.c_str());
            return false;
        }

        setenv("NM_AIR_NO_WIDEN_F16_DIV", "1", 1);
        LoweringResult res_off = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
        unsetenv("NM_AIR_NO_WIDEN_F16_DIV");
        if (res_off.status != NM_AIR_OK ||
            res_off.disasm_text.find("rcp hr") == std::string::npos) {
            std::fprintf(stderr, "[FAIL] v118 part1 opt-out expected rcp hr:\n%s\n",
                         res_off.disasm_text.c_str());
            return false;
        }
    }

    // Part 2: Constant normal FP16 divisor (`x / 2.0h`) must stay native FP16 (`mul.f hr`, 0 `rcp`).
    {
        ModBuilder mb;
        const uint32_t tv = mb.t_void();
        const uint32_t ti32 = mb.t_int(32);
        const uint32_t tf16 = mb.t_half();
        const uint32_t tp_f16 = mb.t_ptr(tf16, 1);
        const uint32_t main_t = mb.t_fn(tv, {tp_f16, tp_f16, ti32});
        const uint32_t fidx = mb.add_func("v118_fp16_const_div_cs", main_t, false);
        const uint32_t h_two = mb.add_const_half_bits(tf16, 0x4000u); // 2.0h

        mb.begin_func_body(fidx, 1);
        const auto &args = mb.mod.functions[fidx].arg_value_ids;
        AirInst gi{}; gi.kind = InstKind::Gep; gi.type_id = tp_f16; gi.aux_type_id = tf16; gi.operands = {args[0], args[2]};
        const uint32_t pi = mb.emit(fidx, 0, gi);
        AirInst li{}; li.kind = InstKind::Load; li.type_id = tf16; li.operands = {pi}; li.alignment = 2;
        const uint32_t x = mb.emit(fidx, 0, li);
        AirInst div{}; div.kind = InstKind::BinOp; div.type_id = tf16; div.opcode = 4; div.operands = {x, h_two};
        const uint32_t y = mb.emit(fidx, 0, div);
        AirInst go{}; go.kind = InstKind::Gep; go.type_id = tp_f16; go.aux_type_id = tf16; go.operands = {args[1], args[2]};
        const uint32_t po = mb.emit(fidx, 0, go);
        AirInst st{}; st.kind = InstKind::Store; st.type_id = tv; st.operands = {po, y}; st.alignment = 2;
        mb.emit(fidx, 0, st, false);
        AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv;
        mb.emit(fidx, 0, ret, false);

        AirEntryPointMeta ep{};
        ep.stage = AirStage::Compute;
        ep.func_val_id = mb.mod.functions[fidx].value_id;
        ep.func_name = "v118_fp16_const_div_cs";
        ep.reqd_workgroup_size[0] = 64; ep.reqd_workgroup_size[1] = 1; ep.reqd_workgroup_size[2] = 1;
        ep.inputs = {
            make_buf_arg(0, 0, 1, 0, 2),
            make_buf_arg(1, 1, 1, 0, 2),
            make_sys_arg(2, AirArgKind::ThreadPosInGrid),
        };
        LoweringOptions opts{};
        opts.allow_fp16 = true;
        opts.bindless = true;
        opts.capture_disasm = true;
        LoweringResult res = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
        if (res.status != NM_AIR_OK ||
            res.disasm_text.find("rcp ") != std::string::npos ||
            res.disasm_text.find("mul.f hr") == std::string::npos) {
            std::fprintf(stderr, "[FAIL] v118 part2 const div expected native FP16 mul.f hr (0 rcp):\n%s\n",
                         res.disasm_text.c_str());
            return false;
        }
    }

    std::printf("[PASS] v118 fp16 FTZ div widening: RainDropsNotMoving smoothstep widened to FP32 (0 rcp hr), opt-out works, const div stays FP16\n");
    return true;
}

#ifdef NM_AIR_HAS_MESA
static bool test_compute_mip_write_tables(ir3_compiler *ir3) {
    x1e_mip::Layout layout{};
    if (layout.append(128, 232, 16) || layout.append(0, 232, 17) || layout.append(0, 0, 16)) return false;
    for (uint32_t i = 0; i < 128; ++i) {
        const auto start = i < 3 ? 232u - i * 16u : 1280u + (i - 3) * 16u;
        if (!layout.append(i, start, 16) || layout.end() != (i < 3 ? 248u : start + 16u)) return false;
        if (layout.append(i, x1e_mip::slot(i + 1), 16)) return false;
    }
    auto reordered = layout;
    std::swap(reordered.base[0], reordered.base[1]);
    if (reordered.matches(layout) || !layout.matches(layout)) return false;

    ModBuilder mb;
    const auto tv = mb.t_void(), ti = mb.t_int(32), ti2 = mb.t_vec(ti, 2), tf4 = mb.t_vec(mb.t_float(), 4);
    const auto tp = mb.t_ptr(mb.t_opaque("metal.texture2d"), 1);
    const auto fn = mb.add_func("mip_writes", mb.t_fn(tv, {tp, tp, tp, ti}), false);
    const auto store = mb.add_func("air.write_texture_2d.v4f32", mb.t_fn(tv, {tp, ti2, tf4, ti}), true);
    const auto coord = mb.add_const_null(ti2), color = mb.add_const_null(tf4);
    const auto zero = mb.add_const_int(ti, 0), one = mb.add_const_int(ti, 1);
    mb.begin_func_body(fn, 1);
    const auto &args = mb.mod.functions[fn].arg_value_ids;
    auto write = [&](unsigned arg, uint32_t lod) {
        AirInst call{};
        call.kind = InstKind::Call;
        call.type_id = tv;
        call.callee_val_id = mb.mod.functions[store].value_id;
        call.operands = {args[arg], coord, color, lod};
        mb.emit(fn, 0, call, false);
    };
    write(0, zero); // ordinary LOD 0 needs no table
    write(2, args[3]);
    write(1, one);
    write(2, one); // reuse the first table
    AirInst ret{};
    ret.kind = InstKind::Ret;
    ret.type_id = tv;
    mb.emit(fn, 0, ret, false);

    AirEntryPointMeta ep{};
    ep.stage = AirStage::Compute;
    ep.func_val_id = mb.mod.functions[fn].value_id;
    ep.func_name = "mip_writes";
    const uint32_t indices[] = {0, 3, 67};
    for (uint32_t i = 0; i < 3; ++i) {
        AirArgMeta t{};
        t.arg_index = i;
        t.kind = AirArgKind::Texture;
        t.location_index = indices[i];
        t.has_location_index = true;
        t.tex_dim = 2;
        t.access = NM_AIR_ACCESS_WRITE;
        ep.inputs.push_back(t);
    }
    ep.inputs.push_back(make_sys_arg(3, AirArgKind::ThreadPosInGrid));
    for (bool tier2 : {false, true}) {
        LoweringOptions opts{};
        opts.bindless = true;
        opts.tier2_argbuf = tier2;
        auto res = compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts);
        unsigned tables = 0;
        for (const auto &b : res.meta.bindings) {
            if (b.kind != x1e_mip::binding) continue;
            if (b.metal_index != (tables ? 3u : 67u) || b.desc_slot != (tables ? 216u : 232u) ||
                b.buffer_size != 16u || b.desc_set != 0u || b.access != NM_AIR_ACCESS_WRITE) {
                std::fprintf(stderr, "[FAIL] unexpected compute mip table %u\n", tables);
                return false;
            }
            ++tables;
        }
        if (res.status != NM_AIR_OK || res.ir3_bytes.empty() || tables != 2u) {
            std::fprintf(stderr, "[FAIL] compute mip write tables: %u tables, %s\n", tables, res.error_detail.c_str());
            return false;
        }
        std::printf("[PASS] compute mip write tables: Tier %d, LOD 0, dynamic/repeated stores (ir3=%zuB)\n",
                    tier2 ? 2 : 1, res.ir3_bytes.size());
    }
    LoweringOptions opts{};
    opts.bindless = true;
    auto compile = [&] { return compile_air_entry_to_ir3(ir3, NM_AIR_CHIP_ADRENO_740, mb.mod, ep, opts); };
    ep.inputs[2].location_index = 128;
    if (compile().status == NM_AIR_OK) {
        std::fprintf(stderr, "[FAIL] mip write accepted out-of-range texture\n");
        return false;
    }
    ep.inputs[2].location_index = 67;
    ep.stage = AirStage::Fragment;
    ep.inputs[3].kind = AirArgKind::FragmentInput;
    ep.inputs[3].interp = AirInterpMode::Flat;
    ep.inputs[3].stage_io_tag = "user(lod)";
    opts.fs_desc_set_1 = true;
    const auto fs = compile();
    if (fs.status != NM_AIR_OK || fs.ir3_bytes.empty()) return false;
    for (const auto &b : fs.meta.bindings) {
        if (b.kind == x1e_mip::binding) return false;
    }
    std::printf("[PASS] mip write bounds and unchanged fragment reflection\n");
    return true;
}
#endif

int main() {
#ifndef NM_AIR_HAS_MESA
    std::fprintf(stderr, "SKIP: NM_AIR_HAS_MESA not enabled\n");
    return 0;
#else
    struct fd_dev_id dev_id{};
    dev_id.chip_id = NM_AIR_CHIP_ADRENO_740;
    const struct fd_dev_info *info = fd_dev_info_raw(&dev_id);
    if (!info) return 1;
    struct ir3_compiler_options opts{};
    opts.disable_cache = true;
    opts.push_ubo_with_preamble = true;
    opts.bindless_fb_read_descriptor = -1;
    opts.bindless_fb_read_slot = -1;
    opts.storage_16bit = info->props.storage_16bit;
    opts.storage_8bit = false;
    opts.uche_trap_base = 0x0001fffffffff000ull;
    struct ir3_compiler *ir3 = ir3_compiler_create(nullptr, &dev_id, info, &opts);
    if (!ir3) return 1;
    glsl_type_singleton_init_or_ref();

    int failures = 0;
    if (!test_compute_mip_write_tables(ir3)) ++failures;
    if (!test_v35_amplification_and_vfx_weather_fixes(ir3)) ++failures;
    if (!test_v119_metallib_list_functions_long_names()) ++failures;
    if (!test_v39_tier2_bindless_slot_bounds_clamp(ir3)) ++failures;
    if (!test_v118_fp16_ftz_div_widening(ir3)) ++failures;
    glsl_type_singleton_decref();
    ir3_compiler_destroy(ir3);
    std::printf("NativeMetal AIR probes: failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
#endif
}
