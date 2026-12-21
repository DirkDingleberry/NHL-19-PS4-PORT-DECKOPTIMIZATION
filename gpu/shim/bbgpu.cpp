#include <cstdlib>
#include "video_core/page_manager.h"
#include "bbport_write_log.h"
#include "bbport_gnm_hooks.h"
// bbport: glue between the C loader and the vendored shadPS4 video core.
#include "bbport_overlay.h"
#include "common/aes.h"
#include "bbport_settings.h"
#include "bbport_copy.h"
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "bbport_free_check.h"
#include "bbport_clobber.h"
#include "bbport_toggles.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <unordered_map> // deck: protection change samples
#include <condition_variable>
#include <boost/asio/io_context.hpp>
#include "common/polyfill_thread.h"
#include "video_core/renderdoc.h"
#include <cstring>
#include <mutex>
#include <string>
#include <chrono>
#include <thread>
#include <vector>
#include <SDL3/SDL.h>
#include "../bbgpu.h"
#include "../../src/build_version.h"

extern "C" const char *bbgpu_version(void) { return BB_BUILD_VERSION; }
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/rdtsc.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "core/signals.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

extern "C" {
// runtime_memory.c
int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
int runtime_memory_write_backing(uintptr_t address, const void* data, uint64_t size);
void runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);
const uint64_t* runtime_memory_generation(void);
void runtime_memory_gpu_protect(uintptr_t address, uint64_t size, int read, int write);
typedef void (*RuntimeGpuRange)(uintptr_t address, uint64_t size);
// runtime_kernel.c: one clock for guest and GPU timestamps
uint64_t runtime_process_time_us(void);
uint64_t runtime_process_time_counter(void);
uint64_t runtime_tsc_frequency(void);
int32_t* runtime_errno(void);
void runtime_memory_set_gpu_hooks(RuntimeGpuRange map, RuntimeGpuRange unmap, RuntimeGpuRange invalidate);
void runtime_memory_set_note_write_hook(RuntimeGpuRange note);
void runtime_memory_set_cpu_write_hook(RuntimeGpuRange hook);
void runtime_memory_set_copy_beside_gpu_hook(int (*hook)(uintptr_t dst, const void* src, int value,
                                                          uint64_t size, int fill));
}

Frontend::WindowSDL* g_window = nullptr;

namespace Libraries::GnmDriver { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
#ifndef BB_NO_AVPLAYER
namespace Libraries::AvPlayer { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
#endif
namespace Libraries::VideoOut { void RegisterLib(Core::Loader::SymbolsResolver* sym); }
namespace Libraries::Kernel { void RegisterEventQueue(Core::Loader::SymbolsResolver* sym); }

namespace {
struct Symbol {
    std::string nid, library, module;
    u64 address;
};
std::vector<Symbol> g_symbols;
u32 g_sdk_version;
} // namespace

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char* library, const char* module, SymbolType,
                                u64 address) {
    g_symbols.push_back({nid, library, module, address});
}
} // namespace Core::Loader

