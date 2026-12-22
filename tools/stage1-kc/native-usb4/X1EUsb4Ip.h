/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Ip.h: 净室实现 USB4NET / Apple ThunderboltIP 控制协议、Path HopID 编码及数据帧封装。
 * 纯 C++17，无内核头依赖，可宿主机 ASan/UBSan 单测。
 *
 * 协议字段依据：
 *   - refs/intel_tbtools/src/data/xdomain.json (MIT, 798f589e-3616-8a47-97c6-5664a920c8dd)
 *   - refs/intel_tbtools/src/data/registers.json (MIT, PATH_CS_0 / PATH_CS_1)
 *   - refs/intel_tbtools/src/trace.rs:1127 (MIT, 实抓 ThunderboltIP 响应帧)
 *   - USB4 1.0 Specification § 8.2.3 (Path Configuration Space) & Inter-Domain Network Spec
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "X1EUsb4Ctl.h"
#include "X1EUsb4XDomain.h"
#include "X1EUsb4NhiDataRing.h"

namespace x1e_usb4 {

// ThunderboltIP 控制帧类型 (word 15)
enum TbIpPacketType : uint32_t {
    kTbIpLogin      = 0u,
    kTbIpLoginResp  = 1u,
    kTbIpLogout     = 2u,
    kTbIpLogoutResp = 3u,
    kTbIpStatus     = 4u,
};

// ThunderboltIP Frame Mode PDF 值（对应 Ring 1 SOF/EOF）
static constexpr uint8_t kTbIpPdfFrameStart = 1u;
static constexpr uint8_t kTbIpPdfFrameEnd   = 2u;

static constexpr uint16_t kTbIpLocalHostHopId = 1u; // X1E HostIF (adp=1) CS5=0x1002 -> maxIn/Out=2, Ring 1 = Hop 1
static constexpr uint16_t kTbIpLocalHopId     = 8u; // Lane (adp=2) CS5=0x880f -> 面向对端链路使用 Hop 8
static constexpr uint32_t kTbIpProtoRevision  = 1u;
static constexpr size_t   kTbIpFrameHdrSize  = 12u;

// ThunderboltIP 数据帧头（12 B 小端，置于以太网帧之前）
struct ThunderboltIpFrameHdr {
    uint32_t frameSize;   // 本帧有效负载字节数（含分片场景为该分片长度）
    uint16_t frameIndex;  // 分片序号（单帧为 0）
    uint16_t frameId;     // 包 ID（同一以太网包的分片共享）
    uint32_t frameCount;  // 总分片数（单帧为 1）
};

inline uint32_t readLE32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint16_t readLE16(const uint8_t *p)
{
    return uint16_t(p[0]) | uint16_t(uint16_t(p[1]) << 8);
}
inline void writeLE32(uint8_t *p, uint32_t v)
{
    p[0] = uint8_t(v & 0xFFu);
    p[1] = uint8_t((v >> 8) & 0xFFu);
    p[2] = uint8_t((v >> 16) & 0xFFu);
    p[3] = uint8_t((v >> 24) & 0xFFu);
}
inline void writeLE16(uint8_t *p, uint16_t v)
{
    p[0] = uint8_t(v & 0xFFu);
    p[1] = uint8_t((v >> 8) & 0xFFu);
}

inline bool isNetProtoUuid(const uint32_t p[4])
{
    return p[0] == kNetProtoUuid[0] && p[1] == kNetProtoUuid[1] &&
           p[2] == kNetProtoUuid[2] && p[3] == kNetProtoUuid[3];
}

// 由 Router UID 派生稳定的本地管理单播 MAC (02:5c:60:xx:xx:xx)
inline void deriveLocalMacFromUid(uint64_t uid, uint8_t outMac[6])
{
    outMac[0] = 0x02u;
    outMac[1] = 0x5Cu;
    outMac[2] = 0x60u;
    outMac[3] = uint8_t((uid >> 16) & 0xFFu);
    outMac[4] = uint8_t((uid >> 8) & 0xFFu);
    outMac[5] = uint8_t(uid & 0xFFu);
}

// 构建 PDF=7 ThunderboltIP Login Request (96 B = 24 dw)
inline bool buildTbIpLoginRequest(uint64_t route, uint8_t seq,
                                  const uint32_t localUuid[4], const uint32_t peerUuid[4],
                                  uint32_t cmdId, uint32_t localRxHopId,
                                  uint8_t outBuf[256], uint16_t &outLen)
{
    if (!outBuf || !localUuid || !peerUuid) return false;
    memset(outBuf, 0, 96u);
    const uint32_t dataSizeDw = 20u; // words 3..22
    writeBE(outBuf + 0u, uint32_t((route >> 32) & 0x7FFFFFFFu));
    writeBE(outBuf + 4u, uint32_t(route));
    writeBE(outBuf + 8u, dataSizeDw | (uint32_t(seq & 3u) << 27));
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, kNetProtoUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 28u + i * 4u, localUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 44u + i * 4u, peerUuid[i]);
    writeBE(outBuf + 60u, kTbIpLogin);         // w15: pktType = 0
    writeBE(outBuf + 64u, cmdId);              // w16: cmdId
    writeBE(outBuf + 68u, kTbIpProtoRevision); // w17: protoVersion = 1
    writeBE(outBuf + 72u, localRxHopId);       // w18: transmit_path (本地 RX HopID)
    // w19..w22 = 0
    writeBE(outBuf + 92u, crc32c(outBuf, 92u));
    outLen = 96u;
    return true;
}

