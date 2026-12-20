// SPDX-License-Identifier: MIT
#pragma once
#import <objc/message.h>
#include "Policy.hpp"
#include "Trace.hpp"
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <unistd.h>
#include "Receipt.hpp"
#include "Packing.hpp"
#include <cstdlib>
// Only a matching current CAMetalDrawable can authorize a full writer.
namespace photos_store {
enum Stage : uint32_t {
    None,
    Setup,
    Reserved,
    Clear,
    Present,
    Write,
    Published,
    Delivering,
    Delivered,
    Failed,
    Private,
    Stashed
};
inline uint64_t nextGeneration() {
    static std::atomic<uint64_t> id{0};
    return (uint64_t(uint32_t(getpid())) << 32) | (1 + id.fetch_add(1));
}
struct Ticket {
    std::atomic<uint32_t> stage{None};
    // Immutable once Reserved. A previously delivered root may be
    // recycled only with the exact same MTL format and valid receipt.
    std::atomic<uint32_t> format{0};
    bool same(uint64_t expected) const {
        return photos_receipt::known(expected) && format.load() == expected;
    }
    uint64_t generation = 0;
    uintptr_t cb = 0, texture = 0;
    uint32_t seed = 0;
    uint64_t drawableID = 0;
    bool hasPrevious = false;
    bool clientClear = false;
    std::atomic<bool> clientWrite{false};
    // Pending identities are published only for committed, dependency-free,
    // autonomous Store tails. Caller may not wait on a submit worker.
    std::atomic<uintptr_t> queued{0};
    struct Gate {
        std::mutex lock;
        std::condition_variable changed;
    };
    static Gate &gate() {
        static Gate g;
        return g;
    }
    bool queueStore(uintptr_t who) {
        uint32_t before = Clear;
        if (!who || !stage.compare_exchange_strong(before, Setup))
            return false;
        uintptr_t empty = 0;
        const bool ok = clientClear && who == cb && same(554) && queued.compare_exchange_strong(empty, who);
        stage.store(Clear);
        return ok;
    }
    bool awaitStore(uintptr_t who, bool allow, unsigned ms = 350) {
        auto old = queued.load();
        if (!old)
            return stage.load() != Failed;
        if (old == who || !allow)
            return false;
        auto &g = gate();
        std::unique_lock<std::mutex> lk(g.lock);
        const bool ok =
            g.changed.wait_for(lk, std::chrono::milliseconds(ms), [&] { return queued.load() != old; });
        const bool free = ok && !queued.load() && stage.load() != Failed;
        lk.unlock();

        return free;
    }
    void completeStore(uintptr_t who) {
        if (!who || queued.load() != who)
            return;
        auto &g = gate();
        {
            std::lock_guard<std::mutex> guard(g.lock);
            if (queued.load() != who)
                return;
            if (stage.load() != Delivered)
                stage.store(Failed);
            queued.store(0);
        }
        g.changed.notify_all();
    }
    unsigned remaining = 0;
    uint32_t next = Failed;
    // Intermediates live only in this driver's leased FP16 shadow. Convert each
    // row through the selected XR packing at a Store boundary, with no IOSurface IO.
    bool quantize(void *base, size_t width, size_t height, size_t bpr, size_t span) const {
        const uint32_t f = format.load();
        if (!photos_receipt::known(f))
            return false;
        if (!width || !height || width > 16384 || height > 16384 || bpr < width * 8u || !base ||
            span / bpr < height)
            return false;
        const size_t bytes = width * photos_pixels::bytes(f);
        auto buf = static_cast<uint8_t *>(std::malloc(bytes));
        if (!buf)
            return false;
        bool ok = true;
        for (size_t y = 0; y < height && ok; ++y) {
            auto row = static_cast<uint8_t *>(base) + y * bpr;
            ok = photos_pixels::convert(f, true, width, 1, row, bpr, bpr, buf, bytes, bytes) &&
                 photos_pixels::convert(f, false, width, 1, buf, bytes, bytes, row, bpr, bpr);
        }
        std::free(buf);
        return ok;
    }
    bool receipt(IOSurfaceRef s, size_t pitch) const {
        uint32_t observed = 0;
        uint64_t g = 0;
        return photos_receipt::accept(s, pitch, format.load(), observed, g) && g == generation &&
               observed == seed;
    }
    bool bind(IOSurfaceRef s, size_t pitch, uintptr_t identity, uint64_t expected) {
        uint32_t prev = stage.load();
        if (queued.load() || !identity || (prev != None && prev != Delivered) ||
            !stage.compare_exchange_strong(prev, Setup))
            return false;
        if (!photos_receipt::geometry(s, pitch, expected) ||
            (prev == Delivered && (!same(expected) || !receipt(s, pitch))))
            return deny("deny-rebind");
        if (prev == None)
            format.store(uint32_t(expected));
        texture = identity;
        seed = IOSurfaceGetSeed(s);
        stage.store(Reserved);
        return true;
    }
    bool cleared(IOSurfaceRef s, size_t pitch, uintptr_t who, uintptr_t t, bool full, bool load = false,
                 bool client = false, [[maybe_unused]] uint32_t reasons = 0) {
        uint32_t prev = stage.load();
        // Trace the first rejecting condition in evaluation order. Only the CAS
        // winner may inspect texture, seed, cb, remaining or receipt state.
#if X1E_PHOTOS_XR_TRACE
        // Count all attempts on quarantined roots, even if !full rejects first.
        if (prev == Failed)
            XR_EVENT("ticket", "clear-prev-failed", 0, prev, full, load, reasons);
#endif
        if (queued.load()) {
            XR_EVENT("ticket", "clear-queued", 1, prev, full, load, reasons);
            return false;
        }
        if (!full) {
            XR_EVENT("ticket", "clear-incomplete", 2, prev, full, load, reasons);
            return false;
        }
        if (!who) {
            XR_EVENT("ticket", "clear-no-owner", 3, prev, full, load, reasons);
            return false;
        }
        if (prev != Reserved && prev != Delivered && prev != Clear && prev != Stashed) {
            XR_EVENT("ticket", "clear-stage", 4, prev, full, load, reasons);
            return false;
        }
        if (!stage.compare_exchange_strong(prev, Setup)) {
            // A failed CAS updates prev to the conflicting stage.
            XR_EVENT("ticket", "clear-race", 5, prev, full, load, reasons);
            return false;
        }
        if (t != texture || IOSurfaceGetSeed(s) != seed) {
            XR_EVENT("ticket", "clear-expired", 6, prev, full, load, reasons);
            return deny("deny-expired");
        }
        if (prev == Clear || prev == Stashed) {
            if ((prev == Clear && who != cb) || remaining >= 256 || (prev == Stashed && remaining != 0)) {
                XR_EVENT("ticket", prev == Clear && who != cb ? "clear-other-cb" :
                                   remaining >= 256 ? "clear-limit" : "clear-stashed",
                         7, prev, full, load, reasons, remaining);
                stage.store(prev);
                return false;
            }
            // Across command buffers only a new whole clear can start this mode.
            // Load in the same CB can refer only to the private quantized store.
            if (!load)
                clientClear = client && same(554);
            else if (prev == Stashed)
                clientClear = false;
            ++remaining;
            cb = who;
            stage.store(Clear);

            return true;
        }
        if (load) {
            stage.store(prev);
            XR_EVENT("ticket", "clear-load", 8, prev, full, load, reasons);
            return false;
        }
        if (hasPrevious && !receipt(s, pitch)) {
            XR_EVENT("ticket", "clear-stale-prior", 9, prev, full, load, reasons);
            return deny("deny-stale-prior");
        }
        clientClear = client && !load && same(554);
        if (!clientClear)
            generation = nextGeneration();
        remaining = 1;
        cb = who;
        stage.store(Clear);
        return true;
    }
    bool confirm(uintptr_t who, uintptr_t t, id drawable, bool verified, bool *extraWrite = nullptr) {
        uint32_t expect = stage.load();
        if (extraWrite)
            *extraWrite = false;
        if (!verified || ![drawable respondsToSelector:@selector(drawableID)] ||
            (expect != Clear && expect != Stashed) || !stage.compare_exchange_strong(expect, Setup)) {
            return false;
        }
        uint64_t idx = 0;
        @try {
            idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(drawable, @selector(drawableID));
        } @catch (NSException *) {
            return deny("drawable ID query failed");
        }
        if (expect == Stashed) {
            if (!extraWrite || remaining || !who)
                return deny("deny-orphan");
            cb = who;
            remaining = 1;
            *extraWrite = true;
        }
        if (!remaining || who != cb || t != texture || (hasPrevious && drawableID == idx))
            return deny("deny-owner-or-replay");
        if (clientClear)
            generation = nextGeneration();
        clientClear = false;
        drawableID = idx;
        hasPrevious = true;
        stage.store(Present);
        return true;
    }
    bool begin(IOSurfaceRef s, size_t pitch, uintptr_t who, bool onlyWrite) {
        uint32_t expect = stage.load();
        if (!onlyWrite || (expect != Clear && expect != Present) ||
            !stage.compare_exchange_strong(expect, Setup)) {
            return false;
        }
        if (!remaining || who != cb || !photos_receipt::geometry(s, pitch, format.load()) ||
            IOSurfaceGetSeed(s) != seed)
            return deny("deny-alias-or-stale");
        --remaining;
        const bool direct = !remaining && expect == Clear && clientClear && same(554);
        if (remaining || (expect == Clear && !direct)) {
            next = remaining ? expect : Stashed;
            stage.store(Private);
            return true;
        }
        if (direct) {
            // No foreign or malformed receipt may be replaced. Old data is never
            // read. A prior direct frame of this exact root needs its own receipt.
            photos_receipt::Record prev{};
            bool exists = false;
            const bool verified = photos_receipt::get(s, prev, &exists);
            if ((exists && (!verified || !generation || !receipt(s, pitch))) || (!exists && generation))
                return deny("deny-foreign-store");
            generation = nextGeneration();
        }
        clientWrite.store(direct);
        if (!photos_receipt::revoke(s))
            return deny("deny-revoke");
        stage.store(Write);
        return true;
    }
    // Called only by the reservation that successfully began this write,
    // before relinquishing exclusive access. Leave completed stores intact.
    void cancelUnfinished() {
        auto expected = stage.load();
        if ((expected == Write || expected == Private) &&
            stage.compare_exchange_strong(expected, Setup))
            deny("aborted writeback");
    }
    bool storedLocal(IOSurfaceRef s) {
        uint32_t expect = Private;
        if (!stage.compare_exchange_strong(expect, Setup))
            return false;
        if (IOSurfaceGetSeed(s) != seed)
            return deny("deny-private-stale");
        const auto dest = next;
        if (dest == Stashed)
            cb = 0;
        stage.store(dest);
        return true;
    }
    bool finish(IOSurfaceRef s, size_t pitch, uint32_t after) {
        uint32_t expect = Write;
        if (!stage.compare_exchange_strong(expect, Setup))
            return false;
        if (uint32_t(seed + 1u) != after ||
            !photos_receipt::publish(s, pitch, format.load(), after, generation))
            return deny("deny-receipt");
        if (clientWrite.exchange(false)) {
            seed = after;
            cb = 0;
            clientClear = false;
            stage.store(Delivered);
            return true;
        }
        seed = after;
        stage.store(Published);
        return true;
    }
    bool handoff(IOSurfaceRef s, size_t pitch, uintptr_t who, uintptr_t tex, id drawable) {
        uint32_t expect = Published;
        if (!stage.compare_exchange_strong(expect, Delivering))
            return false;
        @try {
            if (cb != who || texture != tex || !receipt(s, pitch) ||
                ![drawable respondsToSelector:@selector(drawableID)] ||
                drawableID != ((NSUInteger (*)(id, SEL))objc_msgSend)(drawable, @selector(drawableID)))
                return deny("deny-handoff");
        } @catch (NSException *) {
            return deny("drawable ID query failed");
        }
        return true;
    }
    void delivered() { stage.store(Delivered); }
    // Only the owner of the current transition can quarantine this root.
    // A competing caller losing the CAS must leave the winning ticket alone.
    bool deny([[maybe_unused]] const char *why) {
        auto &g = gate();
        {
            std::lock_guard<std::mutex> guard(g.lock);
            stage.store(Failed);
            clientWrite.store(false);
            queued.store(0);
        }
        g.changed.notify_all();
        XR_EVENT("ticket", why, Failed);
        return false;
    }
};
static inline uintptr_t identity(id obj) {
    return (uintptr_t)(__bridge void *)obj;
}
static inline bool validate(id drawable, id t, id d, uint64_t expected) {
    if (![drawable respondsToSelector:@selector(layer)] || ![drawable respondsToSelector:@selector(texture)])
        return false;
    id layer = ((id (*)(id, SEL))objc_msgSend)(drawable, @selector(layer));
    if (!layer || ![layer isKindOfClass:NSClassFromString(@"CAMetalLayer")])
        return false;
    id owner = ((id (*)(id, SEL))objc_msgSend)(layer, @selector(device));
    id tex = ((id (*)(id, SEL))objc_msgSend)(drawable, @selector(texture));
    auto pf = ((NSUInteger (*)(id, SEL))objc_msgSend)(layer, @selector(pixelFormat));
    BOOL only = ((BOOL (*)(id, SEL))objc_msgSend)(layer, @selector(framebufferOnly));
    return tex == t && owner == d && only && photos_receipt::known(expected) && pf == expected &&
           [tex respondsToSelector:@selector(pixelFormat)] &&
           ((NSUInteger (*)(id, SEL))objc_msgSend)(tex, @selector(pixelFormat)) == expected;
}
} // namespace photos_store
