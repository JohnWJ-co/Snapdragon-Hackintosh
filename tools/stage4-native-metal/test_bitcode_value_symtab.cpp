// SPDX-License-Identifier: MIT
/*
 * Deterministic host test for LLVM Bitcode v1 BLK_VALUE_SYMTAB parsing in bitcode_reader.cpp.
 * Links directly against the real air-to-nir bitcode_reader.cpp (before and after prepare-air-sources.py).
 *
 * Build & run against unpatched bitcode_reader.cpp (must FAIL on T1):
 *   g++ -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined
 *     -I<native-metal-src>/cpp/air-to-nir/include
 *     <native-metal-src>/cpp/air-to-nir/src/bitcode_reader.cpp
 *     <native-metal-src>/cpp/air-to-nir/src/mtlb_parser.cpp
 *     tools/stage4-native-metal/test_bitcode_value_symtab.cpp
 *     -o /tmp/test_vst_before && /tmp/test_vst_before
 *
 * Build & run against prepare-air-sources.py output (must PASS under ASan+UBSan):
 *   python3 tools/stage4-native-metal/prepare-air-sources.py <native-metal-src>/cpp/air-to-nir/src /tmp/air_out
 *   g++ -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined
 *     -I<native-metal-src>/cpp/air-to-nir/include
 *     /tmp/air_out/bitcode_reader.cpp
 *     <native-metal-src>/cpp/air-to-nir/src/mtlb_parser.cpp
 *     tools/stage4-native-metal/test_bitcode_value_symtab.cpp
 *     -o /tmp/test_vst_after && /tmp/test_vst_after
 */

#include "air_to_nir/bitcode_reader.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

// Minimal clean-room LLVM Bitstream writer implementing only the public bitstream framing
// (magic BC 0xC0 0xDE, ENTER_SUBBLOCK, END_BLOCK, DEFINE_ABBREV, UNABBREV_RECORD).
class BitWriter {
public:
    void write_magic() {
        bytes_.push_back('B');
        bytes_.push_back('C');
        bytes_.push_back(0xC0);
        bytes_.push_back(0xDE);
        bitpos_ = bytes_.size() * 8;
    }

    void write_bits(uint64_t val, unsigned width) {
        for (unsigned i = 0; i < width; ++i) {
            const size_t byte_idx = bitpos_ >> 3;
            const unsigned bit_off = static_cast<unsigned>(bitpos_ & 7);
            if (byte_idx >= bytes_.size()) bytes_.push_back(0);
            if ((val >> i) & 1u) {
                bytes_[byte_idx] |= static_cast<uint8_t>(1u << bit_off);
            }
            ++bitpos_;
        }
    }

    void write_vbr(uint64_t val, unsigned width) {
        const uint64_t mask = (uint64_t(1) << (width - 1)) - 1u;
        const uint64_t cont = uint64_t(1) << (width - 1);
        for (;;) {
            uint64_t piece = val & mask;
            val >>= (width - 1);
            if (val != 0) {
                write_bits(piece | cont, width);
            } else {
                write_bits(piece, width);
                break;
            }
        }
    }

    void align32() {
        const size_t rem = bitpos_ & 31u;
        if (rem) write_bits(0, static_cast<unsigned>(32u - rem));
    }

    // Returns byte offset of the 32-bit block-length word to be patched by end_block().
    size_t enter_subblock(unsigned cur_abbrev_w, uint32_t block_id, unsigned new_abbrev_w) {
        write_bits(1, cur_abbrev_w); // ENTER_SUBBLOCK = 1
        write_vbr(block_id, 8);
        write_vbr(new_abbrev_w, 4);
        align32();
        const size_t len_word_byte = bitpos_ >> 3;
        write_bits(0, 32); // placeholder length in 32-bit words
        return len_word_byte;
    }

    void end_block(unsigned cur_abbrev_w, size_t len_word_byte) {
        write_bits(0, cur_abbrev_w); // END_BLOCK = 0
        align32();
        const size_t end_byte = bitpos_ >> 3;
        assert(end_byte >= len_word_byte + 4);
        const uint32_t words = static_cast<uint32_t>((end_byte - (len_word_byte + 4)) / 4);
        bytes_[len_word_byte + 0] = static_cast<uint8_t>(words & 0xFFu);
        bytes_[len_word_byte + 1] = static_cast<uint8_t>((words >> 8) & 0xFFu);
        bytes_[len_word_byte + 2] = static_cast<uint8_t>((words >> 16) & 0xFFu);
        bytes_[len_word_byte + 3] = static_cast<uint8_t>((words >> 24) & 0xFFu);
    }

    void write_unabbrev_record(unsigned cur_abbrev_w, uint32_t code, const std::vector<uint64_t> &ops) {
        write_bits(3, cur_abbrev_w); // UNABBREV_RECORD = 3
        write_vbr(code, 6);
        write_vbr(ops.size(), 6);
        for (uint64_t v : ops) write_vbr(v, 6);
    }

