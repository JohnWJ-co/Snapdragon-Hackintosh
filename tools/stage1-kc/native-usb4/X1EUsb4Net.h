/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Net.h: 独立 USB4 / 雷电 4 网桥以太网控制器（IOEthernetController）。
 * 参考 tools/stage1-kc/native-display/X1EEthernet.cpp 的 26C60 IONetworkingFamily ABI。
 *
 * 设计约束：
 *   - 绝不设置 kIOBuiltin，绝不设置 IOClassNameOverride = "IO80211Controller"，不干扰 en0 Wi-Fi。
 *   - 所有大缓冲（TX 线性化缓冲）均作为类成员，不放内核栈。
 *   - deliverRxBatch() 务必在释放 ringLock 之后调用，防止网络栈同步回包引发自死锁。
 */
#pragma once

#include <IOKit/IOCommandGate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <net/ethernet.h>
#include <net/kpi_interface.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == 0x118, "IOEthernetController size must match 26C60 collection");

class X1EUsb4Net : public IOEthernetController {
    OSDeclareDefaultStructors(X1EUsb4Net)

public:
    using TxFn = bool (*)(void *ctx, const uint8_t *eth, uint16_t len);
    using TxMbufFn = bool (*)(void *ctx, mbuf_t packet, uint32_t len, uint32_t csumReq, uint32_t tsoFlags);
    static constexpr UInt64 kLinkSpeed10G = 10ULL * 1000ULL * 1000ULL * 1000ULL;
    static constexpr UInt64 kLinkSpeed40G = 40ULL * 1000ULL * 1000ULL * 1000ULL;
    static constexpr size_t kMaxEthFrame  = 4076u;
    static constexpr size_t kMaxTxFrame   = 65535u;
    static constexpr size_t kMaxRxFrame   = 65536u;

private:
    IOEthernetInterface *fInterface = nullptr;
    IONetworkMedium *fMedium = nullptr;
    IOEthernetAddress fAddress = {{ 0x02, 0x5C, 0x60, 0x00, 0x00, 0x01 }};
    IOLock *fTxLock = nullptr;
    uint8_t fTxCopy[4096] = {};
    TxFn fTxFn = nullptr;
    TxMbufFn fTxMbufFn = nullptr;
    void *fTxCtx = nullptr;
    volatile UInt32 fLinkSpeedGbps = 10u;
    volatile bool fLinkUp = false;
    volatile bool fEnabled = false;
    char fIfName[16] = "-";
    uint32_t fTxOk = 0u;
    uint32_t fTxDrop = 0u;
    uint32_t fRxOk = 0u;
    uint32_t fRxNoBuf = 0u;
    uint32_t fRxCsumTagged = 0u;

    void refreshIfName() const
    {
        if (!fInterface) return;
        ifnet_t ifp = fInterface->getIfnet();
        if (ifp && ifnet_name(ifp)) {
            snprintf(const_cast<char *>(fIfName), sizeof(fIfName), "%s%u", ifnet_name(ifp), ifnet_unit(ifp));
        }
    }

    static IOReturn gatedLink(OSObject *owner, void *up, void *, void *, void *)
    {
        auto *self = static_cast<X1EUsb4Net *>(owner);
        self->refreshIfName();
        const bool on = (up != nullptr);
        self->fLinkUp = on;
        self->setLinkStatus(kIONetworkLinkValid | (on ? kIONetworkLinkActive : 0),
                            self->fMedium, on ? UInt64(self->fLinkSpeedGbps) * 1000ULL * 1000ULL * 1000ULL : 0);
        IOLog("[x1e-usb4-net] %s link %s speed=%uG (tx=%u/%u rx=%u nobuf=%u)\n",
              self->fIfName, on ? "up" : "down", unsigned(self->fLinkSpeedGbps),
              self->fTxOk, self->fTxDrop, self->fRxOk, self->fRxNoBuf);
        return kIOReturnSuccess;
    }

    static IOReturn gatedSpeed(OSObject *owner, void *gbpsPtr, void *, void *, void *)
    {
        auto *self = static_cast<X1EUsb4Net *>(owner);
        const UInt32 gbps = UInt32(reinterpret_cast<uintptr_t>(gbpsPtr));
        if (gbps == 0u || gbps == self->fLinkSpeedGbps) return kIOReturnSuccess;
        self->fLinkSpeedGbps = gbps;
        if (self->fLinkUp) {
            self->setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive,
                                self->fMedium, UInt64(gbps) * 1000ULL * 1000ULL * 1000ULL);
        }
        return kIOReturnSuccess;
    }

