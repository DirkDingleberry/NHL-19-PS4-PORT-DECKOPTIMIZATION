# Fault cost baseline on the Steam Deck: Windows build under Proton (2026-12-14)

Superseded as the baseline by `02-linux-baseline.md`. Log: `20261214_230009.log` (kept out of the repository). v0.4.2 **Windows** build under Proton, RADV
VANGOGH, 1280x720 output, default `BB_*` settings, frame statistics off. Not a Linux-build baseline:
the fault path there is signals and `mprotect`, here it is Wine's exception dispatch.

## Measured

Means of the 5 s reports; menus are log lines 1000-1260, gameplay 1990-3440 (92 reports).
Times are summed over all faulting threads, so they can exceed 1000 ms/s.

| | Menus | Gameplay |
|---|---|---|
| Frame rate (60 s reports) | 57-60 FPS | 19-23 FPS |
| Draws per frame | ~230 | 1,280-1,620 |
| GPU faults | 2,133/s | 1,709/s |
| Time in the fault handler | 345 ms/s | 1,408 ms/s |
| of it in write faults with a readback | 310 ms/s | 1,341 ms/s (264 faults/s) |
| texture cache + extending the write window | 16 ms/s | 30 ms/s |
| GPU wait on the faulting thread (prewait) | 2 ms/s | 182 ms/s |
| Buffer downloads | 180/s | 247/s |
| Faults in host copies, not stepped | 150/s | 246/s |

- In gameplay, downloads and host-copy faults match in each report (mean difference 0.5/s). So
  nearly every readback comes from the runtime's `memcpy`/`memset`/`memmove` (`src/runtime.c`) writing to
  a page that also holds GPU-written bytes. `DecideWriteStep()` never steps those.
- About 12 such copies a frame, each about 5 ms. A download averages 2.2 KB.
- Single-stepped stores and the protection bookkeeping are cheap: the slowest guest addresses cost
  about 5 ms/s each.

## Not known from this log

- What the other ~1,160 ms/s of the readback time is. The request goes through
  `Liverpool::SendCommand<true>`, which waits for the GPU command thread and drains the draw pipe;
  queueing, drain and copy are not timed separately here. `.readbacks.csv` times the copy.
- Kernel or Wine fault delivery: the log says "dispatch not measured".
- How much frame rate this costs. The waits are spread over threads, and GPU frame time was not logged.

## Related earlier result

`BB_COPY_BESIDE_GPU=1` removes exactly this kind of fault (upstream: 50 -> 60 FPS on a PC), but
made team select jerseys jitter, so it is off since v0.4.0. It is useful on the Deck as a
measurement of the most this could gain, not as a fix.

## Next

1. The same scene with the Linux build (`v0.4.2-linux-test1`), which writes the per-frame and readback CSVs.
2. The same again with `BB_COPY_BESIDE_GPU=1`.