// 构建 PDF=7 ThunderboltIP Login Response (104 B = 26 dw)
inline bool buildTbIpLoginResponse(uint64_t route, uint8_t seq,
                                   const uint32_t localUuid[4], const uint32_t peerUuid[4],
                                   uint32_t cmdId, uint32_t status, const uint8_t localMac[6],
                                   uint8_t outBuf[256], uint16_t &outLen)
{
    if (!outBuf || !localUuid || !peerUuid || !localMac) return false;
    memset(outBuf, 0, 104u);
    const uint32_t dataSizeDw = 22u; // words 3..24
    writeBE(outBuf + 0u, uint32_t((route >> 32) & 0x7FFFFFFFu));
    writeBE(outBuf + 4u, uint32_t(route));
    writeBE(outBuf + 8u, dataSizeDw | (uint32_t(seq & 3u) << 27));
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, kNetProtoUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 28u + i * 4u, localUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 44u + i * 4u, peerUuid[i]);
    writeBE(outBuf + 60u, kTbIpLoginResp);     // w15: pktType = 1
    writeBE(outBuf + 64u, cmdId);              // w16: cmdId
    writeBE(outBuf + 68u, status);             // w17: status
    // Login Response 中 receiver_mac 按大端字节序传输。
    const uint32_t macHi = (uint32_t(localMac[0]) << 24) | (uint32_t(localMac[1]) << 16) |
                           (uint32_t(localMac[2]) << 8) | uint32_t(localMac[3]);
    const uint32_t macLo = (uint32_t(localMac[4]) << 24) | (uint32_t(localMac[5]) << 16);
    writeBE(outBuf + 72u, macHi);              // w18: receiver_mac[0] (big-endian bytes 0..3)
    writeBE(outBuf + 76u, macLo);              // w19: receiver_mac[1] (big-endian bytes 4..5)
    writeBE(outBuf + 80u, 6u);                 // w20: receiver_mac_len = 6
    // w21..w24 = 0
    writeBE(outBuf + 100u, crc32c(outBuf, 100u));
    outLen = 104u;
    return true;
}

// 构建 PDF=7 ThunderboltIP Logout Request (72 B = 18 dw)
inline bool buildTbIpLogoutRequest(uint64_t route, uint8_t seq,
                                   const uint32_t localUuid[4], const uint32_t peerUuid[4],
                                   uint32_t cmdId, uint8_t outBuf[256], uint16_t &outLen)
{
    if (!outBuf || !localUuid || !peerUuid) return false;
    memset(outBuf, 0, 72u);
    const uint32_t dataSizeDw = 14u; // words 3..16
    writeBE(outBuf + 0u, uint32_t((route >> 32) & 0x7FFFFFFFu));
    writeBE(outBuf + 4u, uint32_t(route));
    writeBE(outBuf + 8u, dataSizeDw | (uint32_t(seq & 3u) << 27));
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, kNetProtoUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 28u + i * 4u, localUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 44u + i * 4u, peerUuid[i]);
    writeBE(outBuf + 60u, kTbIpLogout);        // w15: pktType = 2
    writeBE(outBuf + 64u, cmdId);              // w16: cmdId
    writeBE(outBuf + 68u, crc32c(outBuf, 68u));
    outLen = 72u;
    return true;
}

