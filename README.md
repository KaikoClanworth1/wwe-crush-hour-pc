<p align="center">
  <img src="docs/images/logo.png" alt="WWE Crush Hour" width="504">
</p>

<h1 align="center">WWE Crush Hour — PC Port</h1>

<p align="center">
  The 2003 PlayStation 2 game, running natively on Windows. Not an emulator.<br>
  <b>By KaikoClanworth</b>
</p>

<p align="center">
  <a href="https://recomplauncher.com/game/wwe-crush-hour-pc"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

<p align="center">
  <img src="docs/images/title.jpg" alt="The title screen: the Crush Hour sign over a scrapyard, with searchlights and burning barrels" width="100%">
</p>

> [!IMPORTANT]
> **There is no game in this repository.** You need your **own copy** of *WWE Crush Hour* for the PlayStation 2, the **American (USA)** release, `SLUS-20385`, as a disc or a disc image (`.iso`). The installer copies the game from it.

> [!TIP]
> **[Download the latest version](../../releases)**. This is an early alpha: expect faults, and please report them.

---

## Pictures

<table>
  <tr>
    <td width="50%"><img src="docs/images/explosion.jpg" alt="A car blows up between Undertaker's motorcycle and Test's pickup truck"><br><sub><b>A match</b>, in widescreen. This one went badly</sub></td>
    <td width="50%"><img src="docs/images/match.jpg" alt="Triple H's car driving at the giant saw blades in the RAW arena"><br><sub><b>The RAW arena</b> and its saw blades</sub></td>
  </tr>
  <tr>
    <td><img src="docs/images/select.jpg" alt="The Rock and his car on the superstar select screen"><br><sub><b>Pick your superstar</b></sub></td>
    <td><img src="docs/images/split-screen.jpg" alt="A two-player match, one player above the other"><br><sub><b>Two players</b>, split screen</sub></td>
  </tr>
  <tr>
    <td><img src="docs/images/main-menu.jpg" alt="The main menu sign with the new m plank next to options"><br><sub><b>The main menu</b>, with a new <b>m</b> plank that opens the mod menu</sub></td>
    <td><img src="docs/images/mod-menu.jpg" alt="The mod menu open during a match"><br><sub><b>The mod menu</b>, open during a match</sub></td>
  </tr>
</table>

All pictures are of this port running, taken by the game itself in test runs of the newest development version.

---

## Install in 3 steps

1. **[Download](../../releases) and unzip.** Put the folder anywhere you like.
2. **Open `Install WWE Crush Hour.bat`** and pick your own disc image. To use a real disc, or a folder with the disc's files, press Cancel and pick that instead.
3. **Open `Play WWE Crush Hour.bat`.**

Your disc image is only read, never changed. The installer checks that it is the right release of the game, then copies about 1.1 GB into the `GameFiles` folder.

On the first start, the memory card screen waits for a button: press **A** (or **X** on the keyboard). **Start** or **Enter** skips the intro movies.

**You need**

- Your own *WWE Crush Hour* **PlayStation 2** disc or disc image, **American (USA)** release. Other releases are not supported.
- Windows 10 or Windows 11, 64-bit.
- A graphics card with DirectX 11.
- About 1.5 GB of free space.

---

## What works today

In the version you can download now, **alpha 0.0.1**:

- ✅ **The game starts and plays**: movies, menus, Exhibition, New Season and two-player matches.
- ✅ **60 fps** in menus and matches. You can go back to the original 30.
- ✅ **Sharp picture**: up to 4K, drawn through Direct3D 11 from the game's own models and textures.
- ✅ **True widescreen**: you see more of the arena at the sides, and nothing is stretched. Movies and loading screens keep their 4:3 shape.
- ✅ **Two players** in split screen. The game itself has room for two controllers, so two is the most.
- ✅ **Xbox controllers**, with Xbox button pictures in the game, or the keyboard.
- ✅ **A mod menu in the game**: turn the game's own cheats (Unlimited Turbo, Power Hungry, Unlock Everything) on and off while you play, or add PCSX2 cheat files (`.pnach`).
- ✅ **Faarooq**: his finished car was left unused on the disc. Turn him on in the mod menu and pick Bradshaw to drive it. This is experimental.

