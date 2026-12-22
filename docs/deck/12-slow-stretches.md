# Slow frames left after the defaults: protection changes, then the GPU (2026-12-20)

**Status: analysed from run `20261220_225842` (hot pages, early submit, `BB_VMA_DEDICATED_MB=32`,
automatic GPU clock). Protection changes are not the cause; the slow stretches are GPU-bound.**

## Protection changes

In play (900-4,000 draws), protection time on the GPU command thread (`protect_ms`) rises with
frame time:

| protect_ms | frames | median frame | over 33 ms |
|---|---|---|---|
| 0-1 | 3,659 | 16.7 ms | 0.1% |
| 1-2 | 9,350 | 17.1 ms | 0.5% |
| 2-4 | 3,960 | 19.6 ms | 3.8% |
| 4-8 | 534 | 25.9 ms | 25.1% |
| 8+ | 37 | 47.0 ms | 86.5% |

But it is a companion, not the cause: slow frames (over 33 ms) take 3.7 ms against 1.3 ms in
fast ones, ~2.4 ms of a ~21 ms difference. They also have more draws (2,950 against 1,800),
dispatches and images, and more of everything brings more protection work. The 5 s reports by
cause (`Protection changes`) are the same in the 8 worst and the 8 best windows (texture watch
~9.6 against 9.0 ms/s, texture unwatch ~10.4 against 10.6, game write open 24 against 29 ms/s).

## What limits the slow stretches: the GPU

GPU profile, worst 5 s windows in play against the best:

| FPS | frame | GPU busy | GPU idle | command thread busy | draws/frame |
|---|---|---|---|---|---|
| 26.6 | 37.6 ms | 45.2 ms | 8.7 | 66% | 3,694 |
| 28.7 | 34.8 ms | 22.9 ms | 1.2 | 63% | 3,043 |
| 35.5 | 28.2 ms | 26.0 ms | 1.9 | 65% | 2,836 |
| 36.2 | 27.6 ms | 28.2 ms | 2.2 | 65% | 2,759 |
| 60.1 | 16.6 ms | 14.9 ms | 4.2 | 68% | 1,666 |

In the slow windows the GPU is busy for the whole frame (idle 1-2 ms), while the command thread
has a third of its time free. Top passes in the worst window: the 4x MSAA scene 10.5 ms, the
2048x2048 shadow pass 5.3 ms, more 4x scene passes 3.0, 2.7, 1.9 ms. These are the cinematic
cameras of `05-gpu-profile.md` and `08-cinematic-frames.md` (replays, stoppages): the game adds
the shadow map and costlier scene passes.

The fixed-clock run (`08`, 1,600 MHz) did the same live play in 8.9 ms of GPU time against ~14-15
on the automatic clock, and had 2.2% of frames over 33 ms against 3.5% here. So the GPU's clock
is still the largest lever.

## Ideas, not tested

- The Deck's CPU and GPU share one power budget (15 W): CPU the port burns waiting (spinning
  threads, yield loops) may lower the GPU's clock. The logs have neither the GPU clock nor power.
  A cheap diagnostic: sample the GPU clock (`pp_dpm_sclk`) and the APU's power (`hwmon`
  `power1_average`), both readable without root, into the 5 s report and the frame log.
- Per game, the owner can set a manual GPU clock in the Deck's performance menu (the `08` result),
  at a cost in battery and heat.
- Less GPU work in cinematic shots (shadow map size, MSAA) needs the game's settings patched or
  the scene-resolution feature extended to these targets; 2x MSAA saved only 0.6 ms (`06`).

## Clock and power logging (built, not yet run on the Deck)

With `BB_FRAME_STATS=1` a background thread (`gpu/shim/bbport_power.cpp`, Linux only) reads the
amdgpu sysfs files every `BB_POWER_SAMPLE_MS` ms (10 in the first run, now 50); `BB_POWER_STATS=0` turns it off.

