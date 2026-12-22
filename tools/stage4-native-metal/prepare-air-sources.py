"""在独立构建目录生成 X1E 的 AIR 编译单元，保留上游源文件和缓存格式。"""

import argparse
from pathlib import Path


def replace_once(text, anchor, replacement):
    if text.count(anchor) != 1:
        raise ValueError(f"AIR 源文件版本不匹配，未找到唯一位置 {anchor[:70]!r}")
    return text.replace(anchor, replacement, 1)


def parser_source(text):
    anchor = "void sha256_bytes(const uint8_t *data, size_t len, uint8_t out[32]) {"
    return replace_once(text, anchor, anchor + """
    if (x1e_air::digest(data, len, nullptr, 0, out))
        return;""")


def cache_source(text):
    for digest, header, payload, length in (
        ("file_sha", "file_buf.data()", "payload.data()", "payload.size()"),
        ("calc_sha", "raw_data", "raw_data + 128", "payload_bytes"),
    ):
        original = f"""    std::vector<uint8_t> auth_buf;
    auth_buf.reserve(96 + {length});
    put_bytes(auth_buf, {header}, 96);
    put_bytes(auth_buf, {payload}, {length});
    uint8_t {digest}[32]{{}};
    nm::air::sha256_bytes(auth_buf.data(), auth_buf.size(), {digest});"""
        revised = f"""    uint8_t {digest}[32]{{}};
    if (!x1e_air::digest({header}, 96, {payload}, {length}, {digest}))
        return NM_AIR_CACHE_ERR_IO;"""
        text = replace_once(text, original, revised)
    text = replace_once(
        text,
        """NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader) {
    if (!cache_dir || !cache_dir[0] || !valid_hex_key(key) || !shader ||
        !shader->ir3_bytes || shader->ir3_byte_count == 0) {
        return NM_AIR_CACHE_ERR_INVALID;
    }""",
        """static NmAirCacheStatus encode_cache_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          std::vector<uint8_t> &file_buf) {
    if (!valid_hex_key(key) || !shader ||
        !shader->ir3_bytes || shader->ir3_byte_count == 0) {
        return NM_AIR_CACHE_ERR_INVALID;
    }""",
    )
    text = replace_once(
        text,
        """    std::vector<uint8_t> file_buf;
    file_buf.reserve(128 + payload.size());""",
        """    file_buf.clear();
    file_buf.reserve(128 + payload.size());""",
    )
    text = replace_once(
        text,
        """    // Header must be exactly 128 bytes
    if (file_buf.size() != 128) return NM_AIR_CACHE_ERR_INVALID;
    put_bytes(file_buf, payload.data(), payload.size());

    const std::string sub = cache_subdir_path(cache_dir, *key);""",
        """    // Header must be exactly 128 bytes
    if (file_buf.size() != 128) return NM_AIR_CACHE_ERR_INVALID;
    put_bytes(file_buf, payload.data(), payload.size());
    return NM_AIR_CACHE_STORED;
}

NmAirCacheStatus nm_air_cache_encode_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          uint8_t **out_bytes,
                                          size_t *out_size) {
    if (!out_bytes || !out_size) return NM_AIR_CACHE_ERR_INVALID;
    *out_bytes = nullptr;
    *out_size = 0;
    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus st = encode_cache_blob(key, shader, file_buf);
    if (st != NM_AIR_CACHE_STORED) return st;
    auto *copy = static_cast<uint8_t *>(std::malloc(file_buf.size()));
    if (!copy) return NM_AIR_CACHE_ERR_OOM;
    std::memcpy(copy, file_buf.data(), file_buf.size());
    *out_bytes = copy;
    *out_size = file_buf.size();
    return NM_AIR_CACHE_STORED;
}

NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader) {
    if (!cache_dir || !cache_dir[0]) {
        return NM_AIR_CACHE_ERR_INVALID;
    }
    std::vector<uint8_t> file_buf;
    const NmAirCacheStatus enc_st = encode_cache_blob(key, shader, file_buf);
    if (enc_st != NM_AIR_CACHE_STORED) return enc_st;

    const std::string sub = cache_subdir_path(cache_dir, *key);""",
    )
    text = replace_once(
        text,
        """    return NM_AIR_CACHE_HIT;
}

NmAirCacheStatus nm_air_cache_load(const char *cache_dir,""",
        """    return NM_AIR_CACHE_HIT;
}

NmAirCacheStatus nm_air_cache_decode_blob(const uint8_t *blob,
                                          size_t blob_size,
                                          uint32_t chip_id,
                                          const NmAirCacheKey *key,
                                          NmAirCompiledShader *out_shader) {
    if (!blob || blob_size < 128 || !valid_hex_key(key) || !out_shader) {
        return NM_AIR_CACHE_ERR_INVALID;
    }
    std::memset(out_shader, 0, sizeof(*out_shader));
    return decode_cache_blob(blob, blob_size, chip_id, key, out_shader);
}

NmAirCacheStatus nm_air_cache_load(const char *cache_dir,""",
    )
    return text


