// SPDX-License-Identifier: MIT
// Host concurrency and zero-allocation unit tests for the 32-slot inline GPU-use tracker
// and single-fence Dekker wakeup used by -[MTLResource isComplete] / -waitUntilComplete.
//
// Build & run (ASan+UBSan and TSan):
//   SDK=$(xcrun --show-sdk-path)
//   xcrun clang++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
//     -fno-sanitize-recover=all -isysroot "$SDK" -cxx-isystem "$SDK/usr/include/c++/v1" \
//     tools/stage4-native-metal/test_resource_completion_sync.cpp -o /tmp/test_rc_asan && /tmp/test_rc_asan
//   xcrun clang++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=thread \
//     -isysroot "$SDK" -cxx-isystem "$SDK/usr/include/c++/v1" \
//     tools/stage4-native-metal/test_resource_completion_sync.cpp -o /tmp/test_rc_tsan && /tmp/test_rc_tsan

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

static constexpr uint32_t kInlineCap = 32u;

std::mutex gGpuUseMu;
std::condition_variable gGpuUseCv;
std::atomic<uint32_t> gGpuUseWaiters{0u};

struct ResourceMock {
    std::atomic<uint32_t> gpuUses{0u};
    ResourceMock *heap = nullptr;
    ResourceMock *parent = nullptr;

    std::atomic<uint32_t> *effectiveCounter() {
        ResourceMock *r = this;
        for (unsigned d = 0u; r->parent && d < 16u; ++d) {
            r = r->parent;
        }
        return &r->gpuUses;
    }

    bool isPending() {
        std::atomic<uint32_t> *const uses = effectiveCounter();
        return (uses && uses->load(std::memory_order_acquire) != 0u) ||
               (heap && heap->gpuUses.load(std::memory_order_acquire) != 0u);
    }

    bool isComplete() { return !isPending(); }

    void waitUntilComplete() {
        if (!isPending()) return;
        std::unique_lock<std::mutex> lk(gGpuUseMu);
        gGpuUseWaiters.fetch_add(1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const bool ok = gGpuUseCv.wait_for(lk, std::chrono::seconds(2), [&] { return !isPending(); });
        gGpuUseWaiters.fetch_sub(1u, std::memory_order_relaxed);
        assert(ok && "Dekker wakeup must never miss a 1->0 drain");
    }
};

struct CmdBufMock {
    std::mutex lock;
    std::atomic<uint32_t> *inlineUses[kInlineCap]{};
    uint32_t inlineCount = 0u;
    std::vector<std::atomic<uint32_t> *> overflowUses;
    bool begun = false;
    bool completing = false;
    bool finished = false;
    uint64_t commitAtomicOps = 0ULL;

    void noteGpuUse(ResourceMock *r) {
        if (!r || begun) return;
        std::atomic<uint32_t> *const c = r->effectiveCounter();
        if (inlineCount < kInlineCap) {
            inlineUses[inlineCount++] = c;
        } else {
            overflowUses.push_back(c);
        }
    }

    // Mirrors -[NMV2CommandBuffer useResidencySet:] batch retain of `allocs`.
    void useResidencyAllocations(const std::vector<ResourceMock *> &allocs) {
        std::lock_guard<std::mutex> g(lock);
        for (ResourceMock *a : allocs) {
            noteGpuUse(a);
        }
    }

    // Mirrors nm_v2_cb_begin_gpu_uses_locked inside existing commit NMV2_LOCK.
    void commit() {
        std::lock_guard<std::mutex> g(lock);
        if (begun || completing || finished) return;
        begun = true;
        if (inlineCount == 0u && overflowUses.empty()) return;
        for (uint32_t i = 0u; i < inlineCount; ++i) {
            inlineUses[i]->fetch_add(1u, std::memory_order_relaxed);
            ++commitAtomicOps;
        }
        for (auto *c : overflowUses) {
            c->fetch_add(1u, std::memory_order_relaxed);
            ++commitAtomicOps;
        }
        std::atomic_thread_fence(std::memory_order_release);
    }