**Coming in the next version.** Already built, but not in the download yet:

- 🔧 **Each player in their own window**, so two players can use two screens instead of sharing one.
- 🔧 **PlayStation, Switch and other controllers**, and keyboard keys you can change.
- 🔧 **Settings inside the game**: volumes, full screen, frame rate and more, on a second page of the mod menu.
- 🔧 **High refresh rates**: 120, 144, 165 and 240 fps, or whatever your screen runs at.
- 🔧 **Cleaner textures** in the distance, and support for texture packs.
- 🔧 **Faarooq in his own place** on the superstar select screen, next to Bradshaw instead of replacing him. His car and portrait there are still being worked on.
- 🔧 **Report a problem from the game** with **F3**, and read the answer there.
- 🔧 **Saves in your Saved Games folder**, with the previous save kept if something goes wrong while saving.

**Not tested yet.** Most of this was checked in automated test runs on one PC. Still to be tried: a whole season from start to finish, a second PC, and a range of graphics cards.

---

## Controls

Controllers work as on the PlayStation 2, with the buttons in the same places. The first controller is player 1, the second is player 2. The keyboard is player 1.

| Xbox pad | PlayStation 2 | Keyboard |
|---|---|---|
| **A** | Cross | X, Space |
| **B** | Circle | C, Backspace |
| **X** | Square | Z |
| **Y** | Triangle | V |
| **LB** / **RB** | L1 / R1 | Q / E |
| **LT** / **RT** | L2 / R2 | 1 / 3 |
| **Left stick** | Left stick | W A S D |
| **D-pad** | D-pad | Arrow keys |
| **Start** / **Back** | Start / Select | Enter / Tab or right Shift |

| Key | What it does |
|---|---|
| **F1** | Show or hide the frame rate |
| **F2**, or **Back + RB** | Mod menu. On the main menu you can also press right on *options* to reach the **m** plank |
| **Alt+Enter** | Full screen / window |

**Settings** are in `GameFiles\ps2x_settings.ini`: window size, full screen, frame rate, widescreen and sharpness. The `README.txt` in the download explains each one.

---

## Something wrong?

Please open an [issue](../../issues/new). It helps to say:

1. What you were doing: the match type, arena and superstar.
2. What happened, and whether it happens again.
3. Your Windows version and graphics card. A screenshot is very welcome.

Ideas are welcome there too. Please don't attach your disc image or any of the game's files.

---

## For developers

- [Building the port](port/docs/building.md): folders, build steps and what is left out.
- [Port tools](port/tools/README.md): patches, builds and test runs.
- Technical notes: [native renderer](port/docs/native_renderware.md), [performance](port/docs/performance.md), [sound engine](port/docs/seng_protocol.md) and [mod menu](port/docs/mod_menu.md).

---

## Credits

- **KaikoClanworth**: project lead, direction and testing.
- **[Claude Code](https://claude.com/claude-code)** (Anthropic's AI coding assistant) wrote most of the port's code, tools and docs.
- **[PS2Recomp](https://github.com/ran-j/PS2Recomp)** by ran-j: the recompiler and PlayStation 2 runtime the port is built on ([its readme](README.PS2Recomp.md)).
- **Pacific Coast Power & Light** and **THQ** made and published the original game. The Xbox button pictures come from *WWE SmackDown vs. Raw 2011*.

## Legal

This is an unofficial fan project, not affiliated with or endorsed by WWE, Pacific Coast Power & Light, THQ, Sony or Microsoft. *WWE Crush Hour*, its logo and all related names, wrestlers and trademarks belong to their owners.

No disc image, game files or game code is in this repository, original or translated, apart from a few small menu pictures (button icons, the **m** plank and an arena tile) made from the games' artwork. The program in the [releases](../../releases) contains the game's code, translated for Windows, and needs the files from your own disc to run. The logo and pictures above identify the game and show the port running; what they show belongs to the game's owners and is not licensed here.

The source code is under the [GNU GPL, version 3](LICENSE), like PS2Recomp.