def cache_header_source(text):
    anchor = """NmAirCacheStatus nm_air_cache_store(const char *cache_dir,
                                    const NmAirCacheKey *key,
                                    const NmAirCompiledShader *shader);"""
    addition = """

/* Serialize a compiled IR3 shader + reflection into a self-authenticating .nmir3 blob.
 * On NM_AIR_CACHE_STORED, caller owns *out_bytes and frees it with free(). */
NmAirCacheStatus nm_air_cache_encode_blob(const NmAirCacheKey *key,
                                          const NmAirCompiledShader *shader,
                                          uint8_t **out_bytes,
                                          size_t *out_size);

/* Decode and SHA-256-validate a serialized .nmir3 blob.
 * On NM_AIR_CACHE_HIT, caller owns out_shader and frees it with nm_air_shader_free(). */
NmAirCacheStatus nm_air_cache_decode_blob(const uint8_t *blob,
                                          size_t blob_size,
                                          uint32_t chip_id,
                                          const NmAirCacheKey *key,
                                          NmAirCompiledShader *out_shader);"""
    return replace_once(text, anchor, anchor + addition)


def dynamic_threadgroup_source(text):
    # Keep the fixed stride for ordinary kernels. Only a scoped specialization
    # supplies a layout, and AIR must account for its own static allocations.
    member = "    std::vector<nir_load_const_instr *> dyn_tg_base_lcs_;"
    text = replace_once(text, member, member + "\n    std::vector<uint32_t> dyn_tg_indices_;")
    push = "                        dyn_tg_base_lcs_.push_back(base_lc);"
    text = replace_once(text, push, push + "\n                        dyn_tg_indices_.push_back(arg.location_index);")
    fallback = "        const uint64_t extra_bytes = (dyn_count - 1ULL) * 4096ULL;"
    text = replace_once(text, fallback, """        if (auto *request = x1e_tg::current(); request && entry_.stage == AirStage::Compute) {
            uint32_t offsets[x1e_tg::slots]{}, total = 0;
            if (dyn_count > x1e_tg::slots || dyn_tg_indices_.size() != dyn_count ||
                !x1e_tg::pack(request->layout, static_shared, dyn_tg_indices_.data(),
                              static_cast<uint32_t>(dyn_count), offsets, total)) {
                return fail(NM_AIR_ERR_UNSUPPORTED_OPCODE, "invalid dynamic threadgroup layout");
            }
            for (size_t i = 0; i < dyn_count; ++i)
                dyn_tg_base_lcs_[i]->value[0].u32 = offsets[i];
            b_.shader->info.shared_size = total;
            request->applied = true;
            return true;
        }
""" + fallback)
    return '#include "../X1EThreadgroup.hpp"\n' + text


