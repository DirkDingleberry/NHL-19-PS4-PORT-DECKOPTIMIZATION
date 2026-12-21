# Linux baseline on the Steam Deck (2026-12-19)

**The baseline to compare changes with.** Logs: `20261219_231919.log`, `.frames.csv`,
`.readbacks.csv` (kept out of the repository). v0.4.2 Linux build, default NHL 19 `BB_*` settings,
RADV VANGOGH, Mesa 26.2.0-devel, present Mailbox, 60 FPS limit, on battery, about 15 W.
The log does not say the output resolution: note it for the next runs.

Window: CSV time 180-1440 s (21 minutes, 58,517 frames); text reports are log lines 3647-24328.
It holds a whole match with its stoppages, cut scenes and menus.

## Frame rate

| | Value |
|---|---|
| Average | **46.4 FPS** (21.5 ms) |
| Frame time p5 / p50 / p95 / p99 | 8.8 / 20.1 / 37.4 / 62.5 ms |
| Draws, submissions per frame | 1,520 / 28.7 |
| Main menu | 60 FPS (at the limit) |

Pacing is uneven: light frames with no write-fault time (11 ms) are often followed by heavy ones
(31 ms). 17,148 such pairs, averaging 42.5 ms for two frames; 60 FPS needs 33.3 ms.

## Where time goes

Summed over threads, so parts overlap and cannot be added up to a frame.

| | Value |
|---|---|
| GPU write faults | 3,922/s |
| of them with a readback | 439/s, 499 ms/s in the buffer cache |
| GPU copy inside those readbacks | 92 ms/s (0.22 ms each) |
| Wait on the faulting thread (prewait) | ~15 ms/s (11/s, 1.4 ms each) |
| Write-fault time per frame | 13.4 ms |
| `mprotect`/protection changes per frame | 3.8 ms |
| GPU command thread | 12.5 ms CPU per frame, idle 27% |
| Guest waiting for the previous frame | 8.7 ms per frame |
| CPU | 58-72% of 8 threads busy in most match reports |

## Finding: readbacks mostly queue, they do not wait for the GPU

- 539,782 of 539,864 readbacks (99.98%) found the GPU's write already finished (`write_done`).
  All are write faults on one 4 KiB page; 80% are on RenderThread.
- That leaves roughly 390 ms/s of the 499 that is neither GPU copy nor prewait. By the code it is the
  trip through `Liverpool::SendCommand<true>`: wait until the GPU command thread reaches the
  request, then until it has drained the draw pipe. It is inferred by subtraction, not timed.
- The drain almost never uncovers a newer GPU write: 44 readbacks had `ticks_since_write` 0.
- The copy itself also runs on the GPU command thread, so it holds up drawing.
- At equal draw counts frames with readbacks are much slower (1,200-1,500 draws: 11.4 ms with under
  1 ms of write faults, 23.6 ms with 16-24 ms). Not proof of cause: those frames also have about
  three times the dispatches.

## Against the Proton run (01)

About 20 FPS -> 46 FPS; time in readback faults 1,341 -> 499 ms/s although there are more of them
(264 -> 439/s). Not a controlled comparison: other match, other frame limit, resolution unknown.

## Not known

- Whether the GPU would become the limit, and at what frame rate: GPU busy time is not logged. The
  guest waits 8.7 ms a frame for the previous frame, so faster faults may partly become more waiting.
- Kernel signal delivery cost: not in any of these counters.
- Which game code makes the copies. The `from +0x...` offsets of host copies are outside the game's
  modules on Linux, so the caller lookup in `page_manager.cpp` is wrong there. "0 GPU B" on those
  lines means not measured.

## Candidates, in order

1. **Direct readback** (new switch, off by default): when the GPU write is already finished, do the
   download on the faulting thread through `FastReadback` (it has its own queue and mutex) instead
   of sending it to the command thread. Same bytes as now, so in principle no jersey jitter. Must be
   solved first: `GetArena()` can replace an arena meanwhile, a draw still in the pipe may write
   the page, and the tracker and `gpu_modified_ranges` updates must stay consistent. Fall back to
   the present path in any doubtful case. Time queue, drain and copy separately as part of it.
2. **Fewer protection changes**: 3.8 ms a frame and the likely source of cross-core interruptions.
   Batch or skip pages that fault every frame (60 addresses make 95% of the readbacks).
3. **Copies beside GPU data for chosen sites only**, as `BB_WRITE_STEP_SITES` does for stores.
   Largest saving per fault, but upstream saw jersey jitter with it, and it needs the caller fix.

`BB_READBACK_INORDER=1` also avoids the drain, but waits behind the recording thread; it was slower
in UFC 3 (`docs/ufc3/GROK_HANDOFF.md`). `BB_COPY_BESIDE_GPU=1` is still useful as a measure of the
most that candidates 1 and 3 can gain.