    // Mirrors _deliverPresentsAndFinishCompletion: snapshot under lock, release outside lock.
    void complete() {
        std::atomic<uint32_t> *inlineCopy[kInlineCap];
        uint32_t copyCount = 0u;
        std::vector<std::atomic<uint32_t> *> overflowCopy;
        {
            std::lock_guard<std::mutex> g(lock);
            finished = true;
            if (begun) {
                copyCount = inlineCount;
                if (copyCount > 0u) {
                    std::memcpy(inlineCopy, inlineUses, copyCount * sizeof(inlineCopy[0]));
                    inlineCount = 0u;
                }
                overflowCopy.swap(overflowUses);
            } else {
                inlineCount = 0u;
                overflowUses.clear();
            }
        }
        if (copyCount > 0u || !overflowCopy.empty()) {
            endGpuUses(inlineCopy, copyCount, overflowCopy);
        }
    }

    static void endGpuUses(std::atomic<uint32_t> *const *inlinePtrs, uint32_t count,
                           std::vector<std::atomic<uint32_t> *> &overflowPtrs) {
        bool drained = false;
        for (uint32_t i = 0u; i < count; ++i) {
            if (inlinePtrs[i]->fetch_sub(1u, std::memory_order_release) == 1u) drained = true;
        }
        for (auto *c : overflowPtrs) {
            if (c->fetch_sub(1u, std::memory_order_release) == 1u) drained = true;
        }
        overflowPtrs.clear();
        if (drained) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (gGpuUseWaiters.load(std::memory_order_relaxed) != 0u) {
                std::lock_guard<std::mutex> g(gGpuUseMu);
                gGpuUseCv.notify_all();
            }
        }
    }

    ~CmdBufMock() {
        if (begun && (inlineCount > 0u || !overflowUses.empty())) {
            endGpuUses(inlineUses, inlineCount, overflowUses);
            inlineCount = 0u;
        }
    }
};

void test_empty_inline_and_overflow_zero_alloc() {
    // 1. Empty CB: 0 heap allocations, 0 atomic ops.
    {
        CmdBufMock cb;
        cb.commit();
        assert(cb.overflowUses.capacity() == 0u);
        assert(cb.commitAtomicOps == 0ULL);
        cb.complete();
    }

    // 2. Exactly 32 inline resources: 0 heap allocations in overflowUses.
    {
        std::vector<ResourceMock> res(32);
        CmdBufMock cb;
        for (auto &r : res) cb.noteGpuUse(&r);
        assert(cb.inlineCount == 32u);
        assert(cb.overflowUses.capacity() == 0u);
        cb.commit();
        assert(cb.commitAtomicOps == 32ULL);
        // Second commit must be idempotent (no double-increment).
        cb.commit();
        assert(cb.commitAtomicOps == 32ULL);
        for (auto &r : res) {
            assert(!r.isComplete());
            assert(r.gpuUses.load() == 1u);
        }
        cb.complete();
        for (auto &r : res) {
            assert(r.isComplete());
            assert(r.gpuUses.load() == 0u);
        }
    }

    // 3. Overflow (>32): 64 resources split as 32 inline + 32 overflow.
    {
        std::vector<ResourceMock> res(64);
        CmdBufMock cb;
        for (auto &r : res) cb.noteGpuUse(&r);
        assert(cb.inlineCount == 32u);
        assert(cb.overflowUses.size() == 32u);
        cb.commit();
        for (auto &r : res) assert(!r.isComplete());
        cb.complete();
        for (auto &r : res) assert(r.isComplete());
    }
    std::printf("  [PASS] 01_empty_inline32_and_overflow64_zero_alloc\n");
}

