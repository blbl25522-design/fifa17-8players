# F17_8 — 8 local players for FIFA 17 (PC)

Play FIFA 17 on one PC with **up to 8 controllers**. Every controller gets its own player on the
pitch and its own HOME / AWAY choice. 4v4, 5v3, 7v1, all on the couch.

![8-player Side Select, 4v4](images/side_select_4v4.png)

![8 players in a match, one indicator per controller](images/match_8_players.png)

![7 v 1](images/side_select_7v1.png)

## Features
- 8 independent players in a match, each with their own player indicator.
- A Side Select panel for 8 (P1–P8, HOME left / AWAY right).
- Fixed colours: the indicator colour on the pitch matches the colour on the panel.
- Restart Match works, and the game doesn't drop the 8th player at kick-off.

Offline / local multiplayer only. It doesn't touch online modes, EA servers, DRM or the game files on disk.
Everything happens in memory, through a proxy `xinput1_4.dll` next to the game.

## Game version
- Made for the **latest official PC update of FIFA 17**: build 2017-06-09, changelist 3175939. Update
  your game to the latest version through Origin / EA app.
- If the game code is not the one it was made for (an older update, or another build), the mod
  doesn't patch anything. The log then says "game code not recognised", and the game runs with the
  normal 4 controllers.
- Community patches and Frosty mods (squads, faces, kits, gameplay files) change other files. A file
  review found no overlap with what this mod patches, but they were not tested together.

## Requirements
- **Your own copy of FIFA 17 for PC** (Origin / EA app), on the latest update (see above).
- Xbox controllers (Xbox One / Series / 360, wired or wireless). They are read through
  Windows.Gaming.Input.
  - Other pads work if a remapper presents them as **Xbox** controllers.
  - DualShock 4 emulation mode is **not** supported: it crashes at the language screen.
- Windows 10 or 11, 64-bit.

## Install
0. Download `F17_8_v8.7.1.zip` from [Releases](https://github.com/blbl25522-design/fifa17-8players/releases/latest) and unzip it anywhere.
1. Close FIFA 17.
2. Double-click `INSTALL.bat` and drag your FIFA 17 folder (the one with `FIFA17.exe`) into the window,
   then press Enter.

   Manual install: copy `xinput1_4.dll` and `F17_8.ini` next to `FIFA17.exe`.
3. **Connect all controllers before starting the game**, and keep them on during the session.
4. Start a Kick Off match.

## Using the Side Select panel
- Each player moves their own box: **Left** = HOME, **Right** = AWAY, the middle = not playing.
- **Select / View / Back button** (the small button left of the Xbox button, on any controller), or **Tab**
  on the keyboard: hides or shows the panel. Use it when the game opens its own message under the
  panel (for example the "achievements are disabled" Yes/No box), answer it, then press Select again to
  bring the panel back.
- The panel hides itself automatically when the game opens such a message, and comes back after you
  answer it.
- **A** continues, **B** goes back, as in the normal game.

## Uninstall
Run `UNINSTALL.bat`, or delete `xinput1_4.dll` and `F17_8.ini` from the game folder.

## Known limits
**P6 and P8 can't use the menus.** On the pitch all 8 play normally. But in the menus (team select,
settings, pause menu) P6 and P8 can't move the cursor or press buttons. P1–P5 and P7 can, so someone
else drives the menus for them.

Why: the game's menu system only takes input from a limited number of controllers. Opening it to more
controllers (the experimental `FE8=1` setting) made the 8th controller send phantom input, such as the
language screen spinning by itself, so it stays off.

**P8 can't pause with Start.** It's the same limit: pausing goes through that menu system. Any other
player can pause.

**Other limits:**
- A controller that is turned off and on during a session may not control its player until the game
  is restarted.
- `FE8=1` in `F17_8.ini` is experimental and causes phantom input. Keep it at `0`.

## Troubleshooting
The game folder gets `F17_8.log` on every start. If something breaks, close the game and attach that log
when you report it.

## Building from source
`source/` has the full C source. Build it with zig (clang):

    zig cc -target x86_64-windows-gnu -O2 -shared -o xinput1_4.dll f17_8.c pads.c f17_8.def -lole32 -lcfgmgr32 -ldxguid

## A request to other modders
Modern FIFA / EA SPORTS FC games still cap local play at 4 controllers. If you can make a newer FIFA or
FC support more than 4 local players, that would be amazing, and couch football deserves it. This source
is MIT, so take whatever helps. Offline only, please, and without touching anti-cheat or DRM.

## Credits and disclosure
- Built by the uploader together with **Claude (Anthropic, Claude Opus 5.5) in Claude Code**. The AI did
  the reverse engineering, code and builds. The human did all the testing with real controllers.
- No game code or assets are included. The patches are byte replacements of the game's own instructions,
  applied in memory and checked first, so a mismatch leaves the game untouched.
- License: MIT (see `LICENSE`). FIFA is a trademark of EA. This project is not affiliated with or endorsed
  by EA.