    struct AbbrevOpSpec {
        bool is_literal;
        uint64_t literal_val;
        uint32_t enc;   // 1=Fixed, 2=Vbr, 3=Array, 4=Char6, 5=Blob
        uint64_t width; // for Fixed/Vbr
    };

    void define_abbrev(unsigned cur_abbrev_w, const std::vector<AbbrevOpSpec> &ops) {
        write_bits(2, cur_abbrev_w); // DEFINE_ABBREV = 2
        write_vbr(ops.size(), 5);
        for (const auto &op : ops) {
            if (op.is_literal) {
                write_bits(1, 1);
                write_vbr(op.literal_val, 8);
            } else {
                write_bits(0, 1);
                write_bits(op.enc, 3);
                if (op.enc == 1 || op.enc == 2) {
                    write_vbr(op.width, 5);
                }
            }
        }
    }

    void write_blob(const std::string &s) {
        write_vbr(s.size(), 6);
        align32();
        for (unsigned char c : s) {
            write_bits(c, 8);
        }
        align32();
    }

    const std::vector<uint8_t> &bytes() const { return bytes_; }

private:
    std::vector<uint8_t> bytes_;
    size_t bitpos_ = 0;
};

static std::vector<uint64_t> make_vst_entry_ops(uint64_t vid, const std::string &name) {
    std::vector<uint64_t> ops;
    ops.push_back(vid);
    for (unsigned char c : name) ops.push_back(c);
    return ops;
}

static std::vector<uint64_t> make_vst_fnentry_ops(uint64_t vid, uint64_t offset, const std::string &name) {
    std::vector<uint64_t> ops;
    ops.push_back(vid);
    ops.push_back(offset);
    for (unsigned char c : name) ops.push_back(c);
    return ops;
}

static void emit_basic_types(BitWriter &bw, unsigned mod_aw) {
    // BLK_TYPE_NEW = 17
    const unsigned tw = 4;
    const size_t tlen = bw.enter_subblock(mod_aw, 17, tw);
    bw.write_unabbrev_record(tw, 1, {4});         // TYPE_NUMENTRY = 4
    bw.write_unabbrev_record(tw, 2, {});          // type 0: void
    bw.write_unabbrev_record(tw, 7, {32});        // type 1: i32
    bw.write_unabbrev_record(tw, 8, {1, 1});      // type 2: ptr to i32 (addrspace 1)
    bw.write_unabbrev_record(tw, 21, {0, 0});     // type 3: void() function type
    bw.end_block(tw, tlen);
}

static bool test_v1_vst_entry_char_array() {
    BitWriter bw;
    bw.write_magic();
    const unsigned mw = 4;
    const size_t mlen = bw.enter_subblock(2, 8, mw); // BLK_MODULE = 8
    bw.write_unabbrev_record(mw, 1, {1});            // MOD_VERSION = 1 (legacy Bitcode v1)
    emit_basic_types(bw, mw);

    // value 0: GlobalVar (raw_tid=2 ptr to i32, flags=0x04 -> addrspace 1, non-explicit)
    bw.write_unabbrev_record(mw, 7, {2, 0x04, 0, 0});
    // value 1: Function declaration (raw_tid=3 void(), cc=0, is_proto=1)
    bw.write_unabbrev_record(mw, 8, {3, 0, 1});
    // value 2: Function definition (raw_tid=3 void(), cc=0, is_proto=0)
    bw.write_unabbrev_record(mw, 8, {3, 0, 0});

    // BLK_VALUE_SYMTAB = 14 with VST_CODE_ENTRY = 1
    const unsigned vw = 4;
    const size_t vlen = bw.enter_subblock(mw, 14, vw);
    bw.write_unabbrev_record(vw, 1, make_vst_entry_ops(0, "g_uniform_buf"));
    bw.write_unabbrev_record(vw, 1, make_vst_entry_ops(1, "helper_decl"));
    bw.write_unabbrev_record(vw, 1, make_vst_entry_ops(2, "telegram_vertex_main"));
    bw.end_block(vw, vlen);

    bw.end_block(mw, mlen);

    nm::air::AirModule mod;
    std::string err;
    if (!nm::air::parse_air_bitcode(bw.bytes().data(), bw.bytes().size(), mod, err)) {
        std::fprintf(stderr, "[FAIL] T1 parse_air_bitcode failed: %s\n", err.c_str());
        return false;
    }
    if (mod.globals.size() != 1 || mod.functions.size() != 2) {
        std::fprintf(stderr, "[FAIL] T1 unexpected counts: globals=%zu functions=%zu\n",
                     mod.globals.size(), mod.functions.size());
        return false;
    }
    if (mod.globals[0].name != "g_uniform_buf" ||
        mod.functions[0].name != "helper_decl" ||
        mod.functions[1].name != "telegram_vertex_main") {
        std::fprintf(stderr,
                     "[FAIL] T1 Bitcode v1 VST_CODE_ENTRY names missing: "
                     "g0='%s' f0='%s' f1='%s'\n",
                     mod.globals[0].name.c_str(),
                     mod.functions[0].name.c_str(),
                     mod.functions[1].name.c_str());
        return false;
    }
    std::printf("[PASS] T1 Bitcode v1 VST_CODE_ENTRY(1) char-array global & function names\n");
    return true;
}