// 构建 PDF=7 ThunderboltIP Logout Response (76 B = 19 dw)
inline bool buildTbIpLogoutResponse(uint64_t route, uint8_t seq,
                                    const uint32_t localUuid[4], const uint32_t peerUuid[4],
                                    uint32_t cmdId, uint32_t status,
                                    uint8_t outBuf[256], uint16_t &outLen)
{
    if (!outBuf || !localUuid || !peerUuid) return false;
    memset(outBuf, 0, 76u);
    const uint32_t dataSizeDw = 15u; // words 3..17
    writeBE(outBuf + 0u, uint32_t((route >> 32) & 0x7FFFFFFFu));
    writeBE(outBuf + 4u, uint32_t(route));
    writeBE(outBuf + 8u, dataSizeDw | (uint32_t(seq & 3u) << 27));
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 12u + i * 4u, kNetProtoUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 28u + i * 4u, localUuid[i]);
    for (unsigned i = 0; i < 4u; ++i) writeBE(outBuf + 44u + i * 4u, peerUuid[i]);
    writeBE(outBuf + 60u, kTbIpLogoutResp);    // w15: pktType = 3
    writeBE(outBuf + 64u, cmdId);              // w16: cmdId
    writeBE(outBuf + 68u, status);             // w17: status
    writeBE(outBuf + 72u, crc32c(outBuf, 72u));
    outLen = 76u;
    return true;
}

static constexpr uint16_t kTbIpTxFragPayload = kRing1TxFragPayload; // 回退分片 12 + 1514 = 1526 B（ctrl=20，见 X1EUsb4NhiDataRing.h）
// 默认分片 12 + 2032 = 2044 B，两帧拼进同一个 4 KiB RX 缓冲仍是 4088 B。
// 实测 1514 B 分片在约 34 万帧/秒以上成批丢包，增大分片可降低相同吞吐下的帧率。
static constexpr uint16_t kTbIpTxFragPayloadLarge = 2032u;
static_assert(kTbIpTxFragPayload == 1514u, "fallback TX fragment (ctrl=20) must stay at the verified 1514 B");
static_assert(((12u + kTbIpTxFragPayloadLarge + 3u) & ~3u) == 2044u, "large TX frame must be 2044 B");
static_assert(2u * 2044u <= 4096u, "two merged large frames must fit one 4 KiB peer RX buffer");

inline uint32_t inetChecksumAdd(uint32_t sum, const uint8_t *data, size_t len)
{
    size_t i = 0u;
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    if (len >= 8u) {
        uint64_t acc = 0ULL;
        while (i + 8u <= len) {
            uint64_t v = 0ULL;
            memcpy(&v, data + i, 8u);
            acc += v;
            acc += (acc < v) ? 1ULL : 0ULL;
            i += 8u;
        }
        uint64_t lo = (acc & 0xFFFFFFFFULL) + (acc >> 32);
        lo = (lo & 0xFFFFULL) + ((lo >> 16) & 0xFFFFULL) + (lo >> 32);
        uint32_t s16 = uint32_t((lo & 0xFFFFULL) + (lo >> 16));
        s16 = (s16 & 0xFFFFu) + (s16 >> 16);
        // 小端 64-bit 按偶偏移读取的 16-bit 补码和等价于网络大端和的字节交换
        sum += ((s16 & 0xFFu) << 8) | ((s16 >> 8) & 0xFFu);
    }
#endif
    while (i + 1u < len) {
        sum += (uint32_t(data[i]) << 8) | uint32_t(data[i + 1u]);
        i += 2u;
    }
    if (i < len) {
        sum += uint32_t(data[i]) << 8;
    }
    return sum;
}

inline uint16_t inetChecksumFinish(uint32_t sum)
{
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return uint16_t(~sum & 0xFFFFu);
}

// 流式 Internet 校验和累加器（支持任意奇偶字节边界切分，内部偶对齐段复用 64-bit inetChecksumAdd）
struct StreamInetChecksum {
    uint32_t sum = 0u;
    bool oddCarry = false;
    uint8_t pending = 0u;

    void addU32(uint32_t v) { sum += v; }

