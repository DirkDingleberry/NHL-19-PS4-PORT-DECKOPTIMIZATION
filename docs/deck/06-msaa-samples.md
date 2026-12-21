# Fewer MSAA samples (2026-12-20)

**Status: measured, little gain; stays off by default.** `BB_MSAA_SAMPLES=2`, default unset.

## Why

`05-gpu-profile.md`: NHL 19 draws its scene at 1600x900 with 4x MSAA, and those passes take
8.7 ms of the GPU's 15.9 ms per frame in steady play, the largest cost in every kind of stretch.

## Change

`LiverpoolToVK::HostSamples()` caps the sample count of every Vulkan image and graphics pipeline
made for a guest MSAA target (`NumSamples()`, used by image creation, backing images and pipelines)
and of the MSAA copy pipelines (`blit_helper.cpp`). `ImageInfo::num_samples` keeps the guest's
count, so guest memory sizes, cache matching and the code paths for MSAA images are unchanged.

Already in place, which is why the change is small:

- `NumSamples()` already ran guest MSAA images with fewer samples where a GPU lacks a count.
- Shaders reading single samples wrap the index modulo the image's real count (`EmitImageRead`),
  as GCN does: a game resolve averaging samples 0-3 reads 0,1,0,1, the same average.
- The copy shaders between MSAA images work per sample (`gl_SampleID`).
- MSAA images are never uploaded from or detiled to guest memory (`texture_cache.cpp`).
- The fragment shader's coverage mask keeps the guest's 4 bits; the host fills only 2.

Values: 2 or 4; anything else is off. 1 is refused: shaders declare MSAA image types, and resolves
need a multisampled source. `BB_GPU_PROFILE` labels show the host count (`pass 1600x900 x2`).

Risks to look for: rougher edges (expected), shimmering on jerseys, lines and the boards, wrong
colours or black areas after a resolve, alpha-tested edges (alpha to coverage).

## Test

`dist/NHL19-msaa2.AppImage`, with `BB_MSAA_SAMPLES=2` and `BB_GPU_PROFILE=1` added to `nhl19.conf`;
compare with run `20261220_171931` (same build without the cap).

## Result (`20261220_174026`, 2x, against `20261220_171931`, 4x; both with `BB_GPU_PROFILE=1`)

`GPU: MSAA at most 2x` in the log; scene passes labelled `x2`; no new errors.

| | 4x | 2x |
|---|---|---|
| Scene passes at 1600x900, steady play | 8.68 ms/frame | 8.07 ms/frame |
| Main scene pass (`ps eea3bdd8`) | 3.24 ms | 3.01 ms |
| GPU busy per frame, median of match windows | 16.4 ms | 15.8 ms |
| GPU idle per frame, median | 3.9 ms | 3.7 ms |
| FPS, all match windows (steady only) | 47.2 (50.4) | 50.2 (51.7) |
| 5 s windows under 40 FPS | 6 of 47 | 4 of 57 |
| Shadow map in slow stretches | 4.1 ms | 4.2 ms |

Halving the samples saved about 0.6 ms a frame (7% of the scene passes). The FPS difference is
within what separate matches varied by earlier (`03-direct-readback.md`). So the scene's cost is
not in the samples: it is per pixel and per vertex (shading, geometry, bandwidth for the 1600x900
targets), which only a smaller scene or cheaper shaders would reduce. On RDNA 2 the extra samples
are cheap because colour compression stores identical samples once.

Not worth rougher edges: left off. The code stays, behind its switch.
