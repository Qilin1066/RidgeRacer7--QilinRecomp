# Adopting the launcher in another project

This folder, `tools/player-kit/launcher/`, is the players' launcher (`Play <Title>`) for Windows, Linux and macOS, with "Play on iPad" from the Mac. It names no game. Everything about the game is in the download's `kit/game.txt`, and what the game's data is, the project's recompiler says (`qilin identify`). So the folder is copied **unchanged** into each project. There is no shared repository: Toy Commander's copy (ToyCommander--QilinRecomp) is the master, and the other projects copy it again when it moves on. Since launcher 16 every project carries the same folder, byte for byte (the copies had drifted apart: see "Launcher 16" at the end). What one game needs and another doesn't is a `game.txt` key, off by default, never a change to a copy.

## Keeping copies in step

- **Copy the whole folder verbatim**, `tools/player-kit/launcher/` and everything in it, to the same path in the project. Don't edit a copy. A fix belongs in the master, and is then copied out again.
- **`LAUNCHER_VERSION`** holds one number. It goes up by one with every change to this folder (code, tests, CMake or this file). A project knows how far behind it is by comparing its copy's number with the master's. The number is in every `build.log` ("launcher N") and is defined as `QILIN_LAUNCHER_VERSION` for the code.
- A change that needs something new from projects (a new `game.txt` key with no default, a change to the identify contract) must say so here, under "Changes that need the projects".

## The identify contract

Every project's recompiler implements it. The launcher runs `game.txt`'s `identify` command (by default `{qilin} identify {input} --json --build {game:build}`) in `work/`. The tool prints **one JSON object** on standard output, and nothing else:

```json
{"ok": true, "title": "Toy Commander (USA)", "id": "MK-57020", "version": "1.022", "message": "This is Toy Commander (USA), MK-57020 version 1.022: the right disc."}
```

| Exit | `ok` | Meaning | `message` |
|---|---|---|---|
| 0 | `true` | the supported build | what it is, plainly ("This is …: the right disc.") |
| 3 | `false` | readable, but not the supported build (another game, another region or revision, an unknown version) | names what it is and what's needed ("This is Toy Racer (Europe). This download is for Toy Commander (USA), MK-57020 version 1.022.") |
| 2 | `false` | can't be read at all (missing, damaged, not the kind of data) | why, plainly |

- `title`, `id` and `version` describe **what the input is** (as far as it is known, else `""`), not what is wanted. `id` is the product number, disc ID, title ID or ROM set's name; `version` the revision.
- The message is a sentence for a player: no paths into the kit, no stack traces. It is shown as it is, so end it with a full stop.
- Anything else is a broken tool, and the launcher says so: no JSON, `ok` missing, or `ok` and the exit code disagreeing (`true` with 3, `false` with 0), or another exit code. Diagnostics may go to standard error (kept in `work/logs/identify-errors.txt`; the launcher quotes a line from its end for a broken tool).
- It must be quick (it runs at every start and every time a disc or folder is chosen) and must never write anything.
- With `dolphin_images`, identify is also given the chosen **disc image** itself, before Dolphin unpacks it (`refused_image` in `input.hpp`). Reading the image's plain disc header (ID, revision; no decryption) where the format allows (ISO, WBFS, CISO, RVZ, WIA; not GCZ), it answers 0 for the game's ID and revision ("…, a .wbfs image: Dolphin unpacks it first."), 3 for another game, region or revision, naming the ID, region, revision and format found and what is supported, and 2 when it can't read the header. Only an exit 3 from every game of the download stops the launcher (at once, without Dolphin); otherwise the image is unpacked and the folder identified as always. A recompiler that reads only folders answers 2 for an image and nothing changes.
- Toy Commander's is `recomp/src/identify.cpp`, called from `recomp/src/main.cpp`: the disc's bootstrap names the boot file, whose SHA-256 names the build; `--build <title>` says which known build this download wants (both games share one `qilin`). Its tests are `test_identify` in `recomp/tests/tests.cpp`. Elsewhere identify may check a DOL's SHA-256 with the disc ID and revision, an XBE's title ID and timestamp, or each ROM's SHA-1.

## `kit/game.txt`

`name=value` lines (spaces around `=` are fine; a line starting with `#` is a comment, while a `#` after a value is part of it; a later line wins). UTF-8, LF or CRLF. Every key absent takes the default, and the defaults are exactly the first downloads' (Toy Commander's): so an old `game.txt` keeps working.

### The game

| Key | Default | What |
|---|---|---|
| `game` | (required) | short name: the data folder (per-user `qilin/<game>`, or `data/<game>` beside the launcher on Windows with `data_folder = beside`), the release tags. A plain name. |
| `title` | (required) | "Toy Commander": the window, `Play <title>`, the shortcut. |
| `exe` | (required) | the game's program in `work/` (`ToyCommander.exe`; no `.exe` on Linux and macOS). |
| `build` | (required) | the supported build's name, "Toy Commander (USA)". |
| `product`, `disc_version` | empty | its ID and version, shown as "build, product version disc_version" when asking for the data. |
| `boot` | empty | what the recompiler reads, for the progress line ("Recompiling 1GUTH.BIN into C++"); empty: "Recompiling into C++". |
| `package` | empty | the download's folder inside the zip and tarball (`ToyCommander--QilinRecomp`). |
| `release` | — | not read by the launcher; the README's words. |
| `data_folder` | `user` | `user`: the data folder is the per-user `qilin/<game>` (`%LOCALAPPDATA%\qilin\<game>` on Windows), where the runtimes keep their saves by default. `beside` (Windows only; ignored elsewhere): `data/<game>` beside the launcher, passed to the game as `QILIN_SAVE_DIR`, so a download folder carries its saves with it. The runtime must honour `QILIN_SAVE_DIR` (`QILIN_SAVE_DIR` set by the player wins either way). Switching to `beside` starts fresh once: the AppData files are left where they were. |

### The data

