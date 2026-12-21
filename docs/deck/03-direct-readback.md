# Direct readback: BB_READBACK_DIRECT (2026-12-20)

**Status: tested on the Deck (results below). Off by default. Helps steady play; does not touch the stutters.** Candidate 1 of
`02-linux-baseline.md`.

## What it changes

A write fault on a page that holds GPU-written bytes used to send a request to the GPU command
thread, which first drains the draw pipe. With `BB_READBACK_DIRECT=1` the faulting thread copies the
bytes itself on the readback queue when the GPU has already finished writing them. Code:
`BufferCache::TryDirectReadback()`. Linux only. Reads, and every case below, use the old path.

| Left to the old path | Why |
|---|---|
| GPU not done, or the write's tick unknown | nothing finished to copy |
| A draw is binding a page for GPU writes right now | its tick is not noted yet (`GpuWriteSetup`) |
| A draw marked the page during the copy | the CPU must not get the page (`ReadbackGuard`) |
| Under 48 KiB of stack left | the fault handler runs on the game thread's own stack |
| Write windows, write twins, guest memory in place | they keep their own state about the page |

The bytes are written to guest memory and the page opened in one step under the region lock, so no
other thread can see the page open with old bytes in it.

## Known risk

The drain also made every draw already decoded get recorded before the game's write went on. That no
longer happens. Games should not depend on it (their fences are honest now, `BB_HONEST_LABELS`), and
pages without GPU data never had it. But upstream's jersey jitter came from this kind of ordering:
**check the team select jerseys first.**

## New measurements (with or without the switch)

- Log, every 5 s: `Readbacks by the GPU command thread`: ms each for queue, drain, download, wake-up.
- Log, with the switch: `Direct readbacks`: count, ms each, and why others were left to the old path.
- Log, with the switch: `Direct readback parts`: ms each in order: waiting for the readback mutex
  (and how many threads were already waiting), the region lock, the run list, the GPU check, the
  copy, then the finish's region lock, run list lock and write; the slowest readback, how many took
  over 2 ms, and in what share the thread was preempted (pushed off its core) or slept.
- `.readbacks.csv`: new columns `queue_ms`, `drain_ms`, `direct` at the end.
- `.readbacks.csv`: also `mutex_ms` and `checks_ms` (direct rows; the old path writes 0).

## Tests

- `readback-guard` GPU test: two threads race over one page. Passes, also under ThreadSanitizer, and
  fails when either check is taken out.
- `build.sh --test` with link-time optimization passes in WSL. 178 of 179 Python tests pass (21 more are
  skipped); the one failure is an outdated upstream test of the loader, which this does not touch.
- Not covered: the Vulkan copy from a game thread, and a Windows compile.

## To measure on the Deck

Same build, teams and arena, twice: without the switch, then with it. Compare average FPS, p95 frame
time, `write_fault_ms` and the two log lines. Note the output resolution and the overlay's GPU %.

Test build: `dist/NHL19-direct-test.AppImage` (not in the repository), version `v0.4.2-dirty`, made in
WSL with `scripts/package-linux.sh` and `scripts/package-appimage.sh`. Start it with `--play` to use
the launcher's saved settings without opening the launcher, which needs glibc 2.43 (the game: 2.38).

## Results on the Deck (2026-12-20)

Logs `20261220_133410` (switch off) and `20261220_134308` (on), one match each, same build. The owner
saw no difference in jerseys (a little jitter in both) and felt no difference in performance. The
overlay's GPU use swung between the upper 30s and about 90%.

The switch worked as meant: 422 readbacks/s went direct, 1/s still went to the GPU command thread
(refusals: 0.3/s write being bound, 0.2/s page changed).

Each match falls into two kinds of stretch, told apart by the 5 s report's readback fault time
(750 ms/s or more = bad):

| | off: steady (130 s) | on: steady (230 s) | off: bad (70 s) | on: bad (120 s) |
|---|---|---|---|---|
| FPS | 40.9 | 48.3 | 30.9 | 28.6 |
| Readback faults/s | 533 | 666 | 385 | 427 |
| ms each (fault handler) | 0.98 | 0.52 | 3.38 | 3.00 |
| `Stall:` reports per 5 s | 9 | 3 | 42 | 53 |

- Steady play: the direct path halves each readback's cost, as the timers predicted (old path in steady
  play: queue 0.4 + drain 0.2 + download 0.2 ms). Steady FPS was higher with it, but these are two
  short matches with different play: treat it as a hint, not a result.
- Bad stretches (a third of the match, every 45-60 s, 10-25 s long, with more draws per frame):
  ~30 FPS either way. A readback costs 3-6 ms there, yet the copy each direct readback logs
  (`.readbacks.csv`) is mostly under 0.5 ms. So the time goes before the copy (waiting for the
  readback mutex, the region lock or the run list lock) or to other faulting threads, not to the GPU
  copy and not to the command thread's queue. These stretches are what the player feels as stutter.
- Both runs were below the 46.4 FPS baseline match (`02-linux-baseline.md`); matches differ too much
  to compare across days.

Next: time the parts of a direct readback (lock waits, begin, copy, finish) and find what the bad
stretches are in the game (replays, face-off close-ups?).

Timer build: `dist/NHL19-direct-timers.AppImage` (same switch, adds `Direct readback parts`).
What would settle it: in the bad stretches, the part that grows. Readback mutex with threads ahead:
readbacks queue behind each other's copies. Region lock: another thread (likely the GPU thread
protecting pages) holds it. Copy: the GPU is slow to run it. A high preempted share: the CPU cores
are full and the thread just isn't running.