static bool test_v1_vst_fnentry_char_array() {
    BitWriter bw;
    bw.write_magic();
    const unsigned mw = 4;
    const size_t mlen = bw.enter_subblock(2, 8, mw);
    bw.write_unabbrev_record(mw, 1, {1}); // MOD_VERSION = 1
    emit_basic_types(bw, mw);

    // value 0: Function definition
    bw.write_unabbrev_record(mw, 8, {3, 0, 0});

    // BLK_VALUE_SYMTAB = 14 with VST_CODE_FNENTRY = 3: [valueid, bitcode_offset, namechar...]
    const unsigned vw = 4;
    const size_t vlen = bw.enter_subblock(mw, 14, vw);
    bw.write_unabbrev_record(vw, 3, make_vst_fnentry_ops(0, 0x1234, "legacy_fragment_main"));
    bw.end_block(vw, vlen);

    bw.end_block(mw, mlen);

    nm::air::AirModule mod;
    std::string err;
    assert(nm::air::parse_air_bitcode(bw.bytes().data(), bw.bytes().size(), mod, err));
    assert(mod.functions.size() == 1);
    if (mod.functions[0].name != "legacy_fragment_main") {
        std::fprintf(stderr, "[FAIL] T2 VST_CODE_FNENTRY mismatch: got '%s'\n",
                     mod.functions[0].name.c_str());
        return false;
    }
    std::printf("[PASS] T2 Bitcode v1 VST_CODE_FNENTRY(3) skips offset and restores function name\n");
    return true;
}

static bool test_v1_vst_blob_abbrevs() {
    BitWriter bw;
    bw.write_magic();
    const unsigned mw = 4;
    const size_t mlen = bw.enter_subblock(2, 8, mw);
    bw.write_unabbrev_record(mw, 1, {1});
    emit_basic_types(bw, mw);

    // value 0: GlobalVar, value 1: Function
    bw.write_unabbrev_record(mw, 7, {2, 0x04, 0, 0});
    bw.write_unabbrev_record(mw, 8, {3, 0, 0});

    const unsigned vw = 4;
    const size_t vlen = bw.enter_subblock(mw, 14, vw);
    // Abbrev ID 4: VST_CODE_ENTRY(1) with [Lit(1), Vbr(8) valueid, Blob name]
    bw.define_abbrev(vw, {
        {true, 1, 0, 0},
        {false, 0, 2, 8},
        {false, 0, 5, 0},
    });
    // Abbrev ID 5: VST_CODE_FNENTRY(3) with [Lit(3), Vbr(8) valueid, Vbr(8) offset, Blob name]
    bw.define_abbrev(vw, {
        {true, 3, 0, 0},
        {false, 0, 2, 8},
        {false, 0, 2, 8},
        {false, 0, 5, 0},
    });
    // Emit abbrev 4 for value 0 ("blob_global")
    bw.write_bits(4, vw);
    bw.write_vbr(0, 8);
    bw.write_blob("blob_global");
    // Emit abbrev 5 for value 1 ("blob_kernel_entry")
    bw.write_bits(5, vw);
    bw.write_vbr(1, 8);
    bw.write_vbr(42, 8);
    bw.write_blob("blob_kernel_entry");
    bw.end_block(vw, vlen);

    bw.end_block(mw, mlen);

    nm::air::AirModule mod;
    std::string err;
    assert(nm::air::parse_air_bitcode(bw.bytes().data(), bw.bytes().size(), mod, err));
    assert(mod.globals.size() == 1 && mod.functions.size() == 1);
    assert(mod.globals[0].name == "blob_global");
    assert(mod.functions[0].name == "blob_kernel_entry");
    std::printf("[PASS] T3 Bitcode v1 DEFINE_ABBREV Blob encoding (VST_CODE_ENTRY + VST_CODE_FNENTRY)\n");
    return true;
}

