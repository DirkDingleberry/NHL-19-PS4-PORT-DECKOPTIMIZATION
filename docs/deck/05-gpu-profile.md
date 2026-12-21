# GPU time per frame (2026-12-20)

**Status: measured (run `20261220_171931`).** Follows `04-protection-changes.md`: slow stretches look GPU-bound (both CPU
threads of the GPU side partly idle, the game waiting half of each frame for the previous one), and
the game draws its scene at 1600x900 with 4x MSAA whatever the launcher's output.

## Tool

The port already had a GPU profiler, `BB_GPU_PROFILE=1` (`vk_gpu_profiler.h`): a timestamp where
each render pass, dispatch, image transfer and submission starts; every 5 s, `GPU profile: X ms/frame`
then the 30 largest labels in GPU ms per frame. `(between submissions: GPU idle)` is the time the GPU
waited for the next submission. Results are read four frames late.

Change for the Deck: pass labels and keys include the MSAA sample count (`pass 1600x900 x4 [...]`,
`Rasterizer::MarkPass`). Test build: `dist/NHL19-gpu-profile.AppImage`.

Cost: one timestamp per pass and dispatch; the GPU waits at each timestamp for the work before it
(`eAllCommands`), so frames may be slightly slower with it on. Compare FPS with run `163956`.

## To read

- GPU ms per frame against the frame time in the same window (`Frame stats`): near the frame time
  and little idle = GPU-bound.
- The share of the `x4` scene passes: what fewer MSAA samples could save.

## First run printed nothing (`20261220_170454`)

`GPU profile: on`, then no results. The profiler closes a frame (reads results, prints every 5 s) in
`Rasterizer::NoteFrameStart`, which ran only at the display pass with camera motion vectors on. They
are off by default since the Bloodborne profile was removed (commit 9773394), so the profiler never
finished a frame in NHL 19, nor would it in any other game without them.

Fix: with camera motion off, a profiler frame ends at each flip (`FrameCapture::Flips()`, counted on
the VideoOut thread, checked at each draw on the GPU command thread). Not at the display pass: NHL 19
may not draw its last pass into a display buffer (UFC 3 did not, hence `BB_CAPTURE_ON_FLIP`). The
flip trails the command stream by about a frame, which shifts where frames are cut but not the
totals. Behaviour without `BB_GPU_PROFILE` is unchanged. Rebuilt `dist/NHL19-gpu-profile.AppImage`.

## Results (`20261220_171931`)

65 reports. Each report's labels cover the GPU's whole timeline, `(between submissions: GPU idle)`
included; only the 30 largest are printed, so "busy" below is frame time minus idle. Windows with
fewer than 900 draws (menus, loading) are left out. FPS with the profiler on: 50.4 in steady play
(48.6 in run `161311` without it), so its cost is small.

| 5 s windows | FPS | frame | GPU busy | GPU idle | largest cost |
|---|---|---|---|---|---|
| steady (34) | 50.4 | 19.8 ms | ~15.9 ms | 3.9 ms | 1600x900 4x MSAA scene passes, 8.7 ms |
| slow, GPU-bound (41-43, 62) | 31-46 | 23-32 ms | 20-29 ms | 2.5-2.9 ms | 2048x2048 depth-only pass (shadow map), 4.0-5.4 ms (0.14 ms in steady play) |
| slow, GPU waiting (17, 27) | 27-37 | 37 ms | 22-27 ms | 9.6-14.7 ms | CPU side: 1,649 and 2,412 draws/frame, 4,700+ protection calls/s on game threads |

Window 16 (a 317 ms frame registering 151 images) is a scene load and is not counted.

- **Steady play:** the GPU works about 80% of each frame. The 4x MSAA scene at 1600x900 takes
  8.7 ms of the 15.9 ms, over half; its main pass (`ps eea3bdd8`) alone takes 3.2 ms. Compute
  dispatches take 2.1 ms, the 1600x900 single-sample passes 0.8 ms.
- **Slow stretches are of two kinds.** In some, the GPU is the limit: the shadow map depth pass
  (`vs d1c19036`, no pixel shader, about 4 passes a frame) costs 25-35 times its steady cost. That
  fits the owner's guess that wide camera shots and many players stutter. In others the GPU idles
  10-15 ms a frame waiting for commands, so the limit is on the CPU side.
- Caveat: each timestamp waits for the work before it (`eAllCommands`), so passes that would overlap
  are counted one after another. Totals are right; a pass's share may be slightly high.

## Next

- GPU side: render the scene with 2x MSAA instead of 4x, behind a switch. It is the largest cost in
  every stretch. Risks: shaders reading single samples, resolve passes, visible jaggies.
- Shadow map: find what makes the depth pass expensive in some shots. Half of its 2048x2048 area
  may help less than it seems: a depth-only pass this slow is likely limited by geometry, not pixels.
- CPU side: the upload re-watch ping-pong (`04-protection-changes.md`) is still the main thing the
  game's threads and the GPU command thread wait on.
