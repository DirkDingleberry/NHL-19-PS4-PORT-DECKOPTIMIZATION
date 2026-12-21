# Hot pages paced by frames (2026-12-20)

**Status: measured, a clear gain (run `20261220_181157`), nothing wrong seen; the NHL 19 default on Linux (`run.sh`).** `BB_HOT_PAGES=2`.

## Why

`04-protection-changes.md`: in a match about 1,100 buffer pages (1 in 64 sampled: 17 pages, ~130
protections each per 5 s) go round the same loop about every other frame. The GPU side uploads a
page and write-protects it again (`upload re-watch`, ~4,300 calls/s); the game writes it, faults,
and a game thread opens it (`game write open`, ~5,900 calls/s). With signal delivery, that is
~200 ms/s of CPU time over all threads. `05-gpu-profile.md`: in the worst stutters the GPU idles
10-15 ms a frame waiting for commands, and ~4 ms in steady play.

## Earlier attempt

`BB_HOT_PAGES=1` (Bloodborne, `docs/parallel_gpu.md`): a page that faulted twice, ever, stayed
writable and counted as modified always, so it was uploaded on every binding. The set grew to
~14k pages (56 MiB), the uploads cost more than the faults (33 FPS), and a GPU timeout followed.

## Change (`buffer_cache/region_manager.h`, `memory_tracker.h`)

- **Stricter:** a page is hot after 8 write faults within 60 shown frames (~1.2 s). NHL 19's
  ping-pong pages fault ~26 times a second; data written now and then does not qualify.
- **Paced:** a hot page stays writable with its CPU bit clear. Once per shown frame
  (`BbStats::frame_number`), the first upload check on its region (`ForEachUploadRange`,
  `IsRegionCpuModified`) sets the hot pages' CPU bits again, so each is uploaded at most once a
  frame, when bound.
- **Bounded:** at most 4,096 hot pages (16 MiB) in all.
- **GPU writes stay protected:** a page the GPU writes stops being hot at once and is protected
  (`ChangeRegionState<GPU, true>`), so a game write there still faults and reads the GPU's data back.
- **Relearnt:** every 20 s a region's hot set is protected again and learnt anew.
- With hot pages, `UpdateProtection` works out the pages to open and to protect separately (a hot
  page is writable with its CPU bit clear, which the original single-direction mask does not allow).
- Log: `GPU: pages rewritten every frame stay writable, uploaded once a frame (BB_HOT_PAGES=2)`;
  `Frame stats` lines count `hot pages`.

## Risk

The protected path uploads a page again whenever the game wrote it since the last upload, even
twice in one frame. Here a write after the frame's upload waits for the next frame. If the game
rewrites a page for a later submission in the same frame (a ring wrapping within a frame), that
submission would use old data: flickering or jittering objects, wrong animation, black players.

## Test

`dist/NHL19-hot-pages.AppImage`; `nhl19.conf` with `BB_HOT_PAGES=2` and `BB_GPU_PROFILE=1`, without
`BB_MSAA_SAMPLES`. Compare with run `20261220_171931` (same settings, no hot pages): protection calls
per cause, `hot pages`, GPU idle per frame, FPS, frames over 50 ms; and the visual checks.

## Result (`20261220_181157` against `20261220_171931`; both with direct readback, copy-beside and `BB_GPU_PROFILE=1`)

Log line present; 850-1,350 hot pages in play (672 averaged over match windows); no new errors.

| match (900+ draws/frame) | without | with hot pages |
|---|---|---|
| protection, GPU side | 82 ms/s (upload re-watch 3,549 calls/s) | 32 ms/s (959 calls/s) |
| protection, game threads | 163 ms/s (write open 5,082 calls/s) | 50 ms/s (883 calls/s) |
| write faults | 2,469/s | 1,131/s |
| buffer uploads, median frame | 2.79 MB | 1.64 MB |
| GPU idle per frame (profiler, median) | 3.8 ms | 3.1 ms |
| FPS, mean of 5 s windows | 46.9 | 50.4 |
| frame time median | 22.3 ms | 19.6 ms |
| frames over 33 ms | 7.6% | 6.1% |
| frames over 50 ms | 1.1% | 2.5% |

Frames over 50 ms are not a side effect: they come in bursts of frames with ~5,000 draws (against
~1,600 normally), not every 20 s, and this match had one long burst (112 frames at 189 s). At equal
draw counts every bucket is faster:

| draws/frame | median without | median with |
|---|---|---|
| 900-1,500 | 15.8 ms | 15.9 ms |
| 1,500-2,000 | 22.7 ms | 19.8 ms |
| 2,000-2,500 | 27.1 ms | 23.1 ms |
| 2,500-4,000 | 30.6 ms | 27.4 ms |
| 4,000+ | 57.4 ms | 54.1 ms |

Uploads fell too, not yet explained: perhaps the 64 KiB fault windows of the protected path (each
fault opens and later uploads up to 16 pages) moved more than one upload a frame.

Frames with ~5,000 draws (likely replays or crowd shots) are still ~55 ms: the next limit there.

Measured together with `BB_COPY_BESIDE_GPU=1` and `BB_READBACK_DIRECT=1` (the owner's
`nhl19.conf`); with the defaults (both off) it has not been run yet. Hot pages never include
GPU-written pages, which is all those two switches deal with.