static bool test_malformed_and_bounds_safety() {
    BitWriter bw;
    bw.write_magic();
    const unsigned mw = 4;
    const size_t mlen = bw.enter_subblock(2, 8, mw);
    bw.write_unabbrev_record(mw, 1, {1});
    emit_basic_types(bw, mw);

    // value 0: Function, value 1: module constant i32 0
    bw.write_unabbrev_record(mw, 8, {3, 0, 0});
    const unsigned cw = 4;
    const size_t clen = bw.enter_subblock(mw, 11, cw); // BLK_CONSTANTS = 11
    bw.write_unabbrev_record(cw, 1, {1});              // CST_SETTYPE i32
    bw.write_unabbrev_record(cw, 2, {});               // CST_NULL -> value 1
    bw.end_block(cw, clen);

    const unsigned vw = 4;
    const size_t vlen = bw.enter_subblock(mw, 14, vw);
    bw.write_unabbrev_record(vw, 1, {});                             // empty VST_CODE_ENTRY
    bw.write_unabbrev_record(vw, 3, {0});                            // truncated VST_CODE_FNENTRY (no offset)
    bw.write_unabbrev_record(vw, 1, make_vst_entry_ops(9999, "oob"));// OOB valueid
    bw.write_unabbrev_record(vw, 1, {0});                            // empty name
    bw.write_unabbrev_record(vw, 2, make_vst_entry_ops(0, "bb"));    // unknown VST_CODE_BBENTRY(2)
    bw.write_unabbrev_record(vw, 1, make_vst_entry_ops(1, "const")); // points to Constant (not fn/gv)
    bw.write_unabbrev_record(vw, 1, make_vst_entry_ops(0, "safe_fn"));
    bw.end_block(vw, vlen);

    bw.end_block(mw, mlen);

    nm::air::AirModule mod;
    std::string err;
    assert(nm::air::parse_air_bitcode(bw.bytes().data(), bw.bytes().size(), mod, err));
    assert(mod.functions.size() == 1);
    assert(mod.functions[0].name == "safe_fn");
    std::printf("[PASS] T4 OOB/empty/truncated/unknown/non-symbol VST records safely ignored\n");
    return true;
}

static bool test_v2_strtab_not_overwritten() {
    BitWriter bw;
    bw.write_magic();

    // Top-level BLK_STRTAB = 23 with STRTAB_BLOB(1) = "v2_global_constv2_shader_entry"
    const std::string strtab = "v2_global_constv2_shader_entry";
    const unsigned sw = 4;
    const size_t slen = bw.enter_subblock(2, 23, sw);
    bw.define_abbrev(sw, {
        {true, 1, 0, 0},
        {false, 0, 5, 0},
    });
    bw.write_bits(4, sw);
    bw.write_blob(strtab);
    bw.end_block(sw, slen);

    // Top-level BLK_MODULE = 8 with MOD_VERSION = 2
    const unsigned mw = 4;
    const size_t mlen = bw.enter_subblock(2, 8, mw);
    bw.write_unabbrev_record(mw, 1, {2}); // MOD_VERSION = 2
    emit_basic_types(bw, mw);

    // value 0: MOD_GLOBALVAR v2 [strtab_off=0, strtab_len=15, raw_tid=2, flags=0x04]
    bw.write_unabbrev_record(mw, 7, {0, 15, 2, 0x04, 0, 0});
    // value 1: MOD_FUNCTION v2 [strtab_off=15, strtab_len=15, raw_tid=3, cc=0, is_proto=0]
    bw.write_unabbrev_record(mw, 8, {15, 15, 3, 0, 0});

    // Trailing BLK_VALUE_SYMTAB attempting to overwrite already-named v2 symbols
    const unsigned vw = 4;
    const size_t vlen = bw.enter_subblock(mw, 14, vw);
    bw.write_unabbrev_record(vw, 1, make_vst_entry_ops(0, "stale_override_gv"));
    bw.write_unabbrev_record(vw, 3, make_vst_fnentry_ops(1, 0, "stale_override_fn"));
    bw.end_block(vw, vlen);

    bw.end_block(mw, mlen);

    nm::air::AirModule mod;
    std::string err;
    assert(nm::air::parse_air_bitcode(bw.bytes().data(), bw.bytes().size(), mod, err));
    assert(mod.globals.size() == 1 && mod.functions.size() == 1);
    assert(mod.globals[0].name == "v2_global_const");
    assert(mod.functions[0].name == "v2_shader_entry");
    std::printf("[PASS] T5 Bitcode v2 STRTAB names preserved (not overwritten by VALUE_SYMTAB)\n");
    return true;
}

} // namespace

int main() {
    if (!test_v1_vst_entry_char_array()) return 1;
    if (!test_v1_vst_fnentry_char_array()) return 1;
    if (!test_v1_vst_blob_abbrevs()) return 1;
    if (!test_malformed_and_bounds_safety()) return 1;
    if (!test_v2_strtab_not_overwritten()) return 1;
    std::printf("ALL BITCODE V1 VALUE_SYMTAB HOST TESTS PASSED!\n");
    return 0;
}