// ElfInfo's fields are private to Core::Emulator; the port fills them here.
namespace Core {
class Emulator {
public:
    static void FillElfInfo(const BbGpuConfig& config) {
        auto& info = Common::ElfInfo::Instance();
        info.initialized = true;
        info.game_serial = config.serial ? config.serial : "UNKNOWN";
        info.title = config.title ? config.title : "";
        info.sdk_ver = config.sdk_version;
        info.psf_attributes.raw = config.psf_attributes;
    }
};

void MemoryManager::SetRasterizer(Vulkan::Rasterizer* rasterizer_) {
    rasterizer = rasterizer_;
    // Existing guest mappings are replayed by the runtime when hooks are installed.
    runtime_memory_set_gpu_hooks(
        [](uintptr_t address, uint64_t size) {
            auto* r = Memory::Instance()->GetRasterizer();
            r->RegisterMemory(address, size);
            r->MapMemory(address, size);
        },
        [](uintptr_t address, uint64_t size) { Memory::Instance()->GetRasterizer()->UnmapMemory(address, size); },
        [](uintptr_t address, uint64_t size) {
            Memory::Instance()->GetRasterizer()->InvalidateMemory(address, size);
        });
    // bbport: data written into GPU memory by a path the GPU side hears of (file reads, the game's
    // resource loaders): invalidated, and an asset (it may keep a VRAM copy).
    runtime_memory_set_note_write_hook([](uintptr_t address, uint64_t size) {
        Memory::Instance()->GetRasterizer()->NoteAssetWrite(address, size);
    });
    // bbport: the game's libc copies (memcpy, memset, memmove) over pages the caches watch.
    runtime_memory_set_cpu_write_hook([](uintptr_t address, uint64_t size) {
        Memory::Instance()->GetRasterizer()->OnCpuWrite(address, size);
    });
    // NHL 19 (BB_COPY_BESIDE_GPU=1): libc copies onto GPU-written pages that leave the GPU's
    // bytes alone, without a write fault (Rasterizer::CopyBesideGpu). Unset: no call per copy.
    if (const char* env = std::getenv("BB_COPY_BESIDE_GPU"); env && env[0] == '1') {
        runtime_memory_set_copy_beside_gpu_hook(
            [](uintptr_t dst, const void* src, int value, uint64_t size, int fill) -> int {
                auto* rasterizer = Memory::Instance()->GetRasterizer();
                return rasterizer && rasterizer->CopyBesideGpu(dst, src, value, size, fill != 0);
            });
    }
}
void MemoryManager::InvalidateMemory(VAddr address, u64 size) {
    if (rasterizer) rasterizer->InvalidateMemory(address, size);
}
namespace {
// bbport: the mapped region of the last lookup, per thread, valid for the mapping table generation
// it was read at. The GPU command thread clamps and copies thousands of constant ranges a frame,
// nearly all within the region of the one before: two calls into the runtime each (~5% of it).
struct RegionCache {
    u64 generation = 1; // odd: invalid
    uintptr_t start = 0, end = 0;
};
thread_local RegionCache region_cache;

bool CachedMapped(VAddr address, u64 size) {
    static const uint64_t* const generation_ptr = runtime_memory_generation();
    const u64 generation = __atomic_load_n(generation_ptr, __ATOMIC_ACQUIRE);
    if (generation & 1) {
        return false; // being changed
    }
    auto& cache = region_cache;
    if (cache.generation == generation && address >= cache.start && address + size <= cache.end) {
        return true;
    }
    uintptr_t start = 0, end = 0;
    int mapped = 0;
    if (!runtime_memory_region(address, &start, &end, &mapped) || !mapped) {
        return false;
    }
    cache = {generation, start, end};
    return address + size <= end;
}
} // namespace

u64 MemoryManager::ClampRangeSize(VAddr virtual_addr, u64 size) {
    if (size && CachedMapped(virtual_addr, size)) {
        return size;
    }
    return runtime_memory_clamp(virtual_addr, size);
}
static void CopySparseSerial(VAddr source, u8* dest, u64 size) {
    // BB_READBACKS=2 protects GPU-written pages against reads: the copy threads and recorders
    // read through the backing view, as a read fault on them would wait for the GPU thread,
    // which waits for them.
    static const bool precise =
        EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
    if (precise) {
        runtime_memory_read_backing(source, dest, size);
        return;
    }
    if (size && CachedMapped(source, size)) {
        std::memcpy(dest, reinterpret_cast<const void*>(source), size);
        return;
    }
    while (size) {
        uintptr_t start = 0, end = 0;
        int mapped = 0;
        if (!runtime_memory_region(source, &start, &end, &mapped)) {
            end = source + size;
        }
        const u64 n = std::min<u64>(size, end - source);
        if (mapped) std::memcpy(dest, reinterpret_cast<const void*>(source), n);
        else std::memset(dest, 0, n);
        source += n; dest += n; size -= n;
    }
}
void MemoryManager::CopySparseMemory(VAddr source, u8* dest, u64 size) {
    // bbport: large uploads (streaming) are split across the copy threads.
    constexpr u64 Chunk = 512 * 1024;
    if (size < 4 * Chunk || !BbCopy::Enabled()) {
        return CopySparseSerial(source, dest, size);
    }
    BbCopy::ParallelFor((size + Chunk - 1) / Chunk, [&](std::size_t i) {
        const u64 offset = i * Chunk;
        CopySparseSerial(source + offset, dest + offset, std::min(Chunk, size - offset));
    });
}
bool MemoryManager::TryWriteBacking(void* address, const void* data, u64 size) {
    BbWriteLog::Note(reinterpret_cast<uintptr_t>(address), data, size, BbWriteLog::Backing);
    return runtime_memory_write_backing(reinterpret_cast<uintptr_t>(address), data, size) != 0;
}
void AddressSpace::Protect(VAddr virtual_addr, u64 size, MemoryPermission perms) {
    BbStats::Timer timer{BbStats::t_protect};
    const u64 pages = (size + 4095) / 4096;
    BbStats::protect_calls.fetch_add(1, std::memory_order_relaxed);
    BbStats::protect_pages.fetch_add(pages, std::memory_order_relaxed);
    if (!True(perms & MemoryPermission::Write)) {
        BbStats::protect_revoke_calls.fetch_add(1, std::memory_order_relaxed);
        BbStats::protect_revoke_pages.fetch_add(pages, std::memory_order_relaxed);
    }
    // deck: counted by cause and thread (BbStats::ReportProtect).
    const auto started = BbStats::enabled ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    runtime_memory_gpu_protect(virtual_addr, size, True(perms & MemoryPermission::Read),
                               True(perms & MemoryPermission::Write));
    if (BbStats::enabled) {
        const auto* rasterizer = Memory::Instance()->GetRasterizer();
        BbStats::NoteProtect(
            virtual_addr / 4096, pages, !True(perms & MemoryPermission::Write),
            rasterizer && rasterizer->IsGpuSideThread(),
            u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count()));
    }
}
} // namespace Core

