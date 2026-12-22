// SPDX-License-Identifier: GPL-2.0-or-later
// deck: CPU time per thread (gpu/shim/bbport_thread_cpu.cpp): a busy thread and a sleeping one,
// grouped by name in the report.
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>

#include "gpu/shim/bbport_thread_cpu.h"

int main() {
    std::atomic<bool> stop{false};
    std::thread busy([&] {
        pthread_setname_np(pthread_self(), "bb-test-busy");
        while (!stop.load(std::memory_order_relaxed)) {
        }
    });
    std::thread sleeper([&] {
        pthread_setname_np(pthread_self(), "bb-test-sleep");
        while (!stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    char path[] = "/tmp/bb-thread-cpu-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    std::fflush(stdout);
    const int saved = dup(STDOUT_FILENO);
    BbThreadCpu::Report(0);  // baseline
    const auto start = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const double window =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    dup2(fd, STDOUT_FILENO);
    BbThreadCpu::Report(window);
    std::fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    stop = true;
    busy.join();
    sleeper.join();

    char text[8192] = {};
    assert(pread(fd, text, sizeof(text) - 1, 0) > 0);
    close(fd);
    unlink(path);
    std::fputs(text, stdout);
    assert(std::strstr(text, "Thread CPU:"));
    const char* busy_line = std::strstr(text, "bb-test-busy");
    assert(busy_line);
    double busy_pct = 0;
    assert(std::sscanf(busy_line, "bb-test-busy x1 %lf%%", &busy_pct) == 1);
    assert(busy_pct > 50.0 && busy_pct < 110.0);
    const char* sleep_line = std::strstr(text, "bb-test-sleep");
    assert(sleep_line);
    double sleep_pct = 100;
    double waiting = 0, voluntary = 0;
    assert(std::sscanf(sleep_line, "bb-test-sleep x1 %lf%% (%*f%%), waiting %lf, switches %lf",
                       &sleep_pct, &waiting, &voluntary) == 3);
    assert(sleep_pct < 10.0);
    assert(voluntary > 50.0);  // ~200 sleeps a second
    std::printf("thread cpu test passed\n");
    return 0;
}
