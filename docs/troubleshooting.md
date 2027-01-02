# Troubleshooting

What the launcher and the game say when something is wrong, and what helps. The words in quotes are the messages' own, in English; much of the launcher and the menu shows them in your language.

The data folder, with the saves (`dev_hdd0`), the settings (`ridgeracer7.ini`) and the game's log (`ridgeracer7.log`), is `%LOCALAPPDATA%\qilin\ridgeracer7` on Windows, `~/.local/share/qilin/ridgeracer7` on Linux and `~/Library/Application Support/qilin/ridgeracer7` on a Mac. **Open the data folder** in the settings (F1, the Game page) opens it. On Android, **Save troubleshooting log** in the app collects the logs.

## Your game folder isn't accepted

Three things are needed, all from your own disc and console software; the [README](../README.md#your-copy-of-the-game) says where each comes from.

| Message | What to do |
|---|---|
| "There's no PS3 game in that folder" | Choose the folder that holds `PS3_GAME`, not one inside it. |
| "the decrypted program, EBOOT.elf, isn't in the folder yet" | In RPCS3: Utilities, Decrypt PS3 Binaries, and choose `EBOOT.BIN` in your copy's `PS3_GAME/USRDIR`. `EBOOT.elf` has to be beside it. |
| "its EBOOT.elf isn't the decrypted program of this disc's EBOOT.BIN", "its EBOOT.elf doesn't match its EBOOT.BIN" | It was made from another disc or another version. Make it again from this copy's `EBOOT.BIN`. |
| "its EBOOT.elf can't be opened" | Another program holds it (RPCS3, an antivirus scan), or your account may not read it. |
| The PS3's fonts are missing | In RPCS3: File, Install Firmware, with Sony's `PS3UPDAT.PUP`. Copy the `dev_flash` folder it makes into your game folder, beside `PS3_GAME`. |
| "This disc image holds no PS3 game" | The image is of something else, or still encrypted. An encrypted image can't be read here: decrypt it, or choose the disc's folder. |

`RR7.DAT` is larger than 4 GB: a drive formatted as FAT32 can't hold it whole.

## The game doesn't build

| Message | What to do |
|---|---|
| "the drive is full", "Building the game needs about" | Make room on the drive named, or move the whole download to another. What was compiled is kept. |
| "This download is incomplete" | An antivirus program may have taken a file, or the zip was opened without unpacking all of it. **Repair this download** puts it right; or unpack it again. |
| "Smart App Control" | It refuses programs that nobody has signed, and has no exception for a single one: it can only be turned off as a whole, and that protects the whole PC, so it is for you to decide. |
| "which can be too long for the compiler" | Move the download to a short path, such as `C:\Games`. |
| "This folder is in" (OneDrive and the like) | Move the download somewhere that isn't synchronised. |
| "The game needs a graphics driver with Vulkan 1.3." | The launcher looks before it builds. Install the newest driver from the maker of the graphics card (on Linux, what the message names). A card whose newest driver has no Vulkan 1.3 can't run the game. |
| "No program can be started from the folder" (Linux) | The folder is on a drive that is set to start no programs, or that can't mark them (FAT, exFAT). Unpack the download into your home folder. |
| "is already open for this folder" | Another window of the launcher has this folder, or the game it started still runs (its window is hidden meanwhile). Close the game first; if nothing is to be seen, end the launcher in the system's list of programs, or restart the computer. |
| "Building the game needs Apple's command line tools" (Mac) | Install them with the button there, then **Check again**. |

Anything else: **Build again from scratch** compiles everything anew.

**The launcher's window doesn't open.** Windows' blue box "Windows protected your PC" comes first for a program that isn't signed: **More info**, then **Run anyway**. If no window comes at all, build without one, in a terminal in the download's folder, and read what it says: `"Play Ridge Racer 7.exe" --setup "D:\path\to\your game folder"` on Windows, `./"Play Ridge Racer 7" --setup ~/path/to/your-game-folder` on Linux.

## The update doesn't finish

| What you see | What to do |
|---|---|
| "Unpacking and installing..." stays for more than some minutes (0.18.0's launcher does this) | The new version is in place already, only the launcher doesn't come back. End it (Task Manager on Windows, the system monitor on Linux, Force Quit on a Mac) and start it again. |
| "The download failed", "The download size differs from the published size" | Nothing was changed, and the version you have still plays. Try again, or get the new version from the release's page and unpack it over the folder. |
| "the secure connection failed" | Put the computer's date and time right first. Then see whether an antivirus or a proxy reads secure connections, and leave GitHub out of that. |
| "Can't move the kit folder aside" | A program has a file of the download open: a build, the game, an antivirus scan. Close it and try again. |

Your saves, settings and texture packs are in the data folder, which no update touches.

## The game doesn't start

| Message | What to do |
|---|---|
| "no working graphics driver with Vulkan", "the Vulkan loader is older than 1.3", "no GPU here has what" | Install the newest driver for the graphics card from its maker. |
| "This account may not use the graphics card" (Linux) | Add your account to the groups `render` and `video` (`sudo usermod -aG render,video $USER`), then log in again. |
| "This game was built from ..., but ... is ...'s program" | The folder now holds another disc's `EBOOT.elf`. Choose the folder again and build. |
| "can't be opened", "can't be read" with a file's name | The game folder's drive isn't connected, the file is held by another program, or the copy is damaged. |
| No picture, and the game says so after 20 seconds | Close it and start it again: the next start leaves out other programs' overlays (Steam's, OBS's, RivaTuner's), which can stop a game starting. |

A setting that makes the game unplayable: close it and rename `ridgeracer7.ini` in the data folder. It starts with the default settings.

## Picture and speed

- **Render resolution or aspect ratio seems unchanged (#53)**. Both change as you go on playing; up to 0.19.2 they needed another start. Up to 0.19.2, graphics cards whose driver can't blit depth surfaces (a Radeon RX 9070 XT was reported) stayed at 1x and 16:9, and the European disc at 16:9. Render resolution changes the detail inside the picture. **Scaling** controls how much of the screen it fills. Choose **Fit** to use the largest area that preserves the aspect ratio. Check the startup log for a graphics device or game build fallback, or take an F9 capture to see the active and configured values.

- **Adreno 830 device loss during a race (#42):** Qualcomm's driver uses separate render images for reflection cube faces. After the driver stops, the game goes on more carefully: render targets copied before they are sampled, reads of buffers checked, and after a second stop one batch of drawing at a time. A card and driver that stop twice within two minutes are drawn with carefully at the next starts too, at 1x. **Draw as usual from the next start** (Settings, Display) undoes that, as does deleting `graphics-care.txt` in the data folder; another version of the driver, or half an hour of play without a stop (a step for each start), does too. The log then says which pass the GPU stopped in, so include it whole if this still occurs.

- **Slow or uneven:** F3 shows the frame times, and what holds the frame rate back. "held by the graphics card": press **Light** in the settings, Display, or lower the render resolution. "held by the processor": close other programs. "held by the display": the screen refreshes less often than the game draws.
- **The first time in a new version:** a graphics driver makes each shader once. A short hitch then doesn't come again.
- **The picture is wrong:** tick **Original** on the Display page. If the fault goes, one of the settings there causes it.
- **The wrong graphics card draws** (a laptop with two): settings, Display, **Graphics device**. It changes at the next start.
- **"is a software renderer" in the log:** the graphics card's driver is missing, and the processor draws.
- **Too dark, or colours hard to tell apart:** settings, Display, **Colours**.
- **A phone or tablet that gets hot or saves its battery** draws 60 pictures a second, whatever the frame rate is set to, until it has cooled down. So does a Windows or Mac computer on its battery with the battery saver on. Settings, Display, **Frames between also with the battery saver on** keeps them (not on a hot phone).

## Sound

- **None at all:** look at **Mute** and the volume on the settings' Game page. While the computer has no sound device the game goes on without, and plays when one is there.
- **Crackling:** raise **Extra sound latency** on the same page.
- **From one side, or with one earbud:** **Mono** puts both sides on each ear.

## Controllers

- **A button does nothing:** settings, Controls, **Test the controllers** shows what the controller sends and which of the game's buttons it presses.
- **The car pulls to one side:** the same page shows a stick that doesn't rest in the middle. Raise the stick's dead zone.
- **A wheel's pedals do the wrong thing, or nothing:** settings, Controls shows every axis of the wheel as a bar. If no bar moves as you press a pedal, the computer gets nothing from it: check the pedals' plug and start the software of the wheel's maker (for a G25, G27 or Driving Force GT on Windows, Logitech Gaming Software). If one moves, **Set the pedals** on the same page, and press each as it asks. **Turn for full lock** there sets how far the wheel has to be turned.
- **No rumble:** the game was made before the DualShock 3 and never asks for it.
- **"but this account may not read it" (Linux):** install your distribution's `steam-devices` package, then connect the controller again.

## The music DLC

"DISC 2: Net DISC" is there only when the game finds decrypted music. **Unlock the music DLC with RPCS3** in the launcher does that with your own RPCS3 and its licence files; restart the game afterwards.

## "A PlayStation Network connection is required"

This port has no online play, as the game's servers closed long ago: nothing is wrong with your connection, and there is nothing to set up. Everything else in the game works without it.

## Reporting a problem

**Copy details for a report** in the settings puts the version, the disc, the computer, the controllers, the changed settings and the notices on the clipboard; F9 packs the same with the next pictures and the logs into one file in the data folder's `captures`. In the launcher, **Save crash report** (after the game stopped) or **Save a report** (a build that failed, a game that doesn't start, or at any time under **More**) packs the logs, the system and the graphics card into one file, with your home folder's name taken out; look through it before you send it, and send that rather than the logs themselves. Say on which course it happened, and whether it happens again there.
