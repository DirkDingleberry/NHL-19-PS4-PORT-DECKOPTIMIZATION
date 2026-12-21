# GPU idle gaps: sending finished segments early (2026-12-20)

**Status: works (second build, run `20261220_220754`): on the automatic clock, typical frames
reach the 60 Hz cap.** Switch: `BB_EARLY_SUBMIT=N`, off by default.

## Why

- The fixed-clock test (`docs/deck/08-cinematic-frames.md`) showed most of the slow stretches
  come from the GPU running below full clock. The automatic clock likely lowers it because the
  GPU is partly idle.
- `BB_GPU_PROFILE` puts 3.4-4 ms of every frame under `(between submissions: GPU idle)` (run
  `20261220_181157`: 3.36 ms over 9.7 submissions a frame, about 0.35 ms per gap). That is
  time from the end of one submission on the GPU to the start of the next.
- At the same time the draw recording thread (draw pipe stage B) was 84% busy and the GPU
  command thread used about 11 ms a frame, so neither the CPU side nor the GPU was saturated:
  they take turns.

## How work reaches the GPU

1. The GPU command thread (stage A) decodes the game's command buffers.
2. The draw recording thread (stage B) turns draws into closures, in segments of about 64 KiB
   (about 60 draws).
3. Two Vulkan recording threads record the segments into command buffers in parallel.
4. Only when the game's submission ends (`Rasterizer::Flush()`, about 9.7 times a frame) does
   `SubmitAsync` queue one ordered task that submits all the segments in one
   `vkQueueSubmit`, with the timeline semaphore signal (the tick).

So the GPU cannot start a submission until every segment of it is recorded. Run `201734`
averaged 3.5 segments a submission (1.0-4.3 per 5 s window), with the big submissions much
longer.

## The change

`BB_EARLY_SUBMIT=N` (`vk_scheduler.cpp`, `MaybeSplit` and `SubmitEarly`): when a segment is
cut and N segments have been cut since the last submission (early or whole), the run of
segments goes to the queue right after they are recorded, as an ordered task like the full
submission's.

- No semaphores on early parts. Waits and the tick signal stay with the last part. Vulkan
  executes submissions to one queue in order, and a signal covers all work submitted before
  it, so every tick, fence and readback still waits for the whole submission.
- Guest memory copies into staging: flushed before, and waited for in the task, as
  `SubmitAsync` does.
- Never while the buffer cache has sparse binds pending, and never with
  `BB_GUEST_IN_PLACE` (the binds go out with the whole submission and later commands may
  need them). `Rasterizer` sets this check with `Scheduler::SetEarlySubmitCheck`.
- Segments are cut only between render passes or by ending and reopening the pass, so no
  render pass spans two submissions.
- Needs `BB_ASYNC_SUBMIT` (the default) and two or more recording threads.
- Profiling: the gap at an early part is labelled `(between early submissions: GPU idle)`,
  and the cut pass's label resumes after it. The `Recording:` line every 5 s gains
  `early parts/frame`.

Cost: one more `vkQueueSubmit` per early part, on a recording thread (about 65 µs), and a
small gap on the GPU between submissions.

## Test

On the Deck, add `BB_EARLY_SUBMIT=2` to `~/.local/share/NHL19Native/nhl19.conf` with the same
settings as run `201734` (`BB_GPU_PROFILE=1`, frame log). Compare with the automatic clock
(run `181157`), since the point is to let the automatic clock stay up:

- `(between submissions: GPU idle)` plus `(between early submissions: GPU idle)` per frame
  against 3.4-4 ms.
- FPS, median frame, frames over 33 and 50 ms, at equal draw counts.
- Visuals: team select jerseys, players and rink not black, bearded players.

## Results

### First build: froze at launch (run `20261220_213622`)

- The frame log stops 6.3 s after the first flip, at the first big loading stall (82 images,
  ~200 MB of uploads: long submissions, the first ones with early parts). The GPU command thread
  went on: two more flips reported (`Stall:` lines), then the game waited for them (two frames
  ahead) forever. Readbacks waiting on GPU work still finished, so the GPU itself was not hung.
- Cause, a bug in the change: `early_from` (the batch's first segment not yet sent) was set by
  `SubmitEarly` but never reset when a new batch started (`AllocateWorkerCommandBuffers` resets
  `current_segment` to 0). The next submission then skipped its first segments, which were
  never executed, and `current_segment + 1 - early_from` wrapped around, so every later cut
  sent an empty early part. GPU work that never runs leaves results that never arrive; here
  likely the GPU profiler's timestamps (it was on), otherwise missing drawing.
- Fix: `early_from = 0` in `AllocateWorkerCommandBuffers`, and `MaybeSplit` sends early only
  while `early_from <= current_segment`.
- Lesson: no WSL test runs the scheduler (it needs a Vulkan device), so this got through the
  WSL checks.

### Second build (run `20261220_220754`)

`BB_EARLY_SUBMIT=2`, automatic GPU clock, GPU profile on, `BB_FUSE_MAD` off. The first minutes
translated shaders again (the switch had just been removed), up to 247 compiles per 5 s. About
10 early parts a frame in play. The owner found it smoother; no visual problems reported.

| | `181157` (automatic) | `220754` (automatic, early 2) | `201734` (fixed 1,600 MHz) |
|---|---|---|---|
| Flips per second in the match | 49.7 | 52.9 | 56.3 |
| Median frame (900+ draws) | 19.6 ms | 16.8 ms | 16.7 ms |
| Frames over 20 / 33 / 50 ms | 47.5% / 6.4% / 2.5% | 22.9% / 4.5% / 1.8% | 10.0% / 2.2% / 0.1% |
| Median frame, 1,500-2,000 draws | 19.8 ms | 16.8 ms | 16.7 ms |
| Median frame, 2,000-2,500 draws | 23.1 ms | 17.6 ms | 17.2 ms |
| Median frame, 2,500-4,000 draws (p95) | 27.4 ms (53.7) | 17.6 ms (42.3) | 17.6 ms (38.6) |
| Median frame, 4,000+ draws | 54.1 ms | 52.1 ms | 44.2 ms |
| Live play: GPU busy / idle, ms a frame | 15.05 / 3.36 | 13.99 / 2.89 | 8.92 / 8.67 |
| GPU command thread CPU, median | 10.6 ms | 12.2 ms | 11.2 ms |

- Up to 4,000 draws, frames are as fast as with the clock fixed by hand: the 60 Hz cap. GPU
  time per frame barely changed (15.0 to 14.0 ms), so the gain is mostly overlap: the GPU starts
  a long submission while the rest is recorded, instead of after it, and the frame's CPU and
  GPU work no longer add up.
- The heaviest scenes (4,000+ draws, cinematic shots) are unchanged at ~52 ms. There the limit
  is the GPU command thread and the GPU clock, not the gaps.
- Frames over 50 ms fell less (2.5% to 1.8%); part of the rest is the shader translation at the
  start of this run.
- Not compared: `BB_EARLY_SUBMIT=1` or 3, and battery drain.
