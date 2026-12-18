// SPDX-License-Identifier: MIT
#pragma once
#import <IOSurface/IOSurface.h>
#include <cstddef>
#include <atomic>
#include <unistd.h>
#include <cstdint>
#include <cstring>

// Protocol for one already-qualified X1E producer and a read-only consumer.
// A receipt identifies completed content, never grants initial write permission.
// Both ends independently check role, chip, plane 0 offset, descriptor and usage.
// Never interpret this marker as permission to import GPU-compressed data.
namespace photos_receipt {
constexpr uint64_t maxBytes = 128ull << 20;
inline bool fitsShadow(uint64_t width, uint64_t height) {
    if (!width || !height || width > 16384 || height > 16384)
        return false;
    const uint64_t stride = (width * 8 + 63) & ~uint64_t(63);
    return height <= maxBytes / stride;
}
// One budget per command buffer, including earlier staging allocations retained
// by the same command buffer. No charge on allocation failure.
struct StagingBudget {
    std::atomic<uint64_t> bytes{0};
    bool reserve(uint64_t length) {
        auto used = bytes.load();
        do {
            if (!length || length > maxBytes - used)
                return false;
        } while (!bytes.compare_exchange_weak(used, used + length));
        return true;
    }
    void cancel(uint64_t length) { bytes.fetch_sub(length); }
};
inline CFStringRef key() {
    return CFSTR("org.x1e.photos.xr-store-v2");
}
struct Record {
    uint64_t magic, generation;
    uint32_t id, format, width, height, stride, seed;
};
static_assert(sizeof(Record) == 40);
constexpr uint64_t magic = 0x5852365733520002ULL;
// Retain the v2 key and exact 554 receipt for compatibility. Additional
// formats share this one slot (mutually exclusive) and cannot be relabelled
// by changing just Record::format. This is a consistency check, not a MAC.
constexpr bool known(uint64_t f) {
    return f >= 552 && f <= 555;
}
constexpr uint64_t tag(uint64_t f) {
    return f == 554 ? magic : known(f) ? 0x5852374d544c0000ULL | f : 0ULL;
}
inline bool geometry(IOSurfaceRef s, size_t pitch, uint64_t f) {
    if (!s || !known(f) || IOSurfaceGetPlaneCount(s) != 1)
        return false;
    const size_t b = f < 554 ? 8u : 4u;
    if (IOSurfaceGetPixelFormat(s) != (b == 8u ? 0x26773461u : 0x26773372u))
        return false;
    const size_t w = IOSurfaceGetWidth(s), h = IOSurfaceGetHeight(s);
    if (!fitsShadow(w, h) || pitch != ((w + 15u) & ~size_t(15u)) * b || IOSurfaceGetWidthOfPlane(s, 0) != w ||
        IOSurfaceGetHeightOfPlane(s, 0) != h || IOSurfaceGetElementWidthOfPlane(s, 0) != 16 ||
        IOSurfaceGetElementHeightOfPlane(s, 0) != 16 ||
        IOSurfaceGetBytesPerElementOfPlane(s, 0) != 256u * b ||
        IOSurfaceGetBytesPerRowOfPlane(s, 0) != pitch * 16u)
        return false;
    return IOSurfaceGetID(s) != 0 && ((h + 15u) / 16u) <= IOSurfaceGetAllocSize(s) / (pitch * 16u);
}
inline bool get(IOSurfaceRef s, Record &r, bool *present = nullptr) {
    if (present)
        *present = false;
    if (!s)
        return false;
    CFTypeRef v = IOSurfaceCopyValue(s, key());
    if (!v)
        return false;
    if (present)
        *present = true;
    bool ok = CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == sizeof(r);
    if (ok)
        std::memcpy(&r, CFDataGetBytePtr((CFDataRef)v), sizeof(r));
    CFRelease(v);
    return ok && known(r.format) && r.magic == tag(r.format) && r.generation && r.id == IOSurfaceGetID(s) &&
           r.width == IOSurfaceGetWidth(s) && r.height == IOSurfaceGetHeight(s);
}
inline bool accept(IOSurfaceRef s, size_t pitch, uint64_t expected, uint32_t &seed, uint64_t &generation) {
    seed = 0;
    generation = 0;
    if (!geometry(s, pitch, expected))
        return false;
    const uint32_t observed = IOSurfaceGetSeed(s);
    Record r{};
    if (!get(s, r) || r.format != expected || r.stride != pitch || r.seed != observed ||
        IOSurfaceGetSeed(s) != observed)
        return false;
    seed = r.seed;
    generation = r.generation;
    return true;
}
// Only the producer, serialized under its own write reservation, can revoke.
// A previously advanced seed invalidates reads even before explicit revocation.
inline bool revoke(IOSurfaceRef s) {
    if (!s || (IOSurfaceGetPixelFormat(s) != 0x26773372u && IOSurfaceGetPixelFormat(s) != 0x26773461u))
        return false;
    IOSurfaceRemoveValue(s, key());
    CFTypeRef v = IOSurfaceCopyValue(s, key());
    if (v) {
        CFRelease(v);
        return false;
    }
    return true;
}
inline bool publish(IOSurfaceRef s, size_t pitch, uint64_t expected, uint32_t seedAfter,
                    uint64_t generation) {
    if (!generation || !geometry(s, pitch, expected) || IOSurfaceGetSeed(s) != seedAfter)
        return false;
    Record r{tag(expected),
             generation,
             IOSurfaceGetID(s),
             uint32_t(expected),
             (uint32_t)IOSurfaceGetWidth(s),
             (uint32_t)IOSurfaceGetHeight(s),
             (uint32_t)pitch,
             seedAfter};
    CFDataRef value = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(&r), sizeof(r));
    if (!value)
        return false;
    IOSurfaceSetValue(s, key(), value);
    CFRelease(value);
    uint32_t seen = 0;
    uint64_t gen = 0;
    if (accept(s, pitch, expected, seen, gen) && seen == seedAfter && gen == generation)
        return true;
    (void)revoke(s);
    return false;
}

