// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <deque>
#include <mutex>
#include <type_traits>
#include <vector>

#include "bbport_toggles.h"
#include "common/debug.h"
#include "common/types.h"
#include "core/emulator_settings.h"
#include "video_core/buffer_cache/region_manager.h"

namespace VideoCore {

class MemoryTracker {
public:
    static constexpr size_t MAX_CPU_PAGE_BITS = 40;
    static constexpr size_t NUM_HIGH_PAGES = 1ULL << (MAX_CPU_PAGE_BITS - TRACKER_HIGHER_PAGE_BITS);
    static constexpr size_t MANAGER_POOL_SIZE = 32;

public:
    explicit MemoryTracker(PageManager& tracker_) : tracker{&tracker_} {}
    ~MemoryTracker() = default;

    /// Returns true if a region has been modified from the CPU
    bool IsRegionCpuModified(VAddr query_cpu_addr, u64 query_size) noexcept {
        const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
        return IteratePages<true>(
            query_cpu_addr, query_size, [frame](RegionManager* manager, u64 offset, size_t size) {
                if (manager->HotRefreshDue(frame)) { // deck (BB_HOT_PAGES=2)
                    std::scoped_lock lk{manager->lock};
                    manager->RefreshHot(frame);
                }
                return manager->template IsRegionModified<Type::CPU>(offset, size);
            });
    }

    /// bbport (pre-upload): whether the 4 MiB region at `region_addr` holds CPU-modified pages
    /// that are not GPU-modified, with no guest write seen since frame `quiet_since`.
    /// `rewritten`: only regions the guest wrote after the GPU had used them (write faults).
    bool PreuploadCandidate(VAddr region_addr, u32 quiet_since, bool rewritten) noexcept {
        auto* manager = top_tier[region_addr >> TRACKER_HIGHER_PAGE_BITS];
        if (!manager) {
            return !rewritten; // never used by the GPU: all of it is CPU-modified
        }
        std::scoped_lock lk{manager->lock};
        if (rewritten && manager->last_cpu_write_frame == 0) {
            return false;
        }
        return manager->last_cpu_write_frame < quiet_since &&
               manager->preupload_backoff_until <= quiet_since && manager->HasCpuOnlyPages();
    }
    /// bbport (pre-upload): notes that the region was pre-uploaded at `frame`.
    /// Returns how many times it was pre-uploaded before.
    u32 NotePreuploaded(VAddr region_addr, u32 frame) noexcept {
        if (auto* manager = top_tier[region_addr >> TRACKER_HIGHER_PAGE_BITS]) {
            std::scoped_lock lk{manager->lock};
            manager->preupload_frame = frame;
            return manager->preupload_count++;
        }
        return 0;
    }

    /// Returns true if a region has been modified from the GPU
    bool IsRegionGpuModified(VAddr query_cpu_addr, u64 query_size) noexcept {
        return IteratePages<false>(
            query_cpu_addr, query_size, [](RegionManager* manager, u64 offset, size_t size) {
                return manager->template IsRegionModified<Type::GPU>(offset, size);
            });
    }

    /// Mark region as CPU modified, notifying the device_tracker about this change
    void MarkRegionAsCpuModified(VAddr dirty_cpu_addr, u64 query_size) {
        IteratePages<false>(dirty_cpu_addr, query_size,
                            [](RegionManager* manager, u64 offset, size_t size) {
                                std::scoped_lock lk{manager->lock};
                                manager->template ChangeRegionState<Type::CPU, true>(
                                    manager->GetCpuAddr() + offset, size);
                            });
    }

    /// bbport: see RegionManager::ExtendWriteFault.
    void ExtendWriteFault(VAddr window_addr, u64 size) {
        IteratePages<false>(window_addr, size,
                            [](RegionManager* manager, u64 offset, size_t size) {
                                std::scoped_lock lk{manager->lock};
                                manager->ExtendWriteFault(manager->GetCpuAddr() + offset, size);
                            });
    }

