# How the mod works

This is a short overview for people (or AIs) who want to build on the mod.

## Pieces

- **Loader** (`src/loader/dinput8.cpp`, build 119/120): a small `dinput8.dll` that the launcher puts into the game folder. The game loads `dinput8.dll` by name, and Windows looks in the game's folder first, so it gets ours. It passes every DirectInput call on to the real `dinput8.dll` from the Windows folder. Only when the environment variable `ARCANA_PLUSR_DIR` is set (the launcher sets it for the game it starts) does it load `arcana_rollback.dll` from that folder; started from Steam, the game stays the plain game. F1 (or Back + Start) on the mod's main menu switches to the normal game (the Shift skip was removed in build 135). Build 139: on Linux a fresh launch note in the game folder does the job of `ARCANA_PLUSR_DIR` (see the Linux launcher below). No game file is changed. (Up to build 118 the launcher injected the DLL with CreateRemoteThread; Windows Defender took that for malware.)
- **Launcher** (`src/launcher/`, build 120): `Arcana Blood +R.exe`, a small Dear ImGui / Direct3D 9 window in the menus' style. `update.inc` asks the GitHub releases API for a newer version; Update downloads the release's `-files.tar` (plain ustar, read by our own code), checks its SHA-256 against GitHub's asset digest, copies the old files to `update-backup\`, writes the new ones (rollback.ini stays), and restarts the new launcher. `game.inc` finds the game through Steam's `libraryfolders.vdf` and `appmanifest_989550.acf`, makes sure our current `dinput8.dll` is in its folder (comparing the bytes; our DLL is known by its file details), and starts `Million Arthur.exe` with `SteamAppId`, `SteamGameId` and `ARCANA_PLUSR_DIR` set. `--play` does the same without a window.
- **Linux launcher** (build 141-145): the same launcher for Linux, as one AppImage. The screens (`ui.inc`), the updater (`update.inc`) and the game-folder logic (`game.inc`) are shared and take UTF-8 paths; `plat_win.inc` holds everything only Windows has, `plat_linux.inc` the Linux side, and `launcher.cpp` / `launcher_linux.cpp` are the two windows (Win32 + Direct3D 9, SDL2 + OpenGL 2). On Linux the game has to start through Steam (Proton), so the launcher can't hand it `ARCANA_PLUSR_DIR`. Instead, Play:
  1. needs Steam running (a Start Steam button otherwise; `steam.pid` tells whether it runs, normal or Flatpak Steam);
  2. puts `dinput8.dll` into the game folder, as on Windows;
  3. saves `"dinput8"="native,builtin"` under `[Software\\Wine\\AppDefaults\\Million Arthur.exe\\DllOverrides]` in the game's Proton registry (`steamapps/compatdata/989550/pfx/user.reg`), once, while the game and its wineserver are closed (old file kept as `user.reg.before-plusr`), so Proton loads our `dinput8.dll` instead of its own;
  4. writes a launch note, `plusr_launch.txt`, into the game folder (first line: the mod folder as Proton sees it, `Z:\home\...\.local\share\ArcanaPlusR\`) and opens `steam://rungameid/989550`.

  The loader loads the mod when it finds a note younger than 2 minutes and always deletes it, so the next start from Steam is the plain game again. The AppImage carries the mod's files in `usr/bin/mod/` and copies them into `~/.local/share/ArcanaPlusR/` at every start (rollback.ini only once). Its update is the release's `-x86_64.AppImage` asset: downloaded, SHA-256 checked, written next to the running AppImage (`$APPIMAGE`) and renamed over it, then the new one starts. `tools/build-appimage.sh` builds it in an Ubuntu 22.04 container so it runs on older Linux versions too.
- **Installer** (`installer/installer.nsi`): puts the launcher and the mod into `%LOCALAPPDATA%\Arcana Blood +R` (no admin rights, so the launcher can update it), shortcuts to the launcher, takes over rollback.ini from build 119's `<game>\ArcanaPlusR\` and removes that folder. The uninstaller also removes `dinput8.dll` from the game folder (the launcher stores where in HKCU\Software\ArcanaBloodPlusR\GameDir).
- **Mod DLL** (`src/mod/`): runs inside the game.
  - `updcheck.inc`: asks GitHub's release list for a newer version (the main menu shows it, a click opens the download page; nothing is downloaded).
  - `mod.cpp`: start-up (waits until Steam's DRM layer has unpacked the game code), hooks on the game's frame loop and input, saving and restoring the game state (rollback), sync and rollback tests, hotkeys.
  - `addr.h`: the game addresses the mod uses, and the original bytes it expects at each patch site, so it refuses to run on a different game version.
  - `net_session.inc`: online sessions (connect, input exchange, rollback timing, clock sync).
  - `transport.cpp` / `transport.h`: the network layer (loopback stand-in, home network UDP, Steam).
  - `lobby.inc`: the match setup protocol between the two players (lobby, ready, picks, start, rematch).
  - `boot.inc`: starts the fight from the overlay's settings and brings both players back to the overlay afterwards.
  - `overlay.inc`: draws our UI on the game's Direct3D 9 device (Dear ImGui), input capture, and the hooks that tie our screens (menu.inc, roomui.inc, setupui.inc, settingsui.inc, helpui.inc, postui.inc, dcui.inc, hudui.inc) to the game.
  - `canvas.inc`: the 1920x1080 design canvas our menus are laid out on, scaled to the game's resolution.
  - `menu.inc`: our main menu, which the game boots into (the game's own title screen is held while it is up), and its house style.
  - `roomui.inc`: rooms (Steam lobbies): room search, create room, the room screen.
  - `setupui.inc`: My setup (character, colour, Support Knight presets, stage).
  - `settingsui.inc`, `gamecfg.inc`: Settings; `gamecfg.inc` reads and writes the game's own options and button layouts.
  - `helpui.inc`: Help. `logpack.inc`: Pack logs (one zip with private details hidden).
  - `gameart.inc`: reads the game's menu pictures from the player's install (nothing is shipped). `sound.inc`: our menu music and sounds through the game's sound engine.
  - `version.h`: the version number, build number and links.
  - `ui_theme.h`: base Dear ImGui style (text fields); the look itself is in menu.inc.
  - `util.cpp` / `util.h`: logging, ini reading, small helpers.
  - `memlist_builtin.h`: the memory list (see below), built into the mod.
  - `perf.inc`, `heapdiag.inc`, `crashdiag.inc`, `vmfree.inc`: timing, heap and crash reports for the log.
  - `desynclog.inc` (build 121): per-frame random-number check, rollback history, memory snapshot at a desync, ping log.
- **Dear ImGui** (`third_party/imgui`): the UI library, version 1.82, MIT licence.

## Frame loop and rollback

The mod hooks the game's update once per frame. Before each update it saves the memory that holds the fight (only the pages that changed since the last save). When the other player's input arrives late and differs from the guess, the mod restores an older frame and replays the frames up to now with the right inputs, all within one displayed frame.

## What is in the saved state

The mod saves the player structs, the game's fight data and its object pools from the first frame of each fight. On top of that a memory watch marks the rest of the game's writable memory read-only at fight start, and any page the fight logic writes for the first time joins the saved state on the spot. Pages that showed up in earlier test fights (all characters and stages) are listed in `memlist_builtin.h` and are in the state from the start. `rollback_memlist.txt` next to the DLL collects anything new a fight finds.

Lessons from testing:
- Small object pools (under 64 KB) are not covered by the memory watch and must be listed in `addr.h` (`POOL_PTRS`). A missing one crashes a rollback only when that kind of object is used (for example one assist's super cut-in).
- Heap blocks between 8 and 32 MB are watched page by page, so only the written pages are saved.
- Some stages have timers that start ticking before the fight, a different number of times on each PC. Online, the mod resets them at fight start so both PCs start alike.

## Checks

- Online, both PCs exchange a fingerprint of the fight state every few frames; a mismatch is logged as a desync.
- Since build 121 they also compare the random-number state of every fight frame (`desynclog.inc`). At the first frame that differs, both write the random-number callers, inputs and rollback history around it, and then compare a snapshot of the whole fight state at one agreed frame (differing parts in `desync_*.bin`, compared with `tools/desync-compare.py`).
- In the test modes the mod also rewinds and replays the last frames with the final inputs and compares the result (`verify_every`). Each check replays only as many frames as fit in `verify_budget_ms`, so the test does not slow down a slower PC.

## Online sessions

Online play goes through Steam (the game's own Steam networking interface, on a channel of our own). Each frame both PCs send their inputs for the coming frames, plus how far ahead their clock is. The PC that runs ahead stalls one frame now and then, so neither side has to roll back much further than the other.

## Our menus

At start-up the game normally shows logos, an intro and its title menu. The mod holds the game's title screen and draws its own main menu over it instead, with the game's pictures, music and menu sounds. Settings writes the game's own option and button-layout data and saves it through the game's save routine when you leave the screen, so the game's options menu shows the same values.

## Match setup

Build 112+: a room table starts the match (roommatch.inc) and walks this lobby handshake by itself with each player's My setup. The handshake covers: connect, lobby and ready, controls, character, colour, assist and stage picks, and rematch. Each side sends its full lobby state until the other confirms it. When both are ready, player 1 sends the final settings with a checksum and player 2 confirms them. The game's own menus and online lobbies are not used.

## Booting into the fight

When the match setup is final, the mod takes the game from its main menu to the screen change that would normally open character select. At that point it writes both players' character, colour, assists and stage into the game's own match settings and sends the game to the loading screen instead, so the fight starts right away. During the fight the game's own "Request rematch?" box is answered for both players, and when the result is in the mod ends the fight screen and sends the game back to its main menu. There the overlay opens again with Rematch and Back to lobby. Online, only the loading screen and the fight are kept in step between the two PCs; everything before and after is handled by the overlay.

## Settings

`config/rollback.ini` is the short file players get (update check). Every other setting, with its default, is listed in `docs/dev-settings.md`; the mod reads `rollback.ini` from its own folder. The test keys (F4-F11: sync tests, profiling, loopback connect) only work with `[dev] tools=1`.

## Logs

The mod writes `rollback_log.txt` next to itself and keeps the logs of the 4 runs before it (`rollback_log_previous.txt`, `_previous2.txt` .. `_previous4.txt`). A crash writes the crash point, the registers and the call chain to the log, and (build 121) a crash the game does not handle also writes `crash_<date>_<time>.txt` with the last 300 log lines.