    void add(const uint8_t *data, size_t len)
    {
        if (!data || len == 0u) return;
        if (oddCarry) {
            sum += (uint32_t(pending) << 8) | uint32_t(data[0]);
            oddCarry = false;
            pending = 0u;
            data++;
            len--;
        }
        const size_t evenLen = len & ~size_t(1u);
        if (evenLen > 0u)
            sum = inetChecksumAdd(sum, data, evenLen);
        if (len & 1u) {
            pending = data[evenLen];
            oddCarry = true;
        }
    }

    uint16_t finish() const
    {
        uint32_t s = sum;
        if (oddCarry) s += uint32_t(pending) << 8;
        return inetChecksumFinish(s);
    }
};

// 补全 IPv4 ip_len、IPv4 头校验和与 TCP/UDP 全帧校验和（供 TSO4 / TXCSUM 巨帧发出前调用）
inline bool finalizeIpv4OffloadChecksums(uint8_t *eth, size_t len,
                                         bool fixIp, bool fixTcp, bool fixUdp)
{
    if (!eth || len < 34u) return false;
    if (eth[12] != 0x08u || eth[13] != 0x00u) return false;
    if ((eth[14] >> 4) != 4u) return false;
    const size_t ihl = size_t(eth[14] & 0x0Fu) * 4u;
    if (ihl < 20u || 14u + ihl > len) return false;
    const size_t ipTotal = len - 14u;
    if (ipTotal > 65535u) return false;

    const uint16_t oldIpLen = uint16_t((uint16_t(eth[16]) << 8) | eth[17]);
    if (fixIp || oldIpLen == 0u || oldIpLen != uint16_t(ipTotal)) {
        eth[16] = uint8_t((ipTotal >> 8) & 0xFFu);
        eth[17] = uint8_t(ipTotal & 0xFFu);
        eth[24] = 0u;
        eth[25] = 0u;
        const uint16_t ipCsum = inetChecksumFinish(inetChecksumAdd(0u, eth + 14u, ihl));
        eth[24] = uint8_t((ipCsum >> 8) & 0xFFu);
        eth[25] = uint8_t(ipCsum & 0xFFu);
    }

    const uint8_t proto = eth[23];
    const size_t l4Off = 14u + ihl;
    const size_t l4Len = len - l4Off;
    if (proto == 6u && fixTcp && l4Len >= 20u) {
        eth[l4Off + 16u] = 0u;
        eth[l4Off + 17u] = 0u;
        uint32_t sum = 0u;
        sum = inetChecksumAdd(sum, eth + 26u, 8u); // srcIp + dstIp
        sum += 6u;                                 // TCP proto
        sum += uint32_t(l4Len);
        sum = inetChecksumAdd(sum, eth + l4Off, l4Len);
        const uint16_t tcpCsum = inetChecksumFinish(sum);
        eth[l4Off + 16u] = uint8_t((tcpCsum >> 8) & 0xFFu);
        eth[l4Off + 17u] = uint8_t(tcpCsum & 0xFFu);
    } else if (proto == 17u && fixUdp && l4Len >= 8u) {
        eth[l4Off + 6u] = 0u;
        eth[l4Off + 7u] = 0u;
        uint32_t sum = 0u;
        sum = inetChecksumAdd(sum, eth + 26u, 8u); // srcIp + dstIp
        sum += 17u;                                // UDP proto
        sum += uint32_t(l4Len);
        sum = inetChecksumAdd(sum, eth + l4Off, l4Len);
        uint16_t udpCsum = inetChecksumFinish(sum);
        if (udpCsum == 0u) udpCsum = 0xFFFFu;
        eth[l4Off + 6u] = uint8_t((udpCsum >> 8) & 0xFFu);
        eth[l4Off + 7u] = uint8_t(udpCsum & 0xFFu);
    }
    return true;
}

// 只写 12 B ThunderboltIP 帧头（供零中间拷贝直写 DMA 缓冲使用）
inline void writeTbIpFrameHdr(uint8_t *dst, uint16_t ethLen, uint16_t frameId,
                              uint16_t idx = 0u, uint32_t count = 1u)
{
    writeLE32(dst + 0u, uint32_t(ethLen));
    writeLE16(dst + 4u, idx);
    writeLE16(dst + 6u, frameId);
    writeLE32(dst + 8u, count);
}

