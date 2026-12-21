// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "bbport_toggles.h"
#include "common/div_ceil.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"

#ifdef __unix__
#include "common/adaptive_mutex.h"
#else
#include "common/spin_lock.h"
#endif
#include "common/debug.h"
#include "common/types.h"
#include "video_core/buffer_cache/readback_guard.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/page_manager.h"

namespace VideoCore {

#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
using LockType = Common::AdaptiveMutex;
#else
using LockType = Common::SpinLock;
#endif

/**
 * Allows tracking CPU and GPU modification of pages in a contigious 16MB virtual address region.
 * Information is stored in bitsets for spacial locality and fast update of single pages.
 */
class RegionManager {
public:
    explicit RegionManager(PageManager* tracker_, VAddr cpu_addr_)
        : tracker{tracker_}, cpu_addr{cpu_addr_} {
        cpu.Fill();
        gpu.Clear();
        writeable.Fill();
        readable.Fill();
    }
    explicit RegionManager() = default;

    void SetCpuAddress(VAddr new_cpu_addr) {
        cpu_addr = new_cpu_addr;
    }

    VAddr GetCpuAddr() const {
        return cpu_addr;
    }

    static constexpr size_t SanitizeAddress(size_t address) {
        return static_cast<size_t>(std::max<s64>(static_cast<s64>(address), 0LL));
    }

    template <Type type>
    RegionBits& GetRegionBits() noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    template <Type type>
    const RegionBits& GetRegionBits() const noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    /**
     * Change the state of a range of pages
     *
     * @param dirty_addr    Base address to mark or unmark as modified
     * @param size          Size in bytes to mark or unmark as modified
     */
    template <Type type, bool enable>
    void ChangeRegionState(u64 dirty_addr, u64 size) noexcept(type == Type::GPU) {
        RENDERER_TRACE;
        const size_t offset = dirty_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        if constexpr (type == Type::GPU) {
            readback_guard.Changed(start_page, end_page); // deck (BB_READBACK_DIRECT)
        }
        if constexpr (type == Type::CPU && enable) {
            CountWriteFaults(start_page, end_page);
            last_cpu_write_frame = BbStats::frame_number.load(std::memory_order_relaxed);
            NotePreuploadChurn();
        }
        if constexpr (enable) {
            bits.SetRange(start_page, end_page);
        } else {
            bits.UnsetRange(start_page, end_page);
        }
        if constexpr (type == Type::GPU && enable) {
            DropHotPages(start_page, end_page); // deck (BB_HOT_PAGES=2)
        }
        if constexpr (type == Type::CPU) {
            UpdateProtection<!enable, false>();
        } else if (EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise) {
            UpdateProtection<enable, true>();
        }
    }

    /// bbport: after a guest write fault, also unprotects the other pages of the window that
    /// are protected for CPU writes and hold no GPU-modified data (see MarkFaultWindow).
    void ExtendWriteFault(VAddr window_addr, u64 size) {
        const size_t offset = window_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }
        RegionBits add(~(gpu | writeable), start_page, end_page);
        if (add.None()) {
            return;
        }
        cpu |= add;
        UpdateProtection<false, false>();
    }

    /**
     * Loop over each page in the given range, turn off those bits and notify the tracker if
     * needed. Call the given function on each turned off range.
     *
     * @param query_cpu_range Base CPU address to loop over
     * @param size            Size in bytes of the CPU range to loop over
     * @param func            Function to call for each turned off region
     */
    template <Type type, bool clear>
    void ForEachModifiedRange(VAddr query_cpu_range, s64 size, auto&& func) {
        RENDERER_TRACE;
        const size_t offset = query_cpu_range - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        // bbport: nothing modified in the range means nothing to clear or re-protect (CPU bits
        // always match `writeable` after a change); this runs for every buffer binding, so
        // it is checked before building the range mask.
        if (type == Type::CPU && !bits.AnyInRange(start_page, end_page) &&
            !BbToggle::Disabled(BbToggle::PageTrackingEarlyExit)) {
            return;
        }
        RegionBits mask(bits, start_page, end_page);

        if constexpr (clear) {
            if constexpr (type == Type::GPU) {
                readback_guard.Changed(start_page, end_page); // deck (BB_READBACK_DIRECT)
            }
            bits.UnsetRange(start_page, end_page);
            if constexpr (type == Type::CPU) {
                KeepHotPagesModified(start_page, end_page);
                UpdateProtection<true, false>();
            } else if (EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Disabled) {
                UpdateProtection<false, true>();
            }
        }

        for (const auto& [start, end] : mask) {
            func(cpu_addr + start * TRACKER_BYTES_PER_PAGE, (end - start) * TRACKER_BYTES_PER_PAGE);
        }
    }