// deck (BB_FRAME_STATS): protection changes by cause and thread, and how often the same pages are
// watched for writes again. Pages are sampled (1 in 64 page numbers) to keep this cheap.
namespace BbStats {
namespace {
struct ProtectTally {
    std::atomic<u64> calls{0}, pages{0}, ns{0};
};
std::array<std::array<ProtectTally, 2>, NumProtectCauses> protect_tallies; // [cause][gpu side]
std::atomic<u64> revoke_ns{0}, revoke_calls{0}, grant_ns{0}, grant_calls{0};
constexpr u64 SampleEvery = 64;
std::mutex sample_mutex;
std::unordered_map<u64, u32> rewatched; // sampled page -> times watched for writes again
} // namespace

void NoteProtect(u64 first_page, u64 pages, bool revokes_write, bool gpu_side, u64 ns) {
    const unsigned cause = protect_cause < NumProtectCauses ? protect_cause : CauseOther;
    auto& tally = protect_tallies[cause][gpu_side ? 1 : 0];
    tally.calls.fetch_add(1, std::memory_order_relaxed);
    tally.pages.fetch_add(pages, std::memory_order_relaxed);
    tally.ns.fetch_add(ns, std::memory_order_relaxed);
    (revokes_write ? revoke_ns : grant_ns).fetch_add(ns, std::memory_order_relaxed);
    (revokes_write ? revoke_calls : grant_calls).fetch_add(1, std::memory_order_relaxed);
    // GPU-side threads only: the map allocates, and other threads may be in a fault handler.
    if (gpu_side && (cause == CauseUploadReprotect || cause == CauseTextureWatch)) {
        const u64 first = (first_page + SampleEvery - 1) / SampleEvery * SampleEvery;
        if (first < first_page + pages) {
            std::scoped_lock lk{sample_mutex};
            for (u64 page = first; page < first_page + pages; page += SampleEvery) {
                ++rewatched[page];
            }
        }
    }
}

void ReportProtect() {
    if (!enabled) {
        return;
    }
    static constexpr const char* Names[NumProtectCauses] = {
        "upload re-watch", "game write open", "GPU data hidden", "GPU data shown",
        "texture watch",   "texture unwatch", "other"};
    std::string line;
    char part[160];
    for (unsigned cause = 0; cause < NumProtectCauses; ++cause) {
        u64 v[2][3];
        for (unsigned side = 0; side < 2; ++side) {
            auto& t = protect_tallies[cause][side];
            v[side][0] = t.calls.exchange(0, std::memory_order_relaxed);
            v[side][1] = t.pages.exchange(0, std::memory_order_relaxed);
            v[side][2] = t.ns.exchange(0, std::memory_order_relaxed);
        }
        if (v[0][0] + v[1][0] == 0) {
            continue;
        }
        std::snprintf(part, sizeof(part), "%s%s %.0f/%.0f/%.1f | %.0f/%.0f/%.1f",
                      line.empty() ? "" : "; ", Names[cause], v[1][0] / 5.0, v[1][1] / 5.0,
                      v[1][2] / 5e6, v[0][0] / 5.0, v[0][1] / 5.0, v[0][2] / 5e6);
        line += part;
    }
    const u64 rn = revoke_ns.exchange(0), rc = revoke_calls.exchange(0);
    const u64 gn = grant_ns.exchange(0), gc = grant_calls.exchange(0);
    std::printf("Protection changes (5 s), per s calls/pages/ms, GPU side | game threads: %s; "
                "us each: removing write %.1f, adding it %.1f\n",
                line.c_str(), rc ? rn / 1e3 / double(rc) : 0.0, gc ? gn / 1e3 / double(gc) : 0.0);
    std::unordered_map<u64, u32> seen;
    {
        std::scoped_lock lk{sample_mutex};
        seen.swap(rewatched);
    }
    u64 total = 0, every_frame = 0, once = 0;
    for (const auto& [page, count] : seen) {
        total += count;
        every_frame += count >= 100; // ~20/s: about every other frame or more
        once += count == 1;
    }
    std::printf("Pages watched again by the GPU side (5 s, 1 in %llu sampled): %zu pages, "
                "%.1f times each; %.0f%% 100+ times, %.0f%% once\n",
                (unsigned long long)SampleEvery, seen.size(),
                seen.empty() ? 0.0 : double(total) / double(seen.size()),
                seen.empty() ? 0.0 : 100.0 * double(every_frame) / double(seen.size()),
                seen.empty() ? 0.0 : 100.0 * double(once) / double(seen.size()));
}
} // namespace BbStats