    /// NHL 19 (BB_COPY_BESIDE_GPU): after a write through the backing view (no fault), pages
    /// that are not GPU-modified become CPU-modified, as a write fault makes them; for the parts
    /// on GPU-modified pages on_gpu(begin, end) is called instead and their state is kept.
    /// Decided page by page under the region lock (the GPU side marks pages under it too).
    void MarkCpuModifiedBesideGpu(VAddr cpu_addr, u64 size, auto&& on_gpu) {
        IteratePages<false>(cpu_addr, size,
                            [&on_gpu](RegionManager* manager, u64 offset, size_t size) {
                                std::scoped_lock lk{manager->lock};
                                const VAddr base = manager->GetCpuAddr();
                                for (u64 at = offset; at < offset + size;) {
                                    const u64 page_end = std::min<u64>(
                                        offset + size,
                                        (at & ~(TRACKER_BYTES_PER_PAGE - 1)) + TRACKER_BYTES_PER_PAGE);
                                    if (manager->template IsRegionModified<Type::GPU>(
                                            at, page_end - at)) {
                                        on_gpu(base + at, base + page_end);
                                    } else {
                                        manager->template ChangeRegionState<Type::CPU, true>(
                                            base + at, page_end - at);
                                    }
                                    at = page_end;
                                }
                            });
    }

    /// Unmark region as modified from the host GPU
    void UnmarkRegionAsGpuModified(VAddr dirty_cpu_addr, u64 query_size) noexcept {
        IteratePages<false>(dirty_cpu_addr, query_size,
                            [](RegionManager* manager, u64 offset, size_t size) {
                                std::scoped_lock lk{manager->lock};
                                manager->template ChangeRegionState<Type::GPU, false>(
                                    manager->GetCpuAddr() + offset, size);
                            });
    }

    /// deck (BB_READBACK_DIRECT): starts a readback of one page by a faulting thread. False when the
    /// page is not GPU-modified (any more): it is CPU-modified now and nothing is left to do.
    bool BeginDirectReadback(VAddr page) {
        bool started = false;
        IteratePages<false>(page, TRACKER_BYTES_PER_PAGE,
                            [&started](RegionManager* manager, u64 offset, size_t size) {
                                std::scoped_lock lk{manager->lock};
                                if (manager->template IsRegionModified<Type::GPU>(offset, size)) {
                                    manager->readback_guard.Begin(offset / TRACKER_BYTES_PER_PAGE);
                                    started = true;
                                    return;
                                }
                                manager->template ChangeRegionState<Type::CPU, true>(
                                    manager->GetCpuAddr() + offset, size);
                            });
        return started;
    }
    /// deck (BB_READBACK_DIRECT): hands the page to the CPU once write_back() has put the GPU's bytes
    /// into guest memory, all under the region lock: no other thread sees the page open before the
    /// bytes are there, and no draw marks it in between. False (nothing changed, the page is still
    /// protected) when a draw marked it since BeginDirectReadback or write_back() declined.
    bool FinishDirectReadback(VAddr page, auto&& write_back) {
        bool done = false;
        IteratePages<false>(page, TRACKER_BYTES_PER_PAGE,
                            [&](RegionManager* manager, u64 offset, size_t size) {
                                std::scoped_lock lk{manager->lock};
                                if (!manager->readback_guard.Finish(offset /
                                                                    TRACKER_BYTES_PER_PAGE) ||
                                    !write_back()) {
                                    return;
                                }
                                const VAddr addr = manager->GetCpuAddr() + offset;
                                manager->template ChangeRegionState<Type::GPU, false>(addr, size);
                                manager->template ChangeRegionState<Type::CPU, true>(addr, size);
                                done = true;
                            });
        return done;
    }

    /// Removes all protection from a page and ensures GPU data has been flushed if requested
    void InvalidateRegion(VAddr cpu_addr, u64 size, auto&& on_flush) noexcept {
        IteratePages<false>(
            cpu_addr, size, [&on_flush](RegionManager* manager, u64 offset, size_t size) {
                const bool should_flush = [&] {
                    // Perform both the GPU modification check and CPU state change with the lock
                    // in case we are racing with GPU thread trying to mark the page as GPU
                    // modified. If we need to flush the flush function is going to perform CPU
                    // state change.
                    std::scoped_lock lk{manager->lock};
                    if (EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Disabled &&
                        manager->template IsRegionModified<Type::GPU>(offset, size)) {
                        return true;
                    }
                    manager->template ChangeRegionState<Type::CPU, true>(
                        manager->GetCpuAddr() + offset, size);
                    return false;
                }();
                if (should_flush) {
                    on_flush();
                }
            });
    }

