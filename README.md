# NHL 19 PS4 Port: Steam Deck Optimization

**DirkDingleberry's Steam Deck optimization of the Linux build of
[thegh0sts' NHL 19 PS4 port](https://github.com/thegh0sts/NHL-19-PS4-PORT-WINDOWS).**

The port runs the **PS4 version** of *EA SPORTS NHL 19* natively: it loads the game's own x86-64
code, gives it its own versions of the PS4 system libraries, and translates its graphics to Vulkan.
This fork tunes the Linux build for the Steam Deck.

> [!IMPORTANT]
> This project contains **no game files**. You need your own PS4 copy of the game (**CUSA11126**
> or **CUSA11116**, with update 1.60), dumped from your own console. Game files, and files made from
> them, must not be shared.

## Performance on the Steam Deck

Measured in full matches on a Steam Deck (battery, ~15 W, 720p output), before and after this
fork's changes:

| | Before | After |
|---|---|---|
| Average frame rate | 46 FPS | 54-57 FPS |
| 95th percentile frame time | 37 ms | 24-29 ms |
| 99th percentile frame time | 62 ms | 40-47 ms |

Most of normal play now runs at the 60 FPS cap. The remaining slow frames are mostly the heaviest
scenes (pregame, wide shots, some replays).

## What changed

All of these are on by default for NHL 19 on Linux, and each can be turned off with its setting.

- **Hot pages** (`BB_HOT_PAGES=2`). The port tracks what the game writes to memory the GPU uses by
  making those writes fault. Memory the game rewrites every frame now stays writable and is sent to
  the GPU once a frame instead. *Two thirds less memory-protection work; typical frames 3-4 ms faster.*
- **Early submission** (`BB_EARLY_SUBMIT=2`). The Deck's GPU lowers its clock when it sits idle
  waiting for work. Finished parts of each frame's work are now sent to the GPU while the rest is
  still being prepared, so it stays busy and clocked up. *Frames over 20 ms: 47% to 23%.*
- **Shared image memory** (`BB_VMA_DEDICATED_MB=32`). Camera cuts used to allocate fresh graphics
  memory, and clearing it stalled the game for 5-30 ms. Those images now share memory blocks that
  are already allocated. *Frames over 50 ms: 1.8% to 0.8%, with no extra memory used.*
- **Job threads sleep sooner** (`BB_JOB_SPIN_US=50`). The game's four job threads kept the CPU busy
  for up to 250 µs at a time while waiting for work, which suits the PS4 but takes cores and power
  from the rest of the game on the Deck. They now wait at most 50 µs before sleeping. *About a third
  of a CPU core freed; frames over 20 ms in play down by a third to a half.*

### Under the hood

- The job-thread change is a small patch to the game's code at load. It checks that every byte it
  replaces is exactly what NHL 19 v1.60 contains, and does nothing otherwise.
- Fixed a freeze at launch with early submission, and test code that stopped several of the GPU
  tests from building.
- Linux-only code is kept out of the Windows build, and changes to the vendored shadPS4 code are
  marked with `deck:` comments.

### Testing tools

Built to find where the time goes on the Deck. The first two are written to the log with frame
statistics (`BB_FRAME_STATS=1`, plus `BB_FRAME_LOG=<file.csv>` for one row per frame):

- **Power and clocks:** GPU clock, GPU load, and APU, CPU and GPU power from the Deck's own
  sensors, every frame.
- **CPU per thread:** how much each thread runs, and how long it waits for a free core.
- **Sampling profiler** (`BB_PROFILE=1`): where each thread spends its time in the code, and which
  threads spin while waiting.
- **GPU profile** (`BB_GPU_PROFILE=1`) and memory-fault statistics, broken down by cause.

Investigation notes are in [`docs/deck/`](docs/deck/).

## Playing on the Steam Deck

1. Build the AppImage (see [Building](#building)).
2. In desktop mode, start it once. The launcher window asks for your game folder (the one with
   `eboot.bin`; a base game and the 1.60 update side by side are merged for you). The first start
   prepares the files the loader needs from your game, which takes a little while.
3. Add the AppImage to Steam as a non-Steam game to play in game mode.

Settings, saves and the shader cache are in `~/.local/share/NHL19Native/`. Expect some stutter the
first time each scene is shown, while its shaders are built.

To change a setting, put it in the game's Steam launch options before `%command%`, for example
`BB_JOB_SPIN_US=off %command%`. More on the Linux package:
[`packaging/linux/README-Linux.md`](packaging/linux/README-Linux.md).

## Building

Built on Arch Linux (this fork uses an Arch distribution in WSL2); the package list is in
[`.github/workflows/linux.yml`](.github/workflows/linux.yml).

```sh
bash build.sh            # the game loader, graphics library and launcher, in out/
bash build.sh --test     # build and run the tests
bash scripts/package-linux.sh && bash scripts/package-appimage.sh   # the AppImage, in dist/
```

Packaging needs an SDL source tree, shadPS4's `aerolib.inl` and `appimagetool`: the scripts say
which variables point to them (`BB_SDL_SRC`, `BB_AEROLIB`, `APPIMAGETOOL`).

The packaging script reports the newest glibc version the build needs: it must not be newer than
the Deck's. Contributors: see [`CONTRIBUTING.md`](CONTRIBUTING.md) and [`CLAUDE.md`](CLAUDE.md).

## Credits

This fork is built on the work of:

- **[thegh0sts](https://github.com/thegh0sts/NHL-19-PS4-PORT-WINDOWS)**: the NHL 19 PS4 port this
  project is a fork of
- **[GNSB](https://github.com/GNSB/UFC-3-PS4-PORT-LINUX-WINDOWS)**: the UFC 3 port the NHL 19 port
  grew from
- **SacredFire** (T3CHNOLOG1C): the loader and launcher the UFC 3 port grew from
- **bbport** (deadinside28): the original native PS4 loader approach
- **[shadPS4](https://github.com/shadps4-emu/shadPS4)**: the Vulkan graphics backend
- **[Overtime](https://github.com/MatusRiedl/nhl19-pc-online-overtime)** by Puck Peak (MIT): online
  play and NHL 19 game fixes; **Matus Riedl** added Overtime online play to the port
- SDL3, Dear ImGui, Vulkan, Zydis, xxHash, fmt, sirit, LibAtrac9, miniz, AMD FidelityFX FSR and
  others: see [`licenses/`](licenses/)

Code contributors to the upstream projects are listed in [`AUTHORS`](AUTHORS).

## Licence

This project is free software, licensed under the **GNU General Public License v2.0 or later**: see
[`LICENSE`](LICENSE). Third-party components keep their own licences, listed in [`licenses/`](licenses/).

## Legal

This is a fan project and is not affiliated with, endorsed by or connected to Electronic Arts, EA
SPORTS, the National Hockey League, the NHL Players' Association or Sony Interactive Entertainment.
*NHL*, *EA SPORTS* and *PlayStation* are trademarks of their respective owners. The project contains
no copyrighted game code or assets; it only runs a copy of the game you dumped yourself from a
console you own.
