// SPDX-License-Identifier: MIT
// Portions derived from UniXNU/Adreno740 NativeAdrenoHandleIndex.h (MIT License).
// Clean-room fixed-capacity open-addressed hash table for O(1) ClientBo handle lookup
// with backward-shift deletion (no tombstones).
#pragma once
#include <stdint.h>
#include <string.h>

class X1EHandleIndex final {
public:
    static constexpr uint32_t kCapacity = 16384u;  // 2x kMaxClientBos, load <= 0.5
    static constexpr uint32_t kMask = kCapacity - 1u;
    static constexpr uint32_t kEmptySlot = 0xFFFFFFFFu;

    struct Bucket {
        uint64_t handle;
        uint32_t slot;
    };

    void clear() {
        for (uint32_t i = 0; i < kCapacity; i++) {
            buckets_[i].handle = 0;
            buckets_[i].slot = kEmptySlot;
        }
    }

    static uint32_t hashHandle(uint64_t h) {
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        return static_cast<uint32_t>(h) & kMask;
    }

    bool insert(uint64_t handle, uint32_t slot) {
        if (!handle || slot == kEmptySlot)
            return false;
        uint32_t idx = hashHandle(handle);
        for (uint32_t step = 0; step < kCapacity; step++) {
            Bucket &b = buckets_[idx];
            if (b.handle == 0) {
                b.handle = handle;
                b.slot = slot;
                return true;
            }
            if (b.handle == handle) {
                b.slot = slot;
                return true;
            }
            idx = (idx + 1u) & kMask;
        }
        return false;
    }

    uint32_t find(uint64_t handle) const {
        if (!handle)
            return kEmptySlot;
        uint32_t idx = hashHandle(handle);
        for (uint32_t step = 0; step < kCapacity; step++) {
            const Bucket &b = buckets_[idx];
            if (b.handle == 0)
                return kEmptySlot;
            if (b.handle == handle)
                return b.slot;
            idx = (idx + 1u) & kMask;
        }
        return kEmptySlot;
    }

    bool remove(uint64_t handle) {
        if (!handle)
            return false;
        uint32_t pos = hashHandle(handle);
        uint32_t found = kEmptySlot;
        for (uint32_t step = 0; step < kCapacity; step++) {
            if (buckets_[pos].handle == 0)
                return false;
            if (buckets_[pos].handle == handle) {
                found = pos;
                break;
            }
            pos = (pos + 1u) & kMask;
        }
        if (found == kEmptySlot)
            return false;

        uint32_t hole = found;
        uint32_t cur = (hole + 1u) & kMask;
        while (buckets_[cur].handle != 0) {
            const uint32_t home = hashHandle(buckets_[cur].handle);
            // Move cur back to hole if hole lies cyclically in [home, cur).
            const bool shouldMove = (hole <= cur)
                ? (home <= hole || home > cur)
                : (home <= hole && home > cur);
            if (shouldMove) {
                buckets_[hole] = buckets_[cur];
                hole = cur;
            }
            cur = (cur + 1u) & kMask;
        }
        buckets_[hole].handle = 0;
        buckets_[hole].slot = kEmptySlot;
        return true;
    }

private:
    Bucket buckets_[kCapacity] = {};
};
