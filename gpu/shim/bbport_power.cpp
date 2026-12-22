// SPDX-License-Identifier: GPL-2.0-or-later
// deck: GPU clock and APU power sampling; see bbport_power.h.
#include "bbport_power.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef __linux__
#include <fcntl.h>
#include <pthread.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <chrono>
#include <string>
#endif

namespace BbPower {
namespace {

std::atomic<std::uint64_t> g_sum[FieldCount];
std::atomic<std::uint64_t> g_count[FieldCount];
std::atomic<std::uint32_t> g_throttle{0};
std::atomic<std::uint64_t> g_sampler_cpu_us{0};
std::atomic<bool> g_running{false};

#ifdef __linux__
void Add(Field field, std::uint64_t value) {
    g_sum[field].fetch_add(value, std::memory_order_relaxed);
    g_count[field].fetch_add(1, std::memory_order_relaxed);
}

struct Sources {
    std::string device;  // /sys/class/drm/cardN/device
    int metrics = -1, sclk = -1, power = -1, busy = -1;
};

int OpenRead(const std::string& path) {
    return open(path.c_str(), O_RDONLY | O_CLOEXEC);
}

/// Reads a whole small sysfs file from offset 0; returns the bytes read or -1.
long ReadAt0(int fd, char* buffer, std::size_t size) {
    if (fd < 0) {
        return -1;
    }
    const ssize_t n = pread(fd, buffer, size, 0);
    return n;
}

bool FindSources(Sources& out) {
    // BB_POWER_SYSFS=<device folder>: read that folder instead (tests).
    const char* sysfs = std::getenv("BB_POWER_SYSFS");
    for (int card = 0; card < 16; ++card) {
        const std::string device = sysfs && *sysfs ? (card ? std::string() : std::string(sysfs))
                                                   : "/sys/class/drm/card" + std::to_string(card) +
                                                         "/device";
        if (device.empty()) {
            break;
        }
        char vendor[16] = {};
        const int vfd = OpenRead(device + "/vendor");
        if (vfd < 0) {
            continue;
        }
        const long n = ReadAt0(vfd, vendor, sizeof(vendor) - 1);
        close(vfd);
        if (n <= 0 || std::strtoul(vendor, nullptr, 16) != 0x1002) {
            continue;
        }
        out.device = device;
        out.metrics = OpenRead(device + "/gpu_metrics");
        out.sclk = OpenRead(device + "/pp_dpm_sclk");
        out.busy = OpenRead(device + "/gpu_busy_percent");
        for (int hw = 0; hw < 32 && out.power < 0; ++hw) {
            const std::string base = device + "/hwmon/hwmon" + std::to_string(hw);
            out.power = OpenRead(base + "/power1_average");
            if (out.power < 0) {
                out.power = OpenRead(base + "/power1_input");
            }
        }
        return out.metrics >= 0 || out.sclk >= 0 || out.power >= 0;
    }
    return false;
}

std::uint16_t U16(const unsigned char* data, std::size_t offset) {
    std::uint16_t v;
    std::memcpy(&v, data + offset, sizeof(v));
    return v;
}

std::uint32_t U32(const unsigned char* data, std::size_t offset) {
    std::uint32_t v;
    std::memcpy(&v, data + offset, sizeof(v));
    return v;
}

/// gpu_metrics v2 (APUs, kernel include/kgd_pp_interface.h; not packed, natural alignment).
/// v2_1 and later put system_clock_counter after the activity fields; v2_0 put it first, which
/// moves the temperatures and activity 12 bytes and the rest 4 bytes later.
bool SampleMetrics(int fd, bool& reported_format) {
    unsigned char data[512];
    const long n = ReadAt0(fd, reinterpret_cast<char*>(data), sizeof(data));
    if (n < 4) {
        return false;
    }
    const std::uint8_t format = data[2], content = data[3];
    if (!reported_format) {
        reported_format = true;
        std::printf("Power stats: gpu_metrics format %u.%u, %ld bytes\n", format, content, n);
    }
    if (format != 2) {
        return false;
    }
    const std::size_t temp_gfx = content == 0 ? 16 : 4;
    const std::size_t after = content == 0 ? 44 : 40;  // average_socket_power
    // Offsets from average_socket_power.
    constexpr std::size_t socket = 0, cpu = 2, soc = 4, gfx = 6, cur_gfxclk = 36, coreclk = 48,
                          throttle = 68;
    if (std::size_t(n) < after + throttle + 4) {
        return false;
    }
    const auto add16 = [&](Field field, std::size_t offset) {
        const std::uint16_t v = U16(data, offset);
        if (v != 0xFFFF) {
            Add(field, v);
        }
    };
    add16(GpuTempCenti, temp_gfx);
    add16(SocketMw, after + socket);
    add16(CpuMw, after + cpu);
    add16(SocMw, after + soc);
    add16(GfxMw, after + gfx);
    add16(GpuMhz, after + cur_gfxclk);
    std::uint64_t core_sum = 0, cores = 0;
    for (int i = 0; i < 8; ++i) {
        const std::uint16_t v = U16(data, after + coreclk + 2 * i);
        if (v != 0 && v != 0xFFFF) {
            core_sum += v;
            ++cores;
        }
    }
    if (cores) {
        Add(CpuMhz, core_sum / cores);
    }
    g_throttle.fetch_or(U32(data, after + throttle), std::memory_order_relaxed);
    return true;
}

void SampleSclk(int fd) {
    char text[512];
    const long n = ReadAt0(fd, text, sizeof(text) - 1);
    if (n <= 0) {
        return;
    }
    text[n] = 0;
    // Lines like "1: 1040Mhz *"; the current level is marked with '*'.
    for (char* line = text; line && *line;) {
        char* end = std::strchr(line, '\n');
        if (end) {
            *end = 0;
        }
        if (std::strchr(line, '*')) {
            if (const char* colon = std::strchr(line, ':')) {
                Add(SclkMhz, std::strtoull(colon + 1, nullptr, 10));
            }
            return;
        }
        line = end ? end + 1 : nullptr;
    }
}

void SampleNumber(int fd, Field field, std::uint64_t divide) {
    char text[64];
    const long n = ReadAt0(fd, text, sizeof(text) - 1);
    if (n > 0) {
        text[n] = 0;
        Add(field, std::strtoull(text, nullptr, 10) / divide);
    }
}

void Run(Sources sources, int period_ms) {
    pthread_setname_np(pthread_self(), "bb-power");
    bool reported_format = false;
    bool metrics_ok = sources.metrics >= 0;
    // pp_dpm_sclk, hwmon and gpu_busy_percent change slowly or are averaged already: every 5th.
    for (std::uint64_t tick = 0;; ++tick) {
        if (metrics_ok) {
            metrics_ok = SampleMetrics(sources.metrics, reported_format);
        }
        if (tick % 5 == 0) {
            SampleSclk(sources.sclk);
            SampleNumber(sources.power, HwmonMw, 1000);  // microwatts
            SampleNumber(sources.busy, BusyPct, 1);
        }
        timespec cpu{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
        g_sampler_cpu_us.store(std::uint64_t(cpu.tv_sec) * 1000000 + cpu.tv_nsec / 1000,
                               std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::milliseconds(period_ms));
    }
}
#endif

} // namespace

bool Start() {
#ifdef __linux__
    static const bool started = [] {
        const char* off = std::getenv("BB_POWER_STATS");
        if (off && std::strcmp(off, "0") == 0) {
            return false;
        }
        Sources sources;
        if (!FindSources(sources)) {
            std::printf("Power stats: no amdgpu sysfs files found\n");
            return false;
        }
        const char* period = std::getenv("BB_POWER_SAMPLE_MS");
        int period_ms = period ? std::atoi(period) : 50;
        if (period_ms < 1) {
            period_ms = 50;
        }
        std::printf("Power stats: %s, every %d ms (gpu_metrics %s, pp_dpm_sclk %s, hwmon power %s, "
                    "gpu_busy_percent %s)\n",
                    sources.device.c_str(), period_ms, sources.metrics >= 0 ? "yes" : "no",
                    sources.sclk >= 0 ? "yes" : "no", sources.power >= 0 ? "yes" : "no",
                    sources.busy >= 0 ? "yes" : "no");
        g_running = true;
        std::thread(Run, sources, period_ms).detach();
        return true;
    }();
    return started;
#else
    return false;
#endif
}

Snapshot Read() {
    Snapshot s{};
    for (int i = 0; i < FieldCount; ++i) {
        s.count[i] = g_count[i].load(std::memory_order_relaxed);
        s.sum[i] = g_sum[i].load(std::memory_order_relaxed);
    }
    s.throttle = g_throttle.load(std::memory_order_relaxed);
    s.sampler_cpu_us = g_sampler_cpu_us.load(std::memory_order_relaxed);
    return s;
}

void Means(const Snapshot& now, Snapshot& last, double mean[FieldCount]) {
    for (int i = 0; i < FieldCount; ++i) {
        // The count is read before the sum, so a sample may be in the sum and not the count:
        // the mean may be one sample high for one interval, and the next is low by as much.
        if (now.count[i] > last.count[i]) {
            mean[i] = double(now.sum[i] - last.sum[i]) / double(now.count[i] - last.count[i]);
        }
    }
    last = now;
}

void Report(double window_s) {
    if (!g_running) {
        return;
    }
    static Snapshot last{};
    static double mean[FieldCount];
    const Snapshot now = Read();
    const std::uint64_t cpu_us = now.sampler_cpu_us - last.sampler_cpu_us;
    Means(now, last, mean);
    std::printf("Power: GPU %.0f MHz (sclk %.0f), busy %.0f%%, %.1f C; APU %.2f W (hwmon %.2f W): "
                "CPU %.2f W, GPU %.2f W, SoC %.2f W; CPU %.0f MHz; throttle %#x; sampler %.1f ms/s\n",
                mean[GpuMhz], mean[SclkMhz], mean[BusyPct], mean[GpuTempCenti] / 100.0,
                mean[SocketMw] / 1000.0, mean[HwmonMw] / 1000.0, mean[CpuMw] / 1000.0,
                mean[GfxMw] / 1000.0, mean[SocMw] / 1000.0, mean[CpuMhz],
                g_throttle.exchange(0), window_s > 0 ? cpu_us / 1e3 / window_s : 0.0);
}

} // namespace BbPower
