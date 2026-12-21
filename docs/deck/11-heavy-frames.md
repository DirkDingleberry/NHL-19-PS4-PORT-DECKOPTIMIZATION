# Heavy frames and the slow frames left in play (2026-12-20)

**Status: `BB_VMA_DEDICATED_MB=32` tested on the Deck (run `20261220_225842`): the allocation
stalls are gone, frames over 50 ms halved, memory unchanged. The owner found it "quite a bit
smoother".**

## The heaviest frames (4,000+ draws)

- 216 frames in that match, nearly all within one ~10 s stretch near the start of the match
  (t = 77-92 s; in `201734` t = 96-110 s): most likely the pregame presentation, not replays.
- Median 52 ms a frame, ~5,000 draws, 220 dispatches. The GPU command thread spends 25-35 ms of
  CPU on them (6 us a draw, the same per draw as in play: there are simply 2.5x the draws).
  Protection changes 6.5 ms and game-thread write faults 7 ms a frame on top.
- Frames with the command thread under 25 ms still took 44 ms, so it is not the only limit there.
  Making the command thread faster per draw is a large project for ~10 s a match; set aside.

## Slow frames in normal play (900-4,000 draws, over 33 ms)

285 frames (2.6% of the match) against fast ones (20 ms or less):

| median | slow | fast |
|---|---|---|
| frame | 43.7 ms | 16.7 ms |
| draws | 2,794 | 1,769 |
| GPU command thread CPU | 20.0 ms | 11.2 ms |
| game-thread write fault time | 14.5 ms | 0.9 ms |
| images created / time | 2 / 2.7 ms | 0 / 0 |
| new device memory | 15.6 MB | 0 |

224 of 285 slow frames created images and 223 had over 5 ms of write faults; only 7 had none of
compiles, image creation, write faults, protection or a long command thread.

The write fault time is readbacks (`BB_READBACK_DIRECT=1` was on). Their part timers put all of it
in the GPU copy (`FastReadback::Copy`, on the async compute queue): locks and lists ~0, copy up to
30 ms. Matched to the frame log:

| readbacks near a frame that | count | median | over 5 ms |
|---|---|---|---|
| allocated device memory | 2,067 | 0.28 ms | 26.5% |
| created images, no new memory | 4,151 | 0.12 ms | 0.2% |
| neither | 23,687 | 0.14 ms | 0.3% |

By draw count without allocation, over 5 ms stays at 0.2-1.3%: GPU load is not what delays the
copy, new memory is. Likely mechanism (not verified): a new allocation (`vkAllocateMemory`) makes
the kernel clear the memory and update the GPU page tables, and the next GPU submission on any
queue waits for that, so a 1 KB readback copy waits 5-30 ms and the game thread with it.

What allocates: images of 4 MB or more get memory of their own (`BB_VMA_DEDICATED_MB`, default
4, `UniqueImage::Create`), returned to the driver when the image is freed. Slow frames register 2
images and allocate 15.6 MB: two ~8 MB images (1600x900 targets are that size, e.g. depth
D32S8 and its R32 alias, which the image copy lines show), made again at camera cuts.

## First test: no setting change in code

`BB_VMA_DEDICATED_MB=32`: images under 32 MB go into the shared 64 MB VMA blocks, whose freed
space is reused without asking the kernel; the 4x MSAA scene targets stay dedicated. Risk: the
memory held grows (the switch exists because freed images left holes in blocks on a PC). Compare
with `220754`:

- frames over 33 ms in play, readbacks over 5 ms, `alloc_mb` in slow frames;
- `Memory:` lines (Vulkan memory, RSS) at the end of the match;
- visuals as always.

If the allocations go away but frames stay slow, the next suspects are the image creation itself
(2.7 ms) and why the game's camera cuts free and remake these images.

## Result: `BB_VMA_DEDICATED_MB=32` (run `20261220_225842`)

Same build and settings as `220754` (early submit 2, direct readbacks, GPU profile, automatic
clock) plus the setting. A longer match (490 s against 296 s), with more replays and cinematic
shots (52 GPU profile windows with the shadow pass against 23), and almost no shader translation
(`220754` translated shaders in its first minutes).

| | `220754` | `225842` (32) |
|---|---|---|
| Flips per second in the match | 52.9 | 52.7 |
| Frames over 33 / 50 ms | 4.5% / 1.8% | 3.5% / 0.8% |
| Slow frames (over 33 ms, under 4,000 draws) | 2.6% | 2.0% |
| of them: new device memory, median | 15.6 MB | 0 |
| of them: game-thread write fault time, median | 14.5 ms | 2.9 ms |
| Readbacks over 5 ms | 633 | 72 |
| 2,500-4,000 draws: p95 frame | 42.3 ms | 34.4 ms |
| 4,000+ draws: median frame | 52.1 ms | 46.2 ms |
| Vulkan memory at the end | 3,563 MiB | 3,553 MiB |
| VMA blocks unused at the end | 122 MiB | 237 MiB |

- The mechanism holds: allocations in slow frames went away and with them the long readback
  copies. Readbacks near the few allocations left were over 5 ms 3.5% of the time.
- Frames over 20 ms rose (22.9% to 32.8%), all in the 900-1,500 draw range: those frames had 115
  dispatches against 41 and run on the GPU (command thread CPU unchanged, 6.5 ms). A different mix
  of scenes, not the setting; live-play GPU time is the same (13.9 against 14.0 ms).
- Memory did not grow: total Vulkan memory the same, ~115 MiB more held unused in blocks.
- Slow frames left (363): 147 match none of the causes above, 166 have over 4 ms of protection
  changes. Next to look at.
