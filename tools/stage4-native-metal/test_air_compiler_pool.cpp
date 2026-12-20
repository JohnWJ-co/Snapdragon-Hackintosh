// SPDX-License-Identifier: MIT
// Host + ASan/UBSan + TSan stress test for X1EAirCompilerPool.hpp.
#include "X1EAirCompilerPool.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <vector>

using x1e_air_pool::AirCompilerPool;

struct FakeCompiler {
    uint32_t id;
    uint32_t chipId;
    std::atomic<int> activeUsers{0};
    uint64_t compileCount{0}; // non-atomic: TSan will flag any concurrent access!
};

struct FakeFactory {
    std::atomic<uint32_t> nextId{1};
    std::atomic<uint32_t> created{0};
    std::atomic<uint32_t> destroyed{0};
    std::atomic<int> failCreates{0};

    static bool create(uint32_t chipId, FakeCompiler **out, void *ctx) {
        auto *f = static_cast<FakeFactory *>(ctx);
        if (f->failCreates.load(std::memory_order_acquire) != 0) {
            *out = nullptr;
            return false;
        }
        auto *c = new FakeCompiler{};
        c->id = f->nextId.fetch_add(1u, std::memory_order_relaxed);
        c->chipId = chipId;
        f->created.fetch_add(1u, std::memory_order_relaxed);
        *out = c;
        return true;
    }

    static void destroy(FakeCompiler *c, void *ctx) {
        auto *f = static_cast<FakeFactory *>(ctx);
        assert(c != nullptr);
        assert(c->activeUsers.load(std::memory_order_acquire) == 0);
        f->destroyed.fetch_add(1u, std::memory_order_relaxed);
        delete c;
    }
};

static uint64_t mono_ns() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

static void test_env_parser() {
    using Pool = AirCompilerPool<FakeCompiler>;
    assert(Pool::parseWorkerCount(nullptr) == 4u);
    assert(Pool::parseWorkerCount("") == 4u);
    assert(Pool::parseWorkerCount("abc") == 4u);
    assert(Pool::parseWorkerCount("4x") == 4u);
    assert(Pool::parseWorkerCount("0") == 1u);
    assert(Pool::parseWorkerCount("1") == 1u);
    assert(Pool::parseWorkerCount("2") == 2u);
    assert(Pool::parseWorkerCount("4") == 4u);
    assert(Pool::parseWorkerCount("8") == 8u);
    assert(Pool::parseWorkerCount("99") == 8u);
    printf("PASS: test_env_parser\n");
}

static void test_warm_reuse_and_idle_teardown() {
    FakeFactory fac;
    AirCompilerPool<FakeCompiler> pool;
    assert(pool.init(4u, &FakeFactory::create, &FakeFactory::destroy, &fac));
    assert(!pool.hasAnyAlive());

    // Sequential acquires must reuse slot 0 rather than creating 4 compilers.
    bool needArm = false;
    auto l1 = pool.acquire(0x43050a01u, 1000ULL);
    assert(l1.valid() && l1.slot == 0);
    pool.release(l1, 1100ULL, &needArm);
    assert(needArm);
    assert(fac.created.load() == 1u);
    assert(pool.aliveCount() == 1u);

    bool needArm2 = true;
    auto l2 = pool.acquire(0x43050a01u, 1200ULL);
    assert(l2.valid() && l2.slot == 0 && l2.compiler == l1.compiler);
    pool.release(l2, 1300ULL, &needArm2);
    assert(!needArm2); // timer already armed
    assert(fac.created.load() == 1u);

    // Teardown before idleNs (500ns) -> rearm with remaining 300ns, 0 destroyed.
    uint64_t rearm = 0ULL;
    assert(pool.teardownIdle(1500ULL, 500ULL, &rearm) == 0u);
    assert(rearm == 300ULL);
    assert(pool.hasAnyAlive());

    // Teardown at >= 1300 + 500 -> destroys slot 0, rearm == 0.
    assert(pool.teardownIdle(1800ULL, 500ULL, &rearm) == 1u);
    assert(rearm == 0ULL);
    assert(!pool.hasAnyAlive());
    assert(fac.destroyed.load() == 1u);

    // Touch recreates and arms timer again.
    bool needArm3 = false;
    assert(pool.touch(0x43050a01u, 2000ULL, &needArm3));
    assert(needArm3);
    assert(pool.hasAnyAlive());
    assert(fac.created.load() == 2u);

    // Create failure leaves slot clean & reusable.
    auto hold = pool.acquire(0x43050a01u, 2100ULL);
    assert(hold.valid());
    fac.failCreates.store(1, std::memory_order_release);
    auto failLease = pool.acquire(0x43050a01u, 2200ULL);
    assert(!failLease.valid());
    fac.failCreates.store(0, std::memory_order_release);
    auto ok2 = pool.acquire(0x43050a01u, 2300ULL);
    assert(ok2.valid() && ok2.slot != hold.slot);

    // Teardown while 2 slots in-use must skip both and rearm.
    assert(pool.teardownIdle(999999ULL, 500ULL, &rearm) == 0u);
    assert(rearm == 500ULL);

    pool.release(hold, 3000ULL, &needArm);
    pool.release(ok2, 3300ULL, &needArm);
    // Partial teardown: at 3600ns with idleNs=500ns, hold (3000) expires, ok2 (3300) has 200ns left!
    assert(pool.teardownIdle(3600ULL, 500ULL, &rearm) == 1u);
    assert(rearm == 200ULL);
    assert(pool.aliveCount() == 1u);

    // Shutdown destroys remaining compiler cleanly.
    pool.shutdown();
    assert(fac.created.load() == fac.destroyed.load());
    printf("PASS: test_warm_reuse_and_idle_teardown (created=%u destroyed=%u)\n",
           fac.created.load(), fac.destroyed.load());
}

