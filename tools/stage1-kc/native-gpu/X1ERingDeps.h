// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>
// Include after IOLib.h (the host fixture provides allocation doubles).
// A manifest describes 4 KiB pages, not an IOSurface name or a byte rectangle.
namespace x1e_raw {
struct Run {
    uint64_t page;
    uint32_t logical, count;
};
struct Map {
    uint32_t refs, count;
    Map *garbage;
    Run *runs;
    uint64_t maxPage;
    uint64_t pageMask; // Bit (physical page mod 64). A collision proves nothing.
    bool injective;    // Distinct logical pages never alias in this map.
    uint32_t *reserved;
    bool fallback() const { return reserved != nullptr; }
    static void down(Run *v, uint32_t n, uint32_t k)
    {
        while (k < n / 2u) {
            uint32_t i = 2u * k + 1u;
            if (i + 1u < n && v[i].page < v[i + 1u].page) ++i;
            if (v[k].page >= v[i].page) break;
            Run t = v[i]; v[i] = v[k]; v[k] = t;
            k = i;
        }
    }
    // Sort once on import. IOPhysicalSegment calls and allocations never run under CP lock.
    template<class Next,class Spare>
    static Map *build(uint64_t bytes, Next next, Spare *reserve)
    {
        if (!bytes || bytes > (2ULL << 30) || (bytes & 4095u)) return nullptr;
        auto fill = [&](Run *runs, uint32_t cap) -> uint32_t {
            uint32_t n = 0;
            for (uint64_t off = 0; off < bytes;) {
                uint64_t pa = 0, len = 0;
                if (!next(off, pa, len) || !pa || !len) return 0;
                if (len > bytes - off) len = bytes - off;
                if ((pa | len) & 4095u || pa > UINT64_MAX - len) return 0;
                if (runs) {
                    if (n >= cap) return 0;
                    runs[n] = Run{pa >> 12, uint32_t(off >> 12), uint32_t(len >> 12)};
                }
                ++n;
                off += len;
            }
            return n;
        };
        const uint32_t n = fill(nullptr, 0);
        if (!n) return nullptr;
        const size_t bytesNeeded = sizeof(Map) + sizeof(Run) * n;
        Map *m = static_cast<Map *>(IOMallocZero(bytesNeeded));
        if (m) {
            m->runs = reinterpret_cast<Run *>(m + 1);
        } else {
            // Small wired emergency slots. Never silently omit a writer under pressure.
            if (n > 64u || !reserve) return nullptr;
            for (unsigned k = 0; k < 16u; ++k) {
                Spare &s = reserve[k];
                uint32_t expected = 0;
                if (__atomic_compare_exchange_n(&s.held,&expected,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
                    m = &s.map;
                    m->reserved = &s.held;
                    m->runs = s.spans;
                    break;
                }
            }
            if (!m) return nullptr;
        }
        m->refs = 1;
        m->count = n;
        if (fill(m->runs, n) != n) { m->destroy(); return nullptr; }
        Run *v = m->runs;
        for (uint32_t k = n / 2u; k; --k) down(v, n, k - 1u);
        for (uint32_t k = n; k > 1u; --k) {
            Run t = v[0]; v[0] = v[k-1u]; v[k-1u] = t;
            down(v, k-1u, 0);
        }
        // Recompute for every import, including reused emergency slots.
        // Each run is a contiguous physical interval. All aliases are visible
        // in this order, even when logical pages occur in a different order.
        m->maxPage = 0;
        m->pageMask = 0;
        m->injective = true;
        for (uint32_t j = 0; j < n; ++j) {
            const Run &r = v[j];
            if (r.page < m->maxPage) m->injective = false;
            const uint64_t top = r.page + r.count;
            if (m->maxPage < top) m->maxPage = top;
            if (m->pageMask == UINT64_MAX) continue;
            if (r.count >= 64u) {
                m->pageMask = UINT64_MAX;
            } else {
                const uint64_t bits = (1ULL << r.count) - 1ULL;
                const uint32_t shift = uint32_t(r.page & 63u);
                m->pageMask |= (bits << shift) | (bits >> ((64u - shift) & 63u));
            }
        }
        return m;
    }
    void retain() { __atomic_add_fetch(&refs, 1u, __ATOMIC_RELAXED); }
    bool drop() { return __atomic_sub_fetch(&refs, 1u, __ATOMIC_ACQ_REL) == 0; }
    void destroy() {
        if (reserved) __atomic_store_n(reserved,0u,__ATOMIC_RELEASE);
        else IOFree(this, sizeof(Map) + sizeof(Run) * count);
    }
};
// Reclaim retired immutable metadata only after the submit critical section.
struct Reap {
    Map *head = nullptr;
    void release(Map *m) {
        if (m->drop()) { m->garbage = head; head = m; }
    }
    ~Reap() {
        while (head) { Map *m = head; head = m->garbage; m->destroy(); }
    }
};
struct View {
    Map *map;
    uint32_t first, end;
};
struct Access {
    View view;
    uint32_t slot;
    bool write;
};
template<uint32_t Slots> class Ledger;
struct Batch {
    Access *items;
    uint32_t count;
    Ledger<1024> *ledger;
};
// Logical clipping can reorder runs when a BO maps a physical page twice.
// Merge runs ordered by physical start. If a clip changes the
// physical start, scan that single boundary run separately against the peer.
inline bool clip(const View &v, const Run &r, uint64_t &lo, uint64_t &hi)
{
    const uint32_t a = r.logical > v.first ? r.logical : v.first;
    const uint32_t b = r.logical + r.count < v.end ? r.logical + r.count : v.end;
    if (a >= b) return false;
    lo = r.page + (a - r.logical);
    hi = r.page + (b - r.logical);
    return true;
}
// Mark an unresolved pair only when another run actually needs a visit.
// Spending the last unit on a completed miss does not itself imply a wait.
inline bool boundary(const View &a, const View &b, uint32_t &budget, bool *unknown)
{
    if (!a.first) return false;
    for (uint32_t i = 0; i < a.map->count; ++i) {
        if (!budget) { if (unknown) *unknown = true; return false; }
        --budget;
        const Run &r = a.map->runs[i];
        if (r.logical >= a.first || r.logical + r.count <= a.first) continue;
        uint64_t x, y;
        if (!clip(a, r, x, y)) return false;
        for (uint32_t j = 0; j < b.map->count && b.map->runs[j].page < y; ++j) {
            if (!budget) { if (unknown) *unknown = true; return false; }
            --budget;
            uint64_t u, v;
            if (clip(b, b.map->runs[j], u, v) && x < v && u < y) return true;
        }
        break;
    }
    return false;
}
inline bool overlap(const View &a, const View &b, uint32_t &budget, bool *unknown = nullptr)
{
    if (a.map == b.map) {
        if (a.first < b.end && b.first < a.end) return true;
        if (a.map->injective) return false;
    }
    if (a.map->runs[0].page >= b.map->maxPage || b.map->runs[0].page >= a.map->maxPage) return false;
    // A clipped view is a subset of its entire map. Only a disjoint
    // pair of masks can prove absence. Otherwise preserve the exact walk.
    if (!(a.map->pageMask & b.map->pageMask)) return false;
    if (boundary(a,b,budget,unknown) || boundary(b,a,budget,unknown)) return true;
    uint32_t i = 0, j = 0;
    while (i < a.map->count && j < b.map->count) {
        if (!budget) { if (unknown) *unknown = true; return false; }
        --budget;
        const Run &r = a.map->runs[i], &s = b.map->runs[j];
        uint64_t x,y,u,v;
        if (r.logical < a.first || !clip(a,r,x,y)) { ++i; continue; }
        if (s.logical < b.first || !clip(b,s,u,v)) { ++j; continue; }
        if (y <= u) ++i;
        else if (v <= x) ++j;
        else return true;
    }
    return false;
}
template<uint32_t Slots>
class Ledger {
    struct Entry { View view; uint64_t fence; };
    struct Ring {
        Entry entries[Slots];
        uint32_t head, count, runs;
    } rings[2]{};
    static constexpr uint32_t MaxRuns = 1u << 20;
public:
    // Only at service destruction, after the last user client has released its reference.
    void drain() {
        Reap reap;
        for (auto &q : rings) {
            while (q.count) {
                reap.release(q.entries[q.head].view.map);
                q.head = (q.head + 1u) % Slots;
                --q.count;
            }
            q.runs = 0;
        }
    }
    // Called with gCp.lock. Each ring retires in FIFO order. Never evict
    // pending dependencies and never convert a miss into a global wait.
    void retire(uint32_t r, uint32_t done, Reap &reap) {
        Ring &q = rings[r];
        while (q.count) {
            Entry &w = q.entries[q.head];
            if (int32_t(done - uint32_t(w.fence)) < 0) break;
            q.runs -= w.view.map->count;
            reap.release(w.view.map);
            q.head = (q.head + 1u) % Slots;
            --q.count;
        }
    }
    bool room(uint32_t r, const Batch &batch) const {
        uint32_t n = rings[r].count, runs = rings[r].runs;
        for (uint32_t i = 0; i < batch.count; ++i) {
            const Access &a = batch.items[i];
            if (a.write && (++n > Slots || (runs += a.view.map->count) > MaxRuns)) return false;
        }
        return true;
    }
    bool dependency(uint32_t r, const Batch &batch, uint64_t &target,
                    bool *conservative = nullptr) const {
        if (conservative) *conservative = false;
        uint32_t budget = 1u << 20;
        target = 0;
        const Ring &q = rings[r ^ 1u];
        // An identical view can only repeat a proved miss: a hit or an
        // exhausted walk exits immediately. Cache nothing across calls.
        auto same = [](const View &a, const View &b) {
            return a.map == b.map && a.first == b.first && a.end == b.end;
        };
        const View *newer = nullptr;
        for (uint32_t k = q.count; k; --k) {
            const Entry &w = q.entries[(q.head + k - 1u) % Slots];
            if (newer && same(*newer, w.view)) continue;
            newer = &w.view;
            for (uint32_t i = 0; i < batch.count; ++i) {
                const View &a = batch.items[i].view;
                if (i && same(a, batch.items[i - 1u].view)) continue;
                bool unknown = false;
                const bool hit = overlap(a, w.view, budget, &unknown);
                if (hit || unknown) {
                    // Newer entries are proven misses. The current published
                    // writer covers itself and all older writes by ring FIFO.
                    // Never treat unknown as a miss, or invent a global fence.
                    if (!w.fence || (unknown && !conservative)) return false;
                    if (conservative) *conservative = unknown;
                    target = w.fence;
                    return true;
                }
            }
        }
        return true;
    }
    // Returns false and records nothing when the ring's table is full. Later
    // readers then miss this writer, but the submission itself must still go on.
    bool record(uint32_t r, const Batch &batch, uint64_t fence) {
        if (!room(r, batch)) return false;
        Ring &q = rings[r];
        for (uint32_t i = 0; i < batch.count; ++i) {
            const Access &a = batch.items[i];
            if (!a.write) continue;
            a.view.map->retain();
            q.entries[(q.head + q.count) % Slots] = Entry{a.view, fence};
            q.runs += a.view.map->count;
            ++q.count;
        }
        return true;
    }
};
// Most calls take one of the service-owned scratch slots. No 4 KiB
// manifest-sized automatic arrays on the external-method kernel stack.
struct Scratch {
    uint64_t writePas[NativeAdrenoAbiMaxManifestFlexAccesses];
    uint64_t iovas[NativeAdrenoAbiMaxBuffers];
    uint32_t dwords[NativeAdrenoAbiMaxBuffers];
    Access items[NativeAdrenoAbiMaxManifestFlexAccesses];
};
struct State {
    struct Slot { Scratch buf; uint32_t busy; };
    struct Spare { Map map; Run spans[64]; uint32_t held; };
    uint32_t refs;
    Ledger<1024> ledger;
    Slot slots[8];
    Spare reserve[16];
    // Class-local placement new: no C++ runtime allocator or static initializer.
    static void *operator new(size_t, void *p) noexcept { return p; }
    static State *create() {
        void *storage = IOMallocZero(sizeof(State));
        if (!storage) return nullptr;
        State *s = new (storage) State;
        s->refs = 1u;
        return s;
    }
    void retain() { __atomic_add_fetch(&refs,1u,__ATOMIC_RELAXED); }
    void release() {
        if (__atomic_sub_fetch(&refs,1u,__ATOMIC_ACQ_REL)) return;
        ledger.drain();
        this->~State();
        IOFree(this,sizeof(State));
    }
};
struct ScratchLease {
    Scratch *data = nullptr;
    uint32_t *held = nullptr;
    explicit ScratchLease(State *state) {
        if (!state) return;
        for (auto &s : state->slots) {
            uint32_t expected = 0;
            if (__atomic_compare_exchange_n(&s.busy,&expected,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
                held = &s.busy;
                data = &s.buf;
                return;
            }
        }
        data = static_cast<Scratch *>(IOMallocZero(sizeof(Scratch)));
    }
    ~ScratchLease() {
        if (held) __atomic_store_n(held,0u,__ATOMIC_RELEASE);
        else if (data) IOFree(data,sizeof(Scratch));
    }
    ScratchLease(const ScratchLease &) = delete;
    ScratchLease &operator=(const ScratchLease &) = delete;
};
} // namespace x1e_raw