| Key | Default | What |
|---|---|---|
| `input` | `file` | `file` (a disc image), `either` (a file with one of `input_extensions`, or a folder: the window offers both choosers) or `folder` (an extracted Xbox disc with `default.xbe`, a Wii `sys/` + `files/` folder, a MAME ROM folder, a PS3 `PS3_GAME` folder with its decrypted `EBOOT.elf` and the fonts beside it). A folder is chosen with the system's folder dialog or dropped onto the window. |
| `input_extensions` | `cue;gdi;chd` | a file's extensions (`;`, `,` or spaces between them, the dot optional, any case): the file dialog's filter, and what the launcher accepts. Present but empty: any file. Ignored for a folder. |
| `input_noun` | `disc` (a file), `game folder` (a folder) | the player's word for it, everywhere in the window: "Choose your ROM set", "Building the game from your ROM set". |
| `input_hint` | for the default extensions, "Choose your disc's .cue file (with its .bin tracks beside it), its .gdi or its .chd."; else "Choose your <noun>'s .iso or .gcm file." or "Choose the folder that holds your <noun>." | one plain sentence for the chooser, shown under the request and after a wrong choice: "Choose the folder you extracted the disc into, the one holding default.xbe." |
| `input_inside` | (none) | with `input = folder` or `either`: paths the game folder holds (`;` between them, relative, never `..`), such as `sys/main.dol` for a Wii disc's folder. A choice **inside** the game folder, one of these paths or a folder on the way to one (the disc's `sys` folder, its `sys/main.dol`; any case), is taken for the folder that holds it, which is then checked with identify and remembered as if it had been chosen (`input_folder_for` in `input.hpp`, applied by `prepare_input`). Without it such a choice is refused ("That's a file, not a folder."), as before; with it, a file elsewhere is still refused. identify is unchanged: it is given the folder. (Punch-Out!!'s download refused the `sys` folder and `main.dol` its game takes.) |
| `build_time` | "a few minutes, up to 15 on a slower computer" | how long the first build takes, in the README's words, shown while it builds ("This happens once (and after an update): <build_time>."): "about 10 minutes on a fast 8-core PC, half an hour or more on a slower one" |
| `dolphin_images` | (none) | with `input = folder` only: disc images (`wbfs;iso;rvz;wia;gcz;ciso`) the player may choose or drop instead of the folder. The launcher has DolphinTool unpack one (`DolphinTool extract -i <image> -o <out> -p DATA -q`) into the data folder's `discs/<disc ID>-<key>`, `<key>` from the image's contents (or, that drive too full, a `QilinRecomp discs` folder beside the image), after checking there is room for it (the image's size, twice that for RVZ, WIA and GCZ, plus 256 MB). It checks every file against the disc's `sys/fst.bin` (DolphinTool exits 0 after a failed write, so a full drive leaves empty files and a "successful" unpacking), tries once more if it is incomplete, and says so if the drive filled up; and uses that folder as the input from then on; the same image chosen again is not unpacked again, and the same file changed (or its folder damaged) is unpacked again in place of the earlier folder. DolphinTool is, in this order: the one the player named (`$QILIN_DOLPHIN_TOOL`; dropping or choosing `Dolphin.exe`, `DolphinTool.exe`, their folder or `Dolphin.app` once; RecompLauncher's Dolphin row, `--dolphin=<path>`; remembered in `dolphin-tool.txt`); **Dolphin's own release, fetched once** (`dolphin_fetch.cpp`: Windows and macOS; `kDolphinVersion` 2609 from `dl.dolphin-emu.org`, its size and SHA-256 pinned and checked before use; Windows' `.7z` read by the LZMA SDK's 7z decoder, which `launcher.cmake` fetches pinned, keeping only `DolphinTool.exe` and `COPYING`; macOS's `.dmg` mounted read-only and hidden, `Dolphin.app` copied out; into `<LOCALAPPDATA>/qilin/tools/dolphin-2609`, shared by every game, with a `SOURCE.txt` naming the release, its licence and source; `$QILIN_DOLPHIN_ARCHIVE` a copy of the download to use, `$QILIN_DOLPHIN_FETCH=0` never downloads); then a Dolphin installed here (PATH, where it installs, a `dolphin*` folder one level inside Downloads, the Desktop, Documents, Program Files, `C:\` or winget's packages, Flatpak). Linux has no Dolphin release to fetch. The player is told, not asked: the progress line and `discs/unpack.log` say "Reading the disc with Dolphin's disc tool (downloaded once from dolphin-emu.org, GPL)". The launcher itself carries no disc reader and no console key, and nothing of Dolphin is in the repository or its downloads (`disc_image.hpp`). |
| `native_images` | (none) | with `dolphin_images`: those of them (`rvz;wia`) the kit's own recompiler reads, `{qilin} extract <image> --out <folder>` (the folder in Dolphin's layout, `sys` and `files`; checked against its `fst.bin` like DolphinTool's), into `discs/<disc ID>-<key>`. Exit 4 means it can't read that image itself (a Wii disc's encrypted partitions): it goes to DolphinTool as above. Any other failure is said. |
| `extract_disc_images` | `0` | with `input = either` only: `1` makes a file the player chooses a disc image that the kit's own recompiler unpacks, `{qilin} extract <image> --out <folder>` (exit 0 and a non-empty folder when it worked; its output in `discs/extract.log` and `discs/extract-errors.log`), into the data folder's `discs/<key>` (`<key>` from the image's contents, the game and the kit's recompiler; or, that drive too full, a `QilinRecomp discs` folder beside the image). That folder is then the input, checked with `identify` like a folder chosen by hand; the same image chosen again is not unpacked again. (Road Rage's Xbox ISO and XISO images.) |
| `identify` | `{qilin} identify {input} --json --build {game:build}` | the identify contract's command (above). |

The chosen file or folder is remembered in the data folder (`launcher-disc.txt`), whatever it is.

### Recompiling, building, starting

| Key | Default | What |
|---|---|---|
| `step.1` … `step.9` | `step.1 = {qilin} lift {input} --out {gen} --files 64` | the recompiler's commands, run in order in `work/` before compiling; each must exit 0. Numbered from 1 with no gaps (a gap, or `step.10`, is an error at start-up). |
| `compile_memory_mb` | `1200` | what one compiler needs at its peak: no more compilers run at once than free memory allows (3000 or 8000 elsewhere). |
| `build_space_mb` | `2048` | free space a build needs on the drive holding `work/`. |
| `cache_mb` | `2048` | the object cache (`build-cache` in the data folder) is trimmed to its newest this much after a build. |
| `run_args` | `{input}` | the game's arguments (`--data {input} --fullscreen`; empty: none). The game starts in the download's folder, its output in `work/run.log` and `work/run-errors.log`. |
| `old_files` | (none) | what this project's downloads before the launcher left in the download folder, `;`-separated, relative to it (`Play Ghoulies.bat; work/kit.ninja`). Removed at every start. Only plain relative paths inside the folder count; `..` and absolute paths are ignored. |
| `old_input_file` | (none) | where an older download remembered the player's data (`work/disc-folder.txt`): its first line is taken over if the launcher remembers nothing yet, then the file is removed. |
| `compiler` | `toolchain/bin/x86_64-w64-mingw32-clang++.exe` | the compiler: a path in the kit, or absolute (`/usr/bin/clang++` on macOS). |
| `compiler_args` | empty | put before every compiler argument (zig's `c++`). |
| `runner_lib` | (none) | `lib/<name>.a`: an archive of this game's own in the kit's `lib/`, linked after the lifted code and before `build-flags.txt`'s `libs` (several games sharing one runtime, each with its own runner). It is part of the game's identity, the object cache keeps its objects apart from other games', and the lift must write the game's `game` as the first line of `work/gen/lift-game.txt`, or the build stops ("The recompiler didn't complete a lift"). |
| `prepare_shaders` | `0` | `1`: after a build the new game is started once as `<exe> --prepare-shaders <empty folder> <run_args>` to fill its shader cache, and must exit 0 when done. It is best effort: stopped after 18 seconds, its scratch folder (`work/shader-prep-*`, made for it and removed after) never one an earlier run left, its output in build.log, and the build is playable whatever it does. The window says whether it finished. |
| `crash_report` | `0` | `1`: when the game stops with an error, "Save crash report" packs `work/crash-reports/crash-<YYYYMMDD-HHMMSS>.tar.gz` (local time) (the system's `tar`): `report.txt` (the game, its build, the kit's version, the system, the game program's SHA-256, how it stopped), the last MiB of `run.log`, `run-errors.log` and `build.log`, and the newest capture in `crash_captures`. The player chooses whether to send it (a capture shows game frames; logs can name local paths). |
| `crash_captures` | (none) | the folder, inside the game's data folder (a plain relative path), where the game keeps its captures (F9): the newest `<YYYYMMDD-HHMMSS>.tar`, or such a folder's `trace.txt` and images where the game stopped before packing it, goes into the crash report. Without it, the report has no capture. |

**What is compiled:** every `.cpp` under `work/gen`, subfolders too. Each object goes to the same relative path under `work/obj` (`gen/dsp/mixer.cpp` → `obj/dsp/mixer.o`), so names can't collide. Every `.h` and `.hpp` under `gen` is part of every object's cache key. The objects are linked in sorted order, then `build-flags.txt`'s `libs`.

**Commands** (`identify`, `step.N`, and `run_args` after the program) are split into arguments by the launcher itself, never by a shell. Spaces and tabs separate arguments. `"…"` or `'…'` keeps spaces (and the other kind of quote), and quoted and plain text side by side make one argument (`--out="{gen}/sub dir"`). There are no escapes, so Windows backslashes stay as they are. Then the placeholders are replaced within each argument, so a path with spaces or Unicode stays one argument:

| Placeholder | Becomes |
|---|---|
| `{qilin}` | the kit's `qilin` (`qilin.exe` on Windows) |
| `{tool:NAME}` | the kit's `NAME` plus the system's executable suffix (`{tool:qilin-dsp}`). Quote it if NAME has a space: `"{tool:my tool}"`. |
| `{kit}` | the kit folder |
| `{input}` | the player's file or folder |
| `{gen}` | `work/gen` |
| `{work}` | `work/` |
| `{game:KEY}` | game.txt's own `KEY` (`{game:build}`) |
| `{{`, `}}` | a brace |

The program is the first argument. A relative program is taken from the kit folder. An unknown placeholder, an unclosed quote or brace, a bad number or a bad `input` stops the launcher at start-up with a plain message, not halfway through a build. The kit's programs that the steps name (`{tool:NAME}`, or a program in the kit) are part of the build's identity, so a new one means a new build.

Examples:

```
# GameCube: the DOL from the disc, lifted with a plan, then the DSP's code.
input = file
input_extensions = iso;gcm;ciso
input_hint = Choose your disc's .iso, .gcm or .ciso file.
step.1 = {tool:qilin-disc} dol {input} main.dol
step.2 = {qilin} lift main.dol --plan {kit}/plan.tsv --files 32 --out {gen}
step.3 = {tool:qilin-dsp} lift {input} --out {gen}/dsp
compile_memory_mb = 3000

# An arcade game: a ROM folder, two CPUs.
input = folder
input_noun = ROM set
input_hint = Choose the folder holding your ROM set's files.
step.1 = {qilin} lift {input} --out {gen}
step.2 = {qilin} lift {input} --cpu sound --out {gen}/sound
run_args = --roms {input}
```

### "Play on iPad"

| Key | Default | What |
|---|---|---|
| `ios` | `1` | `0`: no "Play on iPad" for this game, though the app carries an iOS kit (a download whose iOS kit is for some of its games only). |
| `ios_settings` | empty | more build settings for the iOS app's `xcodebuild`, `NAME=value` each, split and filled in as a command (`QILIN_GAME={game:game} "QILIN_DISPLAY_NAME={game:title}"`): a download with several games names each one's app here, as the iOS kit's Xcode project is one for all of them. |

### Updates

| Key | Default | What |
|---|---|---|
| `repo` | empty (no updates: the Update button says so) | `owner/name` on GitHub, where releases are published. |
| `release_tag_prefix` | `<game>-v` | the game's release tags before X.Y.Z (`toycommander-v0.16.0`). |
| `release_asset_prefix` | `<package>-` | the downloads' names before `X.Y.Z-<system>`. |

The `<system>` part is fixed by the launcher (`platform_*.cpp`'s `release_asset_suffix`): `windows-x64.zip`, `linux-x86_64.tar.gz`, `linux-arm64.tar.gz`, `macos.dmg`. Drafts and pre-releases are skipped. The zip and tarball hold one folder, `package`, with `Play <title>` and `kit/game.txt` inside, whose `game` must match. The dmg holds `<title>.app`.

## Several games in one download

One download may carry several games that share a runtime (Wii Sports, Wii Play and Wii Sports Resort): the recompiler, the compiler and the runtime's libraries once, and each game built only when the player has its disc. A download of one game is unchanged: `kit/game.txt` alone, no list, everything as above.

**`kit/game.txt`** then names the download and holds what the games share:

| Key | What |
|---|---|
| `library_scan` | `0` | `1`: the list has "Scan a folder for discs": the player chooses a folder and the recompiler lists the discs in it, `{qilin} library <folder> --json`, which prints `{"message": "...", "discs": [{"game": "<game>", "path": "<absolute path>"}, ...]}` and exits 0 (else its `message` says why). Each game not set up shows the disc found for it ("Use the disc found"), which is then checked and set up as if chosen. The folder is remembered (`launcher-library-folder.txt` in the shared data folder) as the next scan's start. |
| `games` | the games, in the order the window lists them: plain names, `;` (or `,` or spaces) between them (`wiisports; wiiplay; wiisportsresort`). Its presence is what makes a download one of several games. |
| `game` | the download's name: the release tags (`release_tag_prefix`'s default, `<game>-v`) and the update's check that a download is this one. Not a game's data folder. |
| `title` | the download's name for the player: `Play <title>`, the window, the macOS app `<title>.app`, the update's messages ("Wii Sports & Wii Play"). |
| any other key | the games' shared value (`package`, `repo`, `input`, `input_hint`, `identify`, `compiler`, `compile_memory_mb`, ...), which a game's own file may change. |

**`kit/games/<name>.txt`**, one for each name in `games`, the same `name=value` lines: each key it has goes over game.txt's. It must say `title`, `exe` and `build` (a game's `title` is never game.txt's); its `game` is `<name>` unless it says otherwise (the data folder, `qilin/<game>`). Its steps are its own if it has any (`step.1`...; game.txt's otherwise), so each game may lift with its own plan:

```
# kit/game.txt
game = wiisports-wiiplay
title = Wii Sports & Wii Play
games = wiisports; wiiplay; wiisportsresort
package = WiiSports-WiiPlay--QilinRecomp
repo = Qilin1066/WiiSports-WiiPlay--QilinRecomp
input = folder
identify = {qilin} identify {input} --json --build {game:build}

# kit/games/wiiplay.txt
title = Wii Play
exe = wiiplay.exe
build = Wii Play (USA)
product = RHAE01
step.1 = {qilin} lift {input}/sys/main.dol -o {gen} --plan {kit}/plans/RHAE01.tsv --files 32
ios_settings = QILIN_GAME=wiiplay "QILIN_DISPLAY_NAME=Wii Play" PRODUCT_NAME=wiiplay
```

What changes for a game of several:

- **Its own folders.** Its data folder is the per-user `qilin/<game>` (with `data_folder = beside`, on Windows, `data/<game>` beside the launcher): its remembered disc, its object cache, `file-hashes.txt`, `input-hashes.txt`, the game's saves. With `QILIN_SAVE_DIR`, `<that folder>/<game>`. Its build is `work/<game>/` (macOS: the data folder's `work/`, as before), so `{gen}` is `work/<game>/gen`. With `data_folder = beside` the launcher passes each game's resolved data folder to it as `QILIN_SAVE_DIR`, so the runtime and launcher agree even for several games or a relative override.
- **`build-flags.txt` is the kit's, for every game**, with `$game` for the game's name: `libs = $kit/lib/lib$game.a $kit/lib/libwii_kit.a ...` links the runtime the games share and the game's own small part. (`$game` works in a download of one game too.) The game's identity takes in its own `games/<name>.txt` as well, so a change to one game's definition rebuilds that game alone.
- **The window** lists every game with its state (not set up, waiting, building, ready, failed) and its buttons: choose its disc, Play, choose another, build again, a shortcut, "Play on iPad" (macOS), Remove. A game played from the list brings the list back when it ends; one started by its own shortcut (`--game`) closes the launcher, as a download of one game does. Remove deletes `work/<game>`, its object cache and its remembered disc; its saves and settings stay. One build runs at a time; others wait their turn. At start-up only the games with a remembered disc are checked and, if the kit changed (an update), built again; the rest stay "not set up".
- **Identification routes the disc.** A disc dropped onto the window is checked with each game's `identify` in turn, and sets up the first game whose identify says it is its build. If none does, the player is told what it is (the `title`, `id` and `version` identify gave) and which game it would have to be: the one whose `build` (or `title`) has the same name before its region in brackets ("Wii Sports (Europe)" for "Wii Sports (USA)"), else all of them. A disc chosen with one game's button is checked for that game first; if it is another game's, that game is set up, and if it is none, that game's identify's message is shown. So identify's message for a wrong disc should name what it is.
- **Shortcuts are per game**: "Wii Play" on the desktop (Windows) or in the applications menu (Linux, `qilinrecomp-<game>.desktop`), starting the launcher with `--game <game>`, which starts that game straight away when it is ready and otherwise shows the list with that game first in line.
- **"Play on iPad" is per game**: the iOS kit (`Contents/Resources/ios-kit`) is one for all games. Its `build-flags.txt` may say `kit_lib` (the runtime the games share; `$game` is the game's name there) and `game_lib` (an archive of the game's own, merged into the lifted code's archive: `lib/lib$game_ios.a`). Each game's `ios_settings` names its app (`PRODUCT_NAME`, the display name); its bundle identifier, team and install are its own, in its data folder.
- **Updates** are the download's: one release, one asset per system, `game` and `title` as game.txt's. After an update the games already set up are built again (each in turn); the others are not.
- **`files.txt`** names `kit/games/*.txt` like any other file of the release.

## What a project provides, step by step

1. **The launcher folder**, copied verbatim (above). In the project's `CMakeLists.txt`, after `project()` and before anything uses the targets:

   ```cmake
   set(QILIN_LAUNCHER_QILIN qilin)   # the recompiler's target, whose identify the build test runs
   include(tools/player-kit/launcher/launcher.cmake)
   ```

   and, once SDL3, Dear ImGui and volk exist (the desktop builds):

   ```cmake
   qilin_launcher_program(IMGUI_DIR ${imgui_SOURCE_DIR} LIBRARIES <imgui target> <volk target> SDL3::SDL3-static Threads::Threads)
   ```

   `launcher.cmake` makes `qilin_launcher_core`, `qilin_launcher_test` (ctest: `qilin_launcher_{json,version,kit,ios}_test`), `qilin_launcher_stub` and `qilin_launcher_build_test` (not when cross-compiling), and the option `QILIN_WINDOWS_RESOURCES` (Windows: `launcher.rc`, the icon; off where there is no resource compiler). It links a `qilin_warnings` target and calls `qilin_tool(<target>)` where the project has them. The launcher needs C++23, SDL3 (built statically), Dear ImGui (its SDL_Renderer backend is compiled here), volk and the Vulkan headers. It needs nothing else from the project: its SHA-256 is its own (`hash.hpp`), and so is the test stub.
2. **`qilin identify`**, the contract above, with unit tests: the supported build, another build (exit 3), an unknown version (exit 3) and an unreadable input (exit 2). `launcher_build_test` also runs the real one on a two-byte file with a Unicode name and expects `"ok": false` with exit 2 or 3. Keep it so.
3. **The player kit** (`-DQILIN_PLAYER_KIT=ON`, Toy Commander's `qilin_player_kit()` in `CMakeLists.txt`, `macos.cmake`, `ios.cmake`): one archive with everything but the lifted code (`kit/lib/lib<game>_kit.a`), the runtime's headers (`kit/include/`), the recompiler and any other tools the steps name (`kit/qilin`, `kit/<tool>`), and `kit/build-flags.txt`: `name = value` lines, `$kit` for the kit folder, read by `build.cpp`:
   - `cxxflags`: how the lifted code is compiled (`-O2 -DNDEBUG -std=c++23 -w … -I$kit/include`); the launcher adds `-Igen`, and this computer's processor's flag.
   - `native` (or `native.<arch>`): that flag (`-march=native` by default; `-mcpu=native` on ARM).
   - `ldflags`, `libs`: the link. Extra objects the game must link whole (a `force_link.o`, the Windows icon's `icon.o`) go in `libs` as `$kit/lib/<file>`.
   - A universal kit (macOS) adds `<name>.arm64` and `<name>.x86_64` after the shared ones.
   - A link check that links the archive with an empty function table proves it complete in CI.
4. **`game.txt`**, written by the packaging scripts (Toy Commander's: `games.sh`'s `write_game_txt`, which writes every key, defaults too, so the file tells the whole story).
5. **The three packaging scripts**, adapted from Toy Commander's (`package.sh` Windows, `package-linux.sh`, `package-macos.sh`, with `games.sh`; and `package-ios-kit.sh` for the iPad). They lay out the download as `kit.hpp` describes. Each writes `kit/VERSION` (the release's X.Y.Z, or `git describe`'s text), `kit/game.txt` and, last of all, `kit/files.txt`: every file the release holds, itself too, relative to the download (macOS: to the app). At every start the launcher removes from `kit/` and `LICENSES/` whatever that list doesn't name (`tidy.hpp`), so a file missing from it is deleted on the player's computer. The launcher is installed as `Play <title>` (`.exe` on Windows; `<title>.app/Contents/MacOS/Play <title>` on macOS). Windows bundles llvm-mingw (`trim-toolchain.sh`), Linux bundles zig (`compiler=toolchain/zig/zig`, `compiler_args=c++`), and macOS uses Apple's clang (`compiler=/usr/bin/clang++`).
6. **The three workflows** (`.github/workflows/player-kit.yml`, `player-kit-linux.yml`, `player-kit-macos.yml`): build each download, check it (`smoke-linux.sh`, `check-macos.sh`, `check-ios-kit.sh`), run the launcher's tests with the bundled compiler on Linux, and attach the files to the release of a `<game>-vX.Y.Z` tag, named `<package>-X.Y.Z-<system>`. CI's main workflow runs `ctest` on Windows (with `-DQILIN_REQUIRE_LAUNCHER_TESTS=ON`), Linux and macOS, which includes the launcher's tests.
7. **The README templates** (`README.txt.in`, `README-linux.txt.in`, `README-macos.txt.in`, `ios/README-ios.txt.in`), filled by `games.sh`'s `fill`: the data the player needs and how to dump it, what's in the download, the controls, the source link.
8. **The licences**, in `LICENSES/<component>/` (macOS: `Contents/Resources/LICENSES`): the project's own; SDL3, Dear ImGui, Vulkan-Headers and volk (the launcher's and the runtime's); the bundled compiler's (llvm-mingw's, or zig's with what it bundles); and whatever the project's runtime adds (Toy Commander: libchdr and what it bundles).
9. **macOS: MoltenVK.** The app carries MoltenVK's own release `libMoltenVK.dylib` in `Contents/Frameworks` (pinned by SHA-256 in the workflow, its licence and the licences of what it contains in `LICENSES/MoltenVK`). The launcher starts the game with `DYLD_FALLBACK_LIBRARY_PATH` and `SDL_VULKAN_LIBRARY` pointing there (`apple_tools.cpp`). The app is signed ad hoc, the dylib and `kit/qilin` first, then the app (`package-macos.sh`). Apple's clang is checked before a build (`xcode-select -p`, Apple clang 16 or newer).
10. **iPad ("Play on iPad", optional).** The Mac app carries `Contents/Resources/ios-kit/` (`docs/platforms.md`, "The iOS kit: the contract with the Mac app"): `lib/lib<game>_ios_kit.a` (the runtime built for iOS, statically, with SDL3 and MoltenVK's static iOS library), `include/`, `build-flags.txt` (`cxxflags`; optional `kit_lib`, `xcode_project`, `xcode_scheme`, `xcode_configuration`, `lifted_lib_setting`, `kit_lib_setting`, `entitlements_setting`, `entitlements_required`), `xcode/` (Toy Commander's `tools/player-kit/ios/` project, which takes `QILIN_LIFTED_LIB`, `QILIN_KIT_LIB` and `QILIN_IOS_KIT`), `README-ios.txt` and `VERSION`. Without it, the button isn't shown. The runtime port must:
    - start through SDL3's `main` and run the game on a stack of its own (iOS gives the main thread 1 MB);
    - link MoltenVK statically (volk with `VOLK_NAMESPACE`, `volkInitializeCustom`);
    - keep its data folder in `Documents/qilin/<game>`;
    - find its data in `Documents`, where the launcher copies it: a file input as the file (a `.cue` or `.gdi` with the track files it names beside it), a folder input as `Documents/<folder name>/…`, every file in it at its relative path. It must skip names starting with a dot, and say plainly what to do when nothing, or more than one, is there.
    - stop GPU work in the background;
    - keep the 4 GB reservation possible (or ask for the extended virtual addressing entitlement);
    - pass a self test in the Simulator (`QILIN_IOS_SELFTEST=1`, `check-ios-kit.sh`).

    **Entitlements.** An app that asks for none (Toy Commander's) needs nothing here. One that does keeps a `.entitlements` file in the project's folder (`xcode/`): the launcher reads its keys as what the app asks for. Its `CODE_SIGN_ENTITLEMENTS` must come from a build setting (`entitlements_setting`, by default `QILIN_ENTITLEMENTS`: `QILIN_ENTITLEMENTS = QilinGame.entitlements` and `CODE_SIGN_ENTITLEMENTS = $(QILIN_ENTITLEMENTS)` in `QilinGame.xcconfig`), so that `QILIN_ENTITLEMENTS=` on xcodebuild's command line builds the app without them. Apple doesn't let every team sign every entitlement (a free Apple ID's "Personal Team" may be refused some, such as Extended Virtual Addressing), and the launcher can't know Apple's rules, so it goes by what it sees: if the build fails with a team that is free (Xcode's settings say so, or its name ends "(Personal Team)"), or xcodebuild's output says an entitlement was refused, it builds again without them and tells the player what that may cost. So the game must run without them and say at start-up, plainly, what it lacks (Ridge Racer 7 says whether the iPad gave it the address space). A game that can't run without them sets `entitlements_required = 1`: a free team is then told before building that a paid Apple Developer Program team is needed, and no build without them is tried.

## Things to watch

- `files.txt` must name every file of the release, or the launcher deletes the unnamed ones from `kit/` at the next start. A list that doesn't name `kit/game.txt`, `kit/files.txt` and `kit/qilin` is taken as wrong, and then nothing is removed.
- identify's message is shown to players word for word. Write it as the player would want it: what they chose, what's needed.
- Steps run every build, and a step that rewrites unchanged files with new timestamps is fine (the cache keys on content), but one that writes different text every time (a date, a random name) recompiles everything every time.
- `run_args` is for the game's real arguments. On iOS there is no command line: the iOS runtime finds its data in Documents.
- The default identify passes `--build {game:build}`. A project whose `qilin` has only one build can set `identify = {qilin} identify {input} --json`.
- Placeholders are replaced after splitting: `{input}` with spaces is safe unquoted, but a literal argument with spaces needs quotes.

## Changes that need the projects

- Launcher 21: for projects with `dolphin_images`, **add a Dolphin row to `recomplauncher.json`** (below), and **`native_images = rvz;wia`** once the recompiler has `extract` (exit 4 for an image it can't read); everyone else copies the folder again, nothing to do. On Windows `launcher.cmake` now fetches the 7-Zip 25.01 source (pinned) for its public-domain 7z decoder.
  - `input_inside` (game.txt, optional, above): a game folder chosen by something inside it, the disc's `sys` folder or its `sys/main.dol`, is taken for the folder (Wii projects: `input_inside = sys/main.dol`). Nothing changes for a project that doesn't set it, nor in the identify contract.
  - `build_time` (game.txt, optional): the first build's length as the README gives it; the launcher said "a few minutes, up to 15" for every game, though some take half an hour or more. A compile, link or recompiler step that fails because the drive filled up now says so ("The disk is full: drive C: has 12 MB free. ..."), from the tool's log or the space left, not only "failed (exit code 1)".
  - **The player installs nothing.** DolphinTool comes from Dolphin's own release, downloaded once when an image first needs it, pinned and checked, into `<LOCALAPPDATA>/qilin/tools` (the `dolphin_images` row above): no window, no question, one line in the progress and the log. The player's own Dolphin, named or installed, still works: named first, installed last (offline, Linux). `native_images` images skip Dolphin altogether. The first screen no longer says whether Dolphin is here (there is nothing to do about it), and the missing-Dolphin message, now rare, says why the fetch failed, what needs no Dolphin, and how to show an installed one.
  - Disc images and Dolphin: RecompLauncher had no way to show the launcher where Dolphin is, and its setup said "drag Dolphin onto this window, or choose it with the button", which it has neither of. Its prepare mode now takes `--dolphin=<path>` (checked, remembered in `dolphin-tool.txt`; `wrong-input dolphin <why>` when it isn't Dolphin) and says to pick Dolphin in that row. Add to `inputs` `{"id": "dolphin", "label": "Dolphin (optional: only if this computer is offline)", "help": "…", "role": "other", "optional": true, "formats": [{"type": "file"}, {"type": "folder"}]}`, name it in each disc input's image format (`"requires": ["dolphin"]`, so it is asked for only with an image), and add `"--dolphin={input:dolphin}"` to `prepare.args` (left out when the row is skipped).
  - Dolphin is also found in a `dolphin*` folder one level inside Downloads, the Desktop, Documents, Program Files, `C:\` and winget's packages (where Windows' "Extract All" and winget put it), not only in a `Dolphin-x64` folder directly there.
  - A DolphinTool failure says how to verify the image in Dolphin.
  - A disc image is given to identify before it is unpacked (the identify contract, above): another game, region or revision is said at once, with its ID, revision and format, without Dolphin and without minutes of unpacking. `InputCheck` carries identify's exit `code`; `not_any_of` names the image's kind.
  - A file with an extension the download doesn't read is named: "That's a .rvz file, and this download reads .iso, .gcm or .ciso files." (it said "That's not your disc").
  - identify's definite answer (exit 0 or 3) is kept in `work/logs/identify-cache.txt`, keyed by its command, the recompiler's file and every input file's `file_stamp`, and used again while none of them changed (nor changed in the two seconds before it was asked): a recompiler that reads a whole ROM set or disc (Apb Arcade's eight seconds) no longer does it at every start. Exit 2, or a drive without change times, is asked every time.
  - Windows: the interface font is found in the folder Windows names (`GetWindowsDirectoryW`, `system_fonts_folder`), then `SystemRoot`/`windir` looked up without case, then `C:\Windows`: started from Git Bash or MSYS (`SYSTEMROOT`, `WINDIR` in capitals), SDL's case-minding lookup missed it and the larger pixel font clipped the text.
  - A download of several games: once every game is checked, the window grows (once, within the screen) to show the whole list; at the default size Toy Racer's "Choose your disc" was half hidden below it.
  - A disc chosen during another game's build says "The disc you chose is checked once the current build finishes." (it said "…is checked when the build running is done.").
  - From Toy Commander's own work since launcher 20: an empty `--disc=<input>:` (an input the player left unset) skips that game instead of failing the others; a result posted in the same frame as another is no longer lost; the crash report counts captures with the host's longer names; a .cue or .gdi naming a track in a text that isn't UTF-8 is said, not a silent end; the `open` started by a button on Linux and macOS is waited for (no zombies); and only curl's and wget's own HTTP status, not any number in their text, counts as a 403 or 429.
- Launcher 20: **nothing for projects to do**; copy the folder again, every file of it (and delete what the copy has that the master hasn't). The copies had drifted again: launcher 19's number was in all of them, but they had been edited in place into seven variants (older update and disc-sheet code in some, a recompiler-runtime include in others, Rhythm Heaven Fever's own RecompLauncher mode). Launcher 20 is Toy Commander's line with what the others had right, and a review of the update, build and input code:
  - The folder builds in every project again: the CUE/GDI track parsing it shares with the Dreamcast runtime is its own copy in `disc_files.hpp` (it included `recomp/runtime/disc_track_path.hpp`, which only the Dreamcast projects have). A track path is joined with the system's separator, so a sheet naming `Tracks/Track 1.bin` resolves under a Windows `\\?\` path too.
  - Windows: a launcher started by a `\\?\` path (some frontends start it that way, so its own path and everything built on it are verbatim) now works with the plain path (`plain_path`). Launcher 19 already stopped `long_path` mangling such paths, which was Ridge Racer 7 #13 ("This download is incomplete: can't open \\?\...\kit\lib\icon.o", in 0.16.2), but the kit's paths still went into the compiler's commands verbatim, where `/` is no separator. `RECOMPLAUNCHER_DATA` and `--disc=` paths are taken the same way.
  - Play and the start no longer read the whole input: whether the game is up to date compares SHA-256 digests remembered in the data folder's `input-hashes.txt` by each file's path, identity, size, write time and change time (`FileDigests`). An edit that keeps the size and sets the write time back still changes the change time, so it is read again; a file changed within two seconds of being read, or on a drive without change times (FAT), is always read. Builds still read everything.
  - Updates: the release list is read for at most ten pages (a thousand releases; an answer that never ends is an error, not a loop). A download folder (`<folder>.qilin-update-*`) left by a launcher closed during an update, or that couldn't be removed, goes at the next start; one kept on purpose (a failed undo, a disk image still mounted, licences that couldn't be put back) has a `KEPT.txt` saying why and stays. What older launchers' updates left (`kit.old`, `LICENSES.old`, `Play *.qilin-new`, `<folder>.qilin-update`) is removed again.
  - Windows builds: removing a file's previous object, and putting an object into the cache or taking one from it, is tried again for up to two seconds while another program (an antivirus or the search indexer reading a file just written) holds the file. A brief hold no longer stops the build with "can't remove the previous object" or costs the cache an object.
  - A changed or damaged disc image chosen again replaces its earlier unpacked folder (gigabytes for a Wii disc) instead of adding another; another image's folders stay.
  - RecompLauncher mode ignores (and says on standard error) an argument it doesn't know, unless it looks like one of its own (`--disc`, `--game`, `--save`, `--recomplauncher...`): a frontend's own addition no longer stops Play. Rhythm Heaven Fever's recomplauncher.json now passes `--disc=game:{input:game}` and `--save-env=BEATTHEBEAT_SAVE_DIR` like the others.
  - The file details say "All rights reserved", as every project's LICENSE does (Captain Toad's copy had it right). The build test's ctest limit is 1500 s, only to catch a hang (it starts several hundred programs; a loaded Windows machine took eight minutes).
  - Tests: the remembered digests, the start-up removal of update leftovers, `plain_path`, and the replaced unpacked folders. A failed object-cache check names its call, the build's error and what the log said of the cache, and the test checks that its own damage to a record was written.
- Launcher 19 keeps the existing kit format and identify contract. It updates input validation, crash reporting, updater staging and Windows child process handling.
- Launcher 18: **nothing for projects to do**; copy the folder again. A review of the build, process, update and window code:
  - Windows: a build tool that can't be put in the build's job object, or resumed, is ended at once with the reason (it would have outlived the launcher, or been waited for forever). Linux and macOS: a tool's standard input is always `/dev/null`, a failed `pipe` no longer leaks the tool's output files, and a signal during `running()` is no longer taken for the tool's end.
  - "Show build.log" and "Open the report's folder" say why when they can't (no file yet, no `xdg-open`, no program for it) instead of doing nothing; on Linux the `xdg-open` they start is waited for, not left as a zombie. The download can be stopped (Stop beside its bar), and one whose size GitHub didn't give moves instead of sitting at nothing.
  - The window: long paths and sentences wrap instead of running off the edge, buttons go to the next line where they don't fit, the text says "computer" rather than "PC" on every system, and a scan whose folder chooser can't open says so.
  - The build: a `build.log` that can't be written, a `work/obj` that can't be made and a lifted file that can't be read are said plainly (with the reason); a missing object cache is logged; at most a tool's first 4 MiB of output goes into `build.log`; the object cache's temporary names include the process id (two launchers may share a cache).
  - Linux desktop entries escape their values (a `%`, a backslash or a quote in the download's path no longer breaks the menu entry); a Windows shortcut's name drops what Windows can't have in a name (`:` and the rest), COM already started by SDL is used rather than refused, and each part of the shortcut is checked.
  - `repo` must be `owner/name` (checked before it goes into GitHub's address); crash reports are named `crash-<YYYYMMDD-HHMMSS>.tar.gz` (another in the same second gets `-2`); an input that is there but out of reach says why rather than "Can't find"; a disc image whose size can't be read stops with that rather than passing the space check; a bad `QILIN_FREE_SPACE_MB` is ignored rather than ending the launcher; Windows says what a 404 or 5xx from the server means; curl's "Connection timed out" counts as offline.
  - Tests: the desktop entry's escapes, shortcut names and `repo` (launcher_test), and in the build test a `build.log` that can't be written, "Show build.log" before there is one and two crash reports in one second.

- Launcher 17: **nothing for projects to do**; copy the folder again. The review of launcher 16's update and build paths:
  - The update's swap retries each rename for about two seconds (Windows' virus scanner and search indexer hold new files for a moment), puts the new launcher beside the old one under a name of its own before touching `kit/` (so the folder is without a launcher for one rename), and when undoing a failed swap fails too, it keeps the download and says what state the folder is in instead of "Nothing was changed".
  - The download is checked against the SHA-256 GitHub publishes for each release asset (`digest`): a mismatch is refused; a release without one is installed as before, and `update.log` in the data folder says which. The unpacked package folder, `kit/` and the new launcher must not be links. Not done, and the owner's decision: a signature of our own (a key compiled into the launcher), which would also stop a release published from a stolen account.
  - Linux and macOS: curl's and wget's files are in a private temporary folder (`mkdtemp`), not named after the process id in the shared one; wget's redirects are checked (a Location that isn't https refuses the download), as curl's `--proto-redir` already did; the pipe that reports a failed `exec` is close-on-exec from the start (`pipe2` on Linux, a lock around pipe and fork on macOS), so one compiler no longer holds another worker's pipe open.
  - macOS: the update takes the one `.app` in the download and checks its game.txt, so a game whose title changes still updates (it was looked for under the old title).
  - The object cache's key includes the toolchain folder (every file's path, size and time) and the compiler file, so a new toolchain whose `--version` says the same doesn't reuse old objects.
  - Starting after an update, the new launcher waits up to three seconds for the old one to let go of the folder instead of saying it is already open.

- Launcher 16: **one launcher for every game.** The copies had drifted into four lines with their own numbers: Toy Commander's (8 several games in one download, 9 Windows data beside the launcher, 10 and 11 the shared validation, CI and file-handling fixes), Wii Play's (8 from Toy Commander, then 9 to 15: disc images unpacked by Dolphin, `dolphin_images`, and the same shared fixes), Road Rage's (8 to 11: title profiles, Xbox image extraction, shader preparation, a disc library scan, the crash report, and the JSON/version/command parser tests) and everyone else's (9: launcher 7 with the shared fixes; 18 Wheeler's 8 without the last of them; Metropolis Street Racer's with bounded reads, safer executable swaps and lock handling). Launcher 16 is all of them in one folder, numbered above every copy, and every project carries it unchanged. What changed for projects:
  - **Nothing to do for a project that wants nothing new**: copy the folder again (and `launcher.cmake` now builds `disc_image.cpp` and `crash_report.cpp`, so a project's own CMake needs no change). Every new behaviour is a `game.txt` key, off by default: `input = either`, `extract_disc_images`, `runner_lib`, `prepare_shaders`, `library_scan`, `crash_report` with `crash_captures`, `ios`, `data_folder` (the table above says what each does).
  - **Windows data beside the launcher is now `data_folder = beside`** (launcher 9 made it unconditional in Toy Commander's copy). A project whose game.txt doesn't say it keeps the per-user folder (`%LOCALAPPDATA%\qilin\<game>`), as all the other projects always had, and the game is no longer given `QILIN_SAVE_DIR` there. Toy Commander's packaging writes `data_folder = beside` to keep what its players have. Turning it on starts fresh once (above).
  - **Road Rage's title profiles are now "several games in one download"**: a `games` list in game.txt and `kit/games/<id>.txt` per game (the section above), the profile mechanism's own data folders (`<game>/games/<profile>`) replaced by each game's own `qilin/<game>`. Its packaging writes the list; the overlay without a list (`kit/games/*.txt` read whatever game.txt says) is gone. Its `runner_lib`, image extraction, shader preparation, library scan and crash report are the keys above; "Play on iPad" for Road Rage alone is `ios = 0` on the other games instead of a game's name in the code.
  - Bounded reads: `kit/game.txt` and a game's file at most 1 MiB, without NUL bytes; `kit/VERSION` one line of at most 1 KiB.
  - The test stub also stands in for `qilin extract <image> --out <folder>` and `qilin library <folder> --json`, writes `lift-game.txt` when `QILIN_STUB_LIFT_GAME` is set, and answers `--prepare-shaders` (it can't: exit 2).

- Launcher 9 (Toy Commander's): Windows downloads use `data/<game>` beside the launcher instead of AppData, and pass that folder to the game through `QILIN_SAVE_DIR`. The runtime must honour that variable. The switch starts fresh once; existing AppData files are left alone. Subsequent updates and builds preserve `data/`; new downloads in separate folders need that folder copied across. macOS and Linux keep their existing per-user locations. (Since launcher 16: only with `data_folder = beside`.)

- Launcher 8: nothing for projects with one game per download; copy the folder again. A download may now carry several games (above, "Several games in one download"): `games` in game.txt and a `kit/games/<name>.txt` per game. New and optional everywhere: `$game` in `build-flags.txt`, `ios_settings` in game.txt, `game_lib` (and `$game` in `kit_lib`) in the iOS kit's `build-flags.txt`. The test stub's `identify` also answers `for:<build>` inputs (right for `--build <build>`).

- Launcher 6: nothing for projects whose iPad app asks for no entitlements; copy the folder again. One whose app asks for some must have `CODE_SIGN_ENTITLEMENTS = $(QILIN_ENTITLEMENTS)` (or name its own setting in `entitlements_setting`) and a game that says at start-up what it lacks without them, or set `entitlements_required = 1` (above, "Entitlements"). "Play on iPad" no longer tells a player that a free Apple ID works for such an app without saying what it may cost.

- Launcher 4: nothing for projects to do; copy the folder again. The object cache works past Windows' 260-character path limit (the data folder's path isn't the player's choice), and a file that can't be cached is logged in build.log instead of silently recompiled every time.

- Launcher 3: nothing for projects to do; copy the folder again. The iPad tests' sample device is "Player's iPad" (it named a person before).

- Launcher 2: two new, optional `game.txt` keys, `old_files` and `old_input_file`, for the files a project's downloads before the launcher left behind (its old `.bat`, its own remembered-data file). Without them nothing changes; with them, unzipping the new download over an old one leaves no clutter and keeps the player's choice.

- Launcher 1 (the first game-neutral copy): projects need `qilin identify` (the defaults run it), `repo` in `game.txt` (it used to default to Toy Commander's repository), and `launcher.cmake` in place of their own launcher targets. The test stub moved from `tools/check/launcher_stub.cpp` to `test_stub.cpp` here.

Cross-repository parser hardening (launchers 9 to 11 in each line, kept in 16): validate calendar dates and timezone/fraction syntax; bound numeric metadata; validate plist structure, characters and numbers; check disc-track descriptors and generated bundle identifier length. Portable regressions are in cross_repo_regressions.inc, invoked by the iOS parser test. No new kit keys are required.