static void test_workers_one_serial() {
    FakeFactory fac;
    AirCompilerPool<FakeCompiler> pool;
    assert(pool.init(1u, &FakeFactory::create, &FakeFactory::destroy, &fac));

    std::atomic<int> cur{0};
    std::atomic<int> maxConc{0};
    constexpr int kThreads = 4;
    constexpr int kIters = 80;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < kIters; ++i) {
                auto lease = pool.acquire(0x43050a01u, mono_ns());
                assert(lease.valid() && lease.slot == 0);
                int c = cur.fetch_add(1, std::memory_order_acq_rel) + 1;
                int prev = maxConc.load(std::memory_order_relaxed);
                while (c > prev && !maxConc.compare_exchange_weak(prev, c)) {}
                lease.compiler->compileCount += 1ULL;
                std::this_thread::sleep_for(std::chrono::microseconds(20));
                cur.fetch_sub(1, std::memory_order_acq_rel);
                bool needArm = false;
                pool.release(lease, mono_ns(), &needArm);
            }
        });
    }
    for (auto &th : threads) th.join();
    assert(maxConc.load() == 1);
    assert(fac.created.load() == 1u);
    pool.shutdown();
    assert(fac.destroyed.load() == 1u);
    printf("PASS: test_workers_one_serial (maxConcurrent=%d)\n", maxConc.load());
}

static void test_8threads_x_200_concurrent_with_teardown() {
    FakeFactory fac;
    AirCompilerPool<FakeCompiler> pool;
    assert(pool.init(4u, &FakeFactory::create, &FakeFactory::destroy, &fac));

    std::atomic<int> cur{0};
    std::atomic<int> maxConc{0};
    std::atomic<uint64_t> totalCompiles{0};
    std::atomic<bool> stopReaper{false};
    std::atomic<uint64_t> reapedTotal{0};

    // Concurrent idle reaper thread with aggressive 1ms TTL to stress teardown-vs-acquire races!
    std::thread reaper([&]() {
        while (!stopReaper.load(std::memory_order_acquire)) {
            uint64_t rearm = 0ULL;
            reapedTotal.fetch_add(pool.teardownIdle(mono_ns(), 1000ULL * 1000ULL, &rearm),
                                  std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    });

    constexpr int kThreads = 8;
    constexpr int kIters = 200;
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < kIters; ++i) {
                auto lease = pool.acquire(0x43050a01u, mono_ns());
                assert(lease.valid());
                assert(lease.slot >= 0 && lease.slot < 4);
                int prevUsers = lease.compiler->activeUsers.fetch_add(1, std::memory_order_acq_rel);
                assert(prevUsers == 0); // strictly exclusive per compiler handle!

                int c = cur.fetch_add(1, std::memory_order_acq_rel) + 1;
                int prevMax = maxConc.load(std::memory_order_relaxed);
                while (c > prevMax && !maxConc.compare_exchange_weak(prevMax, c)) {}
                assert(c <= 4);

                // Non-atomic mutation inside exclusive handle (TSan checks exclusivity).
                lease.compiler->compileCount += 1ULL;
                // Sleep briefly so all 4 slots reliably overlap concurrently.
                if (i < 40) {
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                } else if ((i + t) % 17 == 0) {
                    std::this_thread::sleep_for(std::chrono::microseconds(1500));
                }

                cur.fetch_sub(1, std::memory_order_acq_rel);
                int afterUsers = lease.compiler->activeUsers.fetch_sub(1, std::memory_order_acq_rel) - 1;
                assert(afterUsers == 0);
                totalCompiles.fetch_add(1ULL, std::memory_order_relaxed);

                bool needArm = false;
                pool.release(lease, mono_ns(), &needArm);
            }
        });
    }
    for (auto &w : workers) w.join();
    stopReaper.store(true, std::memory_order_release);
    reaper.join();

    assert(totalCompiles.load() == static_cast<uint64_t>(kThreads * kIters));
    assert(maxConc.load() == 4);

    // Also test holdAllSlots saturation helper.
    std::atomic<bool> held{false};
    pool.holdAllSlots([&]() { held.store(true, std::memory_order_release); });
    assert(held.load());

    pool.shutdown();
    assert(fac.created.load() == fac.destroyed.load());
    assert(!pool.hasAnyAlive());
    printf("PASS: test_8threads_x_200_concurrent_with_teardown (total=%llu maxConc=%d created=%u destroyed=%u reaped=%llu)\n",
           (unsigned long long)totalCompiles.load(),
           maxConc.load(),
           fac.created.load(),
           fac.destroyed.load(),
           (unsigned long long)reapedTotal.load());
}

int main() {
    test_env_parser();
    test_warm_reuse_and_idle_teardown();
    test_workers_one_serial();
    test_8threads_x_200_concurrent_with_teardown();
    printf("ALL X1EAirCompilerPool TESTS PASSED!\n");
    return 0;
}
