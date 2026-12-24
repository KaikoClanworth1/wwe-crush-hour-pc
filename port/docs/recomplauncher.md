# RecompLauncher

[RecompLauncher](https://recomplauncher.com) installs, sets up and starts the port from the
`recomplauncher.json` at the top of each release zip (the repo's copy is the one
`port/tools/package_release.ps1` puts there). The standard is
[docs/DEVELOPERS.md](https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md) in the launcher's
repo; the port is listed there as `wwe-crush-hour-pc`.

## What the launcher does

1. The player picks their disc image. The launcher checks it (`SLUS_203.85` on the disc, serial SLUS-20385) and
   compares it with Redump's USA 1.01 dump (1314127872 bytes, CRC32 `11a834bc`) for the verified badge.
2. The setup step copies the disc's files into `{data}/GameFiles`:
   `WWECrushHour.exe --prepare --to {data}/GameFiles --game=<disc image>`.
3. Play starts `WWECrushHour.exe {data}/GameFiles/SLUS_203.85`.

`{data}` is `recompdata` in the install folder; the launcher passes it as `RECOMPLAUNCHER_DATA`.

## The setup step (`--prepare`, win32_host.cpp)

The disc image is a plain `.iso` or a `.chd` (libchdr, fetched by CMake at a pinned commit; told apart by the
file's first bytes, not its name). A CHD made with `chdman createdvd` / `createhd` holds the 2048-byte sectors as
they are; one made with `createcd` holds 2448-byte frames, with the data at an offset set by the track's mode
and its stored pregap skipped. The launcher checks a `.chd` by the serial only (`ids`): `iso9660` can't see into
one, and the step refuses another game itself.

Runs before `main()` and exits, with no window: reads the ISO 9660 file system of the image, copies every file
and prints `progress <0..1> <text>` lines. `.recomp-prepared` in the folder (the step's version) is written last,
so a run that was cut short counts as not done and the next run copies everything again. With the marker and
`SLUS_203.85` in place it prints `progress 1 Already built` and exits at once, also without `--game` (every new
release runs the step again; `keeps_copy` lets the launcher run it without the disc). A wrong file is refused with
`wrong-input game <reason>`: not a disc image, another game, another release, a damaged image. Exit codes: 2 no
copy or wrong file, 3 another game or release, 4 the folder can't be written, 5 not enough room, 7 damaged image.
Change `kPrepareVersion` when what the step writes changes.

## When `RECOMPLAUNCHER_DATA` is set

Without it nothing changes. With it:

- `ps2x_settings.ini` is `{data}/ps2x_settings.ini` (the launcher writes it first from `config.new`, and its
  settings page edits it), and the `Mods` and `Textures` folders are next to it.
- The save folder (`ps2host::saveDirectory`) is `{data}`: the memory cards `{data}/mc0` and `mc1`, the logs
  `{data}/logs` and the report receipts `{data}/reports`. The early memory card default (before the ELF is
  loaded) points there too, so nothing is written to the working directory.
- The output always goes to `{data}/logs/game.log` (the launcher sends the newest log with a crash report).
- `RECOMPLAUNCHER_MODE=bigpicture` starts full screen; the settings file keeps its own value.

The port has no update check or self-update.

## Key bindings

The settings page's Keyboard & Mouse setting (`bindings`) edits `[Controls]` in `ps2x_settings.ini`: up to three
keys per PS2 button, joined with commas, the same format players write by hand. The defaults in the profile are
the shipped file's. The game (`input::keyCode` in `ps2xRuntime/include/host/input_mapping.h`) reads the
launcher's names as they are: `Return`, `Shift`, `Page Up`, `Numpad 0`, the browser key codes it writes for
symbols (`BracketLeft`, `Minus` ...), and the mouse (`Mouse Left` / `Right` / `Middle` / `4` / `5`, `Wheel Up` /
`Down`, a short press per notch). Names are matched ignoring case, spaces and dashes; an unknown one is logged
(`[host] [Controls] ...`), never dropped without a word.

While the keyboard or mouse was used last, the button prompts show the player's keys on key caps
(`gs/key_caps.cpp`); touching the controller brings its prompts back. `PS2X_KEY_PROMPTS=1` / `0` forces them on
or off (hidden test runs start with the controller's).

## Checking a change

Validate `recomplauncher.json` against https://recomplauncher.com/schema/recomplauncher.json, and when the
paths or settings keys change, keep the file in step with `loadConfig` / `saveDirectory`.
