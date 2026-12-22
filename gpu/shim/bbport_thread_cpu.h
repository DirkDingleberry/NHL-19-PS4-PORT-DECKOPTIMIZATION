// SPDX-License-Identifier: GPL-2.0-or-later
// deck: CPU time per thread for BB_FRAME_STATS (Linux). On the Steam Deck the CPU took ~9 W of
// the APU's 15 W in live play and held the GPU at ~700 MHz (docs/deck/12): this shows which
// threads spend it. Every report reads /proc/self/task/*/{comm,stat,schedstat,status} and
// prints the threads (grouped by name) that ran longest since the last report, with their
// kernel share, time spent waiting for a core, and context switches.
// BB_THREAD_CPU=0 turns it off; BB_THREAD_CPU_TOP=<n> (default 16) sets how many lines.
#pragma once

namespace BbThreadCpu {
/// Prints the report for the time since the last call; the first call only takes a baseline.
void Report(double window_s);
} // namespace BbThreadCpu