public:
    void configure(const uint8_t mac[6], TxFn txFn, void *txCtx)
    {
        if (mac) memcpy(fAddress.bytes, mac, 6);
        fTxFn = txFn;
        fTxCtx = txCtx;
    }

    void configureMbufTx(TxMbufFn fn, void *ctx)
    {
        fTxMbufFn = fn;
        if (ctx) fTxCtx = ctx;
    }

    bool start(IOService *provider) override
    {
        if (!fTxLock) fTxLock = IOLockAlloc();
        if (!fTxLock) return false;
        if (!IOEthernetController::start(provider)) return false;

        OSDictionary *media = OSDictionary::withCapacity(1);
        IONetworkMedium *medium = IONetworkMedium::medium(
            IOMediumType(kIOMediumEthernetAuto) | IOMediumType(kIOMediumOptionFullDuplex), kLinkSpeed40G);
        if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
            OSSafeReleaseNULL(media);
            OSSafeReleaseNULL(medium);
            IOLog("[x1e-usb4-net] cannot publish Ethernet medium\n");
            return false;
        }
        media->release();
        setSelectedMedium(medium);
        setLinkStatus(kIONetworkLinkValid, medium, 0);
        fMedium = medium;

        if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
            IOLog("[x1e-usb4-net] cannot attach IOEthernetInterface\n");
            return false;
        }
        // 不设 kIOBuiltin、不设 IOClassNameOverride="IO80211Controller"
        setProperty("IOModel", "Qualcomm X1E80100 USB4 Thunderbolt Bridge");
        fInterface->setProperty("IOModel", "Qualcomm X1E80100 USB4 Thunderbolt Bridge");
        fInterface->setProperty(kIOMACAddress, fAddress.bytes, kIOEthernetAddressSize);
        fInterface->registerService(kIOServiceSynchronous);

        refreshIfName();
        if (fIfName[0] != '-')
            fInterface->setProperty("IOInterfaceName", fIfName);
        if (ifnet_t ifp = fInterface->getIfnet()) {
            const errno_t tsoErr = ifnet_set_tso_mtu(ifp, AF_INET, 65520u);
            IOLog("[x1e-usb4-net] %s ifnet_set_tso_mtu(AF_INET, 65520) err=%d\n", fIfName, tsoErr);
        }
        IOLog("[x1e-usb4-net] %s published MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
              fIfName, fAddress.bytes[0], fAddress.bytes[1], fAddress.bytes[2],
              fAddress.bytes[3], fAddress.bytes[4], fAddress.bytes[5]);
        return true;
    }

    void stop(IOService *provider) override
    {
        fLinkUp = false;
        fTxFn = nullptr;
        fTxMbufFn = nullptr;
        fTxCtx = nullptr;
        if (fInterface) {
            detachInterface(fInterface);
            OSSafeReleaseNULL(fInterface);
        }
        OSSafeReleaseNULL(fMedium);
        if (fTxLock) {
            IOLockFree(fTxLock);
            fTxLock = nullptr;
        }
        IOEthernetController::stop(provider);
    }

    IOReturn getHardwareAddress(IOEthernetAddress *address) override
    {
        if (!address) return kIOReturnBadArgument;
        *address = fAddress;
        return kIOReturnSuccess;
    }

    // TSO 包上限：16 片 x 1514 B 以太网负载 - 14 B 以太网头（见 X1EUsb4NhiDataRing.h kRing1TxFragPayload）
    static constexpr uint32_t kTsoMtu = 16u * 1514u - 14u; // 24210

    IOReturn enable(IONetworkInterface * /*interface*/) override
    {
        fEnabled = true;
        // XNU kpi_interface.c：须在 if_hwassist 含 IFNET_TSO_IPV4 后设置才生效（start() 中调用返回 EINVAL）
        if (fInterface) {
            if (ifnet_t ifp = fInterface->getIfnet()) {
                const errno_t tsoErr = ifnet_set_tso_mtu(ifp, AF_INET, kTsoMtu);
                uint32_t rb = 0u;
                const errno_t gErr = ifnet_get_tso_mtu(ifp, AF_INET, &rb);
                IOLog("[x1e-usb4-net] %s [enable] ifnet_set_tso_mtu(AF_INET, %u) err=%d rb=%u(gerr=%d)\n",
                      fIfName, kTsoMtu, tsoErr, rb, gErr);
            }
        }
        const bool up = fLinkUp;
        setLinkStatus(kIONetworkLinkValid | (up ? kIONetworkLinkActive : 0),
                      fMedium, up ? UInt64(fLinkSpeedGbps) * 1000ULL * 1000ULL * 1000ULL : 0);
        return kIOReturnSuccess;
    }

    IOReturn disable(IONetworkInterface * /*interface*/) override
    {
        fEnabled = false;
        setLinkStatus(kIONetworkLinkValid, fMedium, 0);
        return kIOReturnSuccess;
    }

    UInt32 getFeatures() const override
    {
        return kIONetworkFeatureNoBSDWait | kIONetworkFeatureTSOIPv4 | kIONetworkFeatureMultiPages;
    }

    IOReturn getMaxPacketSize(UInt32 *maxSize) const override
    {
        if (!maxSize) return kIOReturnBadArgument;
        *maxSize = static_cast<UInt32>(kMaxRxFrame);
        return kIOReturnSuccess;
    }

    IOReturn getChecksumSupport(UInt32 *checksumMask, UInt32 checksumFamily, bool /*isOutput*/) override
    {
        if (!checksumMask) return kIOReturnBadArgument;
        if (checksumFamily == kChecksumFamilyTCPIP) {
            *checksumMask = kChecksumIP | kChecksumTCP | kChecksumUDP;
            return kIOReturnSuccess;
        }
        *checksumMask = 0;
        return kIOReturnUnsupported;
    }
    IOReturn setPromiscuousMode(bool /*active*/) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool /*active*/) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress * /*addresses*/, UInt32 /*count*/) override { return kIOReturnSuccess; }

    UInt32 outputPacket(mbuf_t packet, void * /*param*/) override
    {
        if (!packet) return kIOReturnOutputSuccess;
        const size_t len = mbuf_pkthdr_len(packet);
        ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
        bool sent = false;
        if (fLinkUp && fTxMbufFn && len >= ETHER_HDR_LEN && len <= kMaxTxFrame) {
            mbuf_csum_request_flags_t csumReq = 0;
            u_int32_t csumVal = 0;
            mbuf_tso_request_flags_t tsoFlags = 0;
            u_int32_t tsoMss = 0;
            (void)mbuf_get_csum_requested(packet, &csumReq, &csumVal);
            (void)mbuf_get_tso_requested(packet, &tsoFlags, &tsoMss);
            sent = fTxMbufFn(fTxCtx, packet, uint32_t(len), uint32_t(csumReq), uint32_t(tsoFlags));
        } else if (fLinkUp && fTxFn && fTxLock && len >= ETHER_HDR_LEN && len <= kMaxEthFrame) {
            IOLockLock(fTxLock);
            const errno_t ce = mbuf_copydata(packet, 0, len, fTxCopy);
            if (ce == 0) sent = fTxFn(fTxCtx, fTxCopy, uint16_t(len));
            IOLockUnlock(fTxLock);
        }
        if (sent) {
            fTxOk++;
            if (ifp) ifnet_stat_increment_out(ifp, 1, 0, 0);
        } else {
            fTxDrop++;
            if (ifp) ifnet_stat_increment_out(ifp, 0, 0, 1);
        }
        freePacket(packet);
        return kIOReturnOutputSuccess;
    }

    bool enqueueSingleRx(const uint8_t *frame, uint32_t len, uint32_t &okPkts, uint32_t &okBytes, uint32_t &errPkts)
    {
        if (!frame || len < ETHER_HDR_LEN || len > kMaxRxFrame) {
            errPkts++;
            return false;
        }
        static constexpr size_t kAlign = 2u;
        mbuf_t m = allocatePacket(UInt32(len + kAlign));
        if (!m) {
            fRxNoBuf++;
            errPkts++;
            return false;
        }
        size_t done = 0u;
        bool first = true;
        for (mbuf_t n = m; n && done < len; n = mbuf_next(n)) {
            const size_t lead = mbuf_leadingspace(n);
            size_t room = mbuf_maxlen(n) - lead;
            if (first) {
                if (room < kAlign + ETHER_HDR_LEN) break;
                mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + lead + kAlign, 0);
                room -= kAlign;
            }
            const size_t take = ((len - done) < room) ? (len - done) : room;
            memcpy(mbuf_data(n), frame + done, take);
            mbuf_setlen(n, take);
            done += take;
            first = false;
        }
        if (done != len) {
            freePacket(m);
            fRxNoBuf++;
            errPkts++;
            return false;
        }
        mbuf_pkthdr_setlen(m, len);
        // NHI Ring 1 Frame Mode 已由硬件完成 CRC-32 校验（坏帧在 X1EUsb4NhiDataRing 丢弃），且重组完整性已校验；
        // 仅对标准非分片 IPv4 包标记 L3/L4 校验和已通过，消除 XNU 协议栈对 58 KiB 大帧的逐字节软件重算。
        if (len >= 34u && frame[12] == 0x08u && frame[13] == 0x00u && (frame[14] >> 4) == 4u) {
            const size_t ihl = size_t(frame[14] & 0x0Fu) * 4u;
            const uint16_t ipTot = uint16_t((uint16_t(frame[16]) << 8) | frame[17]);
            const bool isFrag = ((frame[20] & 0x3Fu) != 0u) || (frame[21] != 0u);
            if (ihl >= 20u && ipTot >= ihl && (14u + size_t(ipTot)) <= len) {
                UInt32 csumMask = kChecksumIP;
                if (!isFrag) {
                    const uint8_t proto = frame[23];
                    if (proto == 6u && (size_t(ipTot) >= ihl + 20u))
                        csumMask |= kChecksumTCP;
                    else if (proto == 17u && (size_t(ipTot) >= ihl + 8u))
                        csumMask |= kChecksumUDP;
                }
                if (setChecksumResult(m, kChecksumFamilyTCPIP, csumMask, csumMask))
                    fRxCsumTagged++;
            }
        }
        fInterface->inputPacket(m, UInt32(len), IONetworkInterface::kInputOptionQueuePacket);
        okPkts++;
        okBytes += len;
        return true;
    }

    // 务必在调用方释放 ringLock 后再调用此函数！
    void deliverRxBatch(const uint8_t (*frames)[4096], const uint16_t *lens, unsigned count)
    {
        if (!fInterface || !frames || !lens || count == 0u) return;
        uint32_t okPkts = 0u, okBytes = 0u, errPkts = 0u;
        for (unsigned i = 0u; i < count; ++i)
            enqueueSingleRx(frames[i], lens[i], okPkts, okBytes, errPkts);
        if (okPkts > 0u) {
            fInterface->flushInputQueue();
            fRxOk += okPkts;
        }
        if (ifnet_t ifp = fInterface->getIfnet()) {
            if (okPkts || errPkts) ifnet_stat_increment_in(ifp, okPkts, okBytes, errPkts);
        }
    }

    // 务必在调用方释放 ringLock 后再调用此函数（零拷贝批量提交多帧 64 KiB 重组大帧）！
    void deliverRxFramePtrBatch(const uint8_t *const *frames, const uint32_t *lens, unsigned count)
    {
        if (!fInterface || !frames || !lens || count == 0u) return;
        uint32_t okPkts = 0u, okBytes = 0u, errPkts = 0u;
        for (unsigned i = 0u; i < count; ++i)
            enqueueSingleRx(frames[i], lens[i], okPkts, okBytes, errPkts);
        if (okPkts > 0u) {
            fInterface->flushInputQueue();
            fRxOk += okPkts;
        }
        if (ifnet_t ifp = fInterface->getIfnet()) {
            if (okPkts || errPkts) ifnet_stat_increment_in(ifp, okPkts, okBytes, errPkts);
        }
    }

    // 务必在调用方释放 ringLock 后再调用此函数（支持最大 64 KiB 重组大帧）！
    void deliverRxFrame(const uint8_t *frame, uint32_t len)
    {
        deliverRxFramePtrBatch(&frame, &len, 1u);
    }

    void setLinkSpeedGbps(uint32_t gbps)
    {
        if (getCommandGate())
            getCommandGate()->runAction(gatedSpeed, reinterpret_cast<void *>(uintptr_t(gbps)));
        else
            fLinkSpeedGbps = gbps;
    }

    void setLinkUp(bool up)
    {
        if (getCommandGate())
            getCommandGate()->runAction(gatedLink, up ? reinterpret_cast<void *>(1) : nullptr);
        else
            fLinkUp = up;
    }

    void interfaceName(char *out, size_t cap) const
    {
        if (!out || cap == 0u) return;
        refreshIfName();
        snprintf(out, cap, "%s", fIfName);
    }

    bool isLinkUp() const { return fLinkUp; }
    uint32_t txOk() const { return fTxOk; }
    uint32_t txDrop() const { return fTxDrop; }
    uint32_t rxOk() const { return fRxOk; }
    uint32_t rxCsumTagged() const { return fRxCsumTagged; }
};

OSDefineMetaClassAndStructors(X1EUsb4Net, IOEthernetController)
