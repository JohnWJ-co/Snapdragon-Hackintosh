/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 只处理 Ring 0 快照，绝不直接解引用 DMA 地址。字段见 R0 protocol.md。
#pragma once
#include "X1EUsb4Ctl.h"

namespace x1e_usb4 {

struct alignas(4) ControlDescriptor {
    uint8_t bytes[16] = {};

    bool prepare(uint64_t iova, bool transmit)
    {
        *this = {};
        // 每个控制帧占用一个完整的 256 B 槽。IOVA 归属和映射由调用方保证。
        if (!iova || (iova & 255u)) return false;
        for (unsigned i = 0; i < 8; ++i) bytes[i] = uint8_t(iova >> (8*i));
        bytes[10] = 0xc0;
        if (transmit) {
            bytes[8] = 16;
            bytes[9] = 0x10;
            bytes[10] |= 1;
        }
        return true;
    }
    unsigned length() const { return bytes[8] | ((bytes[9] & 15u) << 8); }
    unsigned pdf() const { return bytes[9] >> 4; }
};
static_assert(sizeof(ControlDescriptor) == 16, "Ring 0 descriptor size");

enum class ReadResult { Waiting, Complete, Unrelated, Rejected, NeedsDrain };

// 串行读事务。超时后由设备层先停止 DMA 并排空旧队列，不能直接重发。
class ControlReader {
    ConfigRead request_{};
    uint64_t deadline_ = 0;
    bool drain_ = false;
    uint8_t sequence_ = 0;
public:
    void disconnect() { drain_ = true; deadline_ = 0; }
    void drained() { deadline_ = 0; drain_ = false; }
    bool begin(ConfigRead read, uint64_t now, uint64_t timeout, uint8_t (&frame)[16])
    {
        if (drain_ || deadline_ || !timeout || now + timeout < now) return false;
        read.sequence = sequence_;
        if (!read.encode(frame)) return false;
        request_ = read;
        sequence_ = (sequence_ + 1) & 3;
        deadline_ = now + timeout;
        return true;
    }
    ReadResult consume(uint64_t now, const ControlDescriptor &rx, const uint8_t *bytes,
                       size_t available, uint32_t *out, size_t capacity, uint8_t &ingress)
    {
        if (drain_) return ReadResult::NeedsDrain;
        if (!deadline_) return ReadResult::Unrelated;
        if (now >= deadline_) {
            disconnect();
            return ReadResult::NeedsDrain;
        }
        const unsigned status = rx.bytes[10];
        if (!(status & 0x20)) return ReadResult::Waiting;
        if ((status & 0x50) || rx.bytes[11] || rx.length() > 256 || rx.length() > available || !bytes)
            return ReadResult::Rejected;
        if (rx.pdf() != 1) return ReadResult::Unrelated;
        if (!request_.decode(1, bytes, rx.length(), out, capacity, ingress)) return ReadResult::Rejected;
        deadline_ = 0;
        return ReadResult::Complete;
    }
};

} // namespace x1e_usb4