// 打包单帧以太网包到 ThunderboltIP DMA 缓冲（12 B LE 头 + 以太网帧 + 4B 对齐）
inline bool packSingleTbIpFrame(const uint8_t *eth, uint16_t ethLen, uint16_t frameId,
                                uint8_t *outBuf, size_t outMax, uint16_t &outDmaLen)
{
    outDmaLen = 0u;
    if (!eth || !outBuf || ethLen < 14u || ethLen > 4076u) return false;
    const size_t total = kTbIpFrameHdrSize + ethLen;
    const size_t aligned = (total + 3u) & ~size_t(3u);
    if (aligned > outMax || aligned > 4092u) return false;
    writeTbIpFrameHdr(outBuf, ethLen, frameId, 0u, 1u);
    memcpy(outBuf + kTbIpFrameHdrSize, eth, ethLen);
    if (aligned > total) memset(outBuf + total, 0, aligned - total);
    outDmaLen = uint16_t(aligned);
    return true;
}

// 零拷贝解析 ThunderboltIP DMA 缓冲视图
inline bool parseTbIpFrameView(const uint8_t *dmaBuf, uint16_t dmaLen,
                               const uint8_t *&outPayload, uint16_t &outEthLen,
                               uint16_t &outFrameId, uint16_t &outIdx, uint32_t &outCount)
{
    outPayload = nullptr;
    outEthLen = 0u;
    outFrameId = 0u;
    outIdx = 0u;
    outCount = 0u;
    if (!dmaBuf || dmaLen < kTbIpFrameHdrSize) return false;
    const uint32_t fsize = readLE32(dmaBuf + 0u);
    outIdx = readLE16(dmaBuf + 4u);
    outFrameId = readLE16(dmaBuf + 6u);
    outCount = readLE32(dmaBuf + 8u);
    if (fsize == 0u || fsize > 0xFFFFu || kTbIpFrameHdrSize + fsize > dmaLen) return false;
    outPayload = dmaBuf + kTbIpFrameHdrSize;
    outEthLen = uint16_t(fsize);
    return true;
}

// 解包单帧 ThunderboltIP DMA 缓冲
inline bool unpackSingleTbIpFrame(const uint8_t *dmaBuf, uint16_t dmaLen,
                                  uint8_t *outEth, size_t outMax, uint16_t &outEthLen,
                                  uint16_t &outFrameId, uint16_t &outIdx, uint32_t &outCount)
{
    outEthLen = 0u;
    outFrameId = 0u;
    outIdx = 0u;
    outCount = 0u;
    const uint8_t *payload = nullptr;
    uint16_t fsize = 0u;
    if (!outEth || !parseTbIpFrameView(dmaBuf, dmaLen, payload, fsize, outFrameId, outIdx, outCount))
        return false;
    if (fsize > outMax) return false;
    memcpy(outEth, payload, fsize);
    outEthLen = fsize;
    return true;
}

// 编码 USB4 Path Configuration Space (PATH_CS_0 / PATH_CS_1)
// 参考 refs/intel_tbtools/src/data/registers.json:
//   CS0: [6:0]=Output HopID, [16:11]=Output Adapter, [23:17]=Path Credits Allocated, [31]=Valid
//   CS1: [3:0]=Weight, [10:8]=Priority, [24]=IFC, [25]=EFC
// 对齐 Linux tb_dma_init_rx_path/tx_path 规格：TB_DMA_PRIORITY=5, TB_DMA_WEIGHT=1，
// RX Path 指向 HostIF 终端时不置 EFC（egress_fc_enable = TB_PATH_SOURCE | TB_PATH_INTERNAL）。
inline void encodePathCs(uint8_t outHopId, uint8_t outAdp, uint8_t credits,
                         uint32_t &cs0, uint32_t &cs1,
                         bool enableEfc = true, uint8_t priority = 3u)
{
    cs0 = (uint32_t(outHopId & 0x7Fu)) |
          (uint32_t(outAdp & 0x3Fu) << 11) |
          (uint32_t(credits & 0x7Fu) << 17) |
          (1u << 31);
    cs1 = (1u << 0) | (uint32_t(priority & 7u) << 8) |
          (1u << 24) | (enableEfc ? (1u << 25) : 0u);
}

