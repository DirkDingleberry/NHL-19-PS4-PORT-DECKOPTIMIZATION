// SPDX-License-Identifier: GPL-2.0-or-later
// deck: GPU clock and power sampling (gpu/shim/bbport_power.cpp) against a fake amdgpu sysfs
// folder, with gpu_metrics laid out as the kernel's structs (kgd_pp_interface.h): v2_0, which
// puts the timestamp first, and v2_2, which the Steam Deck's driver uses.
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "gpu/shim/bbport_power.h"

namespace {

struct metrics_table_header {
    uint16_t structure_size;
    uint8_t format_revision;
    uint8_t content_revision;
};

struct gpu_metrics_v2_0 {
    metrics_table_header common_header;
    uint64_t system_clock_counter;
    uint16_t temperature_gfx, temperature_soc, temperature_core[8], temperature_l3[2];
    uint16_t average_gfx_activity, average_mm_activity;
    uint16_t average_socket_power, average_cpu_power, average_soc_power, average_gfx_power;
    uint16_t average_core_power[8];
    uint16_t average_gfxclk_frequency, average_socclk_frequency, average_uclk_frequency,
        average_fclk_frequency, average_vclk_frequency, average_dclk_frequency;
    uint16_t current_gfxclk, current_socclk, current_uclk, current_fclk, current_vclk, current_dclk;
    uint16_t current_coreclk[8], current_l3clk[2];
    uint32_t throttle_status;
    uint16_t fan_pwm, padding;
};

struct gpu_metrics_v2_2 {
    metrics_table_header common_header;
    uint16_t temperature_gfx, temperature_soc, temperature_core[8], temperature_l3[2];
    uint16_t average_gfx_activity, average_mm_activity;
    uint64_t system_clock_counter;
    uint16_t average_socket_power, average_cpu_power, average_soc_power, average_gfx_power;
    uint16_t average_core_power[8];
    uint16_t average_gfxclk_frequency, average_socclk_frequency, average_uclk_frequency,
        average_fclk_frequency, average_vclk_frequency, average_dclk_frequency;
    uint16_t current_gfxclk, current_socclk, current_uclk, current_fclk, current_vclk, current_dclk;
    uint16_t current_coreclk[8], current_l3clk[2];
    uint32_t throttle_status;
    uint16_t fan_pwm, padding[3];
    uint64_t indep_throttle_status;
};

void WriteFile(const std::string& path, const void* data, std::size_t size) {
    FILE* f = std::fopen(path.c_str(), "wb");
    assert(f);
    assert(std::fwrite(data, 1, size, f) == size);
    std::fclose(f);
}

void WriteText(const std::string& path, const char* text) {
    WriteFile(path, text, std::strlen(text));
}

template <typename Metrics>
void Fill(Metrics& m, uint8_t content) {
    std::memset(&m, 0xAB, sizeof(m));  // garbage everywhere the parser must not read
    m.common_header = {uint16_t(sizeof(m)), 2, content};
    m.temperature_gfx = 6512;
    m.average_socket_power = 14800;
    m.average_cpu_power = 5200;
    m.average_soc_power = 2100;
    m.average_gfx_power = 7400;
    m.current_gfxclk = 1040;
    for (int i = 0; i < 8; ++i) {
        m.current_coreclk[i] = i < 4 ? uint16_t(2800 + 100 * i) : 0;  // 4 cores reported
    }
    m.throttle_status = 0x40;
}

bool Near(double a, double b) {
    return std::fabs(a - b) < 1e-6;
}

int Check(uint8_t content) {
    char dir_template[] = "/tmp/bb-power-test-XXXXXX";
    const char* dir_c = mkdtemp(dir_template);
    assert(dir_c);
    const std::string dir = dir_c;
    WriteText(dir + "/vendor", "0x1002\n");
    if (content == 0) {
        gpu_metrics_v2_0 m;
        Fill(m, 0);
        WriteFile(dir + "/gpu_metrics", &m, sizeof(m));
    } else {
        gpu_metrics_v2_2 m;
        Fill(m, content);
        WriteFile(dir + "/gpu_metrics", &m, sizeof(m));
    }
    WriteText(dir + "/pp_dpm_sclk", "0: 200Mhz\n1: 1040Mhz *\n2: 1600Mhz\n");
    WriteText(dir + "/gpu_busy_percent", "87\n");
    assert(mkdir((dir + "/hwmon").c_str(), 0755) == 0);
    assert(mkdir((dir + "/hwmon/hwmon3").c_str(), 0755) == 0);
    WriteText(dir + "/hwmon/hwmon3/power1_average", "15000000\n");
    setenv("BB_POWER_SYSFS", dir.c_str(), 1);
    setenv("BB_POWER_SAMPLE_MS", "2", 1);

    BbPower::Snapshot last = BbPower::Read();
    assert(BbPower::Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    double mean[BbPower::FieldCount] = {};
    BbPower::Means(BbPower::Read(), last, mean);
    std::printf("v2_%u: gpu %.0f MHz, sclk %.0f, busy %.0f, socket %.0f mW, cpu %.0f, gfx %.0f, "
                "soc %.0f, hwmon %.0f mW, cpu %.0f MHz, temp %.0f\n",
                content, mean[BbPower::GpuMhz], mean[BbPower::SclkMhz], mean[BbPower::BusyPct],
                mean[BbPower::SocketMw], mean[BbPower::CpuMw], mean[BbPower::GfxMw],
                mean[BbPower::SocMw], mean[BbPower::HwmonMw], mean[BbPower::CpuMhz],
                mean[BbPower::GpuTempCenti]);
    std::fflush(stdout);  // the child leaves with _Exit
    assert(Near(mean[BbPower::GpuMhz], 1040));
    assert(Near(mean[BbPower::SclkMhz], 1040));
    assert(Near(mean[BbPower::BusyPct], 87));
    assert(Near(mean[BbPower::SocketMw], 14800));
    assert(Near(mean[BbPower::CpuMw], 5200));
    assert(Near(mean[BbPower::GfxMw], 7400));
    assert(Near(mean[BbPower::SocMw], 2100));
    assert(Near(mean[BbPower::HwmonMw], 15000));
    assert(Near(mean[BbPower::CpuMhz], 2950));
    assert(Near(mean[BbPower::GpuTempCenti], 6512));
    assert(BbPower::Read().throttle == 0x40);
    // No new samples: the means keep their values.
    BbPower::Snapshot same = last;
    BbPower::Means(same, last, mean);
    assert(Near(mean[BbPower::GpuMhz], 1040));
    return 0;
}

} // namespace

int main() {
    // Start() runs once per process: each layout in its own child.
    for (const uint8_t content : {uint8_t(0), uint8_t(2), uint8_t(3)}) {
        const pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            std::_Exit(Check(content));
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            std::printf("power stats test failed for gpu_metrics v2_%u\n", content);
            return 1;
        }
    }
    std::printf("power stats test passed\n");
    return 0;
}
