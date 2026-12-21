// SPDX-License-Identifier: GPL-2.0-or-later
// deck (BB_READBACK_DIRECT): the two checks that let a faulting thread read a page back itself while
// the GPU side goes on recording draws. Standalone, so tests/test_readback_guard.cpp can race it.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace VideoCore {

/// One per tracked region, used under the region's lock. The reader opens a page, copies the
/// GPU's bytes without the lock, and may only hand the page to the CPU if nothing changed its
/// GPU-modified state meanwhile. Readers take turns (one mutex), so one page is enough.
class ReadbackGuard {
public:
    void Begin(std::size_t page_) noexcept {
        page = page_;
    }
    /// The GPU-modified state of [first, end) is being set or cleared.
    void Changed(std::size_t first, std::size_t end) noexcept {
        if (first <= page && page < end) {
            page = None;
        }
    }
    /// True when the page is still as it was at Begin. Ends the readback either way.
    [[nodiscard]] bool Finish(std::size_t page_) noexcept {
        const bool unchanged = page == page_;
        page = None;
        return unchanged;
    }

private:
    static constexpr std::size_t None = ~std::size_t{0};
    std::size_t page = None;
};

/// GPU-written bindings being set up: the page is marked first, its range and tick are noted
/// after. A reader that looks in between would take the new write for an old, finished one. It
/// reads Any() after ReadbackGuard::Begin: a marking before Begin is then either still counted
/// here or has its tick noted; one after Begin ends the readback through Changed().
class GpuWriteSetup {
public:
    class Scope {
    public:
        Scope(GpuWriteSetup& setup_, bool active) noexcept : setup{active ? &setup_ : nullptr} {
            if (setup) {
                setup->count.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        ~Scope() {
            if (setup) {
                setup->count.fetch_sub(1, std::memory_order_release);
            }
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        GpuWriteSetup* setup;
    };
    [[nodiscard]] bool Any() const noexcept {
        return count.load(std::memory_order_acquire) != 0;
    }

private:
    std::atomic<std::uint32_t> count{0};
};

} // namespace VideoCore
