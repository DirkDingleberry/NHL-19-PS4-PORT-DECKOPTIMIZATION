# Fused multiply-adds in translated shaders (2026-12-20)

**Status: no measurable gain on the automatic clock (run `20261220_214131`); a fixed-clock
comparison would settle it.** Switch: `BB_FUSE_MAD=1`, off by default.

## Why

From the shader dump (`docs/deck/08-cinematic-frames.md`, end):

- The PS4 has an unfused multiply-add: `v_mad_f32`, `v_mac_f32` and `v_madmk_f32` multiply,
  round, then add, in one instruction.
- The port translates each as a separate multiply and add (`Translator::V_MAD_F32`,
  `V_MAC_F32`, `V_MADMK_F32` in `vector_alu.cpp`). Every float multiply and add is decorated
  `NoContraction`, so the driver may not fuse them. That keeps results bit-exact.
- As far as I know, RDNA2 (gfx10.3, the Steam Deck) has no unfused multiply-add, only the fused
  `v_fma_f32` / `v_fmac_f32`. So each of the game's multiply-adds is two instructions on the Deck.
- In the costly scene shaders, up to about 200 of ~950 ALU-type instructions are a multiply
  whose only use is an add (an upper bound: some were separate in the game's code).
- `v_madak_f32` was already translated as a fused FMA.

## The change

- `Shader::FuseMadEnabled()` (`shader_recompiler/recompiler.h`, defined in `vector_alu.cpp`)
  reads `BB_FUSE_MAD` once.
- When it is on, `V_MAD_F32`, `V_MAC_F32` and `V_MADMK_F32` emit `FPFma32`, which becomes
  SPIR-V `Fma` (one hardware FMA). Input modifiers (negate, absolute) come through `GetSrc`,
  and output modifiers (clamp, multiply) through `SetDst`, as before.
- The legacy forms (`v_mad_legacy_f32`, `v_mac_legacy_f32`, where 0 times anything is 0) are
  unchanged.
- Shader cache: bit 24 of the shader binary version (`vk_pipeline_serialization.cpp`) is set
  when the switch is on. Cached shaders from the other setting do not match and are translated
  again; changing the switch costs one launch of shader translation stutter.

Difference from the PS4: the fused result skips the rounding after the multiply, so it can
differ in the last bit. If one shader computes a value with a multiply-add and another computes
the same value differently, the two no longer agree exactly. Positions computed that way in
two passes could show as z-fighting, flicker or jittering jerseys.

## Test

- `fuse-mad-test` (`tests/test_fuse_mad.cpp`, in `build.sh --gpu-tests`): a hand-written GCN
  pixel shader with one `v_mad_f32`. With the switch off, one multiply and one add; on, one
  fused multiply-add. `spirv-val` accepts both outputs. To check the "on" case:
  `BB_FUSE_MAD=1 out/gpu/fuse-mad-test`.
- The test needed `tests/test_gpu_runtime_stubs.cpp` fixed (a duplicate definition, three
  missing functions). That also made motion-shader, label-guard, scene-resolution, taa-shader
  and camera-motion link and pass in WSL.

On the Deck:

1. One launch with `BB_FUSE_MAD=1` to translate the shaders again. This run stutters; don't
   measure it.
2. A second launch with the same settings as run `201734` or `181157` (`BB_GPU_PROFILE=1`,
   frame log, automatic clock, without `BB_EARLY_SUBMIT`). Compare the scene passes' ms per
   frame in the GPU profile, FPS, and frames over 33/50 ms at equal draw counts.
3. Visuals: team select jerseys, players and rink not black, bearded players, flicker on
   overlapping surfaces (ice markings, boards, crowd).
4. Removing the switch costs another stuttering launch.

## Results

Run `20261220_214131`: `BB_FUSE_MAD=1`, automatic GPU clock, GPU profile on. It was the first
launch with the switch, so shaders were translated again during play (95, 63, 88, 188, 382
compiles per 5 s early on, none later). The owner noticed no visual difference and no change in
smoothness.

GPU profile, median of 5 s windows (live play: no 2048x2048 shadow pass, 150+ frames):

| run | clock | GPU busy, ms/frame | idle | 4x scene passes (top-30 labels) |
|---|---|---|---|---|
| `181157` | automatic | 15.05 | 3.36 | 7.82 |
| `214131` (fused) | automatic | 14.79 | 3.51 | 7.66 |
| `201734` | fixed 1,600 MHz | 8.92 | 8.67 (60 Hz cap) | 4.35 |

Frame times at equal draw counts match `181157` (median 15.4/19.9/22.9/28.5/51.3 ms by draw
bucket against 15.9/19.8/23.1/27.4/54.1). Frames over 33 ms were 9.4% (6.4% before), most likely
from the shader translation stutter.

- The fused build's GPU time is 2% lower. That is within the run-to-run noise, more so on the
  automatic clock, whose speed varies. If there is a gain it is small: either the scene shaders
  are not mostly limited by arithmetic, or the driver already did better than two instructions
  per multiply-add.
- To settle it: one fixed-clock (1,600 MHz) run with the switch, on a second launch (shaders
  already translated), against `201734`.

**Found on the way:** the same live play took 8.9 ms of GPU time a frame at a fixed 1,600 MHz
and about 15 ms on the automatic clock. The GPU ran at roughly 60% of that speed on automatic,
so the clock is the largest single factor in GPU time measured so far.
