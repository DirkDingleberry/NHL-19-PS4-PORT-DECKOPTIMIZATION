// SPDX-License-Identifier: GPL-2.0-or-later
// deck: BB_PROFILE (gpu/shim/bbport_profile.cpp): a thread spinning on pause and a busy one
// show up under their names, the spinning one marked "pause". Skipped where the kernel does
// not allow perf_event_open.
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>

#include "gpu/shim/bbport_profile.h"

namespace {
std::atomic<bool> stop{false};
std::atomic<unsigned long> sink{0};

__attribute__((noinline)) void Spin() {
    while (!stop.load(std::memory_order_relaxed)) {
        _mm_pause();
    }
}

__attribute__((noinline)) void Work() {
    unsigned long x = 1;
    while (!stop.load(std::memory_order_relaxed)) {
        for (int i = 0; i < 1000; ++i) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
        }
        sink.store(x, std::memory_order_relaxed);
    }
}
} // namespace

int main() {
    char path[] = "/tmp/bb-profile-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    setenv("BB_PROFILE", "1", 1);
    setenv("BB_PROFILE_LOG", path, 1);
    std::thread spinner([] {
        pthread_setname_np(pthread_self(), "bb-test-spin");
        Spin();
    });
    std::thread worker([] {
        pthread_setname_np(pthread_self(), "bb-test-work");
        Work();
    });
    assert(BbProfile::Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));  // a rescan, then samples
    BbProfile::Report(1.5);
    stop = true;
    spinner.join();
    worker.join();

    std::string text;
    if (FILE* f = std::fopen(path, "r")) {
        char line[512];
        while (std::fgets(line, sizeof(line), f)) {
            text += line;
        }
        std::fclose(f);
    }
    unlink(path);
    std::fputs(text.c_str(), stdout);
    if (text.find("samples 0 ") != std::string::npos && text.find("thread ") == std::string::npos) {
        std::printf("profile test skipped: no samples (perf_event_open not allowed here?)\n");
        return 0;
    }
    const std::size_t spin = text.find("thread bb-test-spin");
    const std::size_t work = text.find("thread bb-test-work");
    assert(spin != std::string::npos && work != std::string::npos);
    // The spinning thread's first leaf is at its pause; the worker's is not.
    const std::size_t spin_leaf_end = text.find('\n', text.find("  leaf", spin));
    assert(text.substr(spin, spin_leaf_end - spin).find(" pause") != std::string::npos);
    const std::size_t work_leaf_end = text.find('\n', text.find("  leaf", work));
    assert(text.substr(work, work_leaf_end - work).find(" pause") == std::string::npos);
    std::printf("profile test passed\n");
    return 0;
}
