# Slow stretches: the game's cinematic cameras (2026-12-20)

**Status: investigating.** From run `20261220_181157` (hot pages, `BB_GPU_PROFILE=1`), the fixed-clock run `20261220_201734`, and a shader dump (end of this file).

## What the slow stretches are

The frames over 50 ms come in stretches (106-108 s, 187-200 s of the frame log), not spread over
play. In them:

- The frame log alternates a flip with ~2,600 draws taking 60-70 ms and a flip with no draws (the
  game shows each picture twice): ~12-15 pictures a second. Rows are flips, so "5,000 draws per
  frame" in `07-hot-pages.md` were often two pictures' work in one flip interval.
- The worst 5 s (log line 5467): 19 FPS, 4,316 draws a frame, GPU command thread 6.2 us/draw
  (27 ms a frame, idle 44%), GPU timeline 52 ms a frame of which only 4.4 ms idle: **GPU-bound**.
  If the GPU were fast enough, the command thread (~27 ms) would be the next limit.

## Three passes appear or grow only there

Per-pass cost (GPU profile, us per pass) in live play against these stretches:

| pass | live play | slow stretches |
|---|---|---|
| shadow map 2048x2048, depth only (`vs d1c19036`) | not drawn | 4-6 a frame, 700-970 us each: 3-5 ms |
| scene pass `vs 117aacd7 ps 91015f1c` (4x MSAA) | ~11 a frame, 45-75 us each | 2-12 a frame, 600-3,000 us each: up to 7 ms |
| pass `vs 785d0290 ps fb71aad6` (4x MSAA) | not drawn | 0.5-2 a frame, 250-3,600 us each: up to 4.8 ms |

The shadow pass is drawn in every non-gameplay stretch (the menus' 3D scenes, the start of the
match, stoppages, replays) and never in live play. With the owner's observation (stutters at
camera cuts in replays, close and wide shots), the slow stretches are the game's cinematic cameras:
it adds detailed shadows and its scene shaders cost 10-50 times more per pass, consistent with
close-ups (players filling the screen) or higher-detail models.

Caveat: the profiler makes each pass wait for the one before (`eAllCommands`), so per-pass costs
are upper bounds. Totals per frame are right.

## Open questions and options

1. Is the Deck clocking its GPU down there (CPU and GPU share 15 W)? Free test: fix the GPU clock
   at 1,600 MHz in the Deck's performance menu and compare the same kind of stretch.
2. Are the translated shaders slow? The shadow pass has no pixel shader, so its cost is vertex
   work (0.85 ms a pass). Dump the shaders (emulator setting `IsDumpShaders`, output stays local:
   shader dumps are game-derived) and read `d1c19036`, `91015f1c`, `fb71aad6` for expensive
   translation (vertex fetch, emulated instructions, buffer access).
3. Cheaper settings for those shots only (shadow size, cinematic detail) would need game patches.

## Result: fixed GPU clock (run `20261220_201734`)

Same build and settings as `181157` (hot pages, `BB_GPU_PROFILE=1`), with the GPU clock set by
hand to 1,600 MHz in the Deck's performance menu. The match was longer (327 s against 186 s), so
the comparisons below use equal draw counts or windows of the same kind.

| | `181157` (automatic clock) | `201734` (1,600 MHz) |
|---|---|---|
| Flips per second in the match | 49.7 | 56.3 |
| Median frame (900+ draws) | 19.6 ms | 16.7 ms (the 60 Hz cap) |
| Frames over 20 / 33 / 50 ms | 47.5% / 6.4% / 2.5% | 10.0% / 2.2% / 0.1% |
| Median frame, 2,500-4,000 draws | 27.4 ms (p95 53.7) | 17.6 ms (p95 38.6) |
| Median frame, 4,000+ draws | 54.1 ms | 44.2 ms |
| Windows with the shadow pass: GPU time per frame, flips/s | 24.0 ms, 45.0 | 20.6 ms, 52.3 |
| Shadow pass `d1c19036`, per pass | 750 µs | 666 µs |
| GPU command thread CPU, median | 10.6 ms | 11.2 ms |

This points to the GPU not running at full clock in the slow stretches (the log does not record
the clock, so this is inferred). A likely cause is that the automatic clock lowers it when the GPU
is partly idle, and the port's GPU timeline does have idle gaps (3-4 ms a frame). With the
clock fixed most frames reach the 60 Hz cap, and frames over 50 ms nearly vanish. Protection and
fault times did not change, as expected.

Not measured: battery drain and heat at a fixed clock. The setting is the player's, in the Deck's
own menu; the port cannot set it. What the port could do is leave the GPU fewer idle gaps, which
is also what lets the automatic clock stay up.

The heaviest scenes (4,000+ draws) are still 44 ms, so the shaders are still worth reading.

## Dumping the shaders

