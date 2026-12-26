# Recomp Achievements

[Recomp Achievements](https://github.com/elripalda/RecompAchievements) (RecompLauncher's achievements,
Beaten / Mastered and leaderboards). The library (`rl_achievements`, fetched by CMake at a pinned commit) talks to
RecompLauncher over a local pipe; started without the launcher every call returns at once.

## How the game reports

An **events** list: `host/achievements.cpp` fires named events from hooks in the game's code
(`port/tools/patch_achievements.py`), and the list on recomplauncher.com maps them to achievements. The list is
kept here as `port/achievements.json` and goes live in the developer hub (Achievements box), where the team checks
it; a changed list reaches players without a new release.

| Event | When |
| --- | --- |
| `win` | A human player wins a match (`Referee::Win(player)`, player < the human count at `0x3DA6C4`) |
| `win_<level>` | The same, with the level's name from `gLevelInitData` (`raw`, `smack_down`, `ironman`, `survivor_series`, `cage_match`, `lumberjack`, `running_gauntlet`, `hardcore_arena`, `battle_royal`, `royal_rumble`, `hell_inthe_cell`, `kotr`, `art_test` = Bottom Line, `ladder`) |
| `win_mode_<type>` | The same, with the match's type: `gLevelInitData + 0x2E4` is a number of the game's `gLevelTypeLookupTable` (0x3F9AF0), -1 for an arena's own match. `default` (RAW, SmackDown, Iron Man, Survivor Series, Bottom Line), `deathmatch` (Free for All; 0), `hellinthecell` 1, `elimination` 2, `capture` 3, `rotation` 4, `ladder` 5, `collect` 6, `getandhold` 7, `livesdeathmatch` 8, `crowns` 9, `cagematch` 10, `tagteam` 11, `boss` 12, and `demolition` when the flag at + 0x2EC is set (Demolition Derby) |
| `season_win` | A win while `s_SeasonMode` is set |
| `win_2p` | A win with two human players |
| `season_event` / `season_done` | `Season::CompleteThisEvent`; `season_done` when that event is the last one (progress reaches the event count). Not `Season::SeasonDone`: the season menu only asks it |

Also: `rl_ach_save_loaded()` on `WWFOptions::Load` / `InitialLoad`; `rl_ach_casual("cheats")` once the game's cheat
flags (`Player::muCheatFlags`, also set by the mod menu's cheats) or Unlock Everything are on; a "now playing" line
(`Match: RAW`, `Season match: ...`, `In the menus`).

The game prints `[ach] ...` lines to its log for every win (with the winner, level and type) and event.

## Testing without the launcher

`RL_ACH_TEST=port/achievements.json` (Test Mode) writes every event with its achievement to
`rl_achievements_test.log`, and marks an event the list doesn't know. Hidden test runs can't win a match, so
`PS2X_ACH_ANY_WINNER=1` lets a computer winner fire the win events too (tests only).
