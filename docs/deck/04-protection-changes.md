# Protection changes: what makes them (2026-12-20)

**Status: measuring. No behaviour changed yet.** Candidate 2 of `02-linux-baseline.md`.

## Why

With `BB_READBACK_DIRECT=1` and `BB_COPY_BESIDE_GPU=1` (`03-direct-readback.md`, run `161311`)
write faults cost 4.5 ms a frame. The remaining slow stretches are heavy scenes (2,000-4,300 draws a
frame), where `protect` reads 9-12 ms per stalled frame. That number (`BbStats::t_protect`) adds up
**all threads**: game threads opening pages after their faults as well as the GPU command thread.
About 390 calls a stalled frame, so 25-30 us per `mprotect`, slow for one system call: likely the
process's memory-map lock, TLB shootdowns to the other cores, and the kernel splitting its memory
areas. Which callers and threads make them is not known, so this measures before changing.

## Earlier work on other games

- `BB_HOT_PAGES=1` (pages faulted twice stay writable and are uploaded on every use): Bloodborne fell
  to 33 FPS (whole buffers re-uploaded), UFC 3 lost 5-10%. Never tried with NHL 19.
- Bloodborne: the engine rewrites the same memory every frame (`docs/parallel_gpu.md`).
- UFC 3: batching the protection of new images into one range per arena was proposed, not built
  (`docs/ufc3/UFC-77-menu-smoothness.md`).
- `BB_UFFD=1` removes `mprotect` cost but crashed a Deck with another game (`run.sh`).

## Measurement (BB_FRAME_STATS, on in the launcher's logs)

Each `AddressSpace::Protect` is tagged with a cause (`BbStats::ProtectCauseScope`, set in
`RegionManager::UpdateProtection` and `PageManager::UpdatePageWatchers`) and whether a GPU-side
thread (command or recording thread) made it. Every 5 s:

- `Protection changes (5 s), per s calls/pages/ms, GPU side | game threads:` per cause:
  `upload re-watch` (buffer pages protected again after an upload), `game write open` (opened after a
  game write), `GPU data hidden` / `GPU data shown` (reads, precise readbacks), `texture watch` /
  `texture unwatch`, `other`; then microseconds per call removing and adding write access.
- `Pages watched again by the GPU side`: 1 in 64 page numbers sampled; how many times each was
  protected again in 5 s. Many pages at 100+ times means the same pages every frame.

Test build: `dist/NHL19-protect-stats.AppImage` (both switches above still read from `nhl19.conf`).

What would decide the change:
- Most time in `upload re-watch` on the GPU side, same pages every frame: protect less often (keep
  pages the game rewrites every frame open a while, as hot pages did, but only for small buffers).
- Most time in `game write open` on game threads: wider fault windows (one fault opens more pages).
- Texture causes dominant: batch image watches per arena (the UFC 3 idea).
- Calls removing write access much slower than adding it: TLB shootdowns dominate.

## Results on the Deck (run `20261220_163956`, both switches on)

Match portion (900+ draws/frame), per second (GPU side | game threads):

| cause | steady (225 s, 55.4 FPS) | slow (30 s, 29.7 FPS) |
|---|---|---|
| upload re-watch | 4,274 calls, 75 ms \| 0 | 3,268 calls, 58 ms \| 0 |
| game write open | 169, 3 ms \| 5,925 calls, 122 ms | 104, 2 ms \| 4,689 calls, 96 ms |
| texture watch / unwatch | 302, 6 ms \| 306, 7 ms | 307, 7 ms \| 192, 5 ms |
| other (single pages: stepped writes) | 0 \| 2,696 calls, 22 ms | 0 \| 2,306 calls, 18 ms |
| total | 84 ms \| 151 ms | 67 ms \| 119 ms |

- Each `mprotect` costs 15-19 us, removing write access no slower than adding it: not dominated by
  TLB shootdowns.
- **A ping-pong on the same pages:** of the sampled pages the GPU side protects again after uploads,
  60% were protected 100+ times in 5 s (steady play): the same few thousand pages every frame or two.
  The game writes them again, faults, and a game thread opens them (`game write open`).
- **Not what makes slow frames slow.** On the GPU side it is ~1.5 ms a frame in steady play and
  ~2.3 ms in slow frames. The `protect` 9-12 ms of `Stall:` lines was all threads together.

## What the slow frames wait for

| | steady | slow |
|---|---|---|
| frame | 18.0 ms | 33.7 ms |
| draws/frame | 1,574 | 2,640 |
| GPU command thread busy (us/draw x draws) | 9.3 ms, idle 43% | 16.5 ms, idle 52% |
| draw recording thread busy | 76% | 77% |
| game waits for the previous frame | 9.3 ms | 17.6 ms |

Neither CPU thread of the GPU side is saturated in slow frames, while the game waits for the
previous frame about half of each frame. With the overlay's GPU use reaching ~90% in such scenes,
the GPU itself is the most likely limit there. Not proven: no GPU timestamps yet.

The game draws its 3D scene at 1600x900 with 4x MSAA (log: scene draws `CB0 0x1081da0000 samples 4`,
images and depth copies all 1600x900), on a 1280x800 screen.

Next:
1. Confirm the GPU is the limit and see which passes cost most: GPU timestamps per frame.
2. The ping-pong (candidate for CPU headroom, not for the stutters): keep pages re-watched every frame
   open and mark them modified once per game submission instead of faulting. Correct only if the
   game never writes data a submission needs after submitting it; needs care.

## The launcher's 720p does not shrink NHL 19's scene (2026-12-20)

The owner has used 720p output in every test, yet the scene is 1600x900 in all logs.

- The launcher's resolution sets `BB_INTERNAL_WIDTH/HEIGHT` (`packaging/linux/nhl19.sh`): what
  `sceVideoOutGetResolutionStatus` reports and the output size. NHL 19 picks its own scene size.
- The render-size patch `docs/upscaler.md` describes (`BB_RENDER_RES`, `BB_AUTO_RENDER_RES` in
  `run.sh`) patched Bloodborne's code. It was removed with the Bloodborne profile (commit 9773394,
  2026-10-09); `docs/upscaler.md` is from that time and does not apply to NHL 19.
- The live scene-resolution path that stayed in the GPU library (`vk_scene_resolution.cpp`, with
  `BB_UPSCALER`) skips multisampled images (`num_samples != 1`, line 84). NHL 19's main scene target
  is 4x MSAA, so its heaviest pass would stay full size. Untested with NHL 19 either way.

So nothing in this fork lowers NHL 19's GPU load today. Possible levers, all needing work:
1. GPU timestamps first, to confirm the GPU is the limit and which passes cost most.
2. Fewer MSAA samples (4x to 2x or 1x) for the scene target, if the game's shaders do not read
   individual samples.
3. A patch of the game's own scene size (as Bloodborne had), if its resolution constants are found.
