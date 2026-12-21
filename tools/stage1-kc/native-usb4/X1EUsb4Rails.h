/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// X1E cmd-db v1 布局见 ../native-display/QcomRpmh.c。只解析内存副本中的目录，
// 不解码辅助数据，不访问 RSC、PMIC 或资源地址。命中不代表供电已确认。
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace x1e_usb4::port0 {

struct Rails {
    uint32_t address[4];
    uint32_t slave[4];
};
static_assert(sizeof(Rails) == 32, "Port 0 cmd-db metadata");

// 每槽只公开类型和记录数，不复制资源名、地址表、辅助数据或固件内容。
struct RailTables {
    struct Slot { uint16_t type, rows; } slot[8];
};
static_assert(sizeof(RailTables) == 32, "Port 0 cmd-db table summary");

// 诊断码 0xRRSTNNNN。RR 为错误，S 为目录槽，T 为 slave 低四位，NNNN 为表内序号。
// 位置从 1 开始，0 表示不适用。仅报告首个错误，不发布出错条目或地址。
enum class RailError : uint32_t {
    Header = 1, Version, Magic, Gap, Slave, EmptyTable, TableBounds, AuxBase,
    DuplicateSlave, TableOverlap, EmptyDirectory, AuxBounds, AuxOverlap,
    KeyPadding, DuplicateKey, WrongSlave, AddressType, AddressAlignment, AddressAlias
};

inline bool parseRails(const uint8_t *data, size_t bytes, Rails &out, uint32_t *diagnostic = nullptr,
                       RailTables *summary = nullptr)
{
    out = {};
    if (summary) *summary = {};
    if (diagnostic) *diagnostic = 0;
    auto fail = [&](RailError reason, uint32_t slot = 0, uint32_t id = 0, uint32_t row = 0) {
        if (diagnostic) *diagnostic = (uint32_t(reason) << 24) | (slot << 20) | ((id & 15u) << 16) | row;
        return false;
    };
    constexpr size_t header = 144, stride = 24;
    constexpr char keys[4][8] = {"ldoj1", "ldoj2", "xo.lvl", "cx.lvl"};
    auto u16 = [](const uint8_t *p) -> uint32_t { return p[0] | (uint32_t(p[1]) << 8); };
    auto u32 = [&](const uint8_t *p) { return u16(p) | (u16(p + 2) << 16); };
    if (!data || bytes < header) return fail(RailError::Header);
    if (u32(data) != 1) return fail(RailError::Version);
    if (u32(data + 4) != 0x0c0330dbu) return fail(RailError::Magic);

    // 所有偏移都相对 144 字节头之后。先核对从设备目录，避免越界或重复解释同一表。
    const size_t size = bytes - header;
    struct Table { uint32_t id; size_t begin, end, aux; } tables[8]{};
    unsigned count = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto *s = data + 8 + i * 16;
        const uint32_t id = u16(s);
        if (!id) continue;
        const size_t begin = u16(s + 2), aux = u16(s + 4), n = u16(s + 6);
        if (i != count) return fail(RailError::Gap, i + 1, id);
        if (id > 15) return fail(RailError::Slave, i + 1, id);
        if (!n) return fail(RailError::EmptyTable, i + 1, id);
        if (begin > size || n > (size - begin) / stride) return fail(RailError::TableBounds, i + 1, id);
        if (aux > size) return fail(RailError::AuxBase, i + 1, id);
        const size_t end = begin + n * stride;
        for (unsigned j = 0; j < count; ++j) {
            const auto &t = tables[j];
            // slave 是类型，多个独立表可同属 ARC。拒绝重复的表及任何范围重叠。
            if (id == t.id && begin == t.begin && end == t.end)
                return fail(RailError::DuplicateSlave, i + 1, id);
            if (begin < t.end && t.begin < end) return fail(RailError::TableOverlap, i + 1, id);
        }
        tables[count++] = {id, begin, end, aux};
    }
    if (!count) return fail(RailError::EmptyDirectory);

    Rails found{};
    for (unsigned i = 0; i < count; ++i) {
        const auto &t = tables[i];
        for (size_t at = t.begin; at < t.end; at += stride) {
            auto bad = [&](RailError reason) {
                return fail(reason, i + 1, t.id, uint32_t((at - t.begin) / stride) + 1);
            };
            const auto *entry = data + header + at;
            const size_t len = u16(entry + 20), aux = t.aux + u16(entry + 22);
            if (aux > size || len > size - aux) return bad(RailError::AuxBounds);
            for (unsigned j = 0; len && j < count; ++j)
                if (aux < tables[j].end && tables[j].begin < aux + len) return bad(RailError::AuxOverlap);

            // 8 字节定长键，短名用零填充。只对这四个键检查唯一性和从设备类型。
            for (unsigned k = 0; k < 4; ++k) {
                unsigned p = 0;
                while (p < 8 && entry[p] == uint8_t(keys[k][p])) ++p;
                if (p != 8) {
                    if (p && !keys[k][p - 1]) return bad(RailError::KeyPadding);
                    continue;
                }
                const uint32_t addr = u32(entry + 16);
                if (found.address[k]) return bad(RailError::DuplicateKey);
                if (t.id != (k < 2 ? 4u : 3u)) return bad(RailError::WrongSlave);
                // RPMh 地址的 slave 字段为位 19..16，VRM 的低四位选择同一资源的子寄存器。
                // 规格核对见 Linux drivers/soc/qcom/cmd-db.c 的资源地址比较语义。
                if (((addr >> 16) & 15u) != t.id) return bad(RailError::AddressType);
                if (addr & 3u) return bad(RailError::AddressAlignment);
                const uint32_t mask = t.id == 4 ? 0xffff0u : 0xfffffu;
                for (auto previous : found.address)
                    if ((addr & mask) == (previous & mask)) return bad(RailError::AddressAlias);
                found.address[k] = addr;
                found.slave[k] = t.id;
                break;
            }
        }
    }
    if (summary) {
        for (unsigned i = 0; i < count; ++i) {
            const auto &t = tables[i];
            summary->slot[i] = {uint16_t(t.id), uint16_t((t.end - t.begin) / stride)};
        }
    }
    out = found;
    return true;
}

} // namespace x1e_usb4::port0