def compute_mip_writes(text):
    # A740 typed image stores target the descriptor's base level. Dynamic and
    # non-zero LOD stores need one reflected table per direct compute texture.
    text = '#include "../X1EMipWrite.hpp"\n' + text
    member = "    bool uses_buffer_va_table_ = false;"
    text = replace_once(text, member, member + """
    x1e_mip::Layout mipWrites_{};
    uint8_t mipOrder_[x1e_mip::textures]{};""")
    anchor = "        out.status = NM_AIR_OK;\n        out.nir = b_.shader;\n        out.meta = std::move(meta_);\n        return out;\n    }\n\nprivate:"
    text = replace_once(text, anchor, """        for (uint32_t i = 0; i < mipWrites_.count; ++i) {
            NmAirBinding mb{};
            mb.kind = x1e_mip::binding;
            mb.access = NM_AIR_ACCESS_WRITE;
            mb.metal_index = mipOrder_[i];
            mb.desc_set = stage_desc_set();
            mb.desc_slot = mipWrites_.base[mb.metal_index];
            mb.buffer_size = x1e_mip::levels;
            std::snprintf(mb.name, sizeof(mb.name), "%s", "__nm_tex_mip_table");
            meta_.bindings.push_back(mb);
        }

""" + anchor)
    return replace_once(text, "                nir_def *h = make_tex_bindless_handle(tex_ptr);", """
                nir_def *h;
                uint64_t level = 0;
                if (entry_.stage == AirStage::Compute && tex_ptr.kind == PtrKind::Texture &&
                    tex_ptr.desc_slot == 32u + tex_ptr.metal_index &&
                    !(eval_const_u64(lod, level) && level == 0)) {
                    const uint32_t t = tex_ptr.metal_index;
                    if (t >= x1e_mip::textures) {
                        return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "invalid compute mip texture index");
                    }
                    if (!mipWrites_.base[t]) {
                        const uint32_t i = mipWrites_.count;
                        if (!mipWrites_.append(t, x1e_mip::slot(i), x1e_mip::levels)) {
                            return fail(NM_AIR_ERR_UNSUPPORTED_INTRINSIC, "invalid compute mip layout");
                        }
                        mipOrder_[i] = static_cast<uint8_t>(t);
                    }
                    meta_.uses_bindless = true;
                    nir_def *mip = nir_umin(&b_, as_u32(lod), nir_imm_int(&b_, x1e_mip::levels - 1));
                    h = make_bindless_handle_dynamic(stage_desc_set(), nir_iadd_imm(&b_, mip, mipWrites_.base[t]));
                    lod = nir_imm_int(&b_, 0);
                } else {
                    h = make_tex_bindless_handle(tex_ptr);
                }""")



def lowering_source(text):
    text = compute_mip_writes(text)
    text = dynamic_threadgroup_source(text)
    text = replace_once(text, "            AirArgMeta arg = raw_arg;", """            const bool dynamic = raw_arg.fc_pred_global_val_id != UINT32_MAX ||
                                 raw_arg.location_index_global_val_id != UINT32_MAX ||
                                 raw_arg.array_length_global_val_id != UINT32_MAX;
            AirArgMeta resolved;
            if (dynamic)
                resolved = raw_arg;
            AirArgMeta &arg = resolved;""")
    text = replace_once(text, "const uint32_t vid = fn.arg_value_ids[arg.arg_index];\n"
                        "            const uint32_t tid = fn.arg_type_ids[arg.arg_index];",
                        "const uint32_t vid = fn.arg_value_ids[raw_arg.arg_index];\n"
                        "            const uint32_t tid = fn.arg_type_ids[raw_arg.arg_index];")
    text = replace_once(text, "bind_single_entry_arg(arg, tid, explicit_frag_vars,",
                        "bind_single_entry_arg(dynamic ? resolved : raw_arg, tid, explicit_frag_vars,")
    text = replace_once(text, """        std::string op = name;
        if (starts_with(op, "air.fast_")) {
            op = "air." + op.substr(9);
        }""", """        std::string normalized;
        if (starts_with(name, "air.fast_")) {
            normalized.reserve(name.size() - 5);
            normalized.assign("air.").append(name, 9, std::string::npos);
        }
        const std::string &op = normalized.empty() ? name : normalized;""")
    return replace_once(text, 'std::to_string(arg.arg_index) + " (" + arg.arg_name + ")");',
                        '''std::to_string(arg.arg_index) + " (" + arg.arg_name + ")" +
                                " phase=AIR-entry kind=" + std::to_string(static_cast<unsigned>(arg.kind)) +
                                " type=" + arg.type_name + " addrspace=" + std::to_string(arg.address_space) +
                                " size=" + std::to_string(arg.type_size) + " access=" + std::to_string(arg.access));''')


