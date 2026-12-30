WWE Crush Hour - native PC port   alpha 0.0.9
=============================================

This is an early alpha. It contains NO game files: you need your own copy of
WWE Crush Hour for PlayStation 2 (USA, SLUS-20385) as an .iso or .chd image, or the disc.

Easiest:  RecompLauncher (https://recomplauncher.com/game/wwe-crush-hour-pc) installs, sets up and
          starts the game for you: pick your .iso or .chd once, then press Play.
Install:  or by hand: double-click "Install WWE Crush Hour.bat" and pick your .iso or .chd (or cancel
          and pick the disc drive / a folder with the disc's files). The game data (about 1.1 GB) is
          copied into the GameFiles folder.
Play:     double-click "Play WWE Crush Hour.bat"

New in alpha 0.0.9
------------------
- Widescreen: the scoreboard (portraits and scores) is now at the left edge of the screen, so the menu after a
  match no longer covers the scores.

New in alpha 0.0.8
------------------
- The menu after a match and the pause menu: the frame ran off the bottom of the screen. It is now a whole
  frame in the middle.
- PS4 controllers: a trigger whose analog value is stuck (seen in a report: R2 at full for a whole match)
  now works through its on/off signal. Not tried on a real one yet: tell us with F3 if R2 still does not fire.

New in alpha 0.0.7
------------------
- Fix: the sound cut in and out for the first seconds of movies and the superstars' entrances.
- Controllers: RT / R2 and LT / L2 are read in a new way, for pads where a trigger looked held down
  all the time, so picked-up weapons never fired (seen in a report from a PS4 controller; not tried on
  a real one yet: tell us with F3 if it still does not fire).
- Fix: the button prompts in the memory card messages could show the wrong character.
- Fix: a harmless script error each time the Iron Man arena was loaded.

New in alpha 0.0.6
------------------
- Fix: the machine gun (RB / R1) also pressed "next weapon", so the weapon you had picked up kept
  changing while you fired. LT / L2 also fired the machine gun. Each button now does only its own job.
- The log now shows what each press of RT / R2 does to the ammo. If a picked-up weapon still does not
  fire, press RT / R2 a few times in a match, then send a report with F3.

New in alpha 0.0.5
------------------
- Fix: random crashes in Battle Royal. The end of an arena video could damage the game's memory.
- Fix: loading a car could knock a playing video off its place on the disc.
- Fix: each video left a small piece of memory behind.
- Controllers: RT / R2 and LT / L2 should now also work on pads whose triggers do not fully come to
  rest (not tried on such a pad yet: tell us with F3 if it still does not fire).

New in alpha 0.0.4
------------------
- Fix: health, scores, messages and the menu after the match were missing in the Battle Royal arena.
- Fix: in Battle Royal no new cars came after the first ones were destroyed, so the match never ended.
- Fix: crackling sound in the movies and the superstars' entrances, and too loud sound in busy matches.
- This file now says what each button does in a match (picked-up weapons: RT / R2).

New in alpha 0.0.3
------------------
- Fix: the game froze as a Battle Royal match started (the railway arena), at 60 fps and above.
- Fix: the "finish a season" achievement could fire before the season was finished.

New in alpha 0.0.2
------------------
- RecompLauncher support: one-click setup from your .iso or .chd, settings and key bindings on the
  launcher's page, saves and logs in the launcher's data folder, Recomp Achievements support.
- .chd disc images work (launcher and installer).
- PlayStation button prompts when the launcher reports a PlayStation pad; keyboard key prompts.
- SDL3 controllers (PlayStation, Switch and others), analog triggers, key bindings.
- Two-player matches can play in two windows, one per player (mod menu SETTINGS, or SplitWindows=1).
- Settings in game (mod menu, LB / RB to the SETTINGS page): window, frame rate up to 240, V-Sync,
  texture filtering, volumes and more. High refresh rates and G-Sync / FreeSync.
- Mipmaps, anisotropic filtering and texture replacement packs (GameFiles\Textures).
- Saves in Saved Games\WWE Crush Hour (written safely: a crash mid-save keeps the last save).
- Report a problem or suggest an idea from the game: F3.
- Fixes: widescreen flicker between 4:3 and 16:9, missing split-screen particles.

Status
------
- Boots through the intro movies to the main menu. All five options (Exhibition, New Season,
  Load Season, Multiplayer, Options) show on the sign like on a PS2; Up/Down moves the highlight.
- Exhibition matches play: arena, your vehicle, opponents, HUD (portraits, turbo/special/health),
  countdown and explosions all render correctly. 2-player split-screen matches (Multiplayer) work too.
- 60 fps: menus and matches run at a steady 60 game fps. Game data (asset bundles, sounds) is read into
  memory at startup, so nothing is loaded from the disk mid-match (cold reads from a hard disk caused
  stutters). The arena screens and menu videos no longer drop the game to 30 fps while they play.
- No console window: the game runs as a normal Windows program.
- FPS counter in the top-left corner: FPS = frames shown per second, GAME = frames the game
  itself produced (orange when below 55). F1 hides/shows it (ShowFPS=0 in the settings turns it off).
- Everything runs as native PC code: the game's program and its PS2 vector-unit programs are compiled
  ahead of time to x64 (nothing is interpreted). Rendering is DirectX 11, drawn directly from the game's
  own data: the arenas (including the live video screens), cars, reflections, wrestlers/drivers, the HUD
  and menus, 2D screens, particles (smoke, fire, sparks, explosions) and the crowd in the stands. In the
  menus every object is drawn this way; in a match all but ~0.5% (objects showing a live camera picture,
  which still let the game place that picture first, then are drawn natively too). What still goes
  through the layer that turns PS2 drawing commands into DirectX: screen clears and a few rare
  untextured particle effects.
- Collision/physics fixed (cars no longer get stuck or fall through the arena at spawn), all arenas
  run at full speed, car reflections no longer show green garbage.
- Tested: Exhibition (RAW, SmackDown, Hell in a Cell, Hardcore), New Season, 2-player split screen,
  the pause menu and Options. Cars no longer drop through the floor in Hell in a Cell / Hardcore.
- Mod menu: on the main menu press RIGHT on "options" to reach the "m" plank and press A (or F2 /
  BACK + RB anywhere, also in a match). Mods turn on and off live: the game's own cheats (Unlimited
  Turbo, Power Hungry, Unlock Everything), "Faarooq" (the finished but unused Faarooq car, driven
  when you pick Bradshaw - experimental) and PCSX2 cheat files (.pnach) put in GameFiles\Mods
  (see the README there).
- If the picture ever stops moving, close and restart.
- The first time you boot, the memory card screen asks for a button press (A / X key).
  Skip the intro movies with Start / Enter.

Controls
--------
XInput controllers (Xbox pads) work directly, and the game's button prompts and the Controller
Options screen show Xbox buttons (A, B, X, Y, LB, RB, LT, RT, RS - the glyphs come from WWE
SmackDown vs Raw 2011). Multiplayer is 2-player split screen (the game only supports two
controllers): the first pad is player 1, the second pad is player 2.
In a match (Xbox / PlayStation):
  A / Cross        drive               X / Square     brake, reverse
  B / Circle       turbo               Y / Triangle   special move (full bar)
  RB / R1          machine gun         RT / R2        fire the weapon you picked up
  LT / L2          next weapon         LB / L1        power slide
  Back / Select    change camera
Keyboard (acts as player 1):
  D-pad         Arrow keys          Left stick   W A S D
  A             X or Space          B            C or Backspace
  X             Z                   Y            V
  LB / RB       Q / E               LT / RT      1 / 3
  Start         Enter               Back         Tab or Right Shift
  Alt+Enter     toggle fullscreen   F1           FPS counter on/off
  F2            mod menu (BACK + RB on a controller)
  F3            report a problem or suggest an idea

Problems and ideas
------------------
Press F3 in the game (or mod menu, SETTINGS page, "Report a problem / suggest an idea"). Write in English, without
web addresses. Nothing is sent before you press Send; the window says what is sent. "My reports" shows our answer.
After a crash, start the game again and report it then: the log of the crashed run is kept and sent along.
The logs are in Saved Games\WWE Crush Hour\logs.

Settings  (GameFiles\ps2x_settings.ini, or in game: mod menu, LB / RB to the SETTINGS page)
--------
  Width / Height   window size (default 1920x1080; up to 3840x2160)
  Fullscreen=1     start in borderless fullscreen at the monitor's resolution (4K on a 4K screen)
  VSync            1 = on
  TargetFPS=60     60 fps; 30 = the original pacing; 120 / 144 / 165 / 240 for high refresh displays;
                   0 = the monitor's refresh rate. VSync=0 + a G-Sync / FreeSync display: no tearing
  KeepAspect=1     undistorted picture (4:3 with side bars)
  Widescreen=1     true 16:9 (default): wider 3D view (more of the arena at the sides); HUD, text and menu
                   panels keep their proportions, name tags stay over the cars; movies and loading
                   screens are shown 4:3 with side bars. 0 = original 4:3
  SplitWindows=1   two-player matches (Multiplayer) in two windows: each player sees a full-size picture
                   with the one-player HUD; player 2's window opens beside the main one when the match
                   starts (fullscreen on a second monitor if there is one) and closes after it.
                   0 = the original top / bottom split screen. The game has 2 controller ports, so
                   multiplayer is 2 players. Also in game: mod menu SETTINGS page, "Split-screen
                   windows" (applies from the next match).
  ShowFPS=1        FPS counter on at start (F1 toggles)
  InternalScale=0  render resolution: 0 = automatic from the window / screen size (1080p -> 3x,
                   1440p -> 4x, 4K -> 6x the PS2's 640x448); 1..6 = fixed (1 = original sharpness)

  TextureFiltering=16  mipmaps + 16x anisotropic filtering (0 = PS2 look, 1 = mipmaps only)
  Texture packs: put PNG / DDS files named <texture id>.png in GameFiles\Textures (any resolution).
                   DumpTextures=1 writes the game's textures with their ids to GameFiles\Textures\dump.
  [Audio] MasterVolume / EffectsVolume / CommentaryVolume / MovieVolume   0..100 (percent)
  [Saves] Folder   where saves are kept (default: Saved Games\WWE Crush Hour)

Saves are stored in %USERPROFILE%\Saved Games\WWE Crush Hour\mc0\ (backed up by OneDrive / cloud sync
like other games). Saves from an older version in GameFiles\mc0\ are copied there on the first start;
the old folder is left as it was. Saving writes a copy and swaps it in, so a crash mid-save keeps the
previous save.
