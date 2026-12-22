// SPDX-License-Identifier: GPL-2.0-or-later
// deck: BB_PROFILE=1 (with BB_FRAME_STATS, Linux): where each thread spends its CPU time.
// The kernel samples every thread once per BB_PROFILE_PERIOD_US (default 1000) µs of that
// thread's CPU time (perf_event_open, task clock, user mode only, so the time in the kernel is
// not in it). No signals reach the game's threads. Each sample keeps the code address and the
// first return addresses found through frame pointers (the port's code has them; the game's may
// not, so its callers can be wrong). Every frame-stats window (5 s) the samples go, grouped by
// thread name, to BB_PROFILE_LOG, by default the frame log's path with .profile.txt in place of
// .frames.csv. Addresses: "g+offset" is the game's code (from 0x800000000), "file+offset" an
// offset into a host library, as addr2line takes it. "pause" marks a sample at a pause
// instruction: a thread spinning while it waits.
#pragma once

namespace BbProfile {
/// Starts the sampler once if BB_PROFILE=1; false when not running.
bool Start();
/// Writes the samples of the window that ended (`window_s` long) and prints a summary line.
void Report(double window_s);
} // namespace BbProfile
