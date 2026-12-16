# Problem reports and suggestions

Players can write to us from the game: **F3**, or mod menu > SETTINGS > "Report a problem / suggest an idea". The
reports arrive on the owner's private "Kaiko's Ports" dashboard, port id `wwe-crush-hour` (not a secret). The server
and its protocol belong to the SvR 2011 project (`port/docs/KAIKOS_PORTS.md` there).

Code: `ps2xRuntime/src/lib/host/reports.cpp` (window, requests, session log); hooks in `win32_host.cpp` (F3, the
game picture, log flush) and `mod_menu.cpp` (the settings row).

- The window runs on its own thread, so it also works while the game hangs. Closing it keeps what was written.
- Nothing is sent before Send. A problem report has the player's texts and pictures and, when the box is ticked, a zip:
  `system.txt` (version, Windows, graphics card, memory, settings file, mods that are on), `game.log`, `game.prev.log`
  and `crash.txt`. The user folder, user name and PC name are replaced; pictures are written anew as JPEG, without their
  hidden data. An idea has its texts only.
- Release builds have no console: the output goes to `<save folder>\logs\game.log`; the run before is `game.prev.log`.
- For "The game crashed" the signature is the last crash's code and first three stack entries, the hex digits written as
  letters (g = 0 .. v = 15) because the server takes numbers out. `crash.txt` resolves with `port/tools/crashsym.py` and the `.map` of that very build: keep it with each release.
- Receipts (id + secret) are in `<save folder>\reports\receipts.txt`. Without them a player can't see the answer.

## Testing

`PS2X_REPORT_BASE=http://127.0.0.1:<port>/svr` sends to a server on this PC. Any other address is refused, and hidden
test runs (`PS2X_BACKGROUND`) refuse to send at all without it. Never test against the live server.

Change `kVersion` in `reports.cpp` with every release.
