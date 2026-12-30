// SPDX-FileCopyrightText: Copyright 2026 Mark Hall
// SPDX-License-Identifier: GPL-2.0-or-later
// Vulkan::ChunkGuard (the scheduler's recording-chunk race detector): uncontended entry/exit,
// same-thread re-entry, deterministic cross-thread overlap, first-entry publication across fresh
// threads, and sustained concurrent re-entry (build with -fsanitize=thread).
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "video_core/renderer_vulkan/vk_chunk_guard.h"

namespace {

using Vulkan::ChunkGuard;
using Vulkan::ChunkUser;
using Vulkan::CurrentThreadHandle;
using Vulkan::ThisChunkUser;

int failures = 0;

void Check(bool ok, const char* message) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", message);
    failures += !ok;
}

void* Tag(uintptr_t id) {
    return reinterpret_cast<void*>(0x10000 + id * 0x10);
}

struct CapturedReport {
    std::atomic<int> count{0};
    std::atomic<const ChunkUser*> other{nullptr};
    std::atomic<const ChunkUser*> self{nullptr};
    std::atomic<void*> other_caller{nullptr};
    std::atomic<void*> other_thread{nullptr};
    std::atomic<void*> self_caller{nullptr};
    std::atomic<void*> self_thread{nullptr};
    std::atomic<void*> previous_caller{nullptr};

    void Reset() {
        count.store(0, std::memory_order_relaxed);
        other.store(nullptr, std::memory_order_relaxed);
        self.store(nullptr, std::memory_order_relaxed);
        other_caller.store(nullptr, std::memory_order_relaxed);
        other_thread.store(nullptr, std::memory_order_relaxed);
        self_caller.store(nullptr, std::memory_order_relaxed);
        self_thread.store(nullptr, std::memory_order_relaxed);
        previous_caller.store(nullptr, std::memory_order_relaxed);
    }
};

CapturedReport g_capture;