namespace Core {
boost::icl::interval_set<VAddr> AddressSpace::GetUsableRegions() {
    boost::icl::interval_set<VAddr> set;
    set += boost::icl::interval<VAddr>::right_open(0x10'0000'0000ULL, 0xfc'0000'0000ULL);
    return set;
}
} // namespace Core

// Kernel services the vendored libraries call directly.
namespace Libraries::Kernel {
u64 PS4_SYSV_ABI sceKernelGetTscFrequency() { return runtime_tsc_frequency(); }
u64 PS4_SYSV_ABI sceKernelReadTsc() { return Common::FencedRDTSC(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTime() { return runtime_process_time_us(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter() { return runtime_process_time_counter(); }
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency() { return 1'000'000'000; }
s32 PS4_SYSV_ABI sceKernelIsNeoMode() { return 0; } // base PS4
s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    if (!ver) return ORBIS_KERNEL_ERROR_EINVAL;
    *ver = s32(g_sdk_version);
    return ORBIS_OK;
}
s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds) {
    std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
    return ORBIS_OK;
}
} // namespace Libraries::Kernel

namespace {
// SDL video must be driven from one thread: the window lives on its own host thread.
std::thread g_window_thread;
std::mutex g_window_mutex;
std::condition_variable g_window_cv;
bool g_window_ready;
} // namespace

#ifdef BB_PGO_GENERATE
extern "C" void __gcov_dump(void);
extern "C" void __gcov_reset(void);
// Instrumented build (BB_PGO=generate): the game often ends through _exit (watchdog, guest
// exit), which skips the profile write at exit. Write every 30 s and reset: the files sum the
// intervals.
static void StartProfileWriter() {
    std::thread([] {
        Common::SetCurrentThreadName("bb:pgo");
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            __gcov_dump();
            __gcov_reset();
            std::printf("PGO: profile written\n");
        }
    }).detach();
}
#endif

extern "C" int bbgpu_init(const BbGpuConfig* config) {
    BbSettings::Load();
#ifdef BB_PGO_GENERATE
    StartProfileWriter();
#endif
    g_sdk_version = config->sdk_version;
    if (config->user_dir) setenv("BB_GPU_USER_DIR", config->user_dir, 0);
    Core::Emulator::FillElfInfo(*config);
    const std::string title = config->title ? config->title : "SacredFire";
    const s32 width = config->width, height = config->height;
    const std::string icon = config->icon ? config->icon : "";
    g_window_thread = std::thread([title, width, height, icon] {
        Common::SetCurrentThreadName("bb:window");
        auto* window = new Frontend::WindowSDL(width, height, title.c_str());
        if (!icon.empty()) {
            window->SetIcon(icon.c_str());
        }
        {
            std::scoped_lock lock{g_window_mutex};
            g_window = window;
            g_window_ready = true;
        }
        g_window_cv.notify_all();
        while (window->PollEvents()) {
            SDL_Delay(2);
        }
        Vulkan::SaveDriverPipelineCaches();
        // ufc3 (UFC-47): printed whatever the log level, so that "exited with code 0" in a
        // log reads as a closed window (the X, Alt+F4, the menu's Quit), not a crash.
        std::fflush(stdout);
        std::fprintf(stderr, "Window closed (window close or quit request): exiting with code 0\n");
        std::fflush(stderr);
#ifdef _WIN32
        // ufc3: ExitProcess (what _Exit ends in on Windows) first runs every DLL's detach
        // routine and can hang there after a match (a driver waiting on a thread that never
        // finishes), leaving the closed window white and not responding. End the process at once.
        void BbTerminateSelf();
        BbTerminateSelf();
#endif
        std::_Exit(0);
    });
    g_window_thread.detach();
    {
        std::unique_lock lock{g_window_mutex};
        g_window_cv.wait(lock, [] { return g_window_ready; });
    }
    Core::Loader::SymbolsResolver resolver;
    // GnmDriver creates the presenter that the VideoOut present thread uses.
    Libraries::GnmDriver::RegisterLib(&resolver);
    Libraries::VideoOut::RegisterLib(&resolver);
    return 0;
}

namespace Libraries::Kernel { void StartKernelService(); }
extern "C" void bbgpu_register_kernel(void) {
    Libraries::Kernel::StartKernelService();
    Core::Loader::SymbolsResolver resolver;
    Libraries::Kernel::RegisterEventQueue(&resolver);
#ifndef BB_NO_AVPLAYER
    Libraries::AvPlayer::RegisterLib(&resolver); // Bloodborne's videos; CTR imports none of it (BB_AVPLAYER)
#endif
}

extern "C" uintptr_t bbgpu_resolve(const char* scoped_nid) {
    const char* hash = std::strchr(scoped_nid, '#');
    const size_t length = hash ? size_t(hash - scoped_nid) : std::strlen(scoped_nid);
    for (const auto& symbol : g_symbols) {
        if (symbol.nid.size() == length && !std::memcmp(symbol.nid.data(), scoped_nid, length)) {
            return uintptr_t(symbol.address);
        }
    }
    return 0;
}

extern "C" int bbgpu_handle_fault(void* ucontext, void* address) {
    // SacredFire issue #2, BB_COPY_PROTECT=1: a write into the read-only copy of a submitted
    // command buffer. Reported here; fatal, so that the runtime prints the writer's call chain.
    if (BbClobber::OnFault(ucontext, reinterpret_cast<std::uint64_t>(address))) {
        return 0;
    }
    // BB_LABEL_TRAP (diagnostic): its read-only label pages first. Not passed on to GPU page
    // tracking (a write fault drains the draw pipe: thousands a second would change the timing
    // under test); label pages are not expected to be GPU-tracked.
    if (BbFreeCheck::OnTrapFault(ucontext, reinterpret_cast<std::uint64_t>(address))) {
        return 1;
    }
    if (Core::Signals::Instance()->DispatchAccessViolation(ucontext, address)) {
        return 1;
    }
    return BbFreeCheck::OnStaleTrapFault(reinterpret_cast<std::uint64_t>(address)) ? 1 : 0;
}

extern "C" int bbgpu_handle_step(void* context) {
    return VideoCore::PageManager::OnStepTrap(context) ? 1 : 0;
}

extern "C" void bbgpu_patch_image(unsigned char* image, uint64_t size) {
    BbGnmHooks::PatchImage(image, size);
}

extern "C" unsigned bbgpu_symbol_count(void) {
    return unsigned(g_symbols.size());
}

// Kernel service thread: runs boost::asio timers for equeue timer events.
namespace Libraries::Kernel {
boost::asio::io_context io_context;
static std::mutex m_asio_req;
static std::condition_variable_any cv_asio_req;
static std::atomic<u32> asio_requests;
static std::jthread service_thread;

void KernelSignalRequest() {
    // ufc3: the service thread runs io_context for good (a work guard keeps run() from
    // returning), so timers need no wake-up. The old run()/restart()/counter-reset loop lost a
    // timer scheduled while run() was returning: the game's RenderThread slept forever on an
    // EAThread timer and the screen stayed black, only without gdb (timing).
    std::unique_lock lock{m_asio_req};
    ++asio_requests;
    cv_asio_req.notify_one();
}

static void KernelServiceThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("bb:kernel_service");
    auto guard = boost::asio::make_work_guard(io_context);
    std::stop_callback on_stop{stoken, [] { io_context.stop(); }};
    while (!stoken.stop_requested()) {
        io_context.run();
        if (!stoken.stop_requested()) {
            io_context.restart(); // run() only returns on stop() or an exception
        }
    }
}

void StartKernelService() {
    service_thread = std::jthread{KernelServiceThread};
}

int* PS4_SYSV_ABI __Error() {
    return runtime_errno();
}
} // namespace Libraries::Kernel

// RenderDoc capture hooks: not used by the port.
namespace VideoCore {
void LoadRenderDoc() {}
void StartCapture() {}
void EndCapture() {}
void TriggerCapture() {}
void SetOutputDir(const std::filesystem::path&, const std::string&) {}
bool IsRenderDocLoaded() { return false; }
void RequestScreenshot(ScreenshotRequest) {}
u32 ConsumeGameOnlyScreenshotRequests() { return 0; }
u32 ConsumeWithOverlaysScreenshotRequests() { return 0; }
ScreenshotRequests ConsumeScreenshotRequests() { return {}; }
} // namespace VideoCore

extern "C" int bbgpu_overlay_captures_input(void) {
    return BbOverlay::CapturesInput() ? 1 : 0;
}

extern "C" int bbgpu_pad_rescan_take(void) {
    return BbOverlay::TakePadRescan() ? 1 : 0;
}

extern "C" int bbgpu_text_input_begin(const char* initial, const char* prompt) {
    if (!g_window) return 0;
    g_window->BeginTextInput(initial ? initial : "", prompt ? prompt : "Text");
    return 1;
}

extern "C" int bbgpu_text_input_poll(char* out, uint64_t size) {
    if (!g_window) return 2;
    std::string text;
    const int state = g_window->PollTextInput(text);
    if (size) {
        const size_t n = std::min<size_t>(text.size(), size - 1);
        std::memcpy(out, text.data(), n);
        out[n] = 0;
    }
    return state;
}

extern "C" void bbgpu_trophy_toast(int32_t id, const char* name, const void* png, uint64_t png_size) {
    std::vector<u8> rgba;
    int w = 0, h = 0;
    if (png && png_size) {
        const auto* bytes = static_cast<const u8*>(png);
        if (!Frontend::DecodePngRgba(std::vector<u8>(bytes, bytes + png_size), rgba, w, h)) {
            rgba.clear();
            std::printf("Overlay: trophy %d icon is not a PNG the overlay reads\n", id);
        }
    }
    BbOverlay::ShowTrophy(id, name ? name : "", std::move(rgba), w, h);
}

extern "C" int bbgpu_trophy_decrypt(const uint8_t key[16], const char np_comm_id[16], const uint8_t iv[16],
                                    const uint8_t* in, uint64_t size, uint8_t* out) {
    if (!size || size % 16) return 0;
    u8 trophy_key[16];
    const u8 zero_iv[16] = {};
    if (aes::encrypt_cbc(reinterpret_cast<const u8*>(np_comm_id), 16, key, 16, zero_iv, trophy_key, 16, false) != aes::kErrorOk) return 0;
    const bool ok = aes::decrypt_cbc(in, static_cast<unsigned long>(size), trophy_key, 16, iv, out, static_cast<unsigned long>(size), nullptr) == aes::kErrorOk;
    std::memset(trophy_key, 0, sizeof trophy_key);
    return ok ? 1 : 0;
}

#ifdef _WIN32
// ufc3: ends the process at once (see the window thread above).
extern "C" __declspec(dllimport) void* __stdcall GetCurrentProcess(void);
extern "C" __declspec(dllimport) int __stdcall TerminateProcess(void* process, unsigned int exit_code);
void BbTerminateSelf() {
    TerminateProcess(GetCurrentProcess(), 0);
}
#endif
