// SPDX-License-Identifier: GPL-2.0-or-later
// deck: per-thread CPU sampling with perf_event_open; see bbport_profile.h.
#include "bbport_profile.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef __linux__
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#endif

namespace BbProfile {

#ifdef __linux__
namespace {

constexpr std::uint64_t kGuestBase = 0x800000000ull, kGuestEnd = 0x900000000ull;
constexpr std::size_t kRingPages = 16;

struct Ring {
    int fd = -1;
    void* base = nullptr;
    std::size_t bytes = 0;
    std::string name;
    bool seen = false;
};

struct Chain {
    std::uint64_t ip, c1, c2;
    bool operator==(const Chain& o) const {
        return ip == o.ip && c1 == o.c1 && c2 == o.c2;
    }
};
struct ChainHash {
    std::size_t operator()(const Chain& c) const {
        return std::size_t(c.ip * 0x9E3779B97F4A7C15ull ^ c.c1 * 0xC2B2AE3D27D4EB4Full ^ c.c2);
    }
};

struct ThreadAgg {
    std::uint64_t samples = 0;
    std::vector<int> tids;
    std::unordered_map<std::uint64_t, std::uint64_t> leaves;
    std::unordered_map<Chain, std::uint64_t, ChainHash> chains;
};

std::mutex g_mutex;  // g_window, g_lost
std::map<std::string, ThreadAgg> g_window;
std::uint64_t g_lost = 0;
std::atomic<bool> g_running{false};
std::uint64_t g_period_us = 1000;
std::size_t g_page = 4096;

long PerfEventOpen(perf_event_attr* attr, pid_t tid) {
    return syscall(SYS_perf_event_open, attr, tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
}

std::string ThreadName(const std::string& tid) {
    char name[64] = {};
    const std::string path = "/proc/self/task/" + tid + "/comm";
    if (FILE* f = std::fopen(path.c_str(), "r")) {
        if (std::fgets(name, sizeof(name), f)) {
            name[std::strcspn(name, "\n")] = 0;
        }
        std::fclose(f);
    }
    return name;
}

bool OpenRing(pid_t tid, Ring& ring, bool& reported_failure) {
    perf_event_attr attr{};
    attr.size = sizeof(attr);
    attr.type = PERF_TYPE_SOFTWARE;
    attr.config = PERF_COUNT_SW_TASK_CLOCK;
    attr.sample_period = g_period_us * 1000;  // ns of the thread's CPU time
    attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_CALLCHAIN;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    attr.exclude_callchain_kernel = 1;
    attr.sample_max_stack = 8;
    const long fd = PerfEventOpen(&attr, tid);
    if (fd < 0) {
        if (!reported_failure) {
            reported_failure = true;
            int paranoid = -99;
            if (FILE* f = std::fopen("/proc/sys/kernel/perf_event_paranoid", "r")) {
                if (std::fscanf(f, "%d", &paranoid) != 1) {
                    paranoid = -99;
                }
                std::fclose(f);
            }
            std::printf("Profile: perf_event_open failed for thread %d: %s (perf_event_paranoid %d)\n",
                        int(tid), std::strerror(errno), paranoid);
        }
        return false;
    }
    const std::size_t bytes = (1 + kRingPages) * g_page;
    void* base = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, int(fd), 0);
    if (base == MAP_FAILED) {
        if (!reported_failure) {
            reported_failure = true;
            std::printf("Profile: mmap of the sample buffer failed: %s\n", std::strerror(errno));
        }
        close(int(fd));
        return false;
    }
    ring.fd = int(fd);
    ring.base = base;
    ring.bytes = bytes;
    return true;
}

void CloseRing(Ring& ring) {
    if (ring.base) {
        munmap(ring.base, ring.bytes);
    }
    if (ring.fd >= 0) {
        close(ring.fd);
    }
    ring = Ring{};
}

void Copy(const char* data, std::size_t size, std::uint64_t at, void* out, std::size_t n) {
    char* dst = static_cast<char*>(out);
    for (std::size_t done = 0; done < n;) {
        const std::size_t offset = std::size_t((at + done) % size);
        const std::size_t chunk = std::min(n - done, size - offset);
        std::memcpy(dst + done, data + offset, chunk);
        done += chunk;
    }
}

void Drain(int tid, Ring& ring) {
    auto* meta = static_cast<perf_event_mmap_page*>(ring.base);
    const char* data = static_cast<const char*>(ring.base) + g_page;
    const std::size_t size = kRingPages * g_page;
    const std::uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
    std::uint64_t tail = meta->data_tail;
    std::uint64_t record[512];
    std::lock_guard lock{g_mutex};
    ThreadAgg& agg = g_window[ring.name];
    if (std::find(agg.tids.begin(), agg.tids.end(), tid) == agg.tids.end()) {
        agg.tids.push_back(tid);
    }
    while (tail < head) {
        perf_event_header header;
        Copy(data, size, tail, &header, sizeof(header));
        if (header.size < sizeof(header) || header.size > sizeof(record)) {
            tail = head;  // corrupt: drop the rest
            break;
        }
        Copy(data, size, tail, record, header.size);
        tail += header.size;
        const std::uint64_t* p = record + 1;  // after the header
        if (header.type == PERF_RECORD_LOST) {
            g_lost += p[1];
            continue;
        }
        if (header.type != PERF_RECORD_SAMPLE) {
            continue;
        }
        const std::uint64_t ip = p[0];
        const std::uint64_t nr = p[2];  // p[1]: pid and tid
        const std::uint64_t* chain = p + 3;
        if ((3 + nr) * 8 + sizeof(header) > header.size) {
            continue;
        }
        std::uint64_t callers[2] = {0, 0};
        int found = 0;
        bool skipped_ip = false;
        for (std::uint64_t i = 0; i < nr && found < 2; ++i) {
            const std::uint64_t address = chain[i];
            if (address >= std::uint64_t(PERF_CONTEXT_MAX)) {
                continue;  // context markers
            }
            if (!skipped_ip && address == ip) {
                skipped_ip = true;
                continue;
            }
            skipped_ip = true;
            callers[found++] = address;
        }
        ++agg.samples;
        ++agg.leaves[ip];
        ++agg.chains[Chain{ip, callers[0], callers[1]}];
    }
    __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
}

void Run() {
    pthread_setname_np(pthread_self(), "bb:profile");
    std::map<int, Ring> rings;
    bool reported_failure = false;
    auto next_scan = std::chrono::steady_clock::now();
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_scan) {
            next_scan = now + std::chrono::seconds(1);
            for (auto& [tid, ring] : rings) {
                ring.seen = false;
            }
            if (DIR* dir = opendir("/proc/self/task")) {
                while (const dirent* entry = readdir(dir)) {
                    const int tid = std::atoi(entry->d_name);
                    if (tid <= 0) {
                        continue;
                    }
                    auto it = rings.find(tid);
                    if (it == rings.end()) {
                        Ring ring;
                        if (!OpenRing(tid, ring, reported_failure)) {
                            continue;
                        }
                        it = rings.emplace(tid, ring).first;
                    }
                    it->second.seen = true;
                    it->second.name = ThreadName(entry->d_name);  // names change after start
                }
                closedir(dir);
            }
            for (auto it = rings.begin(); it != rings.end();) {
                if (!it->second.seen) {
                    Drain(it->first, it->second);
                    CloseRing(it->second);
                    it = rings.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& [tid, ring] : rings) {
            Drain(tid, ring);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

struct Mapping {
    std::uint64_t start, end, offset;
    std::string file;
};

std::vector<Mapping> ReadMaps() {
    std::vector<Mapping> maps;
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) {
        return maps;
    }
    char line[1024];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long start, end, offset;
        char perms[8];
        int path_at = 0;
        if (std::sscanf(line, "%llx-%llx %7s %llx %*s %*s %n", &start, &end, perms, &offset,
                        &path_at) < 4 ||
            perms[2] != 'x') {
            continue;
        }
        std::string file = path_at > 0 ? line + path_at : "";
        file.erase(file.find_last_not_of(" \n") + 1);
        const std::size_t slash = file.rfind('/');
        if (slash != std::string::npos) {
            file = file.substr(slash + 1);
        }
        maps.push_back({start, end, offset, file});
    }
    std::fclose(f);
    return maps;
}

std::string Name(const std::vector<Mapping>& maps, std::uint64_t address) {
    char text[160];
    if (address == 0) {
        return "-";
    }
    if (address >= kGuestBase && address < kGuestEnd) {
        std::snprintf(text, sizeof(text), "g+%#llx", (unsigned long long)(address - kGuestBase));
        return text;
    }
    for (const Mapping& m : maps) {
        if (address >= m.start && address < m.end) {
            std::snprintf(text, sizeof(text), "%s+%#llx",
                          m.file.empty() ? "anon" : m.file.c_str(),
                          (unsigned long long)(address - m.start + m.offset));
            return text;
        }
    }
    std::snprintf(text, sizeof(text), "%#llx", (unsigned long long)address);
    return text;
}

/// A pause instruction (F3 90) at or just before the sampled address: a spin-wait loop.
bool AtPause(std::uint64_t address) {
    unsigned char bytes[4] = {};
    iovec local{bytes, sizeof(bytes)}, remote{reinterpret_cast<void*>(address - 2), sizeof(bytes)};
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != ssize_t(sizeof(bytes))) {
        return false;
    }
    return (bytes[0] == 0xF3 && bytes[1] == 0x90) || (bytes[2] == 0xF3 && bytes[3] == 0x90);
}

FILE* OpenLog() {
    std::string path;
    if (const char* p = std::getenv("BB_PROFILE_LOG"); p && *p) {
        path = p;
    } else if (const char* frames = std::getenv("BB_FRAME_LOG"); frames && *frames) {
        path = frames;
        const std::string suffix = ".frames.csv";
        if (path.size() > suffix.size() &&
            path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0) {
            path.resize(path.size() - suffix.size());
        }
        path += ".profile.txt";
    } else {
        path = "bb-profile.txt";
    }
    FILE* f = std::fopen(path.c_str(), "w");
    std::printf("Profile: samples every %llu us of each thread's CPU time, to %s%s\n",
                (unsigned long long)g_period_us, path.c_str(), f ? "" : " (could not open it)");
    return f;
}

} // namespace
#endif

bool Start() {
#ifdef __linux__
    static const bool started = [] {
        const char* on = std::getenv("BB_PROFILE");
        if (!on || std::strcmp(on, "1") != 0) {
            return false;
        }
        if (const char* period = std::getenv("BB_PROFILE_PERIOD_US")) {
            const long long us = std::atoll(period);
            g_period_us = us >= 100 ? std::uint64_t(us) : 1000;
        }
        const long page = sysconf(_SC_PAGESIZE);
        g_page = page > 0 ? std::size_t(page) : 4096;
        g_running = true;
        std::thread(Run).detach();
        return true;
    }();
    return started;
#else
    return false;
#endif
}

void Report(double window_s) {
#ifdef __linux__
    if (!g_running) {
        return;
    }
    static FILE* const log = OpenLog();
    static unsigned window = 0;
    static const auto start = std::chrono::steady_clock::now();
    std::map<std::string, ThreadAgg> taken;
    std::uint64_t lost;
    {
        std::lock_guard lock{g_mutex};
        taken.swap(g_window);
        lost = g_lost;
        g_lost = 0;
    }
    std::uint64_t total = 0;
    for (const auto& [name, agg] : taken) {
        total += agg.samples;
    }
    ++window;
    std::printf("Profile: %llu samples (%.0f%% of a core), %llu lost\n", (unsigned long long)total,
                window_s > 0 ? total * g_period_us / (window_s * 1e4) : 0.0,
                (unsigned long long)lost);
    if (!log) {
        return;
    }
    const auto maps = ReadMaps();
    std::fprintf(log, "window %u t=%.1f s length %.2f s samples %llu lost %llu period_us %llu\n",
                 window,
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                 window_s, (unsigned long long)total, (unsigned long long)lost,
                 (unsigned long long)g_period_us);
    std::vector<std::pair<std::string, const ThreadAgg*>> threads;
    for (const auto& [name, agg] : taken) {
        if (agg.samples >= 10) {
            threads.emplace_back(name, &agg);
        }
    }
    std::sort(threads.begin(), threads.end(),
              [](const auto& a, const auto& b) { return a.second->samples > b.second->samples; });
    for (const auto& [name, agg] : threads) {
        std::fprintf(log, "thread %s x%zu samples %llu\n", name.c_str(), agg->tids.size(),
                     (unsigned long long)agg->samples);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> leaves(agg->leaves.begin(),
                                                                    agg->leaves.end());
        std::sort(leaves.begin(), leaves.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        for (std::size_t i = 0; i < leaves.size() && i < 40; ++i) {
            if (leaves[i].second < 2) {
                break;
            }
            std::fprintf(log, "  leaf %llu %s%s\n", (unsigned long long)leaves[i].second,
                         Name(maps, leaves[i].first).c_str(),
                         AtPause(leaves[i].first) ? " pause" : "");
        }
        std::vector<std::pair<Chain, std::uint64_t>> chains(agg->chains.begin(), agg->chains.end());
        std::sort(chains.begin(), chains.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        for (std::size_t i = 0; i < chains.size() && i < 30; ++i) {
            if (chains[i].second < 3) {
                break;
            }
            std::fprintf(log, "  chain %llu %s < %s < %s\n", (unsigned long long)chains[i].second,
                         Name(maps, chains[i].first.ip).c_str(),
                         Name(maps, chains[i].first.c1).c_str(),
                         Name(maps, chains[i].first.c2).c_str());
        }
    }
    std::fflush(log);
#else
    (void)window_s;
#endif
}

} // namespace BbProfile
