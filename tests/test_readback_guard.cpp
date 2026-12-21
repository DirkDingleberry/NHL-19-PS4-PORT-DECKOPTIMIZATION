// SPDX-License-Identifier: GPL-2.0-or-later
// deck (BB_READBACK_DIRECT): a faulting thread reads a page back while another thread binds it for
// new GPU writes. The steps are those of BufferCache::ObtainBuffer (mark the page, note the range
// and tick, the GPU finishes later) and BufferCache::TryDirectReadback. The page may only be handed
// to the CPU with the bytes of the newest GPU write that marked it.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include "gpu/shadps4/video_core/buffer_cache/readback_guard.h"

using VideoCore::GpuWriteSetup;
using VideoCore::ReadbackGuard;

namespace {
void TestGuard() {
    ReadbackGuard guard;
    assert(!guard.Finish(3)); // never begun
    guard.Begin(3);
    guard.Changed(0, 3); // neighbours do not count
    guard.Changed(4, 9);
    assert(guard.Finish(3));
    assert(!guard.Finish(3)); // only once
    guard.Begin(3);
    guard.Changed(2, 4);
    assert(!guard.Finish(3));
    guard.Begin(3);
    guard.Changed(3, 4);
    guard.Begin(5); // the next readback starts clean
    assert(guard.Finish(5));

    GpuWriteSetup setup;
    assert(!setup.Any());
    {
        const GpuWriteSetup::Scope read_only{setup, false};
        assert(!setup.Any());
        const GpuWriteSetup::Scope a{setup, true}, b{setup, true};
        assert(setup.Any());
    }
    assert(!setup.Any());
}

void TestRace() {
    constexpr std::uint64_t Writes = 300'000;
    std::mutex region;
    ReadbackGuard guard;         // region
    bool gpu_modified = false;   // region
    std::uint64_t marked = 0;    // region: GPU writes that marked the page
    GpuWriteSetup setup;
    std::atomic<std::uint64_t> noted{0};    // tick of the newest write (WriteTicks)
    std::atomic<std::uint64_t> finished{0}; // the GPU's timeline
    std::atomic<std::uint64_t> vram{0};     // what the GPU wrote: the write's number
    std::atomic<bool> stop{false};

    std::thread gpu_side{[&] {
        for (std::uint64_t n = 1; n <= Writes; ++n) {
            {
                const GpuWriteSetup::Scope scope{setup, true};
                {
                    std::scoped_lock lk{region};
                    gpu_modified = true;
                    guard.Changed(7, 8);
                    marked = n;
                }
                if (n % 64 == 0) {
                    std::this_thread::yield();
                }
                noted.store(n, std::memory_order_release);
            }
            if (n % 32 == 0) {
                std::this_thread::yield();
            }
            vram.store(n, std::memory_order_release);
            finished.store(n, std::memory_order_release);
            if (n % 16 == 0) {
                std::this_thread::yield();
            }
        }
        stop = true;
    }};
    std::uint64_t handed_over = 0, refused = 0;
    while (!stop) {
        {
            std::scoped_lock lk{region};
            if (!gpu_modified) {
                continue;
            }
            guard.Begin(7);
        }
        if (setup.Any() || finished.load(std::memory_order_acquire) <
                               noted.load(std::memory_order_acquire)) {
            ++refused;
            continue;
        }
        const std::uint64_t copy = vram.load(std::memory_order_acquire);
        std::scoped_lock lk{region};
        if (!guard.Finish(7)) {
            ++refused;
            continue;
        }
        assert(copy == marked); // else a GPU write is lost
        gpu_modified = false;
        ++handed_over;
    }
    gpu_side.join();
    assert(handed_over != 0);
    std::printf("readback guard: %llu handed over, %llu refused\n",
                (unsigned long long)handed_over, (unsigned long long)refused);
}
} // namespace

int main() {
    TestGuard();
    TestRace();
    std::puts("readback guard: ok");
    return 0;
}
