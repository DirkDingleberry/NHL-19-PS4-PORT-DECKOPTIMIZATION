# NHL 19 native PC port — Linux, Steam Deck optimization

This package runs **EA SPORTS NHL 19** (PlayStation 4, `CUSA11126`, update **1.60**) as a native
Linux program. It is DirkDingleberry's Steam Deck optimization of the Linux build of
[thegh0sts' NHL 19 port](https://github.com/thegh0sts/NHL-19-PS4-PORT-WINDOWS), tested on a Steam
Deck, and **contains no game files**: you need your own PS4 copy of the game, dumped from your own
console.

## Requirements

- Linux x86-64 with Python 3 and an up-to-date Vulkan 1.3 driver (Mesa for AMD and Intel, the
  proprietary driver for NVIDIA). On a Steam Deck, use desktop mode for the first start.
- The game: the base folder `CUSA11126` and the 1.60 update next to it, e.g. `CUSA11126` and
  `CUSA11126-patch` (also `-PATCH`, `-update`, `_patch`). They are merged automatically into
  `CUSA11126-merged` with hard links (no extra space). A folder with the update already merged in
  works too.

## Starting

AppImage: make `NHL19Native-x86_64.AppImage` executable and run it. tar.gz: unpack it and run
`./nhl19.sh`. The launcher window opens: choose your `CUSA11126` folder with **Browse...** (or type
it), check the settings, and press **Play**. It works with a controller too: ✕ / A chooses, L1 / R1
change tabs, Options / Start plays.

Without the window (a terminal, or a launcher of your own):

    ./nhl19.sh --play                   plays with the launcher's settings
    ./nhl19.sh /path/to/CUSA11126       plays that folder and remembers it

The first start prepares the game (a minute or so), and the first match builds the shader cache,
so its loading screen can take a minute or two.

On a Steam Deck, add the AppImage to Steam as a non-Steam game to play it in game mode. Extra
`BB_*` settings for testing go in its launch options, before `%command%`.

## In game

- **Insert**, or **L3+R3** on a controller: the overlay, to change settings while you play
- **Hold ○ (B on Xbox) for 2 seconds** on any screen: "Quit NHL 19?" — ✕ / A (or Enter) quits,
  ○ / B (or Esc) goes back to the game

## Files

- Settings: `~/.local/share/NHL19Native/sacredfire.ini` (the launcher's; the same file as on
  Windows). Extra `BB_*` variables can go in `nhl19.conf` there; one set when starting wins over both.
- Saves and the shader cache: `~/.local/share/NHL19Native/user`
- Logs: a `logs` folder beside the AppImage or `nhl19.sh` (or `~/.local/share/NHL19Native/logs` if
  that one can't be written)

## Problems

Report them on the project's GitHub issues with your distribution, CPU, GPU and driver, what
happened, and the newest `.log` from the `logs` folder. Please don't attach game files.

## Legal

A fan project, not affiliated with or endorsed by Sony Interactive Entertainment, Electronic Arts,
the NHL or the NHLPA. GPL-2.0-or-later; third-party licences are in `licenses/`.
