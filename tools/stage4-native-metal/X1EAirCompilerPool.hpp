// SPDX-License-Identifier: MIT
// X1EAirCompilerPool.hpp — Lock-striped bounded pool of independent NmAirCompiler handles.
// Standalone C++17 + POSIX pthreads header (zero ObjC / XNU / Metal dependencies) so it can
// be unit-tested and TSan/ASan/UBSan-verified directly on Linux hosts as well as compiled
// into arm64e NativeAdrenoMetalV2.bundle.
#pragma once

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

namespace x1e_air_pool {

template <typename CompilerT>
class AirCompilerPool {
public:
    static constexpr uint32_t kMinWorkers = 1u;
    static constexpr uint32_t kDefaultWorkers = 4u;
    static constexpr uint32_t kMaxWorkers = 8u;

    using CreateFn = bool (*)(uint32_t chipId, CompilerT **outCompiler, void *ctx);
    using DestroyFn = void (*)(CompilerT *compiler, void *ctx);

    struct Lease {
        int slot = -1;
        CompilerT *compiler = nullptr;
        bool valid() const noexcept { return slot >= 0 && compiler != nullptr; }
    };

    static inline uint32_t parseWorkerCount(const char *env) noexcept {
        if (!env || env[0] == '\0') {
            return kDefaultWorkers;
        }
        char *endp = nullptr;
        unsigned long long parsed = strtoull(env, &endp, 10);
        if (!endp || endp == env || *endp != '\0') {
            return kDefaultWorkers;
        }
        if (parsed < kMinWorkers) {
            return kMinWorkers;
        }
        if (parsed > kMaxWorkers) {
            return kMaxWorkers;
        }
        return static_cast<uint32_t>(parsed);
    }

    static inline uint32_t clampWorkerCount(uint32_t workers) noexcept {
        if (workers < kMinWorkers) return kMinWorkers;
        if (workers > kMaxWorkers) return kMaxWorkers;
        return workers;
    }

    AirCompilerPool() noexcept = default;
    AirCompilerPool(const AirCompilerPool &) = delete;
    AirCompilerPool &operator=(const AirCompilerPool &) = delete;

    ~AirCompilerPool() noexcept {
        shutdown();
    }

    bool init(uint32_t maxWorkers, CreateFn createFn, DestroyFn destroyFn, void *cbCtx = nullptr) noexcept {
        if (initialized_) {
            return true;
        }
        if (pthread_mutex_init(&mu_, nullptr) != 0) {
            return false;
        }
        if (pthread_cond_init(&cv_, nullptr) != 0) {
            pthread_mutex_destroy(&mu_);
            return false;
        }
        if (pthread_mutex_init(&lifecycleMu_, nullptr) != 0) {
            pthread_cond_destroy(&cv_);
            pthread_mutex_destroy(&mu_);
            return false;
        }
        maxWorkers_ = clampWorkerCount(maxWorkers);
        createFn_ = createFn;
        destroyFn_ = destroyFn;
        cbCtx_ = cbCtx;
        teardownPending_ = false;
        for (uint32_t i = 0; i < kMaxWorkers; ++i) {
            slots_[i].compiler = nullptr;
            slots_[i].inUse = false;
            slots_[i].lastUseNs = 0ULL;
        }
        initialized_ = true;
        return true;
    }

    void shutdown() noexcept {
        if (!initialized_) {
            return;
        }
        (void)destroyAll();
        pthread_mutex_destroy(&lifecycleMu_);
        pthread_cond_destroy(&cv_);
        pthread_mutex_destroy(&mu_);
        initialized_ = false;
    }

    uint32_t maxWorkers() const noexcept {
        return maxWorkers_;
    }