    /**
     * Returns true when a region has been modified
     *
     * @param offset Offset in bytes from the start of the buffer
     * @param size   Size in bytes of the region to query for modifications
     */
    template <Type type>
    [[nodiscard]] bool IsRegionModified(u64 offset, u64 size) noexcept {
        RENDERER_TRACE;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return false;
        }

        const RegionBits& bits = GetRegionBits<type>();
        return bits.AnyInRange(start_page, end_page);
    }

    /// bbport (pre-upload): whether some page is CPU-modified but not GPU-modified.
    [[nodiscard]] bool HasCpuOnlyPages() const noexcept {
        return (cpu & ~gpu).Any();
    }
    /// bbport (pre-upload): the frame of the newest guest write seen in this region.
    u32 last_cpu_write_frame = 0;
    /// bbport (pre-upload): when it was last pre-uploaded, and no pre-upload before this frame:
    /// a region the game writes again soon after a pre-upload backs off, longer each time.
    u32 preupload_frame = 0;
    u32 preupload_backoff_until = 0;
    u8 preupload_strikes = 0;
    u32 preupload_count = 0;
    void NotePreuploadChurn() noexcept {
        constexpr u32 ChurnFrames = 600; // ~10 s: regions the game rewrites every few seconds
        if (preupload_frame == 0 || last_cpu_write_frame - preupload_frame > ChurnFrames) {
            return;
        }
        // One quick rewrite may be the game loading new data there (worth pre-uploading); from
        // the second on it is data it rewrites now and then.
        preupload_strikes = std::min<u8>(preupload_strikes + 1, 7);
        if (preupload_strikes >= 2) {
            preupload_backoff_until = last_cpu_write_frame + (240u << (preupload_strikes - 1));
        }
        preupload_frame = 0;
    }

    LockType lock;
    ReadbackGuard readback_guard; ///< deck (BB_READBACK_DIRECT), under lock