void CaptureReport(const ChunkUser* other, const ChunkUser* self, void* previous_caller) {
    g_capture.other.store(other, std::memory_order_relaxed);
    g_capture.self.store(self, std::memory_order_relaxed);
    g_capture.other_caller.store(other->caller.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
    g_capture.other_thread.store(other->thread.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
    g_capture.self_caller.store(self->caller.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
    g_capture.self_thread.store(self->thread.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
    g_capture.previous_caller.store(previous_caller, std::memory_order_relaxed);
    g_capture.count.fetch_add(1, std::memory_order_release);
}

struct FreshRoundState {
    void* tag_a = nullptr;
    void* tag_b = nullptr;
    std::atomic<uint64_t> races{0};
    std::atomic<uint64_t> bad_fields{0};
};

FreshRoundState g_fresh;

void FreshRaceReport(const ChunkUser* other, const ChunkUser* self, void* previous_caller) {
    g_fresh.races.fetch_add(1, std::memory_order_relaxed);
    void* const other_caller = other->caller.load(std::memory_order_relaxed);
    void* const other_thread = other->thread.load(std::memory_order_relaxed);
    void* const self_caller = self->caller.load(std::memory_order_relaxed);
    void* const self_thread = self->thread.load(std::memory_order_relaxed);
    const bool valid_other_caller =
        (other_caller == g_fresh.tag_a || other_caller == g_fresh.tag_b) &&
        other_caller != self_caller;
    if (other == self || !other_thread || other_thread == self_thread || !valid_other_caller ||
        self_thread != CurrentThreadHandle() || previous_caller != nullptr) {
        g_fresh.bad_fields.fetch_add(1, std::memory_order_relaxed);
    }
}

constexpr int kStressThreads = 4;
constexpr uintptr_t kStressTagMin = 0x10000;
constexpr uintptr_t kStressTagMax = 0x1000000;

struct StressState {
    std::array<void*, kStressThreads> handles{};
    std::atomic<uint64_t> races{0};
    std::atomic<uint64_t> bad_fields{0};
};

StressState g_stress;

void StressRaceReport(const ChunkUser* other, const ChunkUser* self, void* /*previous_caller*/) {
    g_stress.races.fetch_add(1, std::memory_order_relaxed);
    void* const other_caller = other->caller.load(std::memory_order_relaxed);
    void* const other_thread = other->thread.load(std::memory_order_relaxed);
    const auto caller_addr = reinterpret_cast<uintptr_t>(other_caller);
    bool known_thread = false;
    for (void* h : g_stress.handles) {
        if (other_thread == h) {
            known_thread = true;
            break;
        }
    }
    if (other == self || !other_thread || !known_thread || caller_addr < kStressTagMin ||
        caller_addr >= kStressTagMax) {
        g_stress.bad_fields.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

int main() {
    // 1. Uncontended enter and exit.
    {
        std::atomic<ChunkUser*> owner{nullptr};
        g_capture.Reset();
        {
            const ChunkGuard guard{owner, Tag(1), &CaptureReport};
            Check(owner.load(std::memory_order_acquire) == &ThisChunkUser() &&
                      ThisChunkUser().caller.load(std::memory_order_relaxed) == Tag(1) &&
                      ThisChunkUser().thread.load(std::memory_order_relaxed) ==
                          CurrentThreadHandle() &&
                      g_capture.count.load(std::memory_order_acquire) == 0,
                  "uncontended ChunkGuard publishes caller/thread without reporting a race");
        }
        Check(owner.load(std::memory_order_acquire) == nullptr,
              "ChunkGuard destructor clears owner");
    }

    // 2. Same-thread re-entry reports both inner caller and previous outer caller.
    {
        std::atomic<ChunkUser*> owner{nullptr};
        g_capture.Reset();
        {
            const ChunkGuard outer{owner, Tag(2), &CaptureReport};
            const ChunkGuard inner{owner, Tag(3), &CaptureReport};
        }
        Check(g_capture.count.load(std::memory_order_acquire) == 1 &&
                  g_capture.other.load(std::memory_order_relaxed) == &ThisChunkUser() &&
                  g_capture.self.load(std::memory_order_relaxed) == &ThisChunkUser() &&
                  g_capture.self_caller.load(std::memory_order_relaxed) == Tag(3) &&
                  g_capture.previous_caller.load(std::memory_order_relaxed) == Tag(2) &&
                  g_capture.self_thread.load(std::memory_order_relaxed) == CurrentThreadHandle(),
              "same-thread re-entry reports previous_caller and self");
    }

    // 3. Deterministic cross-thread overlap reports the holding thread's caller and handle.
    {
        std::atomic<ChunkUser*> owner{nullptr};
        std::atomic<bool> holder_inside{false};
        std::atomic<bool> racer_done{false};
        std::atomic<void*> holder_handle{nullptr};
        std::atomic<void*> racer_handle{nullptr};
        g_capture.Reset();

        std::thread holder([&] {
            holder_handle.store(CurrentThreadHandle(), std::memory_order_release);
            const ChunkGuard guard{owner, Tag(10), &CaptureReport};
            holder_inside.store(true, std::memory_order_release);
            while (!racer_done.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        });

        std::thread racer([&] {
            racer_handle.store(CurrentThreadHandle(), std::memory_order_release);
            while (!holder_inside.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            {
                const ChunkGuard guard{owner, Tag(11), &CaptureReport};
            }
            racer_done.store(true, std::memory_order_release);
        });

        holder.join();
        racer.join();

        Check(g_capture.count.load(std::memory_order_acquire) == 1 &&
                  g_capture.other.load(std::memory_order_relaxed) !=
                      g_capture.self.load(std::memory_order_relaxed) &&
                  g_capture.other_caller.load(std::memory_order_relaxed) == Tag(10) &&
                  g_capture.other_thread.load(std::memory_order_relaxed) ==
                      holder_handle.load(std::memory_order_acquire) &&
                  g_capture.self_caller.load(std::memory_order_relaxed) == Tag(11) &&
                  g_capture.self_thread.load(std::memory_order_relaxed) ==
                      racer_handle.load(std::memory_order_acquire),
              "cross-thread overlap reports holding thread's caller and handle");
    }

    // 4. First-entry publication visibility across fresh threads (uninitialized TLS ChunkUser).
    {
        g_fresh.races.store(0, std::memory_order_relaxed);
        g_fresh.bad_fields.store(0, std::memory_order_relaxed);

        for (int round = 0; round < 200; ++round) {
            std::atomic<ChunkUser*> owner{nullptr};
            std::atomic<int> ready{0};
            std::atomic<bool> go{false};
            std::atomic<int> inside{0};
            std::atomic<int> done{0};
            g_fresh.tag_a = Tag(100 + round * 2);
            g_fresh.tag_b = Tag(100 + round * 2 + 1);

            auto worker = [&](void* caller_tag) {
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) {
                }
                {
                    // No synchronization between the two threads' ChunkGuard entries except
                    // owner.exchange() itself; `inside` only keeps the winner from leaving early.
                    const ChunkGuard guard{owner, caller_tag, &FreshRaceReport};
                    inside.fetch_add(1, std::memory_order_release);
                    while (inside.load(std::memory_order_acquire) < 2) {
                    }
                }
                done.fetch_add(1, std::memory_order_release);
                while (done.load(std::memory_order_acquire) < 2) {
                }
            };

            std::thread t1(worker, g_fresh.tag_a);
            std::thread t2(worker, g_fresh.tag_b);
            while (ready.load(std::memory_order_acquire) < 2) {
                std::this_thread::yield();
            }
            go.store(true, std::memory_order_release);
            t1.join();
            t2.join();
        }

        Check(g_fresh.races.load(std::memory_order_acquire) == 200 &&
                  g_fresh.bad_fields.load(std::memory_order_acquire) == 0,
              "fresh-thread first-entry races never observe null or stale ChunkUser fields");
    }

    // 5. Sustained multi-thread contention with concurrent guard exit and re-entry.
    {
        std::atomic<ChunkUser*> owner{nullptr};
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<int> done{0};
        g_stress.races.store(0, std::memory_order_relaxed);
        g_stress.bad_fields.store(0, std::memory_order_relaxed);

        std::vector<std::thread> threads;
        threads.reserve(kStressThreads);
        for (int tid = 0; tid < kStressThreads; ++tid) {
            threads.emplace_back([&, tid] {
                g_stress.handles[tid] = CurrentThreadHandle();
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 4000; ++i) {
                    void* const caller_tag = Tag(1000 + tid * 4000 + i);
                    const ChunkGuard guard{owner, caller_tag, &StressRaceReport};
                    for (int spin = 0; spin < 8; ++spin) {
                        std::atomic_signal_fence(std::memory_order_relaxed);
                    }
                }
                done.fetch_add(1, std::memory_order_release);
                while (done.load(std::memory_order_acquire) < kStressThreads) {
                    std::this_thread::yield();
                }
            });
        }
        while (ready.load(std::memory_order_acquire) < kStressThreads) {
            std::this_thread::yield();
        }
        go.store(true, std::memory_order_release);
        for (auto& t : threads) {
            t.join();
        }

        Check(g_stress.races.load(std::memory_order_acquire) > 0 &&
                  g_stress.bad_fields.load(std::memory_order_acquire) == 0,
              "sustained concurrent re-entry observes only valid handles and callers");
    }

    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
