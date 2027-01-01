# RidgeRacer7--QilinRecomp

**Plays on Windows, macOS, Linux and iPad / iPhone (iOS).** The Mac download installs it on your iPad or iPhone.

A static recompilation of **Ridge Racer 7** (Namco Bandai Games, PlayStation 3, 2006) into portable C++23 with a Vulkan 1.3 renderer, for 64-bit Windows, Linux and macOS on x86-64 or ARM64. Any GPU with a Vulkan 1.3 driver is in scope, down to the Raspberry Pi 4 (Mesa 24.3+). Macs run it through MoltenVK (the Mac download needs macOS 14.5 or later).

> **No game data is included, and none ever will be; nor is any PS3 key.** You need your own copy of the game: any of the four discs: the USA's (`BLUS30001` 01.02), Japan's (`BLJS10001` 01.02), Asia's (`BCAS20001` 01.00) or Europe's (`BCES00009` 01.01) (see below). The tools read it from a path you give them.
>
> This is an independent project, not affiliated with or endorsed by Bandai Namco or Sony. *Ridge Racer* is Bandai Namco's trademark and *PlayStation* is Sony's.

## Your disc

**Expanded identification.** Reissues with a listed PlayStation 3 title ID can be recognized through that ID. If a disc has an unfamiliar ID, identification uses the game name in `PARAM.SFO`. Builds outside the pinned versions in the table are accepted, but not officially supported.

**Supported releases**, each pinned by its hashes (`recomp/src/identify.cpp`):

| Disc | Title ID | Version |
|---|---|---|
| USA | `BLUS30001` | 01.02 |
| Japan | `BLJS10001` | 01.02 |
| Asia | `BCAS20001` | 01.00 |
| Europe | `BCES00009` | 01.01 |

Another version of these, or another release whose `PARAM.SFO` names the game, is taken too, but isn't officially supported ([below](#your-copy-of-the-game)).

