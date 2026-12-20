// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

namespace x1e_tg {
constexpr uint32_t slots = 31;
constexpr uint32_t limit = 32768;
constexpr uint32_t stride = 4096;

struct Layout {
    uint32_t mask;
    uint32_t bytes[slots];
};
struct Key {
    Layout layout;
    uint32_t dims[3], globalMask;
};
static_assert(sizeof(Key) == (slots + 5) * sizeof(uint32_t), "cache key must not contain padding");

enum class Plan { Original, Exact, Invalid };

// Inspect only active slots. Encoder lengths have already been rounded to 16 B.
inline Plan plan(const uint32_t *indices, uint32_t count, const uint64_t *lengths,
                 uint32_t shared, Layout &out, uint32_t &sum) {
    out = {};
    sum = 0;
    if (count < 2) return Plan::Original;
    if (!indices || !lengths || count > slots) return Plan::Invalid;
    bool exact = false;
    for (uint32_t i = 0; i < count; ++i) {
        const auto index = indices[i];
        if (index >= slots || (out.mask & (1u << index))) return Plan::Invalid;
        const uint64_t bytes = lengths[index];
        if ((bytes & 15u) || bytes > limit - sum) return Plan::Invalid;
        out.mask |= 1u << index;
        out.bytes[index] = static_cast<uint32_t>(bytes);
        sum += out.bytes[index];
        if (i + 1 < count ? bytes > stride : shared + bytes > limit) exact = true;
    }
    return exact ? Plan::Exact : Plan::Original;
}

// Patch NIR constants in declaration order. Lookup uses Metal argument indices,
// including sparse indices and function-constant specializations.
inline bool pack(const Layout &layout, uint64_t alignedStatic, const uint32_t *indices,
                 uint32_t count, uint32_t *offsets, uint32_t &total) {
    if (!indices || !offsets || count < 2 || count > slots ||
        alignedStatic > limit || (alignedStatic & 15u)) return false;
    uint32_t remaining = layout.mask;
    uint32_t cursor = static_cast<uint32_t>(alignedStatic);
    for (uint32_t i = 0; i < count; ++i) {
        const auto index = indices[i];
        if (index >= slots || !(remaining & (1u << index))) return false;
        remaining &= ~(1u << index);
        const uint32_t bytes = layout.bytes[index];
        if ((bytes & 15u) || bytes > limit - cursor) return false;
        offsets[i] = cursor;
        cursor += bytes;
    }
    if (remaining) return false;
    total = cursor;
    return true;
}

// The generated Metal frontend calls nm_air_compile synchronously. A single
// definition in that frontend owns the TLS slot shared with the AIR object.
// Only the layout participates in cache identity. Never persist the request.
struct Request {
    Layout layout;
    bool applied;
};
Request *&current();
struct Scope {
    Request *saved;
    explicit Scope(Request &request) : saved(current()) { current() = &request; }
    ~Scope() { current() = saved; }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
};
} // namespace x1e_tg
