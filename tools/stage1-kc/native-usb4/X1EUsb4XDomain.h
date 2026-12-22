/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4XDomain.h: 高通 X1E80100 USB4 Hotplug ACK (PDF=3) 与 XDomain Discovery Protocol (PDF=6/7)
 * 纯 C++17 实现，无内核头依赖，可宿主机 ASan/UBSan 单测。
 *
 * 字段依据：
 *   - USB4 1.0 Specification § 6.4.2.7 / 6.4.2.8 / § 10 (Inter-Domain)
 *   - refs/freebsd_thunderbolt/sys/dev/thunderbolt/tbcfg_reg.h (BSD-2-Clause-FreeBSD)
 *   - refs/intel_tbtools/src/data/xdomain.json (MIT)
 *
 * 字节序约定：
 *   - NHI 控制帧中所有 32-bit dword 均按大端序（readBE / writeBE）传输，末尾 4 字节为 CRC32C。
 *   - 应答对端 PDF=6 请求时，原样回传请求帧的 Protocol UUID (word 3..6) 与 SN (word 2 bits[28:27])，
 *     确保与 macOS / Linux / Windows 各端字节序严格匹配。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "X1EUsb4Ctl.h"

namespace x1e_usb4 {

// XDomain Discovery Protocol UUID: b638d70e-42ff-40bb-97c2-90e2c0b2ff07
// USB4/TB 线上控制帧每个 32-bit dword 按小端序字节排布（依据 refs/intel_tbtools/src/trace.rs:1125-1126 与 util.rs:125）
static constexpr uint32_t kXdpProtoUuid[4] = {
    0x0ed738b6u, 0xbb40ff42u, 0xe290c297u, 0x07ffb2c0u
};

// ThunderboltIP / USB4NET Service Protocol UUID: 798f589e-3616-8a47-97c6-5664a920c8dd
// 同上（依据 refs/intel_tbtools/src/trace.rs:1127）
static constexpr uint32_t kNetProtoUuid[4] = {
    0x9e588f79u, 0x478a1636u, 0x6456c697u, 0xddc820a9u
};

// XDomain Discovery Protocol Packet Type (word 7)
enum XdpPacketType : uint32_t {
    kXdpOldUuidReq      = 1u,
    kXdpUuidResp        = 2u,
    kXdpPropReadReq     = 3u,
    kXdpPropReadResp    = 4u,
    kXdpPropChangedReq  = 5u,
    kXdpPropChangedResp = 6u,
    kXdpErrorResp       = 7u,
    kXdpUuidReq         = 12u,
    kXdpLinkStatReq     = 15u,
    kXdpLinkStatResp    = 16u,
    kXdpLinkChgReq      = 17u,
    kXdpLinkChgResp     = 18u,
};

// XDomain Properties Block 常量（"UXD\x01"）
static constexpr uint32_t kPropRootMagic  = 0x55584401u;
static constexpr uint8_t  kPropTypeDir    = 0x44u;
static constexpr uint8_t  kPropTypeData   = 0x64u;
static constexpr uint8_t  kPropTypeText   = 0x74u;
static constexpr uint8_t  kPropTypeValue  = 0x76u;

inline void formatLocalDomainUuid(const uint32_t uuid[4], char out[40])
{
    if (!uuid || !out) return;
    uint8_t b[16] = {};
    for (unsigned i = 0; i < 4u; ++i) {
        b[i * 4u + 0u] = uint8_t(uuid[i] & 0xFFu);
        b[i * 4u + 1u] = uint8_t((uuid[i] >> 8) & 0xFFu);
        b[i * 4u + 2u] = uint8_t((uuid[i] >> 16) & 0xFFu);
        b[i * 4u + 3u] = uint8_t((uuid[i] >> 24) & 0xFFu);
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    static constexpr unsigned kDashAfter[16] = { 0,0,0,1, 0,1, 0,1, 0,1, 0,0,0,0,0,0 };
    unsigned p = 0u;
    for (unsigned i = 0; i < 16u; ++i) {
        out[p++] = kHex[(b[i] >> 4) & 0xFu];
        out[p++] = kHex[b[i] & 0xFu];
        if (kDashAfter[i]) out[p++] = '-';
    }
    out[p] = '\0';
}

// 编码 PDF=3 Hotplug ACK 帧（16 字节含 CRC32C）
// 对应 USB4 § 6.4.2.7 / Linux tb_cfg_ack_plug()
inline bool encodeHotplugAck(uint64_t route, uint8_t port, bool unplug, uint8_t out[16])
{
    if (!out || port > 63u) return false;
    writeBE(out + 0, uint32_t((route >> 32) & 0x7FFFFFFFu));
    writeBE(out + 4, uint32_t(route));
    // event = TB_CFG_HP_ACK (0x07), adapter = bits[13:8], pg = 0x80000000 (plug) / 0xC0000000 (unplug)
    const uint32_t w2 = 0x07u | (uint32_t(port & 0x3Fu) << 8) | (unplug ? 0xC0000000u : 0x80000000u);
    writeBE(out + 8, w2);
    writeBE(out + 12, crc32c(out, 12u));
    return true;
}

// 解析 PDF=5 Hotplug Event 帧（16 字节含 CRC32C）
inline bool decodeHotplugEvent(const uint8_t *data, uint16_t len, uint64_t &route, uint8_t &port, bool &unplug)
{
    if (!data || len != 16u) return false;
    if (crc32c(data, 12u) != readBE(data + 12u)) return false;
    const uint32_t w0 = readBE(data + 0u) & 0x7FFFFFFFu;
    const uint32_t w1 = readBE(data + 4u);
    const uint32_t w2 = readBE(data + 8u);
    route = (uint64_t(w0) << 32) | w1;
    port = uint8_t(w2 & 0x3Fu);
    unplug = (w2 & 0x80000000u) != 0u;
    return port != 0u;
}

// 打包最多 8 字节 ASCII key 到两个大端 dword
inline void packPropKey(const char *key, uint32_t &hi, uint32_t &lo)
{
    uint8_t buf[8] = {};
    for (size_t i = 0; i < 8u && key && key[i]; ++i) buf[i] = uint8_t(key[i]);
    hi = readBE(buf);
    lo = readBE(buf + 4);
}

// 生成标准 USB4 Inter-Domain Properties Block（Qualcomm / Yoga Slim 7x + network 服务目录）
// 布局说明：
//   dw[0] = 0x55584401 (magic)
//   dw[1] = rootEntries * 4 (root 目录内 entry 总 dword 数)
//   dw[2 .. 2 + rootEntries*4 - 1] = root entries (每项 4 dwords: key_hi, key_lo, (type<<24)|len, value/offset)
//   data/subdir 区从 offset = rootEntries * 4 开始，相对 dw[2]（rootdir->entries）计偏移
// ThunderboltIP "prtcstns" 协议设置位（规格来源：Linux drivers/net/thunderbolt/main.c 的
// TBNET_E2E=BIT(0) / TBNET_MATCH_FRAGS_ID=BIT(1) / TBNET_64K_FRAMES=BIT(2)，只读对照，未复制代码）。
// 实测 M1 Max MacBook Pro (26B131) 宣告 prtcstns=0x80000003 = E2E | MATCH_FRAGS_ID | bit31。
static constexpr uint32_t kTbNetPrtcE2E          = 1u << 0;
static constexpr uint32_t kTbNetPrtcMatchFragsId = 1u << 1;
// 实测启用 E2E 搭配 2032 B 分片，Yoga 到 Mac 单流达 17.1 Gb/s。
// Apple 见到 E2E 后其 TX Ring 会等本端 RX 回授 credit，所以本端必须读完对端属性再建 Path（R1Kernel tbipPathsPending）。
// 在 X1E_USB4_LAB 构建中，ctrl=15 只宣告 MATCH_FRAGS_ID，ctrl=16 恢复默认设置。
static constexpr uint32_t kTbNetLocalPrtcstnsDefault = kTbNetPrtcE2E | kTbNetPrtcMatchFragsId;
static constexpr uint32_t kTbNetLocalPrtcstnsE2E     = kTbNetPrtcE2E | kTbNetPrtcMatchFragsId;

struct XDomainPropBlock {
    static constexpr size_t kMaxDwords = 128u;
    uint32_t dwords[kMaxDwords] = {};
    uint16_t count = 0u;
    uint32_t generation = 1u;

    void buildDefault(uint16_t vendorId = 0x05C6u, uint16_t deviceId = 0x0938u,
                      const char *vendorName = "Qualcomm",
                      const char *deviceName = "Yoga Slim 7x",
                      uint32_t prtcstns = kTbNetLocalPrtcstnsDefault)
    {
        memset(dwords, 0, sizeof(dwords));
        // 6 个根目录条目：vendorid, vendor, deviceid, device, devicerv, network
        constexpr uint32_t kRootEntries = 6u;
        constexpr uint32_t kRootLenDw   = kRootEntries * 4u; // 24 dwords
        uint32_t cursor = kRootLenDw; // 数据区相对 dw[2] 起始偏移

        auto writeTextData = [&](const char *s, uint16_t &outLenDw, uint32_t &outOffDw) {
            const size_t slen = strlen(s) + 1u; // 含 NUL
            const uint16_t ldw = uint16_t((slen + 3u) / 4u);
            uint8_t tmp[64] = {};
            const size_t cp = (slen < sizeof(tmp)) ? slen : sizeof(tmp) - 1u;
            memcpy(tmp, s, cp);
            // USB4 / macOS IOThunderboltXDPropertiesDirectory 的偏移均相对 Properties Block 起始 (dwords[0]) 计
            outOffDw = 2u + cursor;
            outLenDw = ldw;
            for (uint16_t i = 0; i < ldw; ++i)
                dwords[2u + cursor + i] = readBE(tmp + i * 4u);
            cursor += ldw;
        };

        auto writeEntry = [&](uint32_t idx, const char *key, uint8_t type, uint16_t lenDw, uint32_t val) {
            const uint32_t base = 2u + idx * 4u;
            uint32_t kh = 0, kl = 0;
            packPropKey(key, kh, kl);
            dwords[base + 0u] = kh;
            dwords[base + 1u] = kl;
            dwords[base + 2u] = (uint32_t(type) << 24) | uint32_t(lenDw);
            dwords[base + 3u] = val;
        };

        // 写 text 字符串数据
        uint16_t vLen = 0, dLen = 0;
        uint32_t vOff = 0, dOff = 0;
        writeTextData(vendorName, vLen, vOff);
        writeTextData(deviceName, dLen, dOff);

        // 写 "network" 服务子目录（4 dwords UUID + 4 entries * 4 = 20 dwords；偏移相对 dwords[0]）
        const uint32_t netOff = 2u + cursor;
        const uint16_t netLenDw = 4u + 4u * 4u;
        dwords[netOff + 0u] = kNetProtoUuid[0];
        dwords[netOff + 1u] = kNetProtoUuid[1];
        dwords[netOff + 2u] = kNetProtoUuid[2];
        dwords[netOff + 3u] = kNetProtoUuid[3];
        auto writeSubVal = [&](uint32_t sIdx, const char *key, uint32_t val) {
            const uint32_t base = netOff + 4u + sIdx * 4u;
            uint32_t kh = 0, kl = 0;
            packPropKey(key, kh, kl);
            dwords[base + 0u] = kh;
            dwords[base + 1u] = kl;
            dwords[base + 2u] = (uint32_t(kPropTypeValue) << 24) | 1u;
            dwords[base + 3u] = val;
        };
        writeSubVal(0u, "prtcid",   1u); // ThunderboltIP / USB4NET protocol id
        writeSubVal(1u, "prtcvers", 1u);
        writeSubVal(2u, "prtcrevs", 1u);
        writeSubVal(3u, "prtcstns", prtcstns);
        cursor += netLenDw;

        // 填根目录头与 6 个条目
        // USB4 / Apple IOThunderboltXDomainLink 约定：文本厂商/型号名与数值 ID 同名（"vendorid"/"deviceid"，type='t'）
        dwords[0] = kPropRootMagic;
        dwords[1] = kRootLenDw;
        writeEntry(0u, "vendorid", kPropTypeValue, 1u,       uint32_t(vendorId));
        writeEntry(1u, "vendorid", kPropTypeText,  vLen,     vOff);
        writeEntry(2u, "deviceid", kPropTypeValue, 1u,       uint32_t(deviceId));
        writeEntry(3u, "deviceid", kPropTypeText,  dLen,     dOff);
        writeEntry(4u, "devicerv", kPropTypeValue, 1u,       1u);
        writeEntry(5u, "network",  kPropTypeDir,   netLenDw, netOff);

        count = uint16_t(2u + cursor);
    }

    // 自检解析器：用于宿主机单测验证 magic、条目边界、key 与 value/offset 完整性
    bool verifySelf(uint16_t expectedVid, uint16_t expectedDid) const
    {
        if (count < 2u || dwords[0] != kPropRootMagic) return false;
        const uint32_t rootLen = dwords[1];
        if ((rootLen & 3u) != 0u || 2u + rootLen > count) return false;
        bool sawVid = false, sawDid = false, sawVendor = false, sawDevice = false, sawNet = false;
        for (uint32_t o = 0u; o < rootLen; o += 4u) {
            uint8_t key[9] = {};
            writeBE(key, dwords[2u + o + 0u]);
            writeBE(key + 4u, dwords[2u + o + 1u]);
            const uint8_t type = uint8_t(dwords[2u + o + 2u] >> 24);
            const uint16_t len = uint16_t(dwords[2u + o + 2u] & 0xFFFFu);
            const uint32_t val = dwords[2u + o + 3u];
            if (type == kPropTypeValue) {
                if (len != 1u) return false;
                if (!strcmp(reinterpret_cast<const char *>(key), "vendorid") && val == expectedVid) sawVid = true;
                if (!strcmp(reinterpret_cast<const char *>(key), "deviceid") && val == expectedDid) sawDid = true;
            } else {
                if (!len || val < 2u + rootLen || val > count || len > count - val) return false;
                if (type == kPropTypeText && !strcmp(reinterpret_cast<const char *>(key), "vendorid")) {
                    if (dwords[val] != 0x5175616cu) return false; // "Qual"
                    sawVendor = true;
                }
                if (type == kPropTypeText && !strcmp(reinterpret_cast<const char *>(key), "deviceid")) {
                    if (dwords[val] != 0x596f6761u) return false; // "Yoga"
                    sawDevice = true;
                }
                if (type == kPropTypeDir && !strcmp(reinterpret_cast<const char *>(key), "network")) {
                    if (len < 4u || ((len - 4u) & 3u) != 0u) return false;
                    if (dwords[val] != kNetProtoUuid[0]) return false;
                    if (dwords[val + 4u] != 0x70727463u) return false; // "prtc"
                    sawNet = true;
                }
            }
        }
        return sawVid && sawDid && sawVendor && sawDevice && sawNet;
    }
};

// XDomain 对端实读属性解析结构（绝不硬编码任何对端名称）
struct XDomainPeerInfo {
    bool valid = false;
    uint32_t vendorId = 0u;
    uint32_t deviceId = 0u;
    uint32_t deviceRev = 0u;
    char vendorName[64] = {};
    char deviceName[64] = {};
    bool hasNetService = false;
    uint32_t netSvcUuid[4] = {};
    uint32_t netProtoId = 0u;
    uint32_t netProtoVer = 0u;
    uint32_t netProtoRev = 0u;
    uint32_t netProtoSettings = 0u; // 对端 "prtcstns"（bit0 = E2E）
};

// 安全解码大端 dword 文本块为 NUL 结尾 C 字符串
inline void decodePropText(const uint32_t *src, uint16_t lenDw, char *out, size_t outCap)
{
    if (!out || outCap == 0u) return;
    out[0] = '\0';
    if (!src || lenDw == 0u) return;
    size_t pos = 0u;
    for (uint16_t i = 0u; i < lenDw && pos + 1u < outCap; ++i) {
        const uint32_t w = src[i];
        const char ch[4] = {
            char((w >> 24) & 0xFFu),
            char((w >> 16) & 0xFFu),
            char((w >> 8) & 0xFFu),
            char(w & 0xFFu)
        };
        for (int b = 0; b < 4 && pos + 1u < outCap; ++b) {
            if (ch[b] == '\0') { out[pos] = '\0'; return; }
            out[pos++] = ch[b];
        }
    }
    out[pos] = '\0';
}

// 净室解析对端 XDomain Properties Block（依据 USB4 1.0 § 10 / 实测 MacBookPro18,2 样本）
inline bool parsePeerProperties(const uint32_t *dwords, uint16_t count, XDomainPeerInfo &out)
{
    out = {};
    if (!dwords || count < 2u || dwords[0] != kPropRootMagic) return false;
    const uint32_t rootLen = dwords[1];
    if ((rootLen & 3u) != 0u || 2u + rootLen > count) return false;
    for (uint32_t o = 0u; o < rootLen; o += 4u) {
        char key[9] = {};
        writeBE(reinterpret_cast<uint8_t *>(key), dwords[2u + o + 0u]);
        writeBE(reinterpret_cast<uint8_t *>(key + 4u), dwords[2u + o + 1u]);
        key[8] = '\0';
        const uint8_t type = uint8_t(dwords[2u + o + 2u] >> 24);
        const uint16_t len = uint16_t(dwords[2u + o + 2u] & 0xFFFFu);
        const uint32_t val = dwords[2u + o + 3u];
        if (type == kPropTypeValue) {
            if (len != 1u) continue;
            if (!strcmp(key, "vendorid")) out.vendorId = val;
            else if (!strcmp(key, "deviceid")) out.deviceId = val;
            else if (!strcmp(key, "devicerv")) out.deviceRev = val;
        } else if (type == kPropTypeText) {
            if (!len || val < 2u + rootLen || val >= count || len > count - val) continue;
            if (!strcmp(key, "vendorid")) decodePropText(dwords + val, len, out.vendorName, sizeof(out.vendorName));
            else if (!strcmp(key, "deviceid")) decodePropText(dwords + val, len, out.deviceName, sizeof(out.deviceName));
        } else if (type == kPropTypeDir) {
            if (len < 4u || val < 2u + rootLen || val >= count || len > count - val) continue;
            if (!strcmp(key, "network")) {
                out.hasNetService = true;
                for (unsigned i = 0; i < 4u; ++i) out.netSvcUuid[i] = dwords[val + i];
                const uint32_t subLen = len - 4u;
                for (uint32_t so = 0u; so + 3u < subLen; so += 4u) {
                    char sk[9] = {};
                    writeBE(reinterpret_cast<uint8_t *>(sk), dwords[val + 4u + so + 0u]);
                    writeBE(reinterpret_cast<uint8_t *>(sk + 4u), dwords[val + 4u + so + 1u]);
                    sk[8] = '\0';
                    const uint8_t st = uint8_t(dwords[val + 4u + so + 2u] >> 24);
                    const uint32_t sv = dwords[val + 4u + so + 3u];
                    if (st == kPropTypeValue) {
                        if (!strcmp(sk, "prtcid")) out.netProtoId = sv;
                        else if (!strcmp(sk, "prtcvers")) out.netProtoVer = sv;
                        else if (!strcmp(sk, "prtcrevs")) out.netProtoRev = sv;
                        else if (!strcmp(sk, "prtcstns")) out.netProtoSettings = sv;
                    }
                }
            }
        }
    }
    out.valid = (out.vendorId != 0u || out.deviceId != 0u || out.vendorName[0] != '\0' || out.deviceName[0] != '\0');
    return out.valid;
}

// XDomain 双向发现状态机
struct XDomainResponder {
    uint32_t localUuid[4] = {};
    uint32_t peerUuid[4] = {};
    bool peerUuidValid = false;
    uint32_t activeProtoUuid[4] = {
        kXdpProtoUuid[0], kXdpProtoUuid[1], kXdpProtoUuid[2], kXdpProtoUuid[3]
    };
    XDomainPropBlock props{};

    // 统计与实机诊断
    uint32_t rxHotplug = 0u;
    uint32_t txHotplugAck = 0u;
    uint32_t rxUuidReq = 0u;
    uint32_t rxPropReq = 0u;
    uint32_t rxPropChanged = 0u;
    uint32_t rxLinkStatReq = 0u;
    uint32_t rxLinkChgReq = 0u;
    uint32_t rxLinkStatResp = 0u;
    uint32_t rxLinkChgResp = 0u;
    uint32_t peerLinkStatStatus = 0xFFFFFFFFu;
    uint8_t  peerSlw = 0u;
    uint8_t  peerTlw = 0u;
    uint32_t peerLinkChgStatus = 0xFFFFFFFFu;
    uint32_t rxUuidResp = 0u;
    uint32_t rxPropResp = 0u;
    uint32_t rxUnknown = 0u;
    uint32_t rxCrcErr = 0u;
    uint32_t txResp = 0u;
    uint32_t firstReqLen = 0u;
    uint32_t firstReqWords[16] = {};
    uint32_t peerPropTotal = 0u;
    uint32_t peerPropSample[8] = {};
    uint32_t peerPropsBuf[256] = {};
    uint16_t peerPropsHave = 0u;
    bool peerPropsComplete = false;
    XDomainPeerInfo peerInfo{};
    uint32_t rxUnplugCount = 0u;
    uint32_t rxPlugCount = 0u;
    uint8_t lastHotplugPort = 0u;
    bool lastHotplugUnplug = false;
    uint16_t lastPropReqOff = 0u;
    uint8_t  currentTlw = 1u;

    // 本端宣告的 ThunderboltIP prtcstns；须在 init() 前设置，init() 时写入 Properties Block
    uint32_t localPrtcstns = kTbNetLocalPrtcstnsDefault;

    void init(uint64_t uid, uint16_t vendorId = 0x05C6u, uint16_t deviceId = 0x0938u)
    {
        // 确定性 RFC 4122 v4 风格 UUID（前 8 字节固定命名空间，后 8 字节来自 Router UID；按 USB4/TB le-dword 传输）
        localUuid[0] = 0x58314534u; // "X1E4"
        localUuid[1] = (uint32_t(uid & 0xFu) << 16) | 0x00004000u; // port marker (0/1/2) + v4
        localUuid[2] = 0x80000000u | uint32_t((uid >> 32) & 0x3FFFFFFFu);
        localUuid[3] = uint32_t(uid);
        peerUuidValid = false;
        memset(peerUuid, 0, sizeof(peerUuid));
        rxHotplug = 0u;
        txHotplugAck = 0u;
        rxUuidReq = 0u;
        rxPropReq = 0u;
        rxPropChanged = 0u;
        rxLinkStatReq = 0u;
        rxLinkChgReq = 0u;
        rxLinkStatResp = 0u;
        rxLinkChgResp = 0u;
        peerLinkStatStatus = 0xFFFFFFFFu;
        peerSlw = 0u;
        peerTlw = 0u;
        peerLinkChgStatus = 0xFFFFFFFFu;
        rxUuidResp = 0u;
        rxPropResp = 0u;
        rxUnknown = 0u;
        rxCrcErr = 0u;
        txResp = 0u;
        firstReqLen = 0u;
        memset(firstReqWords, 0, sizeof(firstReqWords));
        peerPropTotal = 0u;
        memset(peerPropSample, 0, sizeof(peerPropSample));
        memset(peerPropsBuf, 0, sizeof(peerPropsBuf));
        peerPropsHave = 0u;
        peerPropsComplete = false;
        peerInfo = {};
        rxUnplugCount = 0u;
        rxPlugCount = 0u;
        lastHotplugPort = 0u;
        lastHotplugUnplug = false;
        lastPropReqOff = 0u;
        currentTlw = 1u;
        activeProtoUuid[0] = kXdpProtoUuid[0];
        activeProtoUuid[1] = kXdpProtoUuid[1];
        activeProtoUuid[2] = kXdpProtoUuid[2];
        activeProtoUuid[3] = kXdpProtoUuid[3];
        props.buildDefault(vendorId, deviceId, "Qualcomm", "Yoga Slim 7x", localPrtcstns);
    }

    // 主动构建 PDF=6 UUID Request 帧（36 字节含 CRC32C）
    bool buildUuidRequest(uint64_t route, uint8_t seq, uint8_t outBuf[256], uint16_t &outLen) const
    {
        if (!outBuf) return false;
        // words: 0..1 route, 2 attr(size=5 dw, sn=seq), 3..6 protoUuid, 7 pktType=12, 8 crc
        const uint32_t dataSizeDw = 5u;
        writeBE(outBuf + 0u,  uint32_t((route >> 32) & 0x7FFFFFFFu));
        writeBE(outBuf + 4u,  uint32_t(route));
        writeBE(outBuf + 8u,  dataSizeDw | (uint32_t(seq & 3u) << 27));
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, activeProtoUuid[i]);
        writeBE(outBuf + 28u, kXdpUuidReq);
        writeBE(outBuf + 32u, crc32c(outBuf, 32u));
        outLen = 36u;
        return true;
    }

    // 主动构建 PDF=6 Properties Read Request 帧（72 字节含 CRC32C）
    bool buildPropReadRequest(uint64_t route, uint8_t seq, uint16_t offsetDw,
                              uint8_t outBuf[256], uint16_t &outLen) const
    {
        if (!outBuf || !peerUuidValid) return false;
        // words: 0..1 route, 2 attr(size=14 dw, sn=seq), 3..6 protoUuid, 7 type=3,
        //        8..11 srcUuid(local), 12..15 dstUuid(peer), 16 offset, 17 crc
        const uint32_t dataSizeDw = 14u;
        writeBE(outBuf + 0u,  uint32_t((route >> 32) & 0x7FFFFFFFu));
        writeBE(outBuf + 4u,  uint32_t(route));
        writeBE(outBuf + 8u,  dataSizeDw | (uint32_t(seq & 3u) << 27));
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, activeProtoUuid[i]);
        writeBE(outBuf + 28u, kXdpPropReadReq);
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 32u + i * 4u, localUuid[i]);
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 48u + i * 4u, peerUuid[i]);
        writeBE(outBuf + 64u, uint32_t(offsetDw));
        writeBE(outBuf + 68u, crc32c(outBuf, 68u));
        outLen = 72u;
        return true;
    }

    // 主动构建 PDF=6 Properties Changed Notification 帧（52 字节含 CRC32C）
    bool buildPropChangedNotification(uint64_t route, uint8_t seq, uint8_t outBuf[256], uint16_t &outLen) const
    {
        if (!outBuf) return false;
        // words: 0..1 route, 2 attr(size=9 dw, sn=seq), 3..6 protoUuid, 7 type=5,
        //        8..11 srcUuid(local), 12 crc
        const uint32_t dataSizeDw = 9u;
        writeBE(outBuf + 0u,  uint32_t((route >> 32) & 0x7FFFFFFFu));
        writeBE(outBuf + 4u,  uint32_t(route));
        writeBE(outBuf + 8u,  dataSizeDw | (uint32_t(seq & 3u) << 27));
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, activeProtoUuid[i]);
        writeBE(outBuf + 28u, kXdpPropChangedReq);
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 32u + i * 4u, localUuid[i]);
        writeBE(outBuf + 48u, crc32c(outBuf, 48u));
        outLen = 52u;
        return true;
    }

    // 主动构建 PDF=6 Link State Status Request 帧（36 字节含 CRC32C，type=15）
    bool buildLinkStatRequest(uint64_t route, uint8_t seq, uint8_t outBuf[256], uint16_t &outLen) const
    {
        if (!outBuf) return false;
        // words: 0..1 route, 2 attr(size=5 dw, sn=seq), 3..6 protoUuid, 7 pktType=15, 8 crc
        const uint32_t dataSizeDw = 5u;
        writeBE(outBuf + 0u,  uint32_t((route >> 32) & 0x7FFFFFFFu));
        writeBE(outBuf + 4u,  uint32_t(route));
        writeBE(outBuf + 8u,  dataSizeDw | (uint32_t(seq & 3u) << 27));
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, activeProtoUuid[i]);
        writeBE(outBuf + 28u, kXdpLinkStatReq);
        writeBE(outBuf + 32u, crc32c(outBuf, 32u));
        outLen = 36u;
        return true;
    }

    // 主动构建 PDF=6 Link State Change Request 帧（40 字节含 CRC32C，type=17）
    bool buildLinkChgRequest(uint64_t route, uint8_t seq, uint8_t targetWidth,
                             uint8_t outBuf[256], uint16_t &outLen) const
    {
        if (!outBuf) return false;
        // words: 0..1 route, 2 attr(size=6 dw, sn=seq), 3..6 protoUuid, 7 pktType=17, 8 TLW, 9 crc
        const uint32_t dataSizeDw = 6u;
        writeBE(outBuf + 0u,  uint32_t((route >> 32) & 0x7FFFFFFFu));
        writeBE(outBuf + 4u,  uint32_t(route));
        writeBE(outBuf + 8u,  dataSizeDw | (uint32_t(seq & 3u) << 27));
        for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, activeProtoUuid[i]);
        writeBE(outBuf + 28u, kXdpLinkChgReq);
        writeBE(outBuf + 32u, uint32_t(targetWidth & 3u));
        writeBE(outBuf + 36u, crc32c(outBuf, 36u));
        outLen = 40u;
        return true;
    }

    // 处理收到的控制帧（PDF=5 Hotplug / PDF=6 XDomain Req / PDF=7 XDomain Resp）
    // 返回 true 表示需要发送应答帧（outPdf / outBuf / outLen 已填好且含 CRC32C）
    bool handlePacket(uint8_t pdf, const uint8_t *data, uint16_t len,
                      uint8_t &outPdf, uint8_t outBuf[256], uint16_t &outLen,
                      uint8_t &reqTargetWidth)
    {
        outPdf = 0u;
        outLen = 0u;
        reqTargetWidth = 0u;
        if (!data || !outBuf || len < 16u || (len & 3u) != 0u) return false;
        if (crc32c(data, len - 4u) != readBE(data + len - 4u)) {
            rxCrcErr++;
            return false;
        }

        // PDF=5: Hotplug Event -> 回 PDF=3 Hotplug ACK
        if (pdf == 5u) {
            uint64_t route = 0;
            uint8_t port = 0;
            bool unplug = false;
            if (!decodeHotplugEvent(data, len, route, port, unplug)) return false;
            rxHotplug++;
            lastHotplugPort = port;
            lastHotplugUnplug = unplug;
            if (unplug) rxUnplugCount++;
            else rxPlugCount++;
            if (encodeHotplugAck(route, port, unplug, outBuf)) {
                outPdf = 3u;
                outLen = 16u;
                txHotplugAck++;
                return true;
            }
            return false;
        }

        if (len < 36u) return false;
        const uint32_t w0 = readBE(data + 0u) & 0x7FFFFFFFu;
        const uint32_t w1 = readBE(data + 4u);
        const uint32_t w2 = readBE(data + 8u);
        const uint8_t  sn = uint8_t((w2 >> 27) & 3u);
        const uint32_t proto[4] = {
            readBE(data + 12u), readBE(data + 16u), readBE(data + 20u), readBE(data + 24u)
        };
        const uint32_t pktType = readBE(data + 28u);

        // PDF=7: XDomain Response（若属于 ThunderboltIP/USB4NET 协议，则交由上层 X1EUsb4Ip 处理，不计入 rxUnknown）
        if (pdf == 7u) {
            if (proto[0] == kNetProtoUuid[0] && proto[1] == kNetProtoUuid[1] &&
                proto[2] == kNetProtoUuid[2] && proto[3] == kNetProtoUuid[3]) {
                return false;
            }
            if (pktType == kXdpUuidResp && len >= 60u) {
                for (unsigned i = 0; i < 4u; ++i) peerUuid[i] = readBE(data + 32u + i * 4u);
                peerUuidValid = true;
                rxUuidResp++;
            } else if (pktType == kXdpPropReadResp && len >= 76u) {
                const uint32_t sizeOff = readBE(data + 64u);
                const uint32_t total = sizeOff >> 16;
                const uint32_t offset = sizeOff & 0xFFFFu;
                const uint32_t availDw = (len - 76u) / 4u;
                if (total > 0u && total != peerPropTotal) {
                    peerPropTotal = total;
                    if (offset == 0u) {
                        peerPropsHave = 0u;
                        peerPropsComplete = false;
                        peerInfo = {};
                    }
                }
                for (uint32_t i = 0u; i < 8u && i < availDw; ++i)
                    peerPropSample[i] = readBE(data + 72u + i * 4u);
                if (offset <= 256u) {
                    for (uint32_t i = 0u; i < availDw && (offset + i) < 256u; ++i)
                        peerPropsBuf[offset + i] = readBE(data + 72u + i * 4u);
                    if (offset <= peerPropsHave && (offset + availDw) > peerPropsHave) {
                        const uint32_t nextHave = offset + availDw;
                        peerPropsHave = uint16_t(nextHave > 256u ? 256u : nextHave);
                    }
                    if (!peerPropsComplete && peerPropTotal > 0u && peerPropTotal <= 256u && peerPropsHave >= peerPropTotal) {
                        (void)parsePeerProperties(peerPropsBuf, uint16_t(peerPropTotal), peerInfo);
                        peerPropsComplete = true;
                    }
                }
                rxPropResp++;
            } else if (pktType == kXdpLinkStatResp && len >= 44u) {
                peerLinkStatStatus = readBE(data + 32u);
                const uint32_t w9 = readBE(data + 36u);
                peerSlw = uint8_t(w9 & 3u);
                peerTlw = uint8_t((w9 >> 8) & 3u);
                rxLinkStatResp++;
            } else if (pktType == kXdpLinkChgResp && len >= 40u) {
                peerLinkChgStatus = readBE(data + 32u);
                rxLinkChgResp++;
            }
            return false;
        }

        if (pdf != 6u) return false;

        // 记录首个收到的 PDF=6 请求包原始字节，便于实机校验字节序
        if (firstReqLen == 0u) {
            firstReqLen = len;
            const uint32_t nw = len / 4u;
            for (uint32_t i = 0; i < 16u && i < nw; ++i)
                firstReqWords[i] = readBE(data + i * 4u);
            // 记住对端的 Discovery Protocol UUID 字节序
            for (unsigned i = 0; i < 4u; ++i) activeProtoUuid[i] = proto[i];
        }

        // 构造 PDF=7 应答头（原样回传 route、sn、protoUuid）
        auto beginResp = [&](uint32_t respType, uint32_t &cursorDw) {
            writeBE(outBuf + 0u, w0);
            writeBE(outBuf + 4u, w1);
            // word 2 留到 finishResp 填入 dataSizeDw
            for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, proto[i]);
            writeBE(outBuf + 28u, respType);
            cursorDw = 8u;
        };
        auto putDw = [&](uint32_t &cursorDw, uint32_t v) {
            if (cursorDw < 63u) writeBE(outBuf + cursorDw * 4u, v);
            cursorDw++;
        };
        auto finishResp = [&](uint32_t cursorDw) -> bool {
            if (cursorDw < 8u || cursorDw > 63u) return false;
            const uint32_t dataSizeDw = cursorDw - 3u; // 不含 route(2) + hdr(1) + crc(1)
            writeBE(outBuf + 8u, (dataSizeDw & 0x3Fu) | (uint32_t(sn) << 27));
            writeBE(outBuf + cursorDw * 4u, crc32c(outBuf, cursorDw * 4u));
            outPdf = 7u;
            outLen = uint16_t((cursorDw + 1u) * 4u);
            txResp++;
            return true;
        };

        // 若非 XDomain Discovery Protocol（如 ThunderboltIP Login），不误回 Error Response
        if (proto[0] != activeProtoUuid[0] || proto[1] != activeProtoUuid[1] ||
            proto[2] != activeProtoUuid[2] || proto[3] != activeProtoUuid[3]) {
            rxUnknown++;
            return false;
        }

        uint32_t cur = 0u;
        if (pktType == kXdpOldUuidReq || pktType == kXdpUuidReq) {
            rxUuidReq++;
            beginResp(kXdpUuidResp, cur);
            for (unsigned i = 0; i < 4u; ++i) putDw(cur, localUuid[i]); // Source UUID (words 8..11)
            putDw(cur, w0); // Source Route Hi (word 12，回填本域链路路由)
            putDw(cur, w1); // Source Route Lo (word 13)
            return finishResp(cur);
        }

        if (pktType == kXdpPropReadReq && len >= 72u) {
            rxPropReq++;
            // Requestor (对端) UUID 在 words 8..11
            for (unsigned i = 0; i < 4u; ++i) peerUuid[i] = readBE(data + 32u + i * 4u);
            peerUuidValid = true;
            const uint16_t offsetDw = uint16_t(readBE(data + 64u) & 0xFFFFu);
            lastPropReqOff = offsetDw;
            const uint16_t totalDw  = props.count;
            const uint16_t remainDw = (offsetDw < totalDw) ? uint16_t(totalDw - offsetDw) : 0u;
            const uint16_t chunkDw  = (remainDw > 40u) ? 40u : remainDw;

            beginResp(kXdpPropReadResp, cur);
            for (unsigned i = 0; i < 4u; ++i) putDw(cur, localUuid[i]); // Source UUID (words 8..11)
            for (unsigned i = 0; i < 4u; ++i) putDw(cur, peerUuid[i]);  // Dest UUID (words 12..15)
            putDw(cur, (uint32_t(totalDw) << 16) | uint32_t(offsetDw)); // word 16: size | offset
            putDw(cur, props.generation);                               // word 17: generation
            for (uint16_t i = 0; i < chunkDw; ++i)
                putDw(cur, props.dwords[offsetDw + i]);
            return finishResp(cur);
        }

        if (pktType == kXdpPropChangedReq && len >= 52u) {
            rxPropChanged++;
            beginResp(kXdpPropChangedResp, cur);
            return finishResp(cur);
        }

        if (pktType == kXdpLinkStatReq) {
            rxLinkStatReq++;
            beginResp(kXdpLinkStatResp, cur);
            putDw(cur, 0u);                                    // status = OK
            putDw(cur, 2u | (uint32_t(currentTlw) << 8));      // SLW=2 (支持 x2), TLW=当前目标宽度（初始 1）
            return finishResp(cur);
        }

        if (pktType == kXdpLinkChgReq && len >= 40u) {
            rxLinkChgReq++;
            const uint32_t w8 = readBE(data + 32u);
            const uint8_t tlw = uint8_t(w8 & 3u);
            reqTargetWidth = tlw;
            if (tlw >= 2u) currentTlw = tlw;
            else if (tlw == 1u) currentTlw = 1u;
            beginResp(kXdpLinkChgResp, cur);
            putDw(cur, 0u);                  // status = OK
            return finishResp(cur);
        }

        // 未知请求类型：返回 Error Response (Unknown Packet Type = 1)
        rxUnknown++;
        beginResp(kXdpErrorResp, cur);
        putDw(cur, 1u);
        return finishResp(cur);
    }
};

} // namespace x1e_usb4
