# NHL 19 PS4 port: Steam Deck optimization fork

Runs the PS4 build of NHL 19 natively: a C loader maps the game's own x86-64 code, implements the
PS4 system libraries it calls, and translates its graphics to Vulkan (vendored shadPS4 video core).
Upstream (`thegh0sts/NHL-19-PS4-PORT-WINDOWS`) is developed and tested on Windows; its Linux build is
only compiled there. **This fork's goal: make it run well on the Steam Deck (Linux, RADV, 4 cores /
8 threads, memory shared by CPU and GPU).**

## Working setup

- Edit on Windows in this folder. Build for Linux in WSL2. Test on the Deck.
- The WSL distro `archlinux` has every build package. Its clone is `/root/nhl19`, with this Windows
  folder as `origin`: commit here, then `git pull` there. Don't build in `/mnt/z`, which is slow.
  From Windows: `wsl -d archlinux -- bash -c "cd ~/nhl19 && git pull && bash build.sh"`.
- WSL can compile and run tests, but is not evidence for game performance: measure on the Deck.
- The owner is new to Claude Code: explain steps plainly and say which machine each command is for.

## Commands (Linux, from the repo root)

```sh
bash build.sh                              # -> out/sacredfire, out/gpu/libbbgpu.so, out/nhl-launcher
BB_LTO=OFF bash build.sh                   # no link-time optimization, for quicker iteration
bash build.sh --test                       # build + C/C++ runtime tests
bash build.sh --gpu-tests page-watch-perms write-window-merge   # selected GPU-library tests
python3 -m unittest discover -s tests      # script tests, no build needed
BB_GAME_DIR=/path/to/CUSA11126 bash run.sh # run from source; update 1.60 must be merged in
```

- A full build took 2m34s on the owner's 16-thread PC (v0.4.2). The log is `out/gpu-build.log`.
- Baseline at v0.4.2 in WSL: `--test` passes. Of the Python tests one fails once the port is built
  (`test_failed_native_initializer_does_not_enter_game`: outdated, `src/probe.c` accepts 1 on purpose);
  unbuilt, it is skipped. Of the 14 GPU tests in `build.sh`, 12 pass. Settings and
  upscaler-support fail on assertions, as upstream. Five tests (motion-shader, label-guard,
  scene-resolution, taa-shader, camera-motion) could not link upstream; this fork fixed their
  shared stubs (`tests/test_gpu_runtime_stubs.cpp`). loop-guard-test (not in the list) still
  defines stub functions of its own and does not link. `--gpu-tests` without names stops at the
  first failure, so name the tests to run.
- The package list is in `.github/workflows/linux.yml` (Arch Linux). That workflow also builds the
  AppImage on demand. `scripts/package-linux.sh` reports the newest glibc symbol the build needs:
  it must not be newer than the Deck's glibc (`ldd --version` there). Built on Arch, the game and
  `libbbgpu.so` need at most 2.38, but `nhl-launcher` needs 2.43 (`sqrtf`, `acosf`; `bbgpu` avoids
  this with `--wrap`, see `gpu/CMakeLists.txt`). `nhl19.sh --play` or a game folder skips the launcher.
- Windows build, for comparison: `scripts/build-msys2.sh` in an MSYS2 CLANG64 shell.

## Where things are

- `src/`: loader and runtime (C11). `probe.c` is the main program, `runtime_*.c` the PS4 libraries,
  `platform/platform_posix.c` the Linux host layer, `platform/platform_win.c` the Windows one.
- `gpu/shadps4/`: vendored shadPS4 (C++23). `gpu/shim/`: glue between it and the loader.
- `run.sh`: sets the `BB_*` defaults on Linux; the NHL 19 ones are in its `nhl19` profile block.
  `scripts/run-msys2.sh` is the Windows equivalent. Many comments there record why a default was chosen.
- `packaging/linux/nhl19.sh`: what players start. User settings: `~/.local/share/NHL19Native/`.
- `docs/`: investigation notes, many from earlier games on this code (Bloodborne, CTR, UFC 3).
  Search them before trying an idea; their measurements may not hold for NHL 19.

## Memory-fault tracking (first optimization target)