## Third run, switch off by accident (2026-12-20)

`20261220_151832`, the timer build, but `BB_READBACK_DIRECT=1` did not reach the game (start-up line
says off, without a reason: the variable was not set; the owner probably started it without the
typed prefix). The old path's timers, in match (900+ draws/frame), split as above:

| | steady (285 s) | bad (55 s) |
|---|---|---|
| FPS | 50.3 | 30.9 |
| Readback ms each | 0.76 | 2.96 |
| of it: queue for the GPU command thread | 0.39 | 2.02 |
| drain + download + wake-up | 0.37 | 0.90 |

- In bad stretches the old path's extra time is mostly the queue: the GPU command thread is busy with
  something else. The direct path skips that queue yet cost about the same there (3.0 ms), so
  something both paths wait on is probably held up; the direct timers are needed to name it.
- Steady play reached 50.3 FPS with the switch off, above the 48.3 of the run with it on: the earlier
  steady gain was variation between matches, not the switch.
- The owner saw stutters most often at replay camera cuts, with many players on screen and with the
  wide camera (low to medium confidence), plus small ones throughout.

To be sure the switch is on: put `BB_READBACK_DIRECT=1` on its own line in
`~/.local/share/NHL19Native/nhl19.conf`, and check the log's start-up line reads `... on`.

## Fourth run: the timers, switch on (2026-12-20)

`20261220_154914`, switch on via `nhl19.conf`. In match (900+ draws/frame), ms per direct readback:

| | steady (120 s, 47.7 FPS) | bad (75 s, 27.6 FPS) |
|---|---|---|
| readback mutex (others' copies) | 0.47 | 1.91 (worst windows 3.9-5.4) |
| threads already waiting | 0.21 | 0.28 |
| region lock, run list, GPU check, finish locks | ~0.005 together | ~0.005 together |
| copy on the readback queue | 0.32 | 0.78 (worst windows 1.4-1.8) |
| write and open | 0.04 | 0.04 |
| readbacks over 2 ms | 21/s | 45/s (up to 76/s) |
| thread preempted during one | 6.4% | 6.0% |

- **Not lock contention with the GPU side, not a full CPU.** The region and run list locks cost
  nothing, and preemption does not change between steady and bad stretches.
- **The GPU round trip is the cost.** Every readback is a submission on the readback queue and a
  wait for it. When the GPU is busy (the owner's overlay: up to ~90% in heavy scenes) each copy
  takes 3-6x longer, and readbacks from several threads queue behind each other's copies
  (`fast_readback_mutex`, one shared staging buffer). That waiting is the old path's 2 ms queue too.
- The direct path cannot fix this: it only removes the command thread from the round trip.

**Which writes cause readbacks** ("Readback sites" lines, whole run): 129,325 of 135,046 (96%) come
from host copies (the game's `memcpy`/`memset`/`memmove`, run natively by libc), 3,639 from other
stores, 2,079 from stepped-write pages over the byte limit. The "0 GPU B" on host-copy lines is not
measured (see `02-linux-baseline.md`), so whether those copies leave the GPU's bytes alone is unknown.

Next:
1. One match with `BB_COPY_BESIDE_GPU=1` (no new build): those copies then skip the readback when
   they leave the GPU's bytes alone. Shows the most that avoiding these readbacks can gain, and
   whether the jersey jitter that turned it off upstream is visible on the Deck.
2. If it gains a lot: find which copies cause the jitter and leave only those to the readback
   (candidate 3 of `02-linux-baseline.md`).
3. Separately: on the Deck's shared memory a finished GPU write might be read through a CPU mapping
   with no GPU submission at all. Unknown whether the sparse arenas' memory can be mapped; needs
   reading of `GetArena()` and the backing allocations first.

## Fifth run: direct readback and `BB_COPY_BESIDE_GPU=1` (2026-12-20)

`20261220_161311`, both switches on via `nhl19.conf`. The owner saw no jersey problems in team
select and found the match a bit smoother, with stutters still in places. Compared with the fourth
run (direct readback alone), match portion (900+ draws/frame):

| | direct only (`154914`) | direct + copy-beside (`161311`) |
|---|---|---|
| FPS | 39.7 | **48.6** |
| frame ms p50 / p95 / p99 | 20.1 / 60.9 / 89.0 | 18.9 / **35.8** / **54.7** |
| frames over 50 ms | 8.9% | **1.8%** |
| write fault time per frame | 20.0 ms | **4.5 ms** |
| readback faults/s (steady) | 651 | **28** |
| 5 s windows under 35 FPS | 75 s | 25 s |

- Copy-beside removes nearly all readbacks: the game's copies onto GPU-written pages left the GPU's
  bytes alone ("Copies beside GPU data": 0 over GPU bytes). Upstream turned it off for jersey jitter
  on a PC (2026-12-09, before honest fences); on the Deck, with honest fences, the owner saw none.
- The direct copies that remain are slower each (1.1 ms steady, 7 ms in heavy scenes): with few of
  them, they no longer matter (28/s).
- Remaining slow stretches are heavy scenes (2,000-4,300 draws/frame against ~1,500; the owner:
  replay cuts, many players, wide camera). Faults are cheap there now. The game waits 14-28 ms a frame
  for the previous one, and in stalled frames the GPU command thread is on the CPU ~30 ms, of which
  protection changes take 9-12 ms. Whether the GPU itself is also the limit is not measured.

Next: candidate 2 of `02-linux-baseline.md`, fewer protection changes on the GPU command thread, now
the largest measured cost in heavy frames. Before making copy-beside a default of this fork: more
matches and team selects without jitter.