// 依据 ADP_CS_4 (TOTAL_BUFFERS[29:20], NFC_BUFFERS[9:0]) 安全计算 DMA Path Credits
// 参见 refs/intel_tbtools/src/data/registers.json
inline uint8_t computeSafeDmaPathCredits(uint32_t adpCs4, uint8_t reserveCredits, uint8_t maxCredits = 16u)
{
    const uint32_t totalBuf = (adpCs4 >> 20) & 0x3FFu;
    const uint32_t nfcBuf   = adpCs4 & 0x3FFu;
    if (totalBuf == 0u) return (maxCredits < 14u) ? maxCredits : 14u; // Linux TB_DMA_CREDITS 保守默认值（受 maxCredits 夹紧）
    const uint32_t used = nfcBuf + uint32_t(reserveCredits);
    if (totalBuf <= used) return 7u;
    uint32_t avail = totalBuf - used;
    const uint32_t cap = (maxCredits > 127u) ? 127u : uint32_t(maxCredits);
    if (avail > cap) avail = cap;
    if (avail < 7u) avail = 7u;
    return uint8_t(avail);
}

// 配置双向 XDomain 数据通道（HostIF:hostHop <-> Lane:peerTxHop / Lane:laneHop）
// 注意：X1E HostIF (adp=1) 仅 3 条路径（HopID 0=Ring0 控制, 1=Ring1, 2=Ring2），而 Lane (adp=2) 对端链路使用 HopID >= 8。
template <class Ctl>
inline bool setupXDomainDataPaths(Ctl &ctl, uint8_t hostIfAdp, uint8_t laneAdp,
                                  uint8_t hostHop, uint8_t laneHop, uint8_t peerTxHop,
                                  uint32_t &txRbCs0, uint32_t &rxRbCs0,
                                  const char **failStep = nullptr,
                                  uint8_t txCredits = 7u, uint8_t rxCredits = 7u)
{
    txRbCs0 = 0u;
    rxRbCs0 = 0u;
    if (failStep) *failStep = "ok";
    if (!hostIfAdp || !laneAdp || hostHop == 0u || laneHop < 8u || peerTxHop < 8u) {
        if (failStep) *failStep = "bad-arg";
        return false;
    }
    if (txCredits == 0u || txCredits > 127u || rxCredits == 0u || rxCredits > 127u) {
        if (failStep) *failStep = "bad-credits";
        return false;
    }
    uint32_t txCs[2] = {}, rxCs[2] = {};
    // Run 26: 恢复已验证稳态的 IFC=1, EFC=1, Priority=3（Run 24 256M Y->M 稳态 11.40 Gbps 无 1.32G 掉速）
    encodePathCs(peerTxHop, laneAdp, txCredits, txCs[0], txCs[1], true, 3u);
    encodePathCs(hostHop, hostIfAdp, rxCredits, rxCs[0], rxCs[1], true, 3u);
    const uint16_t txOff = uint16_t(hostHop * 2u);
    const uint16_t rxOff = uint16_t(laneHop * 2u);
    if (!ctl.writeConfig(0ULL, Space::Path, hostIfAdp, txOff, txCs, 2u, 200000u)) {
        if (failStep) *failStep = "wTx";
        return false;
    }
    if (!ctl.writeConfig(0ULL, Space::Path, laneAdp, rxOff, rxCs, 2u, 200000u)) {
        if (failStep) *failStep = "wRx";
        return false;
    }
    if (!ctl.readConfig(ConfigRead{0ULL, txOff, 1u, hostIfAdp, 0u, Space::Path}, &txRbCs0, 200000u)) {
        if (failStep) *failStep = "rTx";
        return false;
    }
    if (!ctl.readConfig(ConfigRead{0ULL, rxOff, 1u, laneAdp, 0u, Space::Path}, &rxRbCs0, 200000u)) {
        if (failStep) *failStep = "rRx";
        return false;
    }
    const bool ok = ((txRbCs0 & (1u << 31)) != 0u) && ((rxRbCs0 & (1u << 31)) != 0u);
    if (!ok && failStep) *failStep = "not-valid";
    return ok;
}