Baseline: `docs/deck/02-linux-baseline.md` (Linux build, 46 FPS in a match). Most fault time is readbacks of
data the GPU has already finished, queueing for the GPU command thread; `mprotect` is second.
`BB_READBACK_DIRECT=1` (off by default, `docs/deck/03-direct-readback.md`) halves each readback but did not change
the stutters. Done since (`docs/deck/04`-`07`): protection changes by cause; GPU time per pass
(`BB_GPU_PROFILE=1`; the 4x MSAA scene is over half, 2x saved only 0.6 ms); `BB_HOT_PAGES=2`, now the
NHL 19 default on Linux, cut protection work by two thirds and typical frames by 3-4 ms.
Then the GPU (`docs/deck/08`-`10`): a GPU clock fixed by hand was much faster than the automatic
one, which runs low while the GPU sits idle between submissions. `BB_EARLY_SUBMIT=2`, now the
NHL 19 default on Linux, sends finished parts of a submission early: typical frames reach the
60 Hz cap on the automatic clock. `BB_FUSE_MAD=1` (fused shader multiply-adds) gave no measurable
gain and stays off. The heaviest scenes (4,000+ draws, mostly ~10 s of pregame) are ~46-52 ms.
Then slow frames in play (`docs/deck/11`): camera cuts made ~16 MB of new image memory, and the
kernel clearing it held readbacks 5-30 ms. `BB_VMA_DEDICATED_MB=32`, now the NHL 19 default on
Linux, puts those images in shared blocks: frames over 50 ms 1.8% -> 0.8%, memory unchanged.
Left: ~2% of frames over 33 ms, about half with over 4 ms of protection changes.
Then CPU and power (`docs/deck/12`): protection changes are not the cause of slow stretches; they
are GPU-bound, and the 15 W limit trades CPU power against GPU clock. `BB_POWER_STATS`,
`BB_THREAD_CPU` and `BB_PROFILE=1` (perf sampling) log power, CPU per thread and hot code. The
game's four job threads poll an empty queue 250 us before sleeping; `BB_JOB_SPIN_US=50`, now the
NHL 19 default on Linux, cut frames over 20 ms in play by a third to a half. 0 darkened the ice's
skate marks: the ice is the visual check for any change to job timing.

Guest pages the GPU has cached are write-protected, and pages it has written are read-protected, so
the game's next access faults and the port can synchronize.

Signal path (the default): `fault()` in `src/platform/platform_posix.c` -> `bbgpu_handle_fault()` in
`gpu/shim/bbgpu.cpp` -> `GuestFaultSignalHandler()` in `gpu/shadps4/video_core/page_manager.cpp` ->
`Rasterizer::OnWriteFault()` / `ReadMemory()` -> `gpu/shadps4/video_core/buffer_cache/`.
Protection changes go through `AddressSpace::Protect()` to `mprotect`.

Known before starting:

- A `userfaultfd` backend exists (`UffdImpl` in `page_manager.cpp`, `BB_UFFD=1`). It is off because
  it crashed a Steam Deck 4 times in 9 minutes with another game (see the comment in `run.sh`).
  `docs/parallel_gpu.md` found it removed the mprotect time but did not measurably change stalls.
- From reading the code: `UffdImpl` passes no `step` pointer to `OnWriteFault()` and never sets
  `Impl::self`, so `BB_WRITE_STEP`, `BB_WRITE_STEP_SITES` and `BB_READ_STEP` do not work with it.
  Those are what cut NHL 19's GPU waits, so enabling it as is may be slower.
- Fault cost has separate parts: signal delivery, `mprotect` (address-space lock, TLB flushes on
  cores running this process), single-step traps, and waiting for the GPU in a readback. Measure
  which dominates before changing anything.
- Measure with `BB_FRAME_STATS=1` and `BB_FRAME_LOG=<file.csv>` (`protect_ms`, `write_fault_ms`,
  `read_faults`, `tick_wait_ms`). `BB_FAULT_STATS` (on by default) prints `Write fault time` lines on
  Linux; its per-address breakdown is implemented only in `platform_win.c`.
- This code runs in signal handlers and across threads. Mistakes show up as jittering jerseys, black
  players, freezes or heap corruption, not only as crashes.

## Rules

- Never commit or share game files or anything made from them (`nhl19/`, `CUSA*/`, `out/`, `user/`,
  `boot-linked.bin`, shader dumps).
- One optimization at a time, behind a `BB_*` switch, with before/after numbers from the same scene
  on the Deck. Check visuals too: team select jerseys, players and rink not black, bearded players.
- Keep Windows building: put Linux-only code behind `#ifdef __linux__`.
- Mark changes inside `gpu/shadps4/` with a `deck:` comment, as earlier ports did with theirs, so the
  vendored code can still be compared with upstream.
- C code builds with `-Wall -Wextra -Werror`. Text files use LF line endings.
- Commit messages say what changed and why, with no generated trailers (`CONTRIBUTING.md`).
- Write up investigations in `docs/deck/`, including what did not work.