void test_lifecycle_views_heaps_and_residency_allocs() {
    // 1. Uncommitted CB destruction MUST NOT underflow _gpuUses.
    {
        ResourceMock r;
        {
            CmdBufMock cb;
            cb.noteGpuUse(&r);
        }
        assert(r.gpuUses.load() == 0u && r.isComplete());
    }

    // 2. Committed CB destroyed without complete() MUST still drain _gpuUses.
    {
        ResourceMock r;
        {
            CmdBufMock cb;
            cb.noteGpuUse(&r);
            cb.commit();
            assert(!r.isComplete());
        }
        assert(r.gpuUses.load() == 0u && r.isComplete());
    }

    // 3. Nested texture view shares root counter; heap-backed resource sees heap use.
    {
        ResourceMock root;
        ResourceMock view1;
        view1.parent = &root;
        ResourceMock view2;
        view2.parent = &view1;

        ResourceMock heap;
        ResourceMock subRes;
        subRes.heap = &heap;

        CmdBufMock cb;
        cb.noteGpuUse(&view2);
        cb.useResidencyAllocations({&heap});
        cb.commit();
        assert(!root.isComplete());
        assert(!view1.isComplete());
        assert(!view2.isComplete());
        assert(!heap.isComplete());
        assert(!subRes.isComplete());
        cb.complete();
        assert(root.isComplete() && view2.isComplete() && heap.isComplete() && subRes.isComplete());
    }

    // 4. Two overlapping CBs sharing a resource: resource stays busy until BOTH complete.
    {
        ResourceMock r;
        CmdBufMock cb1, cb2;
        cb1.noteGpuUse(&r);
        cb2.noteGpuUse(&r);
        cb1.commit();
        cb2.commit();
        assert(r.gpuUses.load() == 2u && !r.isComplete());
        cb2.complete();
        assert(r.gpuUses.load() == 1u && !r.isComplete());
        cb1.complete();
        assert(r.gpuUses.load() == 0u && r.isComplete());
    }

    // 5. Residency set batch allocations (allocs): previously missed when NSArray was added
    //    directly to _retainedObjects without iterating elements.
    {
        ResourceMock b0, t0, h0;
        CmdBufMock cb;
        cb.useResidencyAllocations({&b0, &t0, &h0});
        cb.commit();
        assert(!b0.isComplete() && !t0.isComplete() && !h0.isComplete());
        cb.complete();
        assert(b0.isComplete() && t0.isComplete() && h0.isComplete());
    }
    std::printf("  [PASS] 02_lifecycle_views_heaps_multi_cb_and_residency_allocs\n");
}

void test_dekker_multithreaded_stress() {
    // 2000-round single-waiter Dekker race test + 500-round multi-waiter + multi-CB test.
    for (int iter = 0; iter < 2000; ++iter) {
        ResourceMock r;
        CmdBufMock cb;
        cb.noteGpuUse(&r);
        cb.commit();
        assert(!r.isComplete());
        std::thread completer([&] { cb.complete(); });
        r.waitUntilComplete();
        completer.join();
        assert(r.isComplete());
    }

    for (int iter = 0; iter < 500; ++iter) {
        ResourceMock r;
        CmdBufMock cb1, cb2;
        cb1.noteGpuUse(&r);
        cb2.noteGpuUse(&r);
        cb1.commit();
        cb2.commit();
        std::thread c1([&] { cb1.complete(); });
        std::thread c2([&] { cb2.complete(); });
        std::thread w1([&] { r.waitUntilComplete(); });
        std::thread w2([&] { r.waitUntilComplete(); });
        c1.join();
        c2.join();
        w1.join();
        w2.join();
        assert(r.isComplete());
    }
    assert(gGpuUseWaiters.load() == 0u);
    std::printf("  [PASS] 03_dekker_multithreaded_stress_2000x1_and_500x4\n");
}

} // namespace

int main() {
    test_empty_inline_and_overflow_zero_alloc();
    test_lifecycle_views_heaps_and_residency_allocs();
    test_dekker_multithreaded_stress();
    std::printf("ALL RESOURCE COMPLETION SYNC TESTS PASSED!\n");
    return 0;
}