// ThunderboltIP 双向会话状态机
struct ThunderboltIpState {
    bool     peerLoggedIn = false;
    bool     localLoggedIn = false;
    uint32_t peerTxHopId = 0u;
    uint32_t peerProtoRev = 0u;
    uint32_t peerUuid[4] = {};
    uint8_t  peerMac[6] = {};
    uint32_t lastCmdId = 0u;
    uint32_t localCmdSeq = 1u;
    uint32_t rxLogin = 0u;
    uint32_t rxLoginResp = 0u;
    uint32_t rxLogout = 0u;
    uint32_t rxLogoutResp = 0u;
    uint32_t rxStatus = 0u;
    uint32_t rxBadCrc = 0u;
    uint32_t txLoginResp = 0u;
    uint32_t txLogoutResp = 0u;
    uint32_t lastStatus = 0u;

    void reset()
    {
        *this = {};
    }

    // 处理收到的 PDF=7 ThunderboltIP 控制帧
    // 返回 true 表示 outPdf/outBuf/outLen 已准备好待发送
    bool handlePacket(uint8_t pdf, const uint8_t *data, uint16_t len,
                      const uint32_t localUuid[4], const uint8_t localMac[6],
                      uint8_t &outPdf, uint8_t outBuf[256], uint16_t &outLen,
                      bool &needEnablePaths)
    {
        outPdf = 0u;
        outLen = 0u;
        needEnablePaths = false;
        if (pdf != 7u || !data || !outBuf || !localUuid || !localMac || len < 72u || (len & 3u) != 0u)
            return false;
        const uint32_t proto[4] = {
            readBE(data + 12u), readBE(data + 16u), readBE(data + 20u), readBE(data + 24u)
        };
        if (!isNetProtoUuid(proto)) return false;
        if (crc32c(data, len - 4u) != readBE(data + len - 4u)) {
            rxBadCrc++;
            return false;
        }
        const uint64_t route = (uint64_t(readBE(data + 0u) & 0x7FFFFFFFu) << 32) | readBE(data + 4u);
        const uint8_t sn = uint8_t((readBE(data + 8u) >> 27) & 3u);
        uint32_t srcUuid[4] = {};
        for (unsigned i = 0; i < 4u; ++i) srcUuid[i] = readBE(data + 28u + i * 4u);
        const uint32_t pktType = readBE(data + 60u);
        const uint32_t cmdId = readBE(data + 64u);
        lastCmdId = cmdId;

        if (pktType == kTbIpLogin && len >= 96u) {
            rxLogin++;
            for (unsigned i = 0; i < 4u; ++i) peerUuid[i] = srcUuid[i];
            peerProtoRev = readBE(data + 68u);
            peerTxHopId = readBE(data + 72u);
            peerLoggedIn = true;
            needEnablePaths = true;
            if (buildTbIpLoginResponse(route, sn, localUuid, peerUuid, cmdId, 0u, localMac, outBuf, outLen)) {
                outPdf = 7u;
                txLoginResp++;
                return true;
            }
            return false;
        }
        if (pktType == kTbIpLoginResp && len >= 104u) {
            rxLoginResp++;
            const uint32_t status = readBE(data + 68u);
            lastStatus = status;
            if (status == 0u) {
                const uint32_t m0 = readBE(data + 72u);
                const uint32_t m1 = readBE(data + 76u);
                peerMac[0] = uint8_t((m0 >> 24) & 0xFFu);
                peerMac[1] = uint8_t((m0 >> 16) & 0xFFu);
                peerMac[2] = uint8_t((m0 >> 8) & 0xFFu);
                peerMac[3] = uint8_t(m0 & 0xFFu);
                peerMac[4] = uint8_t((m1 >> 24) & 0xFFu);
                peerMac[5] = uint8_t((m1 >> 16) & 0xFFu);
                localLoggedIn = true;
            }
            return false;
        }
        if (pktType == kTbIpLogout) {
            rxLogout++;
            peerLoggedIn = false;
            if (buildTbIpLogoutResponse(route, sn, localUuid, srcUuid, cmdId, 0u, outBuf, outLen)) {
                outPdf = 7u;
                txLogoutResp++;
                return true;
            }
            return false;
        }
        if (pktType == kTbIpLogoutResp) {
            rxLogoutResp++;
            localLoggedIn = false;
            return false;
        }
        if (pktType == kTbIpStatus) {
            rxStatus++;
            if (len >= 72u) lastStatus = readBE(data + 68u);
            return false;
        }
        return false;
    }
};

} // namespace x1e_usb4