def cabi_source(text):
    text = replace_once(text, "v59-x1e-ro-tex-unroll4-t2-fp32div+mesa-",
                        "v59-x1e-ro-tex-unroll4-t2-fp32div-mipw+mesa-")
    anchor = """    nm::air::AirModule mod;
    if (!nm::air::parse_air_bitcode(bc_ptr, bc_size, mod, err)) {"""
    replacement = """    struct X1EFcCache {
        std::mutex mu;
        std::unordered_map<std::string, std::vector<NmAirFuncConstInfo>> map;
    };
    static X1EFcCache &fc_cache = *new X1EFcCache();
    uint8_t bc_digest[32]{};
    (void)x1e_air::digest(bc_ptr, bc_size, nullptr, 0, bc_digest);
    std::string fc_key;
    fc_key.reserve(32 + sizeof(size_t) + 64);
    fc_key.append(reinterpret_cast<const char *>(bc_digest), 32);
    fc_key.append(reinterpret_cast<const char *>(&bc_size), sizeof(bc_size));
    if (function_name) fc_key.append(function_name);
    {
        std::lock_guard<std::mutex> lk(fc_cache.mu);
        auto it = fc_cache.map.find(fc_key);
        if (it != fc_cache.map.end()) {
            const auto &vec = it->second;
            if (vec.empty()) return NM_AIR_OK;
            auto *cached_arr = static_cast<NmAirFuncConstInfo *>(
                std::calloc(vec.size(), sizeof(NmAirFuncConstInfo)));
            if (!cached_arr) return NM_AIR_ERR_OUT_OF_MEMORY;
            std::memcpy(cached_arr, vec.data(), vec.size() * sizeof(NmAirFuncConstInfo));
            *out_fcs = cached_arr;
            *out_count = static_cast<uint32_t>(vec.size());
            return NM_AIR_OK;
        }
    }

    nm::air::AirModule mod;
    if (!nm::air::parse_air_bitcode(bc_ptr, bc_size, mod, err)) {"""
    text = replace_once(text, anchor, replacement)

    tail_anchor = """    if (mod.func_constants.empty()) {
        return NM_AIR_OK;
    }

    auto *arr = static_cast<NmAirFuncConstInfo *>(
        std::calloc(mod.func_constants.size(), sizeof(NmAirFuncConstInfo)));
    if (!arr) return NM_AIR_ERR_OUT_OF_MEMORY;

    for (size_t i = 0; i < mod.func_constants.size(); ++i) {
        const auto &fc = mod.func_constants[i];
        arr[i].index = fc.index;
        arr[i].type = nm::air::encode_air_fc_type_str(fc.type_name);
        arr[i].required = fc.required ? 1u : 0u;
        arr[i].specialized = 0u;
        std::snprintf(arr[i].name, sizeof(arr[i].name), "%s", fc.user_name.c_str());
    }

    *out_fcs = arr;
    *out_count = static_cast<uint32_t>(mod.func_constants.size());
    return NM_AIR_OK;"""
    tail_replacement = """    std::vector<NmAirFuncConstInfo> built(mod.func_constants.size());
    for (size_t i = 0; i < mod.func_constants.size(); ++i) {
        const auto &fc = mod.func_constants[i];
        built[i].index = fc.index;
        built[i].type = nm::air::encode_air_fc_type_str(fc.type_name);
        built[i].required = fc.required ? 1u : 0u;
        built[i].specialized = 0u;
        std::snprintf(built[i].name, sizeof(built[i].name), "%s", fc.user_name.c_str());
    }
    {
        std::lock_guard<std::mutex> lk(fc_cache.mu);
        if (fc_cache.map.size() >= 512u) fc_cache.map.clear();
        fc_cache.map.emplace(std::move(fc_key), built);
    }
    if (built.empty()) {
        return NM_AIR_OK;
    }

    auto *arr = static_cast<NmAirFuncConstInfo *>(
        std::calloc(built.size(), sizeof(NmAirFuncConstInfo)));
    if (!arr) return NM_AIR_ERR_OUT_OF_MEMORY;
    std::memcpy(arr, built.data(), built.size() * sizeof(NmAirFuncConstInfo));

    *out_fcs = arr;
    *out_count = static_cast<uint32_t>(built.size());
    return NM_AIR_OK;"""
    includes = "#include <mutex>\n#include <unordered_map>\n#include <vector>\n"
    return includes + replace_once(text, tail_anchor, tail_replacement)


def prepare(source, output):
    if source.resolve() == output.resolve():
        raise ValueError("请使用独立输出目录")
    output.mkdir(parents=True, exist_ok=True)
    for name, transform in (("air_to_nir.cpp", lowering_source),
                            ("air_to_nir_cabi.cpp", cabi_source),
                            ("air_cache.cpp", cache_source),
                            ("mtlb_parser.cpp", parser_source)):
        text = transform((source / name).read_text())
        if name != "air_to_nir.cpp":
            text = replace_once(text, '#include "air_to_nir/mtlb_parser.hpp"',
                                '#include "air_to_nir/mtlb_parser.hpp"\n#include "X1EAirDigest.hpp"')
        (output / name).write_text(text)
    header_in = source.parent / "include" / "air_to_nir" / "air_cache_cabi.h"
    if header_in.is_file():
        header_out = output / "air_to_nir" / "air_cache_cabi.h"
        header_out.parent.mkdir(parents=True, exist_ok=True)
        header_out.write_text(cache_header_source(header_in.read_text()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