    // Acquire an exclusive compiler handle for the calling thread.
    // Lazy compiler creation runs strictly OUTSIDE `mu_` so concurrent callers
    // and idle teardown never serialize on compiler initialization.
    Lease acquire(uint32_t chipId, uint64_t nowNs) noexcept {
        if (!initialized_) {
            return Lease{};
        }
        pthread_mutex_lock(&mu_);
        int chosen = -1;
        for (;;) {
            int warmIdle = -1;
            int coldIdle = -1;
            for (uint32_t i = 0; i < maxWorkers_; ++i) {
                if (!slots_[i].inUse) {
                    if (slots_[i].compiler != nullptr) {
                        warmIdle = static_cast<int>(i);
                        break;
                    }
                    if (coldIdle < 0) {
                        coldIdle = static_cast<int>(i);
                    }
                }
            }
            chosen = (warmIdle >= 0) ? warmIdle : coldIdle;
            if (chosen >= 0) {
                break;
            }
            pthread_cond_wait(&cv_, &mu_);
        }
        slots_[chosen].inUse = true;
        slots_[chosen].lastUseNs = nowNs;
        CompilerT *existing = slots_[chosen].compiler;
        pthread_mutex_unlock(&mu_);

        if (existing != nullptr) {
            return Lease{chosen, existing};
        }

        CompilerT *created = nullptr;
        bool ok = false;
        if (createFn_ != nullptr) {
            // Serialize Mesa ir3_compiler_create / glsl_type_singleton_init_or_ref across cold
            // slots (Mesa's util_call_once fast-path uses relaxed load on ARM64). Runs strictly
            // outside `mu_` so warm acquires and concurrent nm_air_compile() never wait on it.
            pthread_mutex_lock(&lifecycleMu_);
            ok = createFn_(chipId, &created, cbCtx_) && (created != nullptr);
            pthread_mutex_unlock(&lifecycleMu_);
        }

        pthread_mutex_lock(&mu_);
        if (ok) {
            slots_[chosen].compiler = created;
            slots_[chosen].lastUseNs = nowNs;
            pthread_mutex_unlock(&mu_);
            return Lease{chosen, created};
        }
        slots_[chosen].inUse = false;
        pthread_cond_signal(&cv_);
        pthread_mutex_unlock(&mu_);
        return Lease{};
    }

    void release(const Lease &lease, uint64_t nowNs, bool *outNeedArmTeardown) noexcept {
        if (outNeedArmTeardown) {
            *outNeedArmTeardown = false;
        }
        if (!initialized_ || lease.slot < 0 || static_cast<uint32_t>(lease.slot) >= maxWorkers_) {
            return;
        }
        pthread_mutex_lock(&mu_);
        slots_[lease.slot].lastUseNs = nowNs;
        slots_[lease.slot].inUse = false;
        if (!teardownPending_ && anyAliveLocked()) {
            teardownPending_ = true;
            if (outNeedArmTeardown) {
                *outNeedArmTeardown = true;
            }
        }
        pthread_cond_signal(&cv_);
        pthread_mutex_unlock(&mu_);
    }

    // Reap idle slots whose age >= idleNs. Never touches in-use slots.
    // Destroys detached compiler instances strictly OUTSIDE `mu_`.
    // If any slots remain alive or in-use, sets `*outRearmDelayNs > 0` and keeps
    // `teardownPending_ = true` so the caller rearms one timer without races.
    uint32_t teardownIdle(uint64_t nowNs, uint64_t idleNs, uint64_t *outRearmDelayNs) noexcept {
        if (outRearmDelayNs) {
            *outRearmDelayNs = 0ULL;
        }
        if (!initialized_) {
            return 0u;
        }
        CompilerT *toDestroy[kMaxWorkers]{};
        uint32_t destroyCount = 0u;
        uint64_t minRemainingNs = 0ULL;
        bool anyRemaining = false;

        pthread_mutex_lock(&mu_);
        for (uint32_t i = 0; i < kMaxWorkers; ++i) {
            if (slots_[i].inUse) {
                anyRemaining = true;
                if (minRemainingNs == 0ULL || idleNs < minRemainingNs) {
                    minRemainingNs = idleNs;
                }
                continue;
            }
            if (slots_[i].compiler != nullptr) {
                const uint64_t lastNs = slots_[i].lastUseNs;
                if (nowNs < lastNs) {
                    anyRemaining = true;
                    if (minRemainingNs == 0ULL || idleNs < minRemainingNs) {
                        minRemainingNs = idleNs;
                    }
                } else if ((nowNs - lastNs) < idleNs) {
                    const uint64_t rem = idleNs - (nowNs - lastNs);
                    anyRemaining = true;
                    if (minRemainingNs == 0ULL || rem < minRemainingNs) {
                        minRemainingNs = rem;
                    }
                } else {
                    toDestroy[destroyCount++] = slots_[i].compiler;
                    slots_[i].compiler = nullptr;
                    slots_[i].lastUseNs = 0ULL;
                }
            }
        }
        if (anyRemaining) {
            teardownPending_ = true;
            if (outRearmDelayNs) {
                *outRearmDelayNs = (minRemainingNs > 0ULL) ? minRemainingNs : idleNs;
            }
        } else {
            teardownPending_ = false;
        }
        pthread_mutex_unlock(&mu_);

        if (destroyFn_ && destroyCount > 0u) {
            pthread_mutex_lock(&lifecycleMu_);
            for (uint32_t k = 0; k < destroyCount; ++k) {
                destroyFn_(toDestroy[k], cbCtx_);
            }
            pthread_mutex_unlock(&lifecycleMu_);
        }
        return destroyCount;
    }