- On the Deck, for one launch, add to `~/.local/share/NHL19Native/nhl19.conf`:
  `BB_DUMP_SHADERS=1` (write every shader as it is translated) and `BB_PIPELINE_CACHE=0` (skip
  the on-disk cache: preloaded shaders are not translated again, so they would not be dumped).
  Every shader compiles during play, so that launch stutters: not for measuring. Play until a
  stoppage or replay, so the cinematic shaders are used. Remove both lines afterwards.
- Files go to `~/.local/share/NHL19Native/user/shader/dumps/` (`$BB_GPU_USER_DIR/shader/dumps`,
  `PipelineCache::DumpShader`). Copy the folder to `shader-dumps/` in the repository (ignored by
  git: game-derived).
- Names: `<stage>_0x<hash>.<kind>`, stage `vs` (vertex), `fs` (pixel), `cs` (compute); the
  profile's `ps` hashes are `fs_` files. A `_<n>` suffix is a permutation. Kinds: `.bin`, the
  game's GCN code; `.spv`, the port's SPIR-V for Vulkan; `.irprogram.txt` (text), the port's
  intermediate program; `vs_*.fetch.bin`, the vertex fetch code.
- The shaders: shadow `vs_0x00000000d1c19036`; scene `vs_0x00000000117aacd7` and
  `fs_0x0000000091015f1c`; third pass `vs_0x00000000785d0290` and `fs_0x00000000fb71aad6`; for
  comparison the cheap main pass `fs_0x00000000eea3bdd8`.
- Reading: `spirv-dis` (SPIRV-Tools, in the WSL distro) prints SPIR-V as text; `spirv-cross`
  (Arch package `spirv-cross`, not installed yet) turns it into GLSL. Look at how vertex data is
  read (vertex inputs or buffer loads), loops, and instructions the translation emulates, against
  the size of the game's own code.

## What the shaders show (dump from the Deck, 4,673 files)

**Correction to the table above.** The profiler names a render pass after its *first* draw
(`Rasterizer::MarkPass`), and every later draw in the pass counts under that name. So the
table's labels say how each pass starts, not which shader costs the time.

- `vs d1c19036` is 16 GCN instructions: it draws one triangle covering the target from the
  vertex index, writes no colour, and has no pixel shader. It most likely clears the depth
  buffer by drawing. The "shadow pass" cost (680-970 µs a pass) is the shadow-casting draws
  that follow it, under its label.
- The same holds for the scene passes. Per-draw costs would need a per-draw profiler mode.

**The translation, compared with the game's code.** The scene shaders were read as SPIR-V
(`spirv-dis`) and as the port's intermediate program:

| shader | float multiplies | adds/subtracts | multiplies whose only use is an add | ALU-type ops |
|---|---|---|---|---|
| `fs eea3bdd8` (main pass) | 285 | 219 | 211 | ~940 |
| `fs fb71aad6` | 303 | 240 | 221 | ~1,000 |
| `fs 91015f1c` | 156 | 111 | 107 | ~625 |
| `vs 117aacd7` | 110 | 75 | 96 | ~300 |
| `vs 785d0290` | 39 | 33 | 39 | ~100 |

- The game's `v_mad_f32` / `v_mac_f32` (multiply, round, add: one instruction on the PS4) are
  translated as a separate multiply and add (`Translator::V_MAD_F32`, `V_MAC_F32`, `V_MADMK_F32`),
  and every float multiply and add is decorated `NoContraction` (`emit_spirv_floating_point.cpp`,
  `Decorate`), so the driver may not fuse them. That keeps results bit-exact with the PS4.
- As far as I know, the Deck's GPU (RDNA2, gfx10.3) dropped the unfused `v_mad_f32`/`v_mac_f32`
  and has only the fused `v_fma_f32`/`v_fmac_f32`. If so, each of the game's multiply-adds costs
  two instructions on the Deck where it cost one on the PS4. In these shaders that is up to
  about 200 extra instructions out of ~950 (roughly 20%). Some of the multiply/add pairs may
  have been separate instructions in the game's code already; the counts are an upper bound.
  Whether this matters depends on how much of a pass's time is ALU work rather than texture
  reads or memory.
- `V_MADAK_F32` is already translated as a fused FMA, so the port already accepts the fused
  result for one form of the instruction.
- Smaller items:
  - Every shader asks the driver to keep signed zeros, Inf and NaN exact
    (`SignedZeroInfNanPreserve 32`), which rules out some driver simplifications.
  - `v_med3_f32` becomes about 10 operations with three NaN checks (`EmitFPMedTri32`).
  - Half-precision unpacking takes four IR ops each (the driver likely folds them).
  - Nothing looks broken or pathological: no unexpected loops, and vertex data comes in through
    vertex inputs.

**Candidate:** a switch that translates `v_mad_f32`/`v_mac_f32`/`v_madmk_f32` as fused FMA,
and drops `NoContraction` from those. The result differs from the PS4 only in the last bit of
rounding (the fused form is more precise), but positions computed two ways in different
shaders could then differ, which is the kind of thing that shows up as z-fighting or jittering
jerseys. The switch must also be part of the shader cache key, or cached shaders from the
other setting would be reused.