    /// Call 'func' for each CPU modified range and unmark those pages as CPU modified
    void ForEachUploadRange(VAddr query_cpu_range, u64 query_size, bool is_written, auto&& func,
                            auto&& on_upload) {
        const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
        IteratePages<true>(query_cpu_range, query_size,
                           [&func, is_written, frame](RegionManager* manager, u64 offset,
                                                      size_t size) {
                               // deck (BB_HOT_PAGES=2): hot pages are marked once a frame.
                               if (manager->HotRefreshDue(frame)) {
                                   std::scoped_lock lk{manager->lock};
                                   manager->RefreshHot(frame);
                               }
                               // bbport: read-only bindings skip the region lock when no page
                               // in range is CPU-modified. A guest write sets its bit in the
                               // fault handler before the store, and the draw that uses the
                               // data reaches this thread through the submission queue lock.
                               if (!is_written &&
                                   !BbToggle::Disabled(BbToggle::LockFreeUploadCheck) &&
                                   !manager->template IsRegionModified<Type::CPU>(offset, size)) {
                                   return;
                               }
                               manager->lock.lock();
                               manager->template ForEachModifiedRange<Type::CPU, true>(
                                   manager->GetCpuAddr() + offset, size, func);
                               if (!is_written) {
                                   manager->lock.unlock();
                               }
                           });
        on_upload();
        if (!is_written) {
            return;
        }
        IteratePages<false>(query_cpu_range, query_size,
                            [&func, is_written](RegionManager* manager, u64 offset, size_t size) {
                                manager->template ChangeRegionState<Type::GPU, true>(
                                    manager->GetCpuAddr() + offset, size);
                                manager->lock.unlock();
                            });
    }

    /// Call 'func' for each GPU modified range and unmark those pages as GPU modified
    template <bool clear>
    void ForEachDownloadRange(VAddr query_cpu_range, u64 query_size, auto&& func) {
        IteratePages<false>(query_cpu_range, query_size,
                            [&func](RegionManager* manager, u64 offset, size_t size) {
                                std::scoped_lock lk{manager->lock};
                                manager->template ForEachModifiedRange<Type::GPU, clear>(
                                    manager->GetCpuAddr() + offset, size, func);
                            });
    }

private:
    /**
     * @brief IteratePages Iterates L2 word manager page table.
     * @param cpu_address Start byte cpu address
     * @param size Size in bytes of the region of iterate.
     * @param func Callback for each word manager.
     * @return
     */
    template <bool create_region_on_fail, typename Func>
    bool IteratePages(VAddr cpu_address, size_t size, Func&& func) {
        RENDERER_TRACE;
        using FuncReturn = typename std::invoke_result<Func, RegionManager*, u64, size_t>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        std::size_t remaining_size{size};
        std::size_t page_index{cpu_address >> TRACKER_HIGHER_PAGE_BITS};
        u64 page_offset{cpu_address & TRACKER_HIGHER_PAGE_MASK};
        while (remaining_size > 0) {
            const std::size_t copy_amount{
                std::min<std::size_t>(TRACKER_HIGHER_PAGE_SIZE - page_offset, remaining_size)};
            auto* manager{top_tier[page_index]};
            if (manager) {
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            } else if constexpr (create_region_on_fail) {
                CreateRegion(page_index);
                manager = top_tier[page_index];
                if constexpr (BOOL_BREAK) {
                    if (func(manager, page_offset, copy_amount)) {
                        return true;
                    }
                } else {
                    func(manager, page_offset, copy_amount);
                }
            }
            page_index++;
            page_offset = 0;
            remaining_size -= copy_amount;
        }
        return false;
    }

    void CreateRegion(std::size_t page_index) {
        const VAddr base_cpu_addr = page_index << TRACKER_HIGHER_PAGE_BITS;
        if (free_managers.empty()) {
            manager_pool.emplace_back();
            auto& last_pool = manager_pool.back();
            for (size_t i = 0; i < MANAGER_POOL_SIZE; i++) {
                std::construct_at(&last_pool[i], tracker, 0);
                free_managers.push_back(&last_pool[i]);
            }
        }
        // Each manager tracks a 4_MB virtual address space.
        auto* new_manager = free_managers.back();
        new_manager->SetCpuAddress(base_cpu_addr);
        free_managers.pop_back();
        top_tier[page_index] = new_manager;
    }

    PageManager* tracker;
    std::deque<std::array<RegionManager, MANAGER_POOL_SIZE>> manager_pool;
    std::vector<RegionManager*> free_managers;
    std::array<RegionManager*, NUM_HIGH_PAGES> top_tier{};
};

} // namespace VideoCore