// Linear surfaces are distinct from the one-plane packed carrier. Require a
// separate key and full metadata; neither format nor seed alone proves freshness.
inline CFStringRef linearKey() {
    return CFSTR("org.x1e.photos.linear-store-v2");
}
constexpr uint64_t linearMagic = 0x584c494e00000000ULL;
inline bool linearGeometry(IOSurfaceRef s, size_t pitch, uint64_t f) {
    if (!s || !known(f) || IOSurfaceGetPlaneCount(s) || !IOSurfaceGetID(s))
        return false;
    const size_t bytes = f < 554 ? 8 : 4;
    const size_t w = IOSurfaceGetWidth(s), h = IOSurfaceGetHeight(s);
    return fitsShadow(w, h) && IOSurfaceGetPixelFormat(s) == (bytes == 8 ? 0x77343061u : 0x77333072u) &&
           IOSurfaceGetBytesPerElement(s) == bytes && pitch == IOSurfaceGetBytesPerRow(s) &&
           pitch >= w * bytes && pitch <= UINT32_MAX && h <= IOSurfaceGetAllocSize(s) / pitch;
}
inline bool acceptLinear(IOSurfaceRef s, size_t pitch, uint64_t f, uint32_t &seed, uint64_t &generation) {
    seed = 0;
    generation = 0;
    if (!linearGeometry(s, pitch, f))
        return false;
    const uint32_t observed = IOSurfaceGetSeed(s);
    CFTypeRef value = IOSurfaceCopyValue(s, linearKey());
    if (!value)
        return false;
    Record r{};
    if (CFGetTypeID(value) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)value) == sizeof(r))
        std::memcpy(&r, CFDataGetBytePtr((CFDataRef)value), sizeof(r));
    CFRelease(value);
    if (!r.generation || r.magic != (linearMagic | f) || r.id != IOSurfaceGetID(s) || r.format != f ||
        r.width != IOSurfaceGetWidth(s) || r.height != IOSurfaceGetHeight(s) || r.stride != pitch ||
        r.seed != observed || IOSurfaceGetSeed(s) != observed)
        return false;
    seed = r.seed;
    generation = r.generation;
    return true;
}
inline bool publishLinear(IOSurfaceRef s, size_t pitch, uint64_t f, uint32_t seed) {
    if (!linearGeometry(s, pitch, f) || IOSurfaceGetSeed(s) != seed)
        return false;
    static std::atomic<uint32_t> next{0};
    const uint64_t generation = (uint64_t(uint32_t(getpid())) << 32) | (1u + next.fetch_add(1));
    Record r{linearMagic | f,
             generation,
             IOSurfaceGetID(s),
             uint32_t(f),
             uint32_t(IOSurfaceGetWidth(s)),
             uint32_t(IOSurfaceGetHeight(s)),
             uint32_t(pitch),
             seed};
    CFDataRef value = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(&r), sizeof(r));
    if (!value)
        return false;
    IOSurfaceSetValue(s, linearKey(), value);
    CFRelease(value);
    uint32_t seen;
    uint64_t g;
    return acceptLinear(s, pitch, f, seen, g) && g == generation && seen == seed;
}
inline bool verifyRead(IOSurfaceRef s, size_t pitch, uint64_t f, uint32_t &seed, uint64_t &generation) {
    if (!s)
        return false;
    return IOSurfaceGetPlaneCount(s) == 0 ? acceptLinear(s, pitch, f, seed, generation)
                                          : accept(s, pitch, f, seed, generation);
}
} // namespace photos_receipt