private:
    /**
     * Notify tracker about changes in the CPU tracking state of a word in the buffer
     *
     * @param word_index   Index to the word to notify to the tracker
     * @param current_bits Current state of the word
     * @param new_bits     New state of the word
     *
     * @tparam track True when the tracker should start tracking the new pages
     */
    template <bool track, bool is_read>
    void UpdateProtection() {
        RENDERER_TRACE;
        // deck: counted by cause (BbStats::ReportProtect).
        const BbStats::ProtectCauseScope cause{
            is_read ? (track ? BbStats::CauseGpuWriteHide : BbStats::CauseGpuDataOpen)
                    : (track ? BbStats::CauseUploadReprotect : BbStats::CauseCpuWriteOpen)};
        if constexpr (!is_read) {
            // deck (BB_HOT_PAGES=2): hot pages stay writable while their CPU bit is clear, so
            // the pages to open and to protect are worked out apart.
            if (num_hot != 0 && HotFramesEnabled()) {
                const RegionBits target = cpu | (hot & ~gpu);
                RegionBits open = target & ~writeable;
                RegionBits close = writeable & ~target;
                writeable = target;
                if (open.Any()) {
                    const BbStats::ProtectCauseScope open_cause{BbStats::CauseCpuWriteOpen};
                    tracker->UpdatePageWatchersForRegion<false, false>(cpu_addr, open);
                }
                if (close.Any()) {
                    const BbStats::ProtectCauseScope close_cause{BbStats::CauseUploadReprotect};
                    tracker->UpdatePageWatchersForRegion<true, false>(cpu_addr, close);
                }
                return;
            }
        }
        RegionBits mask = is_read ? (~gpu ^ readable) : (cpu ^ writeable);
        if (mask.None()) {
            return;
        }
        if constexpr (is_read) {
            readable = ~gpu;
        } else {
            writeable = cpu;
        }
        tracker->UpdatePageWatchersForRegion<track, is_read>(cpu_addr, mask);
    }

    // bbport: pages the guest writes again and again (per-frame constants, skinning output)
    // cost a protection fault in the writing thread plus an mprotect with TLB shootdowns on
    // every upload. After HotFaults faults a page stays writable and counts as always CPU
    // modified, so it is uploaded on every use instead. The set is rebuilt every HotPeriod.
    // Opt-in (BB_HOT_PAGES=1): in Hunter's Nightmare the set grew to ~14k pages (56 MB), each
    // re-uploaded on every binding, which cost far more than the faults (33 FPS) and preceded
    // a GPU ring timeout.
    static char HotMode() {
        static const char mode = [] {
            const char* env = std::getenv("BB_HOT_PAGES");
            if (env && env[0] == '2') {
                std::printf("GPU: pages rewritten every frame stay writable, uploaded once a frame "
                            "(BB_HOT_PAGES=2)\n");
            }
            return env && (env[0] == '1' || env[0] == '2') ? env[0] : '0';
        }();
        return BbToggle::Disabled(BbToggle::HotPages) ? '0' : mode;
    }
    static bool HotPagesEnabled() {
        return HotMode() == '1';
    }

public:
    // deck: BB_HOT_PAGES=2, hot pages paced by frames (docs/deck/07-hot-pages.md). NHL 19
    // rewrites ~1,100 buffer pages about every other frame: each time a write fault on a game
    // thread, an mprotect there to open the page and one on the GPU side to protect it again
    // after the upload (04-protection-changes.md). Here a page that faults RewriteFaults times
    // within RewriteWindowFrames stays writable; once per shown frame (BbStats::frame_number)
    // its CPU bit is set again, so the next binding uploads it, at most once a frame. It stops
    // being hot when the GPU writes it (its writes must stay protected), and every HotPeriod.
    static bool HotFramesEnabled() {
        return HotMode() == '2';
    }
    /// Lock-free: whether the hot pages are due to be marked CPU-modified for `frame`.
    [[nodiscard]] bool HotRefreshDue(u32 frame) const noexcept {
        return has_hot.load(std::memory_order_relaxed) &&
               hot_frame.load(std::memory_order_relaxed) != frame;
    }
    /// Under the lock: marks the hot pages CPU-modified for `frame` (they are writable already),
    /// or drops them all when the hot set is HotPeriod old.
    void RefreshHot(u32 frame) {
        if (num_hot == 0 || hot_frame.load(std::memory_order_relaxed) == frame) {
            return;
        }
        hot_frame.store(frame, std::memory_order_relaxed);
        if (std::chrono::steady_clock::now() - hot_since > HotPeriod) {
            BbStats::hot_pages.fetch_sub(num_hot, std::memory_order_relaxed);
            hot.Clear();
            num_hot = 0;
            has_hot.store(false, std::memory_order_relaxed);
            write_faults.fill(0);
            UpdateProtection<true, false>(); // protect them again; they are learnt anew
            return;
        }
        cpu |= hot & ~gpu;
    }

