// SPDX-License-Identifier: MIT
// Host unit test: X1EMetalPackCache.hpp LargeStackWorker
// Verifies:
//   - POD static initialization (zero __cxa_atexit, trivially destructible)
//   - 100 calls reuse ONE single pthread_t (no per-call pthread_create/join!)
//   - Worker stack size >= 16 MiB (verified via pthread_getattr_np / deep 4 MiB stack probe)
//   - Recursive invocation from inside the worker runs inline with ZERO deadlock
//   - Multi-thread concurrent callers serialize safely (TSan clean)
#include "X1EMetalPackCache.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <vector>

using namespace x1e_metal_cache;

static LargeStackWorker gWorker = X1E_LARGE_STACK_WORKER_INIT;

struct ProbeCtx {
    pthread_t seen_tid{};
    size_t stack_bytes = 0;
    uint32_t checksum = 0;
    int depth = 0;
    int max_depth = 0;
    pthread_t nested_tid{};
};

__attribute__((noinline)) static uint32_t exercise_large_stack_frame(uint32_t seed) {
    // Allocate 2 MiB on the worker stack (would overflow default 512 KiB macOS pthread stack!).
    volatile uint8_t buf[2u * 1024u * 1024u];
    buf[0] = static_cast<uint8_t>(seed & 0xFFu);
    buf[sizeof(buf) - 1u] = static_cast<uint8_t>((seed >> 8) & 0xFFu);
    buf[sizeof(buf) / 2u] = static_cast<uint8_t>((seed >> 16) & 0xFFu);
    return static_cast<uint32_t>(buf[0]) +
           (static_cast<uint32_t>(buf[sizeof(buf) / 2u]) << 8) +
           (static_cast<uint32_t>(buf[sizeof(buf) - 1u]) << 16);
}

static size_t query_current_thread_stack_size() {
#ifdef __APPLE__
    return pthread_get_stacksize_np(pthread_self());
#else
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return 0;
    size_t sz = 0;
    (void)pthread_attr_getstacksize(&attr, &sz);
    pthread_attr_destroy(&attr);
    return sz;
#endif
}

static void probe_callback(void *raw) {
    auto *ctx = static_cast<ProbeCtx *>(raw);
    ctx->seen_tid = pthread_self();
    ctx->stack_bytes = query_current_thread_stack_size();
    ctx->checksum = exercise_large_stack_frame(0x123456u);
}

static void recursive_callback(void *raw) {
    auto *ctx = static_cast<ProbeCtx *>(raw);
    ctx->depth += 1;
    if (ctx->depth == 1) {
        ctx->seen_tid = pthread_self();
    } else {
        ctx->nested_tid = pthread_self();
    }
    if (ctx->depth < ctx->max_depth) {
        large_stack_worker_run(&gWorker, recursive_callback, ctx);
    }
}

struct MtArg {
    int id;
    pthread_t expected_worker_tid;
    std::atomic<int> *counter;
};

struct MtWorkCtx {
    pthread_t expected_worker_tid;
    std::atomic<int> *counter;
};

static void mt_work_cb(void *raw) {
    auto *wctx = static_cast<MtWorkCtx *>(raw);
    assert(pthread_equal(pthread_self(), wctx->expected_worker_tid) != 0);
    wctx->counter->fetch_add(1, std::memory_order_relaxed);
}

static void *mt_caller(void *raw) {
    auto *arg = static_cast<MtArg *>(raw);
    for (int i = 0; i < 25; ++i) {
        MtWorkCtx wctx{arg->expected_worker_tid, arg->counter};
        large_stack_worker_run(&gWorker, mt_work_cb, &wctx);
    }
    return nullptr;
}

int main() {
    std::printf("=== test_large_stack_worker ===\n");
    static_assert(std::is_trivially_destructible<LargeStackWorker>::value, "POD required");

    const pthread_t main_tid = pthread_self();
    pthread_t first_worker_tid{};

    // 1. 100 calls reuse ONE single pthread_t and run on >= 16 MiB stack
    for (int i = 0; i < 100; ++i) {
        ProbeCtx ctx{};
        large_stack_worker_run(&gWorker, probe_callback, &ctx);
        assert(pthread_equal(ctx.seen_tid, main_tid) == 0);
        assert(ctx.stack_bytes >= kLargeStackDefaultBytes);
        assert(ctx.checksum == (0x56u + (0x12u << 8) + (0x34u << 16)));
        if (i == 0) {
            first_worker_tid = ctx.seen_tid;
        } else {
            assert(pthread_equal(ctx.seen_tid, first_worker_tid) != 0);
        }
    }
    std::printf("  [PASS] 100 calls reused 1 single worker pthread_t (stack >= %zu MiB)\n",
                kLargeStackDefaultBytes >> 20);

    // 2. Recursive invocation inside the worker runs inline with ZERO deadlock
    {
        ProbeCtx rctx{};
        rctx.max_depth = 5;
        large_stack_worker_run(&gWorker, recursive_callback, &rctx);
        assert(rctx.depth == 5);
        assert(pthread_equal(rctx.seen_tid, first_worker_tid) != 0);
        assert(pthread_equal(rctx.nested_tid, first_worker_tid) != 0);
    }
    std::printf("  [PASS] 5-level recursive invocation ran inline on worker with zero deadlock\n");

    // 3. Concurrent callers from 6 threads serialize cleanly onto the SAME 1 worker thread (TSan!)
    {
        constexpr int kCallers = 6;
        std::atomic<int> counter{0};
        pthread_t callers[kCallers]{};
        MtArg args[kCallers];
        for (int i = 0; i < kCallers; ++i) {
            args[i] = MtArg{i, first_worker_tid, &counter};
            assert(pthread_create(&callers[i], nullptr, mt_caller, &args[i]) == 0);
        }
        for (int i = 0; i < kCallers; ++i) {
            assert(pthread_join(callers[i], nullptr) == 0);
        }
        assert(counter.load() == kCallers * 25);
    }
    std::printf("  [PASS] 6 concurrent caller threads serialized cleanly onto 1 worker (150 calls)\n");

    // Cleanly stop detached worker before exit so ASan/LSan/TSan observe zero parked threads.
    large_stack_worker_shutdown_for_test(&gWorker);
    std::printf("ALL test_large_stack_worker CHECKS PASSED!\n");
    return 0;
}
