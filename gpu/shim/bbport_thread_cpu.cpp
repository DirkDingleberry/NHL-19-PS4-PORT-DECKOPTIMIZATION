// SPDX-License-Identifier: GPL-2.0-or-later
// deck: CPU time per thread; see bbport_thread_cpu.h.
#include "bbport_thread_cpu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef __linux__
#include <algorithm>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>
#endif

namespace BbThreadCpu {

#ifdef __linux__
namespace {

struct Times {
    std::uint64_t run_ns = 0, wait_ns = 0, user_ticks = 0, system_ticks = 0, voluntary = 0,
                  forced = 0;
};

struct Thread {
    std::string name;
    Times times;
};

long ReadFile(const std::string& path, char* buffer, std::size_t size) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    const ssize_t n = read(fd, buffer, size - 1);
    close(fd);
    buffer[n > 0 ? n : 0] = 0;
    return n;
}

bool ReadThread(const std::string& dir, Thread& out) {
    char text[2048];
    // stat: "tid (name) state ppid ..."; utime and stime are fields 14 and 15.
    if (ReadFile(dir + "/stat", text, sizeof(text)) <= 0) {
        return false;
    }
    const char* open_paren = std::strchr(text, '(');
    const char* close_paren = std::strrchr(text, ')');
    if (!open_paren || !close_paren || close_paren < open_paren) {
        return false;
    }
    out.name.assign(open_paren + 1, close_paren);
    const char* p = close_paren + 1;
    for (int field = 3; field <= 15 && *p; ++field) {
        while (*p == ' ') {
            ++p;
        }
        if (field == 14) {
            out.times.user_ticks = std::strtoull(p, nullptr, 10);
        } else if (field == 15) {
            out.times.system_ticks = std::strtoull(p, nullptr, 10);
        }
        while (*p && *p != ' ') {
            ++p;
        }
    }
    // schedstat: time on a core and time waiting for one, ns (more exact than the ticks).
    if (ReadFile(dir + "/schedstat", text, sizeof(text)) > 0) {
        char* end = nullptr;
        out.times.run_ns = std::strtoull(text, &end, 10);
        out.times.wait_ns = std::strtoull(end, nullptr, 10);
    } else {
        const long hz = sysconf(_SC_CLK_TCK);
        out.times.run_ns =
            (out.times.user_ticks + out.times.system_ticks) * (1000000000ull / (hz > 0 ? hz : 100));
    }
    if (ReadFile(dir + "/status", text, sizeof(text)) > 0) {
        if (const char* v = std::strstr(text, "\nvoluntary_ctxt_switches:")) {
            out.times.voluntary = std::strtoull(v + 25, nullptr, 10);
        }
        if (const char* f = std::strstr(text, "\nnonvoluntary_ctxt_switches:")) {
            out.times.forced = std::strtoull(f + 28, nullptr, 10);
        }
    }
    return true;
}

struct Group {
    std::string name;
    int threads = 0;
    double run_ns = 0, wait_ns = 0, user_ticks = 0, system_ticks = 0, voluntary = 0, forced = 0;
};

} // namespace
#endif

void Report(double window_s) {
#ifdef __linux__
    static const bool enabled = [] {
        const char* value = std::getenv("BB_THREAD_CPU");
        return !(value && std::strcmp(value, "0") == 0);
    }();
    if (!enabled) {
        return;
    }
    static std::map<long, Thread> last;
    static bool have_baseline = false;
    std::map<long, Thread> now;
    if (DIR* dir = opendir("/proc/self/task")) {
        while (const dirent* entry = readdir(dir)) {
            const long tid = std::strtol(entry->d_name, nullptr, 10);
            Thread thread;
            if (tid > 0 && ReadThread(std::string("/proc/self/task/") + entry->d_name, thread)) {
                now.emplace(tid, std::move(thread));
            }
        }
        closedir(dir);
    }
    if (!have_baseline || window_s <= 0) {
        have_baseline = true;
        last = std::move(now);
        return;
    }
    std::map<std::string, Group> groups;
    Group total;
    int born = 0, ended = 0;
    for (const auto& [tid, thread] : now) {
        const auto before = last.find(tid);
        const Times old = before != last.end() ? before->second.times : Times{};
        born += before == last.end();
        const Times& t = thread.times;
        Group& g = groups[thread.name];
        g.name = thread.name;
        for (Group* sum : {&g, &total}) {
            sum->threads += 1;
            sum->run_ns += double(t.run_ns - std::min(old.run_ns, t.run_ns));
            sum->wait_ns += double(t.wait_ns - std::min(old.wait_ns, t.wait_ns));
            sum->user_ticks += double(t.user_ticks - std::min(old.user_ticks, t.user_ticks));
            sum->system_ticks +=
                double(t.system_ticks - std::min(old.system_ticks, t.system_ticks));
            sum->voluntary += double(t.voluntary - std::min(old.voluntary, t.voluntary));
            sum->forced += double(t.forced - std::min(old.forced, t.forced));
        }
    }
    for (const auto& [tid, thread] : last) {
        ended += now.find(tid) == now.end();
    }
    last = std::move(now);

    std::vector<Group> sorted;
    for (auto& [name, g] : groups) {
        sorted.push_back(g);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const Group& a, const Group& b) { return a.run_ns > b.run_ns; });
    static const std::size_t top = [] {
        const char* value = std::getenv("BB_THREAD_CPU_TOP");
        const int n = value ? std::atoi(value) : 16;
        return std::size_t(n > 0 ? n : 16);
    }();
    const auto core_pct = [&](double ns) { return ns / (window_s * 1e7); };
    const auto kernel_pct = [&](const Group& g) {
        const double ticks = g.user_ticks + g.system_ticks;
        return ticks > 0 ? core_pct(g.run_ns) * g.system_ticks / ticks : 0.0;
    };
    std::printf("Thread CPU: %.0f%% of a core in all (kernel %.0f%%), waiting for a core %.1f ms/s; "
                "%d threads (%d new, %d ended); by name: %% of a core (kernel), waiting ms/s, "
                "switches/s voluntary/forced\n",
                core_pct(total.run_ns), kernel_pct(total), total.wait_ns / (window_s * 1e6),
                total.threads, born, ended);
    double rest_ns = 0;
    int rest_threads = 0;
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        const Group& g = sorted[i];
        if (i >= top) {
            rest_ns += g.run_ns;
            rest_threads += g.threads;
            continue;
        }
        std::printf("  %-16s x%-2d %5.1f%% (%4.1f%%), waiting %5.1f, switches %6.0f / %4.0f\n",
                    g.name.c_str(), g.threads, core_pct(g.run_ns), kernel_pct(g),
                    g.wait_ns / (window_s * 1e6), g.voluntary / window_s, g.forced / window_s);
    }
    if (rest_threads) {
        std::printf("  (others)         x%-2d %5.1f%%\n", rest_threads, core_pct(rest_ns));
    }
#else
    (void)window_s;
#endif
}

} // namespace BbThreadCpu