private:
    // The fault count that makes a page hot, and the frames it must happen within: NHL 19's
    // pages fault ~26 times a second; data the game writes now and then does not qualify.
    static constexpr u8 RewriteFaults = 8;
    static constexpr u32 RewriteWindowFrames = 60;
    // At most 16 MiB hot in all, a bound on the uploads (Bloodborne's hot set reached 56 MiB).
    static constexpr s64 MaxHotPages = 4096;

    void NoteRewrite(size_t page) {
        const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
        if (frame - rewrite_window_start >= RewriteWindowFrames) {
            write_faults.fill(0);
            rewrite_window_start = frame;
        }
        if (write_faults[page] < 255) {
            ++write_faults[page];
        }
        if (write_faults[page] < RewriteFaults || hot.Get(page) || gpu.Get(page) ||
            BbStats::hot_pages.load(std::memory_order_relaxed) >= MaxHotPages) {
            return;
        }
        if (num_hot == 0) {
            hot_since = std::chrono::steady_clock::now();
            hot_frame.store(frame, std::memory_order_relaxed); // its CPU bit is being set now
        }
        hot.Set(page);
        ++num_hot;
        has_hot.store(true, std::memory_order_relaxed);
        BbStats::hot_pages.fetch_add(1, std::memory_order_relaxed);
    }

    /// GPU writes to [start_page, end_page): its hot pages stop being hot and are protected.
    void DropHotPages(size_t start_page, size_t end_page) {
        if (num_hot == 0) {
            return;
        }
        const RegionBits dropped(hot, start_page, end_page);
        u32 count = 0;
        for (const auto& [start, end] : dropped) {
            hot.UnsetRange(start, end);
            count += u32(end - start);
        }
        if (count == 0) {
            return;
        }
        num_hot -= count;
        BbStats::hot_pages.fetch_sub(count, std::memory_order_relaxed);
        if (num_hot == 0) {
            has_hot.store(false, std::memory_order_relaxed);
        }
        UpdateProtection<true, false>();
    }
    // A short period re-protects thousands of pages at once and each faults again before it is
    // hot, a fault storm (a 2 s period gave ~20k faults/s and frame spikes).
    static constexpr u8 HotFaults = 2;
    static constexpr auto HotPeriod = std::chrono::seconds(20);

    void CountWriteFaults(size_t start_page, size_t end_page) {
        const char mode = HotMode();
        for (size_t page = start_page; page < end_page; ++page) {
            if (writeable.Get(page)) {
                continue; // not protected: no fault
            }
            BbStats::tracker_faults.fetch_add(1, std::memory_order_relaxed);
            if (mode == '2') {
                NoteRewrite(page); // deck
                continue;
            }
            if (mode != '1') {
                continue;
            }
            if (write_faults[page] < HotFaults) {
                ++write_faults[page];
                continue;
            }
            if (!hot.Get(page)) {
                if (num_hot == 0) {
                    hot_since = std::chrono::steady_clock::now();
                }
                hot.Set(page);
                ++num_hot;
                BbStats::hot_pages.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void KeepHotPagesModified(size_t start_page, size_t end_page) {
        if (num_hot == 0 || HotFramesEnabled()) { // deck: mode 2 keeps them its own way
            return;
        }
        if (!HotPagesEnabled() ||
            std::chrono::steady_clock::now() - hot_since > HotPeriod) {
            // Re-protect them (on this upload) and start counting again.
            BbStats::hot_pages.fetch_sub(num_hot, std::memory_order_relaxed);
            hot.Clear();
            write_faults.fill(0);
            num_hot = 0;
            return;
        }
        cpu |= RegionBits(hot, start_page, end_page);
    }

    std::array<u8, NUM_PAGES_PER_REGION> write_faults{};
    RegionBits hot{};
    u32 num_hot = 0;
    std::chrono::steady_clock::time_point hot_since{};
    u32 rewrite_window_start = 0;           ///< deck (BB_HOT_PAGES=2)
    std::atomic<bool> has_hot{false};       ///< deck: num_hot != 0, read without the lock
    std::atomic<u32> hot_frame{0};          ///< deck: the frame hot pages were last marked for

    PageManager* tracker;
    VAddr cpu_addr = 0;
    RegionBits cpu;
    RegionBits gpu;
    RegionBits writeable;
    RegionBits readable;
};

} // namespace VideoCore
