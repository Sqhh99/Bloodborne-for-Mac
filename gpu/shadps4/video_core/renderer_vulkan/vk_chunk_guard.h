// SPDX-FileCopyrightText: Copyright 2026 Mark Hall
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <pthread.h>

namespace Vulkan {

/// Per-thread record published while a thread holds the scheduler's recording chunk.
/// Fields are atomic so a racing thread reading them inside a race reporter has no C++ data race
/// even if the owning thread exits and re-enters its guard concurrently.
struct ChunkUser {
    std::atomic<void*> caller{nullptr};
    std::atomic<void*> thread{nullptr}; ///< pthread_t
};

[[nodiscard]] inline ChunkUser& ThisChunkUser() noexcept {
    static thread_local ChunkUser user{};
    return user;
}

[[nodiscard]] inline void* CurrentThreadHandle() noexcept {
    return (void*)(uintptr_t)pthread_self(); // a pointer (macOS) or an integer (Linux)
}

/// Reports overlapping users of a single-writer recording chunk.
/// `acq_rel` on the exchange guarantees the preceding stores to `user.caller` and `user.thread`
/// happen-before another thread observes `&user` as `other` on weakly ordered CPUs (ARM64).
struct ChunkGuard {
    using ReportFn = void (*)(const ChunkUser* other, const ChunkUser* self, void* previous_caller);

    std::atomic<ChunkUser*>& owner;

    ChunkGuard(std::atomic<ChunkUser*>& owner_, void* caller, ReportFn report) : owner{owner_} {
        ChunkUser& user = ThisChunkUser();
        // kept: a same-thread re-entry reports it
        void* const previous_caller = user.caller.load(std::memory_order_relaxed);
        user.caller.store(caller, std::memory_order_relaxed);
        user.thread.store(CurrentThreadHandle(), std::memory_order_relaxed);
        if (ChunkUser* other = owner.exchange(&user, std::memory_order_acq_rel)) {
            report(other, &user, previous_caller);
        }
    }
    ~ChunkGuard() {
        owner.store(nullptr, std::memory_order_release);
    }
    ChunkGuard(const ChunkGuard&) = delete;
    ChunkGuard& operator=(const ChunkGuard&) = delete;
};

} // namespace Vulkan