**What to choose:** the disc's folder (the one holding `PS3_GAME`), copied as it is, with `EBOOT.elf`, which RPCS3 decrypts from its `EBOOT.BIN`, in `PS3_GAME/USRDIR`, and the PS3's fonts (`dev_flash`) where the game finds them. Or a **decrypted disc image**: an `.iso`, or the first part of one split in parts (`.iso.0`, `.iso.001`, `.iso.66600`), with your `RPCS3` folder beside it ([below](#a-disc-image-iso)). An image that is still encrypted, a PlayStation Store `.pkg` or an archive (`.zip`, `.7z`, `.rar`) isn't read. Nothing is uploaded, and the project has no PS3 keys.

**Make one from your own console:** copy your disc's folder and decrypt `EBOOT.BIN` with RPCS3, as [Your copy of the game](#your-copy-of-the-game) says.

**Check your dump:** `PARAM.SFO`'s title ID and version, `EBOOT.BIN`'s SHA-256 (the USA disc's `095ed6cb…d4c0db`), the SHA-256 of `EBOOT.elf`'s loaded segments, the data files (`RR7.DAT` whole) and the fonts. `qilin identify <disc folder> --json` checks them all (the launcher runs it when you choose the folder) and prints, for the USA disc, `This is Ridge Racer 7 (USA), BLUS30001 version 01.02: the right game folder, with its decrypted EBOOT.elf and the PS3's fonts.` Another game is named with its title ID, region and version ("This is <title> (<title ID>, <region>, version <v>). This download is for …").

## Features

### Picture

- **Widescreen** — Auto (the screen's shape), 21:9 ultrawide (64:27) and 32:9 as well as the game's 16:9: the race is seen wider, not stretched; the race's HUD goes to the screen's edges (or stays in the middle, or is stretched), and can be moved in from the edges by up to 25%; menus and films stay in the middle at their own shape
- **Higher resolution** — the game drawn up to 4 times its own 1920 by 1080 each way (3840 by 2160 at 2x)
- **Anti-aliasing and upscaling** — SMAA, AMD FSR 1 upscaling with adjustable sharpening, AMD FSR 3 temporal anti-aliasing and upscaling of the 3D scene, and 2x to 16x anisotropic filtering for sharp roads into the distance
- **Texture packs** — replacement PNGs at any size, loaded without holding up a frame; the game's own textures can be saved out to make one
- **A CRT look** — raster lines and phosphor stripes, each adjustable

### Performance

- **Up to 240 frames a second** — interpolated frames drawn between the game's 60, as many as the display shows
- **Low latency** — vsync with at most one frame waiting, or vsync off; even frames on 144 Hz-class displays (120 Hz in full screen) and G-Sync, FreeSync and VRR support
- **Frame-time overlay** — the frame rate, 1% and 0.1% lows and recent frame times on F3

### Play

- **Controllers and keyboard** — any gamepad as the DualShock 3, with pressure on the triggers for throttle and brake; every button rebindable in the game, and the sticks' dead zone adjustable
- **Settings menu in the game** — F1, Esc or Back + Start opens it over the game, which pauses
- **Windows, Linux and macOS** — on x86-64 and ARM64, with a launcher that builds the game from your copy; and the iPad, built and installed from the Mac (a paid Apple developer membership is likely needed)
- **Your eyes and ears** — brightness, contrast, gamma, saturation and an aid for colour blindness; mute on a key of your choice, mono, balance and a night mode
- **Save protection** — a second copy of the game on the same data folder is refused, and the settings file is never left half-written
- **Two players on a split screen** — Multi Battle (in Arcade) and Pair Time Attack (in Global Time Attack), with two controllers, or the keyboard, a steering wheel or a phone's touch controls and one
- **No online play** — the game's servers closed long ago. Where it says that a PlayStation Network connection is required, nothing is wrong with yours
- **Steering wheels** — a PC wheel steers, and its pedals accelerate and brake whichever controller configuration the game has; with force feedback, the game's own, where its driver offers it
- **Bug reports in one key** — F9 captures the next frames, the log and the settings into one archive

In F1, tick **Original** to compare with a native-resolution output preview. Untick it to restore your display settings. The widescreen layout is selected at launch.

**Something wrong?** [docs/troubleshooting.md](docs/troubleshooting.md) lists what the launcher and the game say, and what helps.

## Status

Runs from start-up through its logos, title film and menus to its races, with the 3D world drawn, music, films, a controller and saves. Some drawing is still wrong. It is developed on Windows; the Linux and macOS downloads are built by CI, and players have raced on an Apple M2 Mac (#12).

| Part | State |
|---|---|
| Reading your copy | ✅ disc folder, `EBOOT.BIN` header, `EBOOT.elf`, `PARAM.SFO`, `RR7.DAT`'s 12,810 files (`docs/elf-analysis.md`) |
| PPU decoder and control flow | ✅ 383 instructions, matching objdump; 14,294 functions, 0 unknown words |
| PPU lifter | 🔨 all 14,294 functions lift, 0 differences in 1,404,384 test runs; exception landing pads as entries still to do (`docs/recompiler-core.md`) |
| SPU decoder and control flow | ✅ 199 instructions, matching objdump; 42 programs, 2,332 functions, 0 unknown words |
| SPU lifter | ✅ all 2,332 functions lift, 0 differences in 374,784 test runs |
| RSX shaders | ✅ all 242 translated to SPIR-V at build time and passed by `spirv-val` |
| Renderer (RSX on Vulkan 1.3) | 🔨 menus and races drawn; some drawing still wrong (`docs/runtime.md`) |
| System libraries | 🔨 enough to reach a race; anything missing stops the game by name |
| Films and sound | ✅ MPEG-2 and ATRAC3plus through FFmpeg's decoders |
| Controller | ✅ gamepad or keyboard, triggers with pressure; a second controller for two players |
| Thread scheduling | ✅ two core tokens handed out by the threads' priorities, waiters woken in the order their objects ask (`ridgeracer7/src/kernel_sched.hpp`) |
| Settings menu (F1) | ✅ controls (with the sticks' dead zone), display (render resolution up to 4x, Auto, 21:9 and 32:9 widescreen, the HUD at the edges with custom insets, 60 native frames per second with optional interpolation up to 240 Hz, depending on the display and GPU, texture packs, scaling, anisotropic filtering, the game's motion blur on or off, SMAA, AMD FSR 1, a CRT look, vsync, low latency), game (sound: volume, device, mute when unfocused; the console's settings); pauses the game |
| CI | ✅ seven configurations, warnings as errors; the game itself needs your copy, so isn't built there |
| Downloads | 🔨 Windows, Linux and macOS players' kits with a launcher that builds the game from your copy |
| iPad | 🔨 built by the Mac download ("Play on iPad"; a paid Apple developer membership is likely needed, a free Apple ID's build goes without the capability that asks for the PS3's address space; `docs/platforms.md`) |

## Playing

### Your copy of the game

You need three things, all from your own disc and console software; the project ships none of them, and no PS3 keys:

1. **The disc's folder**, the one holding `PS3_GAME`, copied as it is (keep it outside this repository). `RR7.DAT` is 5.2 GB: a FAT32 drive holds no file over 4 GB in one piece. A copy split in parts there (`RR7.DAT.66600`, `.66601`, ...) is read as it is.
2. **The decrypted program.** `EBOOT.BIN` is encrypted, so decrypt it yourself, once: in [RPCS3](https://rpcs3.net), **Utilities > Decrypt PS3 Binaries**, and choose your `PS3_GAME/USRDIR/EBOOT.BIN`. It writes `EBOOT.elf` beside it; keep it there, in `USRDIR`. `qilin` refuses an ELF that isn't that `EBOOT.BIN`'s program. `qilin identify` (the players' launcher's check) does it for you when it finds RPCS3 where it finds the PS3's fonts (below): a folder holding `rpcs3.exe` and its `dev_flash`, or `RPCS3.app` in Applications on a Mac. Or, once `qilin` is built, `qilin decrypt <game folder> <RPCS3 folder>` does it all: RPCS3 (from its command line, `--decrypt`) decrypts a copy of `EBOOT.BIN` elsewhere, and the result is put in `USRDIR` only once it is checked against `EBOOT.BIN`'s plain headers (`--rpcs3 <program>` names RPCS3's program when it isn't in that folder).
3. **The console's fonts**, from a PS3's system software: in RPCS3, **File > Install Firmware** with Sony's `PS3UPDAT.PUP` (or `rpcs3 --installfw PS3UPDAT.PUP`) makes its `dev_flash` folder. The game finds it by itself in the disc's folder (`dev_flash` beside `PS3_GAME`), in an `RPCS3` folder beside the disc's folder or a `dev_flash` there, in RPCS3's own folder where the system has a standard one (`RPCS3_CONFIG_DIR`; Linux `~/.config/rpcs3` or the Flatpak's; macOS `~/Library/Application Support/rpcs3`), and in the data folder (`qilin/ridgeracer7`). On Windows RPCS3 keeps `dev_flash` beside `rpcs3.exe`: copy it into the disc's folder. `--flash <dev_flash>` names one by hand when the game is started from a command line; the launcher and `Play Ridge Racer 7.bat` check your copy with `qilin identify`, which looks only in the places above.

`qilin identify <disc folder>` checks all three and says what is missing.

#### A disc image (`.iso`)

The launcher takes a decrypted PS3 disc image in place of the folder, whole or split in parts (choose the first part), and unpacks it once into its data folder: about 7 GB, or beside the image when that drive is full. The image needs no work by hand, but it holds neither the decrypted program nor the console's fonts, so put your RPCS3 folder, with the PS3's system software installed in it, beside the image and name it `RPCS3`: `EBOOT.elf` is made with it and the fonts are copied from it. An `EBOOT.elf` you put beside the image is used if it is that disc's. If something is missing, it says so before unpacking the rest. From a command line: `qilin extract <disc image> --out <folder>`.

An image as a PC drive reads it off the disc is encrypted, and is recognised and refused: this project has no PS3 keys. On Android, choose a folder: the one the launcher made from the image on a PC, copied to the device, has everything in it.

**Every region's disc** is supported and pinned, each one read, lifted whole and played from start-up to a race here (December 2026):

| Disc | Title id, version | Its program |
|---|---|---|
| USA | `BLUS30001` 01.02 | the first one supported |
| Japan | `BLJS10001` 01.02 | its own build: 1,136 bytes more code, every function moved |
| Asia | `BCAS20001` 01.00 | Japan's code, byte for byte, with data of its own (its `RR7.DAT` differs) |
| Europe | `BCES00009` 01.01 | its own build, on a newer SDK: 35 functions more, the decoders' end of sequence (`cellVdecEndSeq`, `cellAdecEndSeq`) and the resolution converter (`cellResc`, for a PAL television: not reached on the port's high-definition picture); French, German, Italian and Spanish too, with their own DJ voices |

Each disc's program is its own, so a game built from one plays only that one (it says so, naming both). Nothing in the tools or the runtime is tied to either program's addresses: the code, the archive's directory, the shaders and the SPU programs are all found by their shape. The language is the console's, `language` in the settings file's `[console]` (or the settings menu): `english` and `japanese` on every disc; `french`, `german`, `spanish` and `italian` on Europe's (another disc shows its English). In Japanese, the Japanese and Asian discs confirm with Circle whatever the console says, as on a Japanese console; Europe's follows the console's `enter_button` (Cross unless set to `circle`). Both programs keep their play data under one name, `BLJS10001GAME`, in the port's one data folder, so a save carries over from one release to the other (tried: the USA disc's save, read by the Japanese disc, its distance driven and its profile kept).

**Other releases** are taken too, but aren't officially supported: another version of any disc, and any other release whose `PARAM.SFO` names the game (a reprint's, or another region's), with its `EBOOT.elf` checked against its `EBOOT.BIN` and every step stopping with a clear message on anything it doesn't know. `qilin identify` prints their hashes. If building or playing one stops, please [open an issue](https://github.com/Qilin1066/RidgeRacer7--QilinRecomp/issues) with that message and those hashes; once one copy is known to work, its build is pinned too.

### Downloadable content (the music packs, stickers and events)

What the PlayStation Store sold for the game is read from the game's folder on the console's hard disk, `dev_hdd0/game/BLJS10001` (the USA program names the Japanese folder too), as on a console. It comes encrypted (`.edat` files), and this project has no PS3 keys, so RPCS3 decrypts it, once, as it does `EBOOT.BIN`:

1. Install the content in RPCS3 as for playing it there: **File > Install Packages/Raps/Edats**, with the content's `.pkg` and, if it came with one, its `.rap` licence.
2. Run `qilin dlc <your RPCS3 folder>` (the folder holding RPCS3's `dev_hdd0`: on Windows the one holding `rpcs3.exe`; Linux `~/.config/rpcs3`; macOS `~/Library/Application Support/rpcs3`; `--rpcs3 <program>` names RPCS3's program when it isn't there). It copies each file into this port's hard disk (`qilin/ridgeracer7/dev_hdd0`, or `--to <dev_hdd0>`), has RPCS3 decrypt the copy (`rpcs3 --decrypt`, which writes `<name>.edat.unedat`), and checks the result: a sound bank must read as one, so a missing licence is reported rather than played as noise. RPCS3's own folder is only read.

Restart the game after importing the content. It scans for tracks at startup, and **DISC 2: Net DISC** becomes selectable when it finds at least one imported music track. Copying the `.edat` and `.rap` files there by hand isn't enough: they are still encrypted, and the game leaves them out. If DISC 2 stays greyed out, the game says why on screen as it starts, and in `ridgeracer7.log`. If `qilin dlc` says RPCS3 made no decrypted copy even with the licence installed, decrypt the files in RPCS3's own window (**Utilities > Decrypt PS3 Binaries**), leave the `.unedat` files beside the `.edat` files and run `qilin dlc` again: it takes them as they are. The `qilin` program is in the downloads' `kit` folder. In a build from source, look in `build-game` or in the `Release` subfolder of your Visual Studio build directory.

### The downloads (Windows, Linux, macOS)

The [Releases](https://github.com/Qilin1066/RidgeRacer7--QilinRecomp/releases) page has a download for each system: `RidgeRacer7--QilinRecomp-X.Y.Z-windows-x64.zip`, `-linux-x86_64.tar.gz` (and `-linux-arm64.tar.gz`), and `-macos.dmg` (Apple silicon and Intel). Unpack it, double-click **Play Ridge Racer 7**, and choose your disc's folder: the launcher checks it (`qilin identify`), and the first start builds the game from your copy (it lifts the code of your `EBOOT.elf` and translates its shaders, then compiles that code with the compiler in the download: LLVM-MinGW on Windows, zig's Clang on Linux, Apple's Clang on macOS, which the app offers to install). Then Play. Each download's `README.txt` says the rest.

What a build needs: about 2 GB free on the drive, and memory for each compiler the launcher runs at once (it runs as many as fit, at 700 MB each: the largest of the 43 files, the translated shaders, peaks at about 400 MB with Clang). On a desktop PC the first build takes a few minutes; later ones recompile only what changed. The downloads are made by `.github/workflows/player-kit*.yml` (`tools/player-kit/`, the launcher shared with the other QilinRecomp projects in `tools/player-kit/launcher/`); nothing in them is made from the game.

With RecompLauncher, `recomplauncher.json` takes the same four discs: the USA's (`BLUS30001` 01.02), Japan's (`BLJS10001` 01.02), Europe's (`BCES00009` 01.01) and Asia's (`BCAS20001` 01.00).

ARM64 (Raspberry Pi 4 and 5 included) is built, but isn't expected to hold the game's frame rate yet.

On a Mac with Xcode, the app can also build the game for an iPad and install it there (**Play on iPad**; it copies your game folder across, about 6.7 GB), as the other QilinRecomp projects' do. For this game it is likely to need a **paid Apple Developer Program membership**: for the PS3's 4 GB of address space the app asks iPadOS for a capability (Extended Virtual Addressing) that a free Apple ID may not be able to sign. With a free Apple ID the app is built again without it, and the app says so; the game then says when it starts whether the iPad gave it the address space all the same. `docs/platforms.md` has what is built and what CI checks in the iPad Simulator.

### Android

Each release also has `RidgeRacer7--QilinRecomp-X.Y.Z-android.apk`, which builds the game on the phone itself from your own copy, with no PC step: Android 13 or later, ARM64, with a Vulkan 1.3 driver. Install the APK (allow installs from your browser or file manager when Android asks), open **Ridge Racer 7**, and choose your disc's folder: the one holding `PS3_GAME`, with your decrypted `EBOOT.elf` in `PS3_GAME/USRDIR` and the console's fonts in `dev_flash/data/font` beside it (as above; prepare them on a PC). The app copies it (about 6.7 GB, so the phone needs room for it and the build), checks it, and **Build game** lifts and compiles it on the phone with the compilers in the APK (the recompiler, and zig's Clang); then **Play**, by touch (touch the screen for the controls) or with a game controller. The first build takes a long time on a phone. It is experimental.

The APK is signed with the project's own key, the same for every release, so a newer release installs over an older one and keeps your copied game. An earlier preview APK (before the release ones) was signed differently: uninstall it first. CI builds the APK (`.github/workflows/android-apk.yml`, `tools/player-kit/build-android-apk.sh`) and runs its on-device toolchain in an Android emulator before each release.

### From the source on Windows

You need Visual Studio 2022 17.10 or newer with **Desktop development with C++** and **C++ CMake tools for Windows**. Add **C++ Clang Compiler for Windows** too and the game is built with Clang, whose code runs the game's SPU programs about 1.6 times as fast (`docs/toolchain.md`).

- **`Play Ridge Racer 7.bat`** starts the game, building it from your copy first if needed (the first build takes a long while).
- **`Update Ridge Racer 7.bat`** gets the latest code, rebuilds what changed and starts the game.
- **`Analyse game.bat`** builds `qilin` and writes what it reads from your copy to `analysis-out\`.

Each asks for your disc's folder the first time. Play and Update run:

```
powershell -ExecutionPolicy Bypass -File tools\build-ridgeracer7.ps1 [-Game <path>] [-Run] [-Pull] [-Play] [-ChooseGame]
```

It lifts your copy into `build-game\gen` and builds `build-game\ridgeracer7.exe` with Clang (`build-game\Release\ridgeracer7.exe` with Visual Studio's own compiler), compiling as many files at once as free memory allows (3 GB counted for each with Clang, 8 GB with Visual Studio's compiler).

### Linux and macOS from the source

CI builds everything but the lifted code there, and links the game's program with stand-ins for it. By hand, after the build below:

```sh
build/qilin lift    <game> --out build/gen
build/qilin shaders <game> --out build/gen
cmake -S . -B build -DQILIN_GEN_DIR="$PWD/build/gen"
cmake --build build --parallel 4 --target ridgeracer7
build/ridgeracer7 <game> [--flash <dev_flash>]
```

### Controls and saves

Any gamepad works as the DualShock 3 (several at once all play it, together). On the keyboard:

| Key | Button | Key | Button |
|---|---|---|---|
| Arrows | D-pad | Q / W | L1 / R1 |
| Z | Cross | 1 / 2 | L2 / R2 |
| X | Circle | Return | Start |
| A | Square | Backspace | Select |
| S | Triangle | C / V | L3 / R3 |
| I J K L | Left stick | Keypad 8 4 2 6 | Right stick |

F1 or Esc (a controller: Back and Start together) opens the settings menu over the game, which pauses: every button can be set there by pressing the key or pad button for it, and the picture (its render resolution, its scaling, anisotropic filtering, SMAA anti-aliasing, AMD FSR 1 upscaling and its sharpness, a CRT look), the display (vsync and low latency, the refresh), the sound (its volume, the device, silence while another window is in front) and the console's language and confirming button changed. F11 or Alt+Enter is full screen, F3 shows the frame times, and F9 captures the next frames, the log and the settings into `captures/` for a bug report. The settings are kept in `ridgeracer7.ini`.

In the game, the F1 menu's Controls page shows every control, and the first start shows a hint, both for the controller configuration in your save (the game's Options, Controller). A new save uses configuration A: accelerate with Cross (key Z), brake with Square (key A); configurations D and E accelerate with R2 and brake with L2.

**Two players:** connect two controllers, press a button on player one's first and then on player two's, and choose Multi Battle in Arcade or Pair Time Attack in Global Time Attack. With one controller, set "Second player" on the Controls page to "The first controller (player one on the keyboard)": the controller is then player two's, and player one has the keyboard, or the touch controls on a phone. A steering wheel is always player one's. Everywhere else in the game every controller drives player one's car. "Reset automatic player order" lets you choose again who is who. If a player's controller is gone (an empty battery) while the game is paused by them, the other player ends the pause by holding Start for a second. On a release of the game other than those listed above, switch on "Two play now" on the Controls page first, and off afterwards.

Saves go in `qilin/ridgeracer7` in your per-user application data, or in `RIDGERACER7_SAVE_DIR`, or else `QILIN_SAVE_DIR` (the launcher's).

### Where your files are

The data folder is `%LOCALAPPDATA%\qilin\ridgeracer7` on Windows (paste it into Explorer's address bar), `~/Library/Application Support/qilin/ridgeracer7` on a Mac, and `$XDG_DATA_HOME/qilin/ridgeracer7` on Linux (`~/.local/share/qilin/ridgeracer7` without it); the environment variable `RIDGERACER7_SAVE_DIR` (or else `QILIN_SAVE_DIR`, which the launcher sets) names another. It holds:

| What | Where in the data folder |
|---|---|
| Settings | `ridgeracer7.ini` (a file that doesn't read is kept as `ridgeracer7.ini.bad`, the lines that read kept; one edited while the game ran as `ridgeracer7.ini.edited`) |
| The log, for bug reports | `ridgeracer7.log`, and `ridgeracer7.old.log` from the run before (start again after a crash and its log is still there); the last log that ended with a stop is kept as `ridgeracer7.crash.log` |
| Your saves | `dev_hdd0/home/00000001/savedata/` |
| A save from the phone or another computer | put the `.zip` of the Android app's **Back up saves**, of a `savedata` folder, or of one save's folder (`BLJS10001GAME`), in the data folder itself, then choose it under Save recovery, Previous saves, on the menu's Game page: it takes the save's place at the next start, and the save it replaces is kept as the newest copy |
| The five versions of each save before its latest, the most recent first, and the last of an earlier day and of an earlier week | `save-history/<save>/1` to `5`, `day` and `week`: to go back, choose one under Save recovery on the menu's Game page, or close the game and copy one's files over the save's folder |
| Texture packs | `textures/load/` (PNG files named `<width>x<height>_<hash>.png`, in folders there if you like; `dump_textures` saves the textures drawn so named to `textures/dump/`); the log says how many were found, and names a PNG whose name isn't of that form. A replacement larger than the GPU's images is left out (said in the log); up to 1 GB of replacements is kept read, those drawn longest ago read again when next drawn; a texture the game keeps changing (a film, a reflection) stops being dumped after a few |
| F9's bug-report captures | `captures/` |
| F12's screenshots | `screenshots/` |
| The graphics pipelines made ahead | `pipelines.keys` and `pipelines.cache` (safe to delete: they are made again) |

Only one copy of the game runs on a data folder at a time.

## Building

The whole project is **C++23**. You need CMake 3.25 or newer and one of:

| Compiler | Minimum | Notes |
|---|---|---|
| GCC | 14 | Debian 13 / Raspberry Pi OS (Trixie) and Ubuntu 24.04 (`g++-14`) have it |
| Clang | 19 | Older Clang can't use libstdc++'s `std::expected` |
| Apple Clang | Xcode 16 | |
| MSVC | Visual Studio 2022 17.10 | |

CMake stops with a clear message if the compiler is older or the target is 32-bit. It fetches and pins SDL3, the Vulkan headers, volk, Dear ImGui, FreeType and part of FFmpeg's libavcodec (`cmake/ffmpeg.cmake`). On Linux, SDL3 needs the X11, Wayland and sound development packages listed in `.github/workflows/ci.yml`. The checks need Python 3.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

With Visual Studio, add `--config Release` and `-C Release`; the programs land in `build\Release\`. `-DQILIN_WERROR=ON` makes warnings errors. On a Raspberry Pi add `-DQILIN_CPU=pi4` (or `pi5`); `docs/toolchain.md` has the other options (link-time and profile-guided optimisation) and what each was measured to give.

CI builds and tests on Linux x64 (GCC 14, Clang 19), Linux ARM64, macOS ARM64 and x64, and Windows x64 (MSVC and clang-cl) with warnings as errors, and runs both decoder sweeps.

## Using it

`<game>` is your copy: the disc's folder, `PS3_GAME` or `USRDIR` inside it, `EBOOT.BIN`, or `EBOOT.elf`.

```sh
build/qilin --version
build/qilin info    <game> [--json info.json]   # the disc's description, EBOOT.BIN's plain header, the program
build/qilin imports <game>                      # every system library imported and each function id taken from it
build/qilin exports <game>                      # what the program offers the system
build/qilin sfo     <game>                      # every entry of PARAM.SFO
build/qilin id      <name>                      # the id a system function of that name has
build/qilin archive <game> [--files]            # RR7.DAT's directory, read from the program
build/qilin data    <game>                      # the game's own files; the sound banks' and films' headers
build/qilin shaders <game> [--disasm] [--out folder]   # the compiled shader programs; their SPIR-V translation
build/qilin spu     <game>                      # the SPU programs the program carries
build/qilin cfg     <game>                      # the control-flow pass: functions, switches, system calls, coverage
build/qilin spu-cfg     <game>                  # the SPU programs' control flow: functions, coverage, channels
build/qilin spu-insns   <game>                  # every word of the SPU programs' code
build/qilin spu-profile <game>                  # how often the SPU programs use each instruction
build/qilin spu-disasm  <file> [--base address] [--ignore-reserved]   # a file of raw SPU words
build/qilin lift    <game> [--out folder] [--pc] [--registers] [--per-file N] [--file-kb K]   # lift the PPU and SPU code to C++
build/qilin identify <disc folder> [--json] [--build <name>]   # the launcher's check: the right disc, EBOOT.elf, the fonts
build/qilin extract <disc image> --out <folder>   # a decrypted .iso, whole or in parts, to a game folder
build/qilin dlc     <RPCS3 folder> [--rpcs3 <program>] [--to <dev_hdd0>]   # downloadable content, decrypted by RPCS3 (above)
build/qilin decrypt <game folder> <RPCS3 folder> [--rpcs3 <program>]      # EBOOT.elf, made by RPCS3 from EBOOT.BIN
build/qilin insns   <game>                      # every word of the program's code: address, word, instruction
build/qilin profile <game>                      # how often the code uses each instruction
build/qilin disasm  <file> [--base address]     # a file of raw big-endian PPU words
```

With only `EBOOT.BIN` there, `info` prints its plain header and says how to make `EBOOT.elf`. Everything `qilin` writes about your copy is derived from the game: keep it out of the repository.

### Tests

`ctest` runs the unit tests (on files built in memory: no game files needed), the host layer's tests, and the differential tests `qilin_difftest` and `qilin_spu_difftest`, which lift random encodings and compare the lifted code with a separately written reference interpreter.

### Decoder checks

```sh
python3 tools/check/verify_decoder.py     --qilin build/qilin --sweep
OBJDUMP_SPU=<spu-elf-objdump> python3 tools/check/verify_spu_decoder.py --qilin build/qilin --sweep
```

Each proves a decoder identical to GNU objdump (PowerPC; binutils 2.31.1 for the SPU) over a sweep of the encoding space. `--game <game>` checks the game's code instead.

### Shader checks

With the game built, `ridgeracer7_shader_check` builds a pipeline for every translated shader on the local Vulkan driver, and `python3 tools/check/validate_shaders.py build/gen --spirv-val <spirv-val>` runs Khronos' validator over them.

### Test runs

`ridgeracer7` takes `RR7_...` environment settings for headless, timed and logged runs (`RR7_QUIET=1`, `RR7_ANSWER`, `RR7_PRESS`, `RR7_SECONDS`, `RR7_SAVE_FRAME`, `RR7_DRAWLOG` and others), described in `docs/runtime.md`.

## Layout

| Path | What |
|---|---|
| `recomp/src/` | The file readers (`elf`, `self`, `sfo`, `title`, `media`, `archive`), the decoders (`ppu`, `spu`), control-flow passes (`cfg`, `spu_cfg`), lifters (`lift`, `spu_lift`), the shader translation (`rsx_program`, `rsx_spirv`), `main` (the `qilin` CLI) |
| `recomp/tests/` | Unit tests; `difftest/` and `spu_difftest/`, the lifters against reference interpreters |
| `runtime/` | What lifted code compiles against: CPU state, floating point, VMX, the SPU, guest memory, error reports |
| `ridgeracer7/src/` | The game's machine and the system it calls, one file per part (threads, files, RSX and renderer, sound, films, SPURS, controller, saves) |
| `host/` | Window and input on SDL3, Vulkan 1.3 through volk, presentation, sound output |
| `cmake/` | `ffmpeg.cmake`: the parts of libavcodec the game needs; `toolchain.cmake`: compiler options for speed (processor presets, LTO, PGO) |
| `tools/` | `build-ridgeracer7.ps1`, `analyse-game.ps1`, `build_shaders.py`; `check/` (decoder and shader checks) |
| `docs/` | Roadmap and design targets, the program's analysis, the data files, the recompiler's core, the runtime, the toolchain, prior art, naming |

## Versions and changes

Releases are tagged `vX.Y.Z` on GitHub, and every release is recorded in [`CHANGELOG.md`](CHANGELOG.md). The version lives in one place, `project(... VERSION ...)` in `CMakeLists.txt`, and `qilin --version` prints it. A minor bump (0.**x**) marks a milestone and a patch bump (0.x.**y**) a fix. 1.0.0 will be the first build that plays the whole game.

## Licence

All rights reserved. No licence is granted for this project's own code or documentation: nobody may use, copy, change or distribute it without the owner's explicit written permission ([LICENSE](LICENSE)). Previously released versions remain subject to the licenses under which they were distributed. The libraries CMake fetches keep their own licences, as does AMD FSR 3 (MIT: its shaders, compiled to SPIR-V, and AMD's licence are fetched when CMake configures, pinned in `ridgeracer7/src/fsr3/third_party.txt`, and the licence ships in the downloads' `LICENSES/FidelityFX-FSR3`); FFmpeg's libavcodec is LGPL-2.1-or-later.

The game itself is Bandai Namco's and is not covered by anything here: you need your own copy, and nothing built from it may be shared.

## Design targets

- **Efficiency and reliability come first.** Cheaper to run on low-end hardware, and failing loudly rather than misbehaving quietly.
- **Static recompilation, ahead of time:** PPU and SPU code → C++, RSX shaders → SPIR-V. No interpreter and no JIT. Hand-written C++ can override any lifted function.
- **Vulkan 1.3 only**, with a small baseline (1.3 core plus what the Pi 4's driver offers), so one render path runs everywhere.
- **The system is replaced natively at its API:** every imported function and system call. What is linked into the program (engine, C and C++ libraries, the graphics library's command writers) is lifted with it.
- **Ground truth is RPCS3** running the original game. Its code is not copied.

See [`docs/`](docs/) for the roadmap and the analysis notes. Before changing anything, read [docs/shared-lessons.md](docs/shared-lessons.md): how faults are found, how improvements are judged, and what each fault taught, for all 18 sister ports.