    uint32_t destroyAll() noexcept {
        if (!initialized_) {
            return 0u;
        }
        CompilerT *toDestroy[kMaxWorkers]{};
        uint32_t destroyCount = 0u;

        pthread_mutex_lock(&mu_);
        for (uint32_t i = 0; i < kMaxWorkers; ++i) {
            if (slots_[i].compiler != nullptr) {
                toDestroy[destroyCount++] = slots_[i].compiler;
                slots_[i].compiler = nullptr;
            }
            slots_[i].inUse = false;
            slots_[i].lastUseNs = 0ULL;
        }
        teardownPending_ = false;
        pthread_mutex_unlock(&mu_);

        if (destroyFn_ && destroyCount > 0u) {
            pthread_mutex_lock(&lifecycleMu_);
            for (uint32_t k = 0; k < destroyCount; ++k) {
                destroyFn_(toDestroy[k], cbCtx_);
            }
            pthread_mutex_unlock(&lifecycleMu_);
        }
        return destroyCount;
    }

    bool hasAnyAlive() noexcept {
        if (!initialized_) return false;
        pthread_mutex_lock(&mu_);
        const bool alive = anyAliveLocked();
        pthread_mutex_unlock(&mu_);
        return alive;
    }

    uint32_t aliveCount() noexcept {
        if (!initialized_) return 0u;
        pthread_mutex_lock(&mu_);
        uint32_t count = 0u;
        for (uint32_t i = 0; i < kMaxWorkers; ++i) {
            if (slots_[i].compiler != nullptr) {
                ++count;
            }
        }
        pthread_mutex_unlock(&mu_);
        return count;
    }

    bool touch(uint32_t chipId, uint64_t nowNs, bool *outNeedArmTeardown) noexcept {
        if (outNeedArmTeardown) {
            *outNeedArmTeardown = false;
        }
        Lease lease = acquire(chipId, nowNs);
        if (!lease.valid()) {
            return false;
        }
        release(lease, nowNs, outNeedArmTeardown);
        return true;
    }

    // Host-test helper: atomically reserves all `maxWorkers_` slots so the pool is
    // completely saturated while `fn()` runs OUTSIDE `mu_`, then releases them all.
    template <typename Fn>
    void holdAllSlots(Fn &&fn) noexcept {
        if (!initialized_) {
            return;
        }
        pthread_mutex_lock(&mu_);
        for (;;) {
            bool anyBusy = false;
            for (uint32_t i = 0; i < maxWorkers_; ++i) {
                if (slots_[i].inUse) {
                    anyBusy = true;
                    break;
                }
            }
            if (!anyBusy) {
                break;
            }
            pthread_cond_wait(&cv_, &mu_);
        }
        for (uint32_t i = 0; i < maxWorkers_; ++i) {
            slots_[i].inUse = true;
        }
        pthread_mutex_unlock(&mu_);

        fn();

        pthread_mutex_lock(&mu_);
        for (uint32_t i = 0; i < maxWorkers_; ++i) {
            slots_[i].inUse = false;
        }
        pthread_cond_broadcast(&cv_);
        pthread_mutex_unlock(&mu_);
    }

private:
    struct Slot {
        CompilerT *compiler = nullptr;
        bool inUse = false;
        uint64_t lastUseNs = 0ULL;
    };

    bool anyAliveLocked() const noexcept {
        for (uint32_t i = 0; i < kMaxWorkers; ++i) {
            if (slots_[i].compiler != nullptr) {
                return true;
            }
        }
        return false;
    }

    pthread_mutex_t mu_{};
    pthread_mutex_t lifecycleMu_{};
    pthread_cond_t cv_{};
    bool initialized_ = false;
    uint32_t maxWorkers_ = kDefaultWorkers;
    bool teardownPending_ = false;
    Slot slots_[kMaxWorkers]{};
    CreateFn createFn_ = nullptr;
    DestroyFn destroyFn_ = nullptr;
    void *cbCtx_ = nullptr;
};

} // namespace x1e_air_pool
