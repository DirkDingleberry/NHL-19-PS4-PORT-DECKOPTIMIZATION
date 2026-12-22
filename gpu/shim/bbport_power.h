// SPDX-License-Identifier: GPL-2.0-or-later
// deck: GPU clock and APU power sampling (Linux, amdgpu), for BB_FRAME_STATS and BB_FRAME_LOG.
// On the Steam Deck CPU and GPU share one power budget, and the automatic GPU clock ran at about
// 60% of a fixed 1,600 MHz (docs/deck/08, 12). This records the clock and the power split per
// frame, to see whether the clock drops in slow stretches and whether CPU power is the reason.
// A background thread reads sysfs every BB_POWER_SAMPLE_MS (default 50) ms: gpu_metrics (SMU
// clocks and power by CPU / GFX / SoC), pp_dpm_sclk, hwmon power1_average, gpu_busy_percent.
// BB_POWER_STATS=0 turns it off. On other systems every value reads as 0.
#pragma once

#include <cstdint>

namespace BbPower {

enum Field : int {
    GpuMhz,     // gpu_metrics current_gfxclk
    SclkMhz,    // pp_dpm_sclk, the level marked current
    SocketMw,   // gpu_metrics average_socket_power (whole APU)
    CpuMw,      // gpu_metrics average_cpu_power
    GfxMw,      // gpu_metrics average_gfx_power
    SocMw,      // gpu_metrics average_soc_power
    HwmonMw,    // hwmon power1_average (whole APU, as the performance overlay shows)
    BusyPct,    // gpu_busy_percent
    CpuMhz,     // gpu_metrics current_coreclk, mean of the cores reported
    GpuTempCenti, // gpu_metrics temperature_gfx, hundredths of a degree C
    FieldCount
};

/// Running sums since start; a value's mean over an interval is its sum's change divided by the
/// change of its count (each field has its own count: sources are read at different rates).
struct Snapshot {
    std::uint64_t sum[FieldCount];
    std::uint64_t count[FieldCount];
    std::uint32_t throttle;   // gpu_metrics throttle_status bits seen since the last Report
    std::uint64_t sampler_cpu_us;
};

/// Starts the sampler once (when enabled and on Linux); false when nothing is sampled.
bool Start();
Snapshot Read();

/// Means since `last` (updated to `now`); a field without new samples keeps its value in `mean`.
void Means(const Snapshot& now, Snapshot& last, double mean[FieldCount]);

/// One line for the 5 s frame stats.
void Report(double window_s);

} // namespace BbPower