- `gpu_metrics` (the SMU's table, read every sample): current GPU clock, power of the whole APU
  (socket) and of its CPU, GFX and SoC parts, the CPU cores' clocks, GPU temperature, throttle
  bits. v2_0 and the later v2 layouts are read (the timestamp moved in v2_1; later revisions
  are assumed to keep v2_2's start, checked for v2_3); `power-stats-test` checks the offsets
  against the kernel's structs. The startup line prints the format the Deck reports. Power is
  taken to be in mW, as on Van Gogh; the hwmon value is the check.
- `pp_dpm_sclk` (the level marked current), hwmon `power1_average` (µW) and `gpu_busy_percent`,
  every fifth sample.

The 5 s report gains a `Power:` line (means over the window, throttle bits, the sampler's own CPU
time). `BB_FRAME_LOG` gains `gpu_mhz, sclk_mhz, gpu_busy, apu_w, hwmon_w, cpu_w, gpu_w, soc_w,
cpu_mhz, gpu_temp_c`: means over the frame, or the previous frame's values when no sample fell
in it. Questions for the run: does the GPU clock drop in the slow stretches, is the APU at its
power limit then, and how much of it does the CPU take.

### Run `20261221_121614` (power-stats build, automatic clock, a match)

The readings are consistent: `gpu_metrics` format 2.4; the SMU's GPU clock matches `pp_dpm_sclk`
and its APU power matches hwmon within a few percent in play (so its power is in mW, as
assumed). The sampler took 26-37 ms of CPU per second (~0.3 ms a read of `gpu_metrics`, at
100 Hz): about 1% of the four cores, in a power-limited system. Later runs should sample less
often.

The APU sat at its 15 W limit from about 45 s on, with throttle bits 0x6 (the power-limit
bits) set in every 5 s window. Within those 15 W the firmware trades CPU against GPU:

| frames (from 45 s) | n | frame median | GPU clock | GPU busy | CPU power | CPU clock | GPU power | draws |
|---|---|---|---|---|---|---|---|---|
| GPU under 900 MHz | 14,301 | 16.7 ms | 690 MHz | 87% | 8.9 W | 3,175 MHz | 2.3 W | 1,550 |
| GPU 900-1,300 MHz | 2,723 | 18.9 ms | 1,072 MHz | 86% | 6.7 W | 2,982 MHz | 3.3 W | 1,806 |
| GPU 1,300 MHz and over | 6,102 | 20.4 ms | 1,519 MHz | 98% | 3.7 W | 2,424 MHz | 7.4 W | 1,035 |

- Live play is the first row: the CPU takes ~9 W at ~3.2 GHz and leaves the GPU ~2.3 W, so the
  GPU runs at ~700 MHz and is busy ~87-92% of the time. Frames reach 60 Hz with little margin,
  which fits a third of frames over 20 ms (33.6%; over 33 / 50 ms: 3.4 / 0.8%, as in `225842`).
- Replays and stoppages are the last row: the CPU drops to ~3.5 W and the GPU gets ~7.5 W, near
  its 1,600 MHz top, busy 98-99%, and the frame rate is still 40-50. These stretches are limited
  by the GPU's work even with most of the power; less CPU power would not help them.
- The heaviest windows (2,000-4,400 draws, 21-38 FPS, mostly pregame) need both: CPU ~5-7 W
  and GPU ~1,150-1,430 MHz at 95-97% busy.
- Of the 781 frames over 33 ms, 502 had the GPU at 900-1,300 MHz, 218 at 1,300 and over, 61
  under 900.

So the earlier fixed-clock result (`08`) is explained: a fixed 1,600 MHz makes the firmware cut
the CPU instead. What the CPU spends ~9 W on in live play is not known yet: the logs have no CPU
time per thread. That is the next measurement; less CPU power in live play would raise the GPU's
clock there. Replays need less GPU work instead.

## CPU time per thread (built, not yet run on the Deck)

With `BB_FRAME_STATS=1` every 5 s report now ends with `Thread CPU:` lines
(`gpu/shim/bbport_thread_cpu.cpp`, Linux only; `BB_THREAD_CPU=0` turns it off,
`BB_THREAD_CPU_TOP=<n>` sets how many names are listed, default 16). It reads
`/proc/self/task/*`: time on a core (`schedstat`, ns), the kernel's share of it (`stat` ticks),
time spent waiting for a free core, and voluntary / forced context switches, summed by thread
name (Linux keeps 15 characters of a name). `thread-cpu-test` checks it with a busy thread and
a sleeping one. The power sampler now reads every 50 ms by default, to cost less.

Questions for the run: which threads account for the ~3.2 GHz CPU load in live play (the game's
own, the GPU command and recording threads, the fault handling), and whether any of them spin
(much CPU with many voluntary switches, or near 100% of a core while the frame waits).

### Run `20261221_131402` (thread CPU build, automatic clock, a match)

The power sampler now costs ~6 ms of CPU a second (28 before). Power and clocks repeat the
previous run: live play CPU ~9 W at ~3.2 GHz, GPU ~735 MHz. CPU time per thread, as % of one
core, averaged over the 5 s windows of each kind:

| thread | what it is | live play (45 windows) | replays (13) |
|---|---|---|---|
| `bb:DrawRec` | port: records draws into Vulkan | 77 (kernel 11) | 70 |
| `shadPS4:GpuComm` | port: reads the game's GPU commands | 58 | 40 |
| `bb:VkRecorder`, `bb:VkRecorder1` | port: recording workers, submissions | 58 | 42 |
| `bb:DrawPrep0-3`, `bb:DrawScan` | port: draw preparation | 51 | 36 |
| `General Job 0-3` | game: job workers | 184 (46 each) | 179 |
| `RenderThread` | game | 36 | 34 |
| `SimThread` | game | 24 | 21 |
| others (63 threads) | | 26 | 21 |
| all | | 518 (kernel 50) | 447 (kernel 46) |

- Live play keeps about five of the Deck's eight hardware threads busy. The port's own threads
  are about half of it (~2.45 cores), the game's the other half (~2.5 cores).
- Threads were ready but had no free core for ~2 s per second in all (live play): CPU work is
  bunched (most threads wake together each frame), so the clock is pushed up.
- The game's four `General Job` threads take ~45% of a core each, about the same in live play
  and replays. Their known waits are semaphores (4-6 a frame, 8-10 ms); whether the rest is work
  or spinning before they block cannot be told from these counters. Guest `sched_yield` calls
  are not counted.
- The port's cost per draw in live play (57 FPS x 1,609 draws, ~92,000 draws/s): `DrawRec`
  ~8.4 µs, the command processor ~6.3 µs, all port threads ~27 µs.
- No port thread spins: high CPU use comes with few switches (`DrawRec` ~300 voluntary/s), and
  the threads with many switches (`VkRecorder` ~1,800/s) use little CPU per switch.

Next: a sampling profile (where in the code each thread spends its time) to see whether the
`General Job` threads spin, and what the ~8 µs per draw in `DrawRec` is.

## Sampling profile

`BB_PROFILE=1` (with `BB_FRAME_STATS`, Linux; `gpu/shim/bbport_profile.cpp`): the kernel samples
every thread once per millisecond of its own CPU time (`perf_event_open`, task clock, user mode
only; `BB_PROFILE_PERIOD_US` changes the period). Unlike `BB_SAMPLE_THREAD` (SIGPROF, all
threads in one list, wall time) no signal reaches the game's threads, so their sleeps and waits
are not interrupted. A thread named `bb:profile` reads the samples every 50 ms and finds new
threads every second. Every 5 s window goes to `<stamp>.profile.txt` beside the frame log
(`BB_PROFILE_LOG` overrides): per thread name, the 40 most sampled code addresses ("leaf") and
the 30 most sampled address-and-two-callers chains, with "pause" where the address is at a
`pause` instruction (a spin-wait). Game addresses are `g+offset` from 0x800000000; host ones are
`library+offset`, for addr2line against the same build (`dist/NHL19-profile.AppImage`). Callers
come from frame pointers: the port's code keeps them, the game's may not, and a leaf function
without its own frame hides its direct caller. `profile-test` checks a thread spinning on
`pause` against a busy one.

### Run `20261221_201514` (profile)

340 s: menus, live play, replays and a heavy stretch (210-225 s, 2,600-4,100 draws, 22-30 FPS).
The profiler worked on the Deck: no failures, no lost samples, and the bb:profile thread itself
cost 0.8% of a core. It counts user-mode time only, so it saw 489% of a core in live play where
`Thread CPU` counted 520% with kernel time.

Share of a core by thread, from the samples (30 live windows, 6 replay, 4 heavy):

| Thread | live | replay | heavy | Where the time goes |
|---|---|---|---|---|
| `General Job 0-3` | 187 | 184 | 165 | game job workers; see below |
| `bb:DrawRec` | 68 | 61 | 73 | spread over draw recording: `Image::GetBarriers` 3.4%, `TouchImage` 2.7%, `RunDrawPacket` 2.5%, `BindBuffers`, `AccessBuffer`, `BindTexturesFromSet` ~1.5% each |
| `shadPS4:GpuComm` | 56 | 42 | 54 | `CollectRingBindings` ~16%, `NotePendingRead` + `PendingWriteOverlaps` 10%, libc (copies) 10%, xxhash 5%, `TryPreparedPipeline` 3% |
| `bb:DrawPrep0-3` | 45 | 33 | 44 | `StageSpecialization::operator==` 6%, `ImageResource::GetSharp` 6%, `GetProgram` 3%, libc 12% |
| `bb:VkRecorder`, `VkRecorder1` | 49 | 38 | 49 | libc (host copies of small guest data) 19%, RADV 11%, a `pause` spin in `RecorderThread` 6-8% |
| `RenderThread`, `SimThread` | 56 | 51 | 46 | game |

Percentages inside a row are of that thread's samples. Port threads spin little: `pause` is 6-8%
of the recorders and 1.5% of `DrawRec` in play (21% of `DrawRec` in menus).

The game's job threads spin. In every window, live or replay, at least 16% of their samples
are in one small code range, g+0x32b5b00-0x32b5e00, reached through g+0x32bc9ca from a loop at
g+0x32b6675. Another 8.6% are clock reads (`sceKernelGetProcessTime`/`Counter` or
`clock_gettime`, through `platform_monotonic_ns` and the vDSO), from the same loop. That is at
least a quarter of 1.65-1.87 cores, about 0.45 of a core, and only a lower bound: the file keeps
the 40 most sampled addresses per thread and window, which cover a third of their samples. No
`pause` is in the loop, so it spins at full power. Each job thread also sleeps on a semaphore
(g+0x32c0298) about 3 times a frame, so the loop is most likely a poll of the job queue that
reads the clock to decide when to give up and sleep. UFC 3, on the same EA engine, showed the
same pattern (`docs/ufc3/GROK_HANDOFF.md`, perf round 3): job threads spinning in the queue's
try-pop plus `clock_gettime`; renicing them did not help on a 12-thread desktop, and a
yield/backoff patch was planned but never written.

On the Deck this matters more than on a desktop: CPU and GPU share 15 W, and the slow stretches
are GPU-bound at a GPU clock held down by the power limit. Half a core spinning at ~3 GHz costs
power the GPU could use, and the port's threads wait for a core 1-2 s per second in total
(`DrawRec` 67 ms/s, `DrawPrep` ~145 ms/s each in live play).

The port-side hot spots (`CollectRingBindings`, the pending-write checks, `StageSpecialization`
compares) match the UFC 3 perf list and are candidates after the job spin.

## The job workers' polling limit (`BB_JOB_SPIN_US`)

Read from the v1.60 eboot (`eboot.bin` copied to the PC outside the repository, never committed).
The worker loop at g+0x32b6540 calls the job runner through a function pointer (return address
g+0x32b6675). The runner (g+0x32bc800-0x32bd550) calls the queue's try-pop at g+0x32b5960 (the
hot range g+0x32b5b00-0x32b5e00 is inside it). When try-pop finds nothing:

- the first time, it notes the time (`sceKernelGetProcessTimeCounter`, g+0x32bd480);
- after that, on each empty poll it reads the time again (g+0x32bd011) and compares the time since
  then with a limit in g+0x61ec908: `cmp [limit], rax; jae <poll again>`. Under the limit it polls
  again at once, with no `pause`. Over it, the worker goes to sleep on its semaphore (g+0x32c0298).

The same test is in two other loops of the job system (g+0x32bb634, g+0x32bc31e). The job manager
sets the limit at start (g+0x32b8a95) to a float from its settings times the counter ticks per
millisecond; the float's default is 0.25 (g+0x32b4bf2), so 250 us on the port's 1 GHz counter.
On the PS4 each worker has a core of its own, and polling a quarter of a millisecond saves a
wake-up. On the Deck the four workers share 8 hardware threads with ~2.5 cores of port threads and
one 15 W budget.

`BB_JOB_SPIN_US=<n>` (0-100000; `src/runtime_jobspin.c`, applied at load after the patches)
rewrites the three tests to `cmp rax, n*1000; nop; jbe <poll again>`: the same 13 bytes, the same
jump target, the same "poll again while the elapsed time is at most the limit", with a fixed limit.
Every site and the store must hold the expected bytes, else nothing changes. Unset, the game keeps
its limit; either way the log prints it once the game has set it (`Job spin (deck): the game's own
limit is ... us`, with the frame stats). `jobspin-test` (`build.sh --test`) runs the rewritten
compare on a synthetic image. A shorter limit means more semaphore sleeps and wake-ups: a job
queued just after a worker went to sleep waits for the wake-up, so frame times can also get worse.

Build: `dist/NHL19-jobspin.AppImage`. To measure: CPU power and GPU clock in live play, frame times
in the heavy stretches, `General Job` CPU and semaphore waits per frame, against run `20261221_131402`
(the thread CPU build: the same defaults, no profiler; unset, this switch changes nothing).

### Runs `20261221_205725` and `20261221_210549` (`BB_JOB_SPIN_US=50`)

Both runs had the cap at 50 us (the second was meant to be 0, but the launch options stayed at 50).
Both logs print the game's own limit as 250.0 us. Both ended normally, and the jerseys, players,
rink and bearded players looked right. The baselines are runs `20261221_121614` (power logging)
and `20261221_131402` (thread CPU): the same defaults, no profiler.

The job threads (live play, `Thread CPU`): 45-47% of a core each before, 35-39% after, so about
0.35 of a core less for the four. They sleep on their semaphore 6.2 times a frame instead of 4.5.
All threads together wait for a core 1,625-1,743 ms/s instead of 2,058.

The runs played different scenes (one had more low-draw replays), so frames are compared by draw
count. Frame times after the first 45 s:

| Draws per frame | Mean ms (before: 121614 / 131402) | Mean ms (50 us: 205725 / 210549) | Over 20 ms (before) | Over 20 ms (50 us) | Over 33 ms (before) | Over 33 ms (50 us) |
|---|---|---|---|---|---|---|
| 1,000-1,400 | 17.6 / 17.1 | 15.8 / 16.3 | 31.8 / 22.5% | 12.3 / 16.0% | 1.3 / 1.5% | 0.4 / 0.8% |
| 1,400-1,700 | 17.7 / 17.9 | 16.9 / 16.8 | 24.1 / 23.3% | 13.8 / 10.8% | 0.4 / 1.3% | 1.2 / 0.6% |
| 1,700-2,000 | 20.1 / 19.7 | 18.5 / 18.5 | 43.4 / 38.6% | 23.4 / 22.9% | 0.8 / 1.6% | 0.7 / 0.7% |
| 2,000-2,500 | 21.3 / 20.8 | 19.4 / 19.6 | 50.9 / 46.8% | 33.8 / 33.0% | 2.3 / 1.9% | 0.8 / 0.8% |
| 2,500+ | 29.1 / 24.6 | 22.5 / 24.6 | 74.0 / 57.5% | 39.3 / 49.4% | 28.5 / 14.7% | 13.0 / 22.1% |

Up to 2,500 draws both capped runs agree with each other and are better than both baselines:
1-2 ms lower means, and frames over 20 ms down by a third to a half. Over 2,500 draws (pregame
and the heaviest replays, a different mix in each run) the result is mixed. CPU power and GPU
clock in these frames barely changed (CPU ~8.3-8.7 W, GPU ~800-1,000 MHz in both): the gain is
not power given to the GPU. More likely it comes from the cores the workers no longer hold: the
port's draw, command and recording threads run sooner.

Not yet tried: `BB_JOB_SPIN_US=0` (sleep after the first empty poll).

### Run `20261221_211927` (`BB_JOB_SPIN_US=0`)

Worse than 50 us, and wrong on screen. Skate marks on the ice were very dark, and the ice
reflections smeared more and more as the match went on. Frames over 20 ms: 31-32% at 1,000-1,700
draws (50 us: 11-16%, before: 22-32%), 31% at 2,000-2,500 (50 us: 33%). The job threads used 35%
of a core each (50 us: 37%) and switched ~1,900 times a second (50 us: ~1,100). The log shows no
sign of the ice problem: no new errors, and the fault, readback and stepped-write counts fall
between the baseline's and the 50 us run's. Sleeping after every empty poll changes when the
game's jobs run against the frame; something in the ice effect depends on that order (in the game,
or in how the port syncs the textures those jobs write). The 50 us runs showed no visual problems.
0 is not an option.

`BB_JOB_SPIN_US=50` is now the NHL 19 default on Linux (`run.sh`; `BB_JOB_SPIN_US=off` keeps the
game's 250 us). Build: `dist/NHL19-jobspin50.AppImage`. Still to watch: the skate marks and ice
reflections late in a match.

### Are close-ups of the arena glass slow?

The frame log does not record the camera, so the glass cannot be checked directly. What it does
show, over runs `121614`, `131402`, `205725` and `210549` (frames over 33 ms after the first 45 s):
72% of them have 2,500 or more draws, 23% have 800-2,500 and 5% under 800. A large transparent
surface filling the screen would make frames slow with few draws (the GPU shading the same pixels
again), and those are rare. Most slow frames come with many draws, as in doc 11 (pregame, wide
shots, replays near the boards). A close-up through the glass usually shows the crowd behind it,
which would explain both. Telling them apart needs a way to mark moments during play, so the
GPU passes of those windows (`BB_GPU_PROFILE=1`) can be read.
