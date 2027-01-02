# Changelog

All notable changes to this project are recorded here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses [Semantic Versioning](https://semver.org/). While the recompiler is being built, a minor bump (0.**x**) marks a milestone and a patch bump (0.x.**y**) a fix. 1.0.0 will be the first build that plays the game. Past entries are never rewritten.

## [Unreleased]

- This update may build the whole game once more, as at the first start; your saves and settings stay as they are. Later updates build only what changed in them.

### Added

- Replays are picked from a list, as on the console, and writing over one asks first.
- The game's own messages and questions are shown over its picture, in Japanese, Korean, Chinese and Russian letters too, and can be answered with the controller.
- A save from your phone or another computer can be brought in as a .zip: put it in the data folder and choose it under Save recovery, which says how old each of the two is. The save it replaces is kept.
- Save recovery keeps the last save of an earlier day and of an earlier week too, lists saves set aside as damaged, and shows how far each one had got.
- American and Japanese releases: if you have no save yet and RPCS3 has one, Save recovery offers a copy of it.
- Steering wheels: show the game which pedal is which by pressing them, also pedals with a plug of their own, and choose how far to turn for full lock.
- Another sound device is taken at once, without starting the game again.
- "Play a sound" lets you hear the sound settings, also while the game is paused.
- The console's clock can follow the computer's time zone, with its summer time; a time zone of your own is chosen as UTC-5:00 and the like.
- The run's notices can be read again on the settings menu's Game page.
- A controller that disconnects or runs low is told of over the picture, by its name.
- When two begin to play, the game says whose controller is whose.
- If the game shows no new picture for half a minute, it says so on the screen, with where its log is.
- A game that vanished without an error is mentioned at the next start, and its log is kept.
- Windows: locking the computer, switching users or losing a remote connection pauses the game, as sleep does ("Pause when the computer sleeps or is locked").
- Launcher 49: "Save a report" (under More, and where a build or the game failed) packs the logs at any time, not only right after a crash, with those kept of the last failed run and build.
- The launcher's More page shows what saved reports take on the disk, with a button to remove them.
- Android: a copy of the disc that was cut off goes on with one button.
- On an ultrawide screen the game asks once whether the race should fill it. Until you say yes it stays 16:9, and the Display page has the choice at any time.

### Changed

- "21:9 ultrawide" is exactly 21:9 now; it was a little wider (64:27). "Auto" fills an ultrawide monitor to its edges, as before.
- The first start and each update no longer wait for the whole game folder to be read, which took two and a half minutes from a USB drive: with four processor cores the first build takes 2 minutes where it took 4 and a half.
- An update that leaves the game's translated code as it was is ready in about 20 seconds: the files compiled before are kept, also when the new version is unpacked with another program or into another folder.
- In races the graphics card has much less to do: on an NVIDIA GeForce GTX 1080 Ti a frame took it 58 to 65% less time at the original resolution and about 73% less at 4x.
- With pictures drawn between the game's own on a display of 144 Hz or more, a race asks much less of the processor: its drawing took 40% less processor time a frame at 144 Hz, held to four logical processors of an AMD Ryzen 7 5800X.
- At 4x with pictures in between on a 144 Hz display, a race no longer falls to 30 frames a second in its busiest moments on an NVIDIA GeForce GTX 1080 Ti and an AMD Ryzen 7 5800X. One frame late there, and the game answered with fifteen slow ones.
- With pictures drawn between the game's own, each is shown when it is due, not up to a millisecond late, and a late one of the game's no longer shifts those after it.
- With vertical sync on a display above 240 Hz (280, 300, 360, 500, 540 Hz), every picture in between is shown for the same time.
- F3 shows the game's own frame rate beside the one with the pictures in between.
- On a Windows or Mac computer running on its battery with the battery saver (low power mode) on, the game draws no pictures in between. "Frames between also with the battery saver on" on the Display page keeps them, on a phone or tablet too unless it is hot.
- Minimised, the game no longer draws pictures nobody sees, and the screen may turn off.
- The frame times of F3 and F9 start afresh when a picture setting changes, and no longer count the time the game was minimised or paused.
- Screenshots are much smaller files. So is an F9 report at a high render resolution, and the game no longer stands still as its pictures are taken.
- With a texture pack on, the textures it doesn't replace take as little graphics memory as without one.
- A texture pack's pictures come in over a few frames instead of all in one, and the newest asked for come first.
- After a slow moment, a display at a rate such as 75, 100 or 165 Hz no longer shows a picture in between out of its turn.
- The controller answers a little sooner: it is looked at just before the game reads it, which saves 1 to 2 ms, and some 6 ms where the graphics card can't keep up (FSR 3 at 4x on an NVIDIA GeForce GTX 1080 Ti).
- Turning off the pictures in between gives their graphics memory back after a few seconds.
- After the graphics driver has stopped twice, the game also leaves out the pictures in between, to keep going, and the menu names everything it leaves out.
- B (Circle) goes back everywhere in the settings menu: out of a question or list first, then to the game. Start, Escape and Android's Back do the same.
- LB and RB turn the settings menu's pages.
- The settings menu names the buttons of the controller in your hands: L1, ZL, Share, Options.
- Setting the pedals also works where the accelerator and the brake share one axis and the brake is let go at once.
- A steering wheel whose accelerator was held and brake floored right after it was connected no longer has the two the wrong way round until it is plugged in again.
- A controller that Steam shows to the game twice no longer takes player two's place.
- The hint at the start has its full time once the game's first picture is there, also after a slow first start.
- The console's fonts are also found where the game's folder is in the "games" folder of RPCS3.
- A steering wheel pulled out after minutes of driving without a button pauses the race like any other.
- The sound test ends, or plays on another device, where the sound device stops in the middle of it.
- Linux and Android: an RR7.DAT in parts is also found where the disc's folders have their names in small letters.
- A wheel's buttons and D-pad work the settings menu; the wheel itself and its pedals don't.
- "Test the controllers" shows a steering wheel's turn and pedals as the game gets them, and no longer takes a turned wheel for a worn stick.
- The settings menu, notices and F3 are larger on a 4K screen whose system reports no scale; a size you set stays.
- The menu says which quick picture choice is in force, which changes wait for the next start, and which display or sound device isn't connected.
- A control left without a key is named as another takes its key.
- Another display chosen by mistake goes back by itself after 15 seconds.
- The explanations in the menu are easier to read over a bright picture.
- A sound kept off from the last time is said at the start.
- The settings file also takes on and off, and yes and no.
- On the keyboard, of left and right held together the one pressed last counts.
- The sound device is closed after five minutes of pause, so a wireless headset can go to sleep; it comes back with the game.
- Names show Polish, Czech, Turkish, Korean and simplified Chinese letters, from the console's own fonts. A character that no font has, such as an emoji, is a question mark, and the rest of the line stays in its place.
- The game's message about PlayStation Network says that there is no online play here and nothing to repair.
- A replay that can't be loaded is named.
- Music and films cut short in your copy of the disc are named when the game starts, and so is a font file cut short, where the game ran without any text.
- Without a graphics driver, the game says in plain words what to install.
- "Copy details for a report" and F9 name the disc, the computer, the controllers and the notices of this run. F9's logs no longer name the folders your game, your data and your RPCS3 are in.
- The log has the time since the start before each line. It names the sound device that plays, the graphics memory in use, and what was drawn when a graphics driver stopped.
- Reports of a crash or a freeze say much more: threads by name, what each waits for, what the graphics wait for, and the computer's kinds of cores.
- A report saved in the launcher names the graphics card and its driver and holds the start of long logs as well as their end. It takes your home folder's name out in more places, and the folders your game, your data and your RPCS3 are in. Look through it before you send it.
- "Copy the message" in the launcher names its version and the system.
- "Choose your game folder" in the launcher opens a chooser for folders, with "Choose your disc image" beside it for an image. A folder that holds only a disc image gets the advice to choose the image.
- After a folder is refused, the launcher's "Check again" looks at it again once you have added what was missing.
- What the launcher says about your game folder or disc image is in German, French, Spanish and Italian too.
- Started with `--play` (Steam, a frontend), the launcher starts the game by itself once an update is built, and keeps `--play` and the game's options when it updates itself.
- While the game folder is read at the start, as a network drive can need, the launcher shows how far it is. Setting up from Recomp Launcher or a terminal shows it for a move of the big files, which can be stopped.
- The launcher says when compiled files couldn't be kept because their drive is full, and which drive is short of room for an update.
- A failed secure connection, a Vulkan that doesn't start and a launcher inside a Flatpak get advice that fits them.
- "Play on iPad" copies the PS3's fonts with the game.
- iPad and iPhone: a fault in the game is told at the next start, and a game folder with something missing says what is missing.
- Android: the folder above the game's can be chosen too, and the console's updater is no longer copied.
- Android: a disc folder without its music, a film or RR7.DAT is refused before anything is copied, and the missing file is named.
- Android: the app says when the PS3's fonts have to be copied into the folder by hand.
- Android: a backup of the saves is checked before it is said to be made.

### Fixed

- The announcer beginning to speak just as a crash or another effect sounds no longer ends the game with error code 70 (#58). Now and then both took the same place among the game's sounds. It had nothing to do with the car.
- Wider than 16:9, nitrous no longer squeezes the race into the middle of the screen with an old picture left at both sides: it fills the whole width, blur streaks included (#57).
- On a Mac with Apple silicon a crash report also names the function that called the one at fault, where that one calls no other.
- The films and the menus' backdrops reach the left and bottom edges of the picture: a thin black line stood there.
- When the graphics card's memory runs out in the middle of a race, the game goes on at a smaller resolution and says so. It ended with an error.
- Above the original resolution the buttons of the pause menu are whole: a thin dark line ran through the frame of each.
- A backup or cloud program holding an old copy of a save no longer stops the game from saving.
- A save the disk refused is written as soon as it can be, at the latest when you quit. A replay is not: save it again.
- If the drive with your saves is away for a moment, the game says so and never starts anew over your progress.
- If the drive with the game's files goes away, the game waits for it and goes on once it is back.
- A copy of the disc with RR7.DAT split in parts (.66600, .66601) is played as it is.
- Files that Windows and macOS leave in the folder no longer push downloaded music and stickers off the game's list.
- Disc images without the console's system update are taken, and a short read error no longer ends the unpacking.
- Windows: a data folder deep in other folders can be saved to.
- Quitting always ends the program, within 20 seconds, even if the graphics driver no longer answers; a save being written is finished first.
- The game's sound stops as its window closes, instead of playing on while the last files are written.
- Started again right after quitting, the game waits for the last run to finish writing its files, with a small window that says so, instead of saying that it is already running.
- Windows: the game and its log no longer stop when text is selected in its console window.
- Where the computer refuses the game one more thread, a race goes on with those it has, and the game asks again.
- At 3x and 4x the glow and the cars' reflections no longer shimmer: thin lights count whole as the picture is made smaller for them.
- On a graphics card short of memory the game goes on where it ended: kept vertices, pictures in between and single draws too large for it are given up first.
- The game no longer ends when the graphics driver has no memory for a picture, or for a shader, for a moment.
- Large texture packs no longer fill the graphics card's memory over a session: textures unused for long are let go of by their size too.
- The pipelines made while playing are noted on the disk as the game runs, so a game that ended by force doesn't make them anew.
- "Original" keeps the picture smooth: its lines are even on screens that aren't 1080p.
- "Move to display" works on a maximised window.
- The game remembers its window's place and size when it is closed in full screen, maximised or minimised.
- A window that reaches a little past the edge of the screen, or lies across two screens, opens where it was left, and keeps the size it was given.
- On a screen scaled to 150% or 200% in Windows, the first window opens as large as it should, with room for the settings menu.
- In full screen on a display that is switched off and on again, the game goes back to it.
- Half-written F9 reports, left by a run that ended in the middle of one, are removed.
- A film with a damaged place plays on, its sound and picture together, where it could stand still.
- A damaged place in a music file is a moment of silence. The music ended there for the rest of the race.
- Music loops cleanly: the start of a loop sounds as it does in the music played straight through.
- No more click where a moment of sound was missing.
- A sound device you chose is found again after it was plugged into another port.
- A headset switched off while you play no longer holds up the sound as it goes.
- Notices show in front of the open settings menu, and several at once; a second one took the first away unread.
- Closing the settings menu with a button held no longer holds back the other buttons.
- The settings menu takes no controller's presses while another window is in front.
- Keyboards other than the American one show the right names for their keys.
- A steering wheel's two buttons for R2 and L2 work, so the nitrous is there in every configuration; the wheel's other buttons can be set in the controls.
- Steering wheels that report nothing until they are first touched no longer start with their pedals read as held down.
- A controller or wheel that another program was holding as the game started is tried again, also when you open the settings' page for controllers.
- A spare controller that falls asleep no longer pauses the race.
- Linux: a controller your account may not read is named in the settings also while a wheel or another controller is connected.
- Touch: a thumb that lands beside the gas takes it as it slides there, and steering goes all the way when the thumb wanders up or down.
- Phones that list a controller that isn't there show the touch controls.
- Android: restoring saves puts the ones it replaces into Save recovery, and refuses another game's.
- Android: a game that the system closed for want of memory says so on more phones.
- Android: with another window in front, the triggers bring the game back as the other buttons do.
- Play in the launcher says when the game folder's drive isn't connected and offers to look again, instead of starting a game that stops at once.
- The launcher's window fits small screens with a large scale, such as handhelds.
- Ctrl+V of a path that isn't there says so in the launcher.
- In a wide picture the pause darkens the whole race, and the bands over a course's introduction reach from edge to edge: both ended short of the sides. So does the blue of the loading page.
- The pause menu's title stays in one piece in a wide picture: "PAUSE" stood at the left, away from "MENU".
- In a wide picture the car on the page before a race ends at the menu's edge, as on the console, instead of standing out into the black beside it.
- Steering wheels: pedals you set yourself no longer count as half pressed until they are first touched.
- Steering wheels (#59): the pedals also work where the driver joins them on one axis and still lists the others ("combined pedals"), where Windows says nothing of them until the wheel is first touched, and on Linux and macOS with a G25, G27 or G29, whose clutch comes first. The Controls page shows every axis of the wheel moving, and says so if the wheel is in its compatibility mode or gives no pedals.
- Touch controls: a second thumb on a button that is already held presses it again, and a thumb resting at a button's edge no longer makes it flutter.
- If the window is replaced while the graphics card is being chosen, as some systems do at the start, the game goes on starting.
- Android: a backup of the saves that was packed on a Mac leaves none of the Mac's own small files among them.

## [0.20.0] - 2027-01-01

- This update builds the whole game once more, as at the first start; your saves and settings stay as they are.
- Linux, Mac, iPhone and iPad: everything under 0.19.2 below is new here too. That version was made for Windows and Android only.

### Added

- Two players: a second controller plays Multi Battle and Pair Time Attack on the split screen. The game said "Player 2 controller not detected" whatever was connected. The first controller to have a button pressed is player one's, the next player two's; "Second player" on the Controls page also gives player one the keyboard, or a phone's touch controls, and player two the only controller. A controller unplugged in a race is told on the screen, and connected again it goes back to its player; until then the other player ends a pause its player had opened by holding Start for a second. In 21:9 and 32:9 each player's half is drawn from edge to edge, with their gauges at its sides. Everywhere else every connected controller still drives player one's car.
- On the split screen both halves are as sharp as the render resolution you chose. The game draws one half at a time, so the pictures between the game's own and FSR 3 rest there, and come back once you leave it.
- Force feedback for steering wheels in races: the game's own forces, on wheels whose driver offers constant force. The game now reads your wheel as a Logitech G25, pedals and all, with finer steering than before. Strength (30% at first), off and reverse are on the Controls page. They start gently, and stop while the game loads, waits or is left. On a Mac, Logitech's wheels steer without them (#52).
- Android: a folder that lacks something the game needs is told before anything is copied, naming each missing file and how to get it, and a disc image in it is recognised. It copied everything first. The names may be in small letters (#46).
- Linux and Steam Deck: the downloads read Nintendo's Switch 2 controllers by USB cable (they need the system's libusb, and leave to open the controller, which the `steam-devices` rules give).
- Display settings: the game's motion blur can be turned off. That takes away the streaks while the nitrous burns and, at night, the red trails of the cars' lights. It is on, as the game has it, unless you turn it off.
- Save, Delete Data works: it lists your saves with their dates, and asks before it deletes one. A deleted save is kept under Save recovery on the settings menu's Game page, where you can bring it back until the game has saved it anew more than five times. Delete Data did nothing before.

### Changed

- "120 (AMD FSR 3 frame generation)" is gone from the frame rates. At speed it showed the bumper twice beside your car, with dark blurs on the road. If you had it on, you now get the frames drawn between the game's own, which are exact and go up to 240 a second. FSR 3's anti-aliasing and upscaling stay.
- The render resolution changes at once, while you play. It needed another start of the game.
- The aspect ratio changes at once too, and "Original" now shows 16:9 as well. Auto follows the window to another screen.
- At 2x to 4x, leaves, thin bright lines and lit windows keep their full brightness when the picture is brought down to the window's size. They came out a little too dark.
- With FSR 3 at quality, balanced or performance, textures are as sharp as the picture's full size asks for.
- Pictures between the game's own come at even steps on displays of 75, 90, 144 and 165 Hz too. In 0.19.2 the motion was uneven there.
- Pictures between the game's own are given up one step at a time when drawing them all makes the game itself late, and tried again later.
- The frame rate setting says what it does on displays other than 120 Hz, and F3 judges the frame rate by the display's.
- "Test the controllers": every button can be tried. The controllers leave the menu alone meanwhile, and B (Circle) held for a second ends the test.
- The launcher says where the unpacked disc and the compiled files go as you choose your disc image or game folder, and lets you pick another folder there.

### Fixed

- The game's own install (Options, Install) could leave the picture standing still for minutes, until it was done, instead of showing Xevious and the percentage.
- A render resolution that needs more than the graphics card's memory no longer makes the game crawl or ends it. The game draws the largest that fits and tells you, and the Display page marks the steps that are too much. Where another program takes the memory later, the game goes a step lower and says so; your setting stays, for the next start.
- On computers whose graphics chip shares the computer's memory, the higher render resolutions are judged by all of that memory, not by the small part set aside for the chip.
- FSR 3 smeared the race where it wasn't told how the scenery moves. It now follows the camera's own movement everywhere, and no longer works on the cars' shadows instead of the race, as it did in many frames.
- A higher render resolution reaches the whole picture. The race was drawn at 2x to 4x and then brought back to 1920 by 1080 before it was shown; only the speedometer, the map and the menus were sharper.
- A picture the game's own program had looked at is still shown at the render resolution and width you chose, not at 1x and 16:9.
- Widescreen: the course map stays in its place when "WRONG WAY" comes up.
- Choosing a car no longer ends the game with error code 1 (#49, #54). It happened when the next car was ready before the last one was gone: scrolling through the cars in Arcade mode, or taking the second car in the Grand Prix. The change in 0.19.1 didn't mend it.
- On a disc whose program differs from the American and the Japanese one, so that the change above can't be made in it, each load begins a moment later instead, and the last car is gone before the next is there. The log says so.
- A picture's part the renderer can't draw is left out and named in the log. It ended the game, as in #43.
- The same goes for everything else the game can ask of the graphics chip: a surface, a blend or a vertex format the renderer has not, vertices or textures that run off the end of memory, a command it doesn't know.
- The on-screen keyboard, everything that needs PlayStation Network, and a few text and font functions no longer end the game when it asks for them: the keyboard counts as closed, the network as not connected.
- The game's copy of the screen into a picture of its own is made. It ended the game.
- Downloaded music, stickers and events that are still locked, or that another program holds open, are not available in the game, and the log says why. Asking for one ended the game.
- When the game ends itself with an error, a message says so. Its window only went away.
- When the computer has no memory left to give the game, it is asked again for two seconds, and the message says that this was the reason.
- The game is no longer refused memory it still has because the free part lies in pieces.
- Memory of the game's own that was written over at its edge no longer ends it with `abort() is called`: that block is left alone, and the log says so (#49, #54).
- The log says at the start which places of the disc's program were found, and which of the mends for them are missing.
- Render resolution and widescreen work on graphics cards that can't copy depth pictures to another size (a Radeon RX 9070 XT was reported): the game stayed at 1x and 16:9 there (#53).
- Widescreen and the draw distance look for the cameras' values in the disc's own program, so they no longer depend on the disc being the USA's, Japan's or Asia's (#53).
- A render resolution too large for the graphics card gives the largest that fits, not 1x.
- At a larger render resolution or in widescreen the game no longer asks the graphics driver for something Vulkan doesn't allow (a view of a picture that is only copied).
- After the graphics driver has stopped, the game goes on more carefully each time, and starts that way with a card and driver that stopped twice in a short while. After half an hour of play without a stop the next start is a step less careful, and a button in the display settings goes back at once. The log says what the graphics card was drawing, and what the driver reports of its fault (#42 stays open).
- After the graphics driver has stopped three times in a short while, the game tries once more, drawn as carefully as it can be, before it ends (#42 stays open).
- A drawing program of the game's that is given wrong numbers can no longer keep the graphics card busy without end, which made the driver stop.
- Graphics memory running short while the game prepares its drawing ahead no longer ends it.
- A window that moves to a screen another graphics card drives, or whose driver is being updated, is drawn again. The game could end there.
- The display settings say it for as long as the graphics card can't give the render resolution or the wide picture you chose; it was said only at the start (#53).
- On Android the game no longer stands still for as long as another window (a performance panel, a chat bubble, split screen) keeps the focus: a touch on the picture and it goes on. A line on the screen, in the menu's language, says why it is paused.
- On Android the game no longer ends when the system refuses its picture's surface once on the way back from another app.
- On Android the picture comes back after a quick switch to another app and back.
- On a phone or tablet that runs out of memory, the game gives back textures it hasn't used for a while.
- Five more of the PS3's texture formats are drawn instead of stopping the game, as another one did in #7.
- An older save put back in the settings is put back once: where its request couldn't be removed, it replaced the save again at the next start, with what was played since. One whose putting back was cut off halfway is finished at the next start.
- The button that closes the menu no longer counts in the game as well.
- Android: turning the phone's bold text on or off no longer ends the game, and Android offers to keep your saves when the app is uninstalled.
- Android: the game also opens full screen after an update straight from 0.19.1 or an earlier version (#51).
- Sound: when the system changes to another playback device (a Bluetooth headset connecting), the game no longer stands still until that one is open.
- Steam Deck: in game mode the full screen box in the menu is the desktop's setting only, F11 leaves the game over the whole screen, and the screen's refresh rate is left to game mode.
- Setting the game up in Recomp Launcher, or with `--setup`, says before the disc is unpacked, not minutes later, that Vulkan 1.3 or room on the drive is missing. A folder with too long a path is named as the reason when a build fails.
- Recomp Launcher no longer asks for another disc when the drive is too full to unpack the one you chose: it says so.
- Linux: started by a program that is an AppImage, the launcher no longer takes that program's libraries for a missing graphics driver.
- Reports leave out your account name in Windows' short form (`ALICES~1`), where the home folder is reached by a link, and where the name has accents, too.
- When the game froze and Windows closed it, the launcher says so.
- "This download is incomplete" is said only when a file is gone. A file that an antivirus holds for a moment is waited for.
- The launcher starts faster from FAT and exFAT drives (many USB sticks and cards): the game's files are no longer read whole each time.
- Files that Finder or Explorer leave in the download's folder no longer have the game built again.
- Linux: the game is compiled for one C library version (2.35) instead of your system's own. It keeps starting after Bazzite, Silverblue or SteamOS go back to an earlier image, and inside a Flatpak's or Steam's container.
- Linux on ARM: the game is compiled for every 64-bit ARM processor, no longer for what the compiler takes yours to be. On some, such as the Snapdragon 8 Gen 2, that could end a game with "illegal instruction".
- The first press of Enter, or of a controller's A, does what the menu's highlighted button says, in its questions too, and a key held since the game answers nothing. It did nothing where a mouse or the program itself had opened the question. The same goes for the launcher.
- A damaged save no longer costs you your progress: the game goes on with the newest good copy kept of it, and the damaged one stays in the folder `save-history`. That includes a save a power cut left full of zeros, which the game itself didn't notice: it began anew and saved over it.
- A save whose file can't be read just then (a cloud folder's file that isn't on the computer at the moment, say) isn't taken for a damaged one: it stays as it is, and nothing is saved over it.
- Saving waits a moment for a virus scanner that is looking at the last save's copy. It failed.
- A save still encrypted by the PS3 it was copied from is recognised and kept, and a line on the screen says that it can't be used.
- The log says what the game was doing when it stopped: where in its program it was, how long it had run, the last files it read, its memory, the graphics card and the settings. The last log that ended with a stop is kept as `ridgeracer7.crash.log`, and the next start's log repeats its last lines.
- Launcher 48: moving the files folder, or unpacked discs, to another place no longer loses the rest of a file the drive couldn't read to its end. Such a file stays where it is, and the launcher names it.

## [0.19.2] - 2026-12-29

Windows and Android only.

### Added

- Pictures between the game's own at up to 240 a second, as many as the display shows. It was 120.
- Colours in the display settings: brightness, contrast, gamma and saturation, and an aid for eyes that see red, green or blue weakly.
- Sound settings: mute, which keeps your volume, also on a key or controller button of your choice; mono; the balance between left and right; and a night mode that makes loud moments quieter and quiet ones louder.
- One click for a light, balanced or best picture, and one for the least delay.
- "Test the controllers" in the settings shows each controller's sticks, triggers, buttons and battery as you move them.
- Controls page: a short force test for a connected steering wheel. The game itself doesn't drive a wheel's motor (#52).
- The frame times (F3) say what holds the frame rate back: the graphics card, the processor or the display.
- Phones and tablets: the controls drawn on the screen can be moved to where your thumbs are, and on Android the phone's motor can answer each press.
- A page for when something is wrong: `docs/troubleshooting.md`.

### Changed

- Render resolution and widescreen work on more graphics cards. Where a card can't do what you set, the game says so at the start, and F9's capture names what is in use (#53).
- Android, Adreno 830: reflections in a race are drawn another way. After the graphics driver has stopped, the game goes on with copies of what was drawn (#42 stays open).
- A phone or tablet that gets hot or saves its battery leaves out the pictures between the game's own until it has cooled down.
- The settings menu, open and left alone, is drawn only a few times a second.
- Texture packs' PNG files load faster, and screenshots and saved textures are written faster.
- The window closes at once when you quit; what is still to be saved is saved behind it.
- The graphics programs made while you play are saved when the game pauses or ends, no longer in the middle of a race. The menu's and the picture filters' are kept too.

### Fixed

- Full screen moved to another display takes that display's refresh rate.
- A settings file cut short by a power failure is taken from the last good copy, instead of leaving the missing settings at their defaults.
- A short lack of graphics memory, as when another game starts, no longer ends the game while a picture or buffer is made; a screenshot is left out instead.
- After setting a control, a trigger or button that hangs no longer keeps the controller from moving in the menu.
- Windows: PNG textures and captures work in folders with very long paths.

## [0.19.1] - 2026-12-27

### Fixed

- Android: the game opens full screen by default. Its Display page can hide or show the system bars (#51).
- Fix a crash when switching to the second car in Arcade mode by using the game's lifted archive decoder (#49).

## [0.19.0] - 2026-12-27

### Added

- The settings menu and the hint at the start call a controller's buttons by the names on your controller: View and Menu, Create and Options, Cross or Circle, instead of an Xbox 360 controller's.
- Android: the app speaks German, French, Spanish and Italian as well as English: your phone's language, or the one chosen for the app in Android's settings.
- The launcher's Update button finishes (launcher 43): the new version was put in place, but the launcher then stayed at "Unpacking and installing..." for good. 0.18.0 still does that when it updates to this version: end it (on Windows with Task Manager; restarting the computer does it too), then start the launcher again, and the new version is there.
- Music packs in one step (#9): when the launcher finds the store's `.edat` files still encrypted, in RPCS3 or copied into the game's folder, it says so and offers **Unlock the music DLC with RPCS3**, which has your own RPCS3 (the one that made EBOOT.elf) decrypt them with its licence, shows each file as it goes, and then says how many tracks the game will offer, or why it couldn't, such as RPCS3 having no `.rap` licence for the pack. DISC 2: Net DISC can then be chosen at the next start.

### Changed

- When the graphics driver stops or restarts while you play (a driver update, an overheating card, a PC woken from sleep), the game pauses, starts drawing again on the restarted driver and goes on where it was, with the settings menu still open if it was. While no graphics card is there the window waits and can be closed. Before, the game ended there and the race was lost.
- Phones and tablets: play without a controller. Touch the screen and the race's controls are drawn on it: gas and brake, held as far as you like, nitro, the gears, the steering under the other thumb, and the buttons for the menus. They follow the controller configuration you choose in the game. Their size, how solid they are, a left-handed layout and turning them off are in the settings menu, which a finger now scrolls and presses.
- The settings menu, its notices and its questions speak German, French, Spanish and Italian as well as English: your system's language, or the one you choose under "The menu's language" on the Game page. If a wording reads wrong in your language, tell us and it is corrected.
- Long texts and buttons in the settings menu stay inside the window, on small screens too.
- Phones and tablets: the settings menu leaves out what only a computer has (refresh rate modes, function keys, muting for another window).
- The game no longer drops to 30 frames a second for half a second at a time on a busy computer. Work on the graphics side that woke a thousandth of a second late cost one frame, and the game answers a lost frame with fifteen slow ones.
- A single late picture is now just that. The game answered each one with 15 more at half the rate; it still does so on a computer that is late again and again.
- No more short stops the first time a course is raced: the graphics programs of 20 courses are prepared as the game starts, not four courses'.
- On a computer busy with other programs, the threads that keep the game's sixty pictures a second wake on time far more often: they no longer hand their processor core to other programs just before they need it.
- Loading: the game's data is read from the disc copy ahead of time, going by the game's own list of what it loads next, and the menus' data already while the game starts. What is read is unpacked by code made for your computer, byte for byte the same as the console's.
- Starting: the game's program is loaded while the disc's files are checked, and the log says how long each part of the start took.
- Saving, listing replays and looking for downloadable content no longer hold up the game's other threads while the disk is at work.
- A frame no longer waits up to 5 ms longer than it has to when the graphics side finishes just after the game looks.
- The renderer does less for each thing it draws: pieces of a car or the track that share textures share their set-up, a picture the game draws and then uses as a texture is used where it is instead of being copied, and a picture the game reads back is copied only where it was drawn.
- Things drawn one after another with the same settings are prepared once, and models, lists of triangles and textures that have not changed are found again with less work.
- The first moments of a new scene, such as the start of a race, take much less work to draw.
- Reflections are drawn and used in one place on the graphics card instead of being copied together first.
- Computers with four or more processor threads prepare each frame's graphics on two of them instead of one, which gives a higher frame rate where that work was the limit, as in a race with many cars.
- The graphics card is told more exactly what has to wait for what, so it can prepare the next pieces while it still draws the last ones. Phones' graphics chips are built to work this way.
- The game's shaders are less than half the size they were. Scenes that need no alpha test, and the widescreen adjustment at 16:9, are drawn with shaders that leave them out.
- The game's own code does less: functions no longer save and reload registers nobody uses, and calls go straight to their target. The sound and effects programs likewise.
- The reverb, resampling, volume ramps, mixing and engine sounds take less processor time, with exactly the same sound.
- The light trails behind the cars and the other effects take less processor time, with exactly the same picture. A frame's small background jobs that start one another no longer wake a new thread each time.
- Loading in the Japanese version uses the same faster memory bookkeeping as the USA version.
- The window no longer shows the same picture again and again between the game's frames, which spares the graphics card on fast displays and with vertical sync off.
- FSR 3 and its frame generation prepare their work once instead of in every frame. SMAA and FSR 1 give their memory back a few seconds after they are turned off.
- Texture packs are read by several processor cores, behind the game's own work, and large pictures are copied in the background. Computers with less than 16 GB of memory keep fewer replacements in memory at a time.
- Compressed textures stay compressed on graphics chips that support only some of their formats.
- Letters already drawn are kept, instead of being drawn from the font each time.
- ARM computers and phones: textures, vertices, sound and films use the processor's vector instructions, as on other computers.
- Windows 11: the game asks not to be slowed down while its window is covered or another window has the focus.
- Linux, Android, macOS and iOS: the threads that make the picture ask the system for a higher priority.
- Building the game for the first time uses all of your processor's cores from the first step on, and more files are compiled at once where little memory is free. After an update, far fewer files need compiling again when little has changed in them.
- Android and Windows: the downloads leave out compiler files the game never uses.

### Fixed

- The game could end with "a write at guest address ..., which is not memory the game has" after some minutes, when two of its threads wrote to the same piece of a texture's memory at the same moment for the second time (issue #50).
- A rare crash while a race was loading ("a read at guest address 00000008"). Two of the game's threads could use its list of textures at the same moment; a busy computer made that likelier than it was on the console.
- Two of the game's threads could also load pictures into the same place, or miscount them, while a race was loading: a wrong picture, or memory that was never given back.
- A texture that changed at the same moment as another one was being drawn could stay the old one.
- After a draw the graphics driver refused, the next one could get the wrong textures.
- Three of the game's shaders, which move meshes by their bones, skipped that work.
- In Windows builds made with Microsoft's compiler, some of the game's 3D calculations could lose part of a sum.
- A film's pictures or its sound could, rarely, be corrupted when two threads used the decoder at once.
- A damaged or too large picture in a texture pack is skipped once, instead of being looked for all session.
- The log names ARM64 Linux boards instead of calling their processor unknown.
- When another program (a virus scanner, a cloud folder, a backup) holds several of your saves, the message names them, those very deep in folders too. Of more than three it names two and says how many more there are.
- Sound: on a Bluetooth headset whose microphone is in use, and other devices of a low sample rate, music and voices no longer have a harsh hiss or ringing over them. Every other device sounds exactly as before.
- The time beside an earlier save no longer changes by a second from one look to the next.
- A save that can't be written (a full drive, a folder that can't be written to) is told on the screen, with the reason and what to do.
- The first time you start the game, its language is your system's, if your disc has it. It was always English. A language you have chosen stays.
- Android: a new installation pauses the game while another app is in front: in split screen, under the notifications, on a call's screen. It goes on when you are back. "Pause when another app is in front" in the menu turns this on or off.
- Phones and tablets: the hint at the start and the list of keys name what a phone has (Back, a controller's Back + Start) instead of F1 and F11. Back opens the menu and no longer also leaves the game.
- Steam Deck: in game mode the game starts full screen. Its small window was enlarged and blurred.
- When the game stops with an error, the launcher offers "Save crash report": one file with the logs and your newest F9 capture, to send with a report. Nothing is sent by itself.
- Android: another game's folder is refused after its first bytes, with its name. It was copied whole first.
- A save of several files, one of which another program held while the game loaded it, is written again only once that file has been read. Another file of it read was enough, and the next save went over the one the game had not got.
- When a file can't be written while the disc image is unpacked, the message gives the system's own reason.
- A game folder, or a file in it, that another program has open or that isn't yours to read is named as that. It was called damaged, or a folder without a PS3 game.
- After later updates the game is built again only when its code has changed. This update builds it once more.
- The launcher's download line and building time are wholly in German, French, Spanish and Italian. The time left was in English.
- The launcher calls a disc image damaged only when it is. A full drive or a folder that can't be written to is named for what it is.
- Windows: a download or update in the launcher that breaks off goes on where it stopped. It began again from the start.
- The launcher finishes an update that was cut off (a power cut, say) the next time you start it, and its leftover folder of over 1 GB is removed. A "Play ..." file to start is always there.
- The launcher waits longer for an antivirus that is still reading the game it has just built, and tries once more when one is in the way, where the build used to fail.
- The launcher says so when its folder is on a drive that was taken out during a build, or when the drive with the temporary files is the full one.
- Building leaves less on the disk: the recompiled code goes once the game is built (not on a Mac), and on Linux no second copy of it stays in your home folder.
- "Room on the disk" in the launcher also shows the download itself and what updates that didn't finish left beside it, which can be removed there.
- The launcher's line on which file to choose is in German, French, Spanish and Italian too.
- Windows: the game starts a little sooner.
- Windows: a disc image is unpacked into a very deep folder too (a cloud folder, a download several folders down). The message was that the drive may be full.
- Windows: a file with half a character in its name (rare) no longer ends the program when it lies in the game's folder.
- Linux: building the game takes less time and much less room.
- Android: a phone that goes off just after copying or building no longer leaves half a game that counts as ready. A game that isn't whole is built again, and the old copy goes only once the new one is safely stored.
- Android: "Remove or rebuild the game". Remove frees the space of the disc's copy and the build; Rebuild makes the game again from the copy that is there, for a game that doesn't start. Your saves stay either way.
- Android: when memory is short and Android ends a part of the build, that part is started again, up to twice, instead of the whole build stopping.
- Android: a copy of the disc that was cut off or stopped goes on from the files it already has when you choose the same folder again.
- Android: a copy or a build that was cut off is told of when you next open the app.
- Android: Rebuild counts the space the old build gives back, so it is no longer refused on a phone where the game fits.
- Android: Play pressed right after leaving the game, or twice, works. The new game could be closed together with the last one.
- Android: plain messages, with what to do, when the game has to be built first, when an SD card or USB drive is taken out during a copy, and when the phone doesn't give the app its storage. In that case the app asked for the game again; it now says that your game is still there.
- Android: a saves file that was cut off while it was copied is always refused, and your saves stay as they are. One cut exactly between two files was taken for whole, and the saves after the cut were gone from the game.
- Leftover files of up to 100 MB in the data folder, from a game that ended while it saved its compiled shaders, are removed.
- The download has the full licence texts of the Vulkan headers.
- The screen may turn off, as in other programs, once the game has been paused and untouched for a minute: its menu is open or it waits behind another window. The game kept it lit, on a phone until the battery was empty. The game and its sound wait where they were.
- Android: the phone's screen is asked for the rate of the game's pictures, 60, or 120 with one put between each two. A 90 Hz screen can then show 60 evenly, and one at 120 Hz needn't refresh twice for each.
- Saves: a save that a virus scanner, a cloud program or a backup has open is waited for (two seconds at most). If it is still held then, the game is told that it can't be read, not that there is none, the save is named on screen, and nothing is written over it before the game has read it. Before, the game started a new save, which then took the place of yours. A replay left out of the list for the same reason is named too.
- Linux: started from a launcher that is an AppImage (Quiver's Linux download), the build and the game no longer get that launcher's own programs and libraries, and an update uses the system's curl and tar, not ones packed in the AppImage.
- Linux: the bundled compiler ignores a developer's include and library settings (CPATH, LIBRARY_PATH, Nix's, ZIG_LIB_DIR), which could make it build the game against the wrong headers; build.log says when it left one out.
- Linux: when the system's security rules (SELinux, AppArmor) refuse to start the bundled compiler from where the download was unpacked, the message says so, instead of saying the file isn't marked as a program.
- Bazzite and Fedora Atomic: without Vulkan, the launcher suggests rpm-ostree, as dnf can't install there; and a disc kept in the download folder is still found after the folder is moved, though /home is a link there.
- A game that gets ahead of its SPU work no longer stops: on a slow or hot phone the course select piled up more than 32 SPU tasks at once and the game closed with "a 33rd task" (#42, "crashes only when not screen recording"). v0.17.7 made room for 128; now a new task waits for one of them to end instead of being refused, and the log says when that happens.
- A start that waits for ever on a disc file the game won't take now stops after ten seconds with which file and why, even while the game reads other files meanwhile or asks for two files in turn: one read of any other file used to restart the count, so the window could stay black with nothing said (#2).
- Music packs copied from RPCS3 as they are (#9: the `.edat` files and a `.rap`, DISC 2: Net DISC greyed out): the message at the start now names the pack's content ID and its licence, and says that a `.rap` copied into the game's folder can't be used there, only by RPCS3. `qilin dlc`, when RPCS3 can't decrypt a file, says whether RPCS3 holds that file's `.rap` and where a copy of it is.
- Phones, tablets and iPads: leaving the game for another app or the home screen stops it properly. The picture, the sound and the game's time stand still, your settings are written at once, and the game goes on where it was when you come back. The system's message that the app is leaving didn't reach the game before.
- Android: closing the app from the list of recent apps gives the game up to five seconds to finish what it is writing, instead of one.
- Plainer words for another version of a disc: it isn't officially supported, and the launcher and the texts say so.

## [0.18.0] - 2026-12-25

### Added

- Steering wheels: a PC wheel that SDL has no gamepad layout for steers as the left stick with no dead zone, its buttons and paddles work as a pad's, and its pedals accelerate and brake, part way too, in every controller configuration of the game's (A to E). Made from the layouts wheels report and tested without one: reports are welcome.
- **Save recovery** on the menu's Game page: each save's five latest previous copies, with their dates, and a button to put one back at the next start. The save it replaces is kept as a copy first.
- F12 saves a screenshot of the game's picture, at the resolution it is drawn, in the data folder's `screenshots` (unless you use F12 as a control).
- The menu's Game page has **Open the data folder** and **Copy details for a report** (the version, the graphics card, and the settings you changed; none of your names).
- After the computer slept, the game waits with the settings menu open; the Display page can turn that off. Two more pauses can be turned on there and on the Controls page: while another window has the focus, and when a controller is disconnected.
- The window opens where you left it, maximized if it was.
- Share, the four paddles and the touchpad of controllers that have them can be bound to controls.
- A `gamecontrollerdb.txt` in the data folder is read, for controllers SDL doesn't know.
- Android: **Back up saves** and **Restore saves** in the app, to and from a zip that also takes a PC's saves.
- Linux: a controller that is connected but that your account may not read is named on the Controls page, with what to install.
- Android: the disc's copy and the game's build have a **Stop** button, a build that was stopped goes on where it was, and a notification says when either is done.
- Android: why the game ended is said when Android closed it for want of memory, it stopped answering, or it failed. The app has an icon, and a device without Vulkan 1.3 is told the version it has.
- The launcher is new (40): the big files can go to another folder or drive, split disc images are joined, the window speaks German, French, Spanish and Italian, and a stopped download goes on where it was. The first start after this update compiles the game once in full; later ones recompile only what changed.
- **Menu size** on the menu's Display page, 75 to 200%. The menu also follows the display's own scale when its window moves to another one.
- **Extra sound latency** on the Game page, up to 100 ms, for a computer whose sound crackles. It is off unless you set it.
- A button on the Display page puts the picture settings back to their defaults, asked first. The window, the display, the graphics device and the menu's size stay as they are.
- A button on the Game page saves a screenshot, for a phone or a controller without F12.
- Linux and macOS: after a run that stopped by itself, the next start says why and where its log is.
- The game says on screen when it is drawn by the processor for want of a graphics driver, and the Display page says why when the chosen graphics card isn't the one in use.
- The log says which system, processor and memory the computer has, and which settings aren't at their defaults.
- The mouse cursor hides after three seconds without the mouse over the game's window, and comes back when it moves, clicks or scrolls, or leaves the window.
- The launcher takes a decrypted PS3 disc image as well as the disc's folder (asked for in #46): an `.iso`, or one split in parts (`.iso.0`, `.iso.001`, `.iso.66600`). It is unpacked once, with `EBOOT.elf` made by RPCS3 and the fonts copied from it when RPCS3 is beside the image. `qilin extract <disc image> --out <folder>` does the same from a command line. An image that is still encrypted is recognised and refused.

### Changed

- Android: the game's code is compiled several files at a time, as the device's cores and free memory allow, and an app update compiles only what it changed.
- The downloads are smaller: no debug information in the Linux one's libraries, no symbols in the Windows one's programs.
- The hint with the driving keys is shown at the first start only; the Controls page has it at any time.

- Every push checks the whole history for game data and lifted code, and that a download has every header the game's build needs. The Linux checks keep compiled files between runs, and the Android app waits three hours for the release it belongs to.

### Fixed

- Windows: signing out or shutting down ends the game properly: the save being written, the settings and the pipelines made are finished first. Windows never told the game before.
- A crash waits up to two seconds for a save that is being written.
- Windows: a read-only settings or save file that can't be replaced after all (another program holds it) stays read-only.
- macOS and iPad: saves and settings are written through to the drive itself, so a power cut right after a save doesn't lose it.
- A window the system refuses a picture for a moment (a display switched, a driver restarting) is asked again for ten seconds before the game stops.
- A graphics card out of memory for a moment is given back what isn't needed and asked again before the game stops. The settings menu could also run out of its own small share.
- A second damaged settings file no longer replaces the copy kept of the first one. Where no copy can be kept, the file is left alone and the menu says that nothing is saved.
- A settings file left empty or full of zeros by a power cut is replaced by the last start's settings.
- A control waiting for its button takes none pressed while another program has the keyboard.
- Going from one graphics card to another and back no longer makes every pipeline again: each card keeps its own file.
- The window can't be made too small to use the menu in.
- The Mac download tells Finder it needs macOS 14.5, where it said 13.3 and the first build then failed.
- The recompiler took a jump table's size from a comparison whose branch could still reach the jump. No table is trusted on that ground any more.
- Android: a disc folder in an online app (Drive, OneDrive) is waited for until its list is whole, and a file that came through cut short is said instead of being kept.
- Android: too little free space is said before the disc is copied or the game built, not after; a compiler Android ended for want of memory is run again on its own.
- Windows: the game opens files in folders deeper than 260 characters where Windows allows long paths.
- After the computer slept, the game's clock no longer jumps by the hours it slept, and the vertical blanks of that time no longer come all at once.
- The game's picture and sound go on while its window is dragged or resized on Windows.
- Pressing Back and Start together opens the menu without the game seeing either press, and Start closing the menu isn't seen by the game.
- Sound: a device unplugged or changed is noticed within half a second, and opening the new one no longer holds the game up; after a stall the sound keeps a little more in hand for a while instead of stalling again.
- Two displays, sound devices or graphics cards of the same name are numbered in the menu, and each can be chosen.
- Closing the game's console window, Ctrl+C, or logging out ends the game as closing its window does: the settings, the save being written and the pipelines made are kept.
- The settings file is only written when something changed, and one you edited while the game ran is kept as `ridgeracer7.ini.edited` instead of being written over.
- Out of graphics memory: the game stops with what to do, and the next start draws at one step less of the render resolution.
- Memory or a thread the system refuses for a moment is asked for again for two seconds before the game stops for it.
- A stop shows a message box when the game was started without a console, saying why and where the log is; a second thread's crash no longer mixes into the first's report.
- AMD FSR 3 is offered only where the graphics card can run its passes, and FSR 1 keeps to its limits; a driver without them could crash.
- A window whose picture stops reaching the screen is noticed, said in the log, and its images made again.
- Temporary files left by a write that never finished are removed from the data folder.
- The frame rate's 120 (interpolated frames) draws a frame between each two of a race's: it did for about one in twenty, and the rest of the race was at 60. The game shows two surfaces in turn, and what it drew on the one wasn't taken for the same thing on the other.
- With interpolated frames (120), wheels and whatever else turns fast keep their size in the frames between the game's own. Each number of a model's matrices was averaged with the last frame's, which shrinks what turns: a wheel to 0.71 of its size at a quarter of a turn a frame, to nearly nothing at half a turn. It is now turned by half the angle.
- A start with an `RR7.DAT` of the wrong size, or one that can't be opened or read (a cut-off or changed copy, a drive removed), stops after ten seconds and says which file and why. The game asks for the file for ever, so the window stayed black, and the log said nothing after its "game data" line (#2).
- Downloadable content (#9): music copied into `dev_hdd0/game/BLJS10001/USRDIR` without the package's `PARAM.SFO` no longer leaves **DISC 2: Net DISC** greyed out for that reason alone. Files that are still encrypted, or in a folder the game doesn't read, are named on screen and in the log at the start, with what to do. An encrypted track is no longer offered: choosing it stopped the game.
- `qilin dlc` finds the content under any game's folder in RPCS3, or in a plain folder of `.edat` files, uses copies already decrypted with RPCS3 (`.edat.unedat`), and no longer waits for ever when RPCS3 asks for a file's key.
- The log says when 32 or more SPU tasks are at work at once, how many wait and which programs they are (#42).
- Course loads stall less: the game's heap finds a new or freed block's place in its list of blocks in use through an index, not by walking the list (thousands long) from its start. The lifted code still makes the walk's last step, so every result is the game's own. In three runs each, the first course load's longest frame went from 33.6, 27.3 and 33.4 ms to 28.0 ms and two under 25 ms, and the heap left that frame's profile (4 to 7 of about 20 samples before). `RR7_HEAP_INDEX=0` turns it off; `RR7_HEAP_CHECK=1` also walks each list and compares.
- The RSX's memory is made resident when the game sets the RSX up (about 25 ms, while it first loads), instead of a 4 KB page at a time where the game first writes it: the first course load had about 8,900 page faults in its longest frame, now about 700. That frame was no shorter in the one run measured: the time is spent elsewhere there. `RR7_PREFAULT=0` turns it off.
- An F9 capture's pictures are made into PNGs on the file thread with the archive, no longer on the main loop's thread (it polls and presents): each of the four took about 66 ms there at 1920x1080, between the frames being captured. The archive is the same, byte for byte. The pictures kept for it are held to 96 MB; past that the rest are made into PNGs as they are taken, as before, and the log says so once.
- The settings (F3, F11 or Alt+Enter, closing the menu, the window's size) and F9's capture archive are written on a thread of their own. Each write ended with a disk sync on the thread that polls the window and presents, so the picture stopped for as long as the disk took (tens of milliseconds, far longer for a capture's frames on a busy disk). A failed save or capture still says so on screen. The game's exit, a quit from the menu and a fatal stop wait for what is being written.

- Loading a course stalls less. The game's memory copy (its C library's `memcpy`, called from 882 places) runs as the computer's own instead of instruction by instruction; a texture's memory rewritten by the game is made writable all at once, not one 4 KB page per fault (1,355 faults in one 33 ms frame of a course's load, now 12); and render targets whose memory holds a single colour (all of a race's first nine) are cleared on the GPU instead of being copied in. Over the same route, frames more than 25 ms apart went from ten to three; the course's own load gap from 39 ms to 28 ms (one run each).
- A course's first frame no longer spends about a millisecond on each new render target's memory (nine for a race's start, 8 ms): render targets now take their memory from large blocks, as textures do. A race effect's pipeline is built in too (476 ms when a draw first needed it); the list holds 114.
- Points drawn by a vertex program that writes no point size are one pixel wide on GPUs with `VK_KHR_maintenance5` (nearly all), as on the console; their size was undefined in Vulkan, a validation error.
- The menus' scrolling text, which the game redraws as pictures every frame or so, uploads only the rows that changed, and linear 32-bit textures are copied to the GPU as they are; a film's new pictures are no longer hashed on the renderer's thread before they are uploaded.
- Films and compressed textures cost far less to put on the GPU. A film's picture planes (one byte a pixel) were widened to four bytes each before upload, and every DXT1/3/5 texture was unpacked to four bytes a pixel on the CPU; both now go to the GPU as the game holds them (DXT as BC1/2/3 where the GPU takes those, as every desktop GPU does). On the same route through the menus to a race, 4.4 GB of texture uploads became 0.9 GB and texture decoding 522 ms became 116 ms; loading Rave City Riverfront decoded 90 ms of textures in one stretch, now about 1 ms, and the longest frame there went from 58 ms to 33 ms. `RR7_DECODE_TEXTURES=1` (or `QILIN_NO_BC=1` for the compressed ones) brings back the old CPU decode.
- Polygon offset (decals, road markings, shadows laid on the track) is as strong near the camera as far from it: on GPUs whose depth buffer is a float one (most), Vulkan counts the game's offset in units that halve at each halving of the depth, so close-up surfaces got half, a quarter or less of the offset the console gives them and could flicker through. Where the driver has `VK_EXT_depth_bias_control` the unit is the console's 24-bit one everywhere; where it hasn't, the log says so.
- The depth range the game sets with its viewport (`cellGcmSetViewport`'s min and max) clips what lies beyond it, as on the console, instead of everything up to the depth buffer's limits being drawn.
- Draws the game asks not to be clipped at the near and far planes (it turns that clipping off for every draw of its menus, where it was looked at) are no longer clipped there: their depth is clamped, as on the console, where the GPU can (nearly all).
- Draws with the RSX's signed blend equations (`FUNC_ADD_SIGNED`, `FUNC_REVERSE_ADD_SIGNED`, `FUNC_REVERSE_SUBTRACT_SIGNED`) no longer stop the game: they are drawn with the unsigned operation of the same direction (the console's half-bias of each colour can't be given to the GPU's blending), and the log says so once. On a 16-bit float surface the constant blend colour is taken from both blend colour words, as halves.
- The attract demo, the title and the loading screen's minigame no longer compile 6 pipelines while they draw (up to 44 ms each, on a first run): the built-in list now holds 113.
- Blending by a constant colour (`CONSTANT_COLOR`, `CONSTANT_ALPHA` and their "one minus" forms, with the game's blend colour) is drawn; such a draw stopped the game.
- A film or the music no longer waits for the game's loading of another file: each file has its own lock now, where one lock over every file held a film's read behind a 2 MB load for 1.5 s on a busy disk. Opening a file no longer holds up the other files' reads either.
- The log is written by a thread of its own: a line written to a busy disk could hold the thread that said it for seconds (the picture stopped for about 3 s at regular points, and the sound's thread once woke 3 s late).
- The first Arcade race on Rave City Riverfront, and the menus before it, no longer compile 24 pipelines while they draw (up to 16 ms each): the built-in list the game makes ahead at its start holds 107 now.
- Writing a save (its history copy, its files and their syncs to the disk) no longer holds one of the two PPU threads for its whole length: the game's other threads, its sound and films among them, run meanwhile, as on the console.
- Two threads stopping at the same moment no longer write two "stopped:" reports one after the other into the log: the first one holds the log to the end.
- The pipeline cache is written as the program ends (the window closed, the menu's quit, the game's own exit). It was written only once the game had made no new pipeline for three seconds, so those of a race quit soon after it began were compiled again, stuttering, at the next start.
- Music and films in 5.1 sound had their channels in the wrong places: the subwoofer got the right surround and the left surround the bass. They are in the right order now, in stereo downmixes too.
- Films no longer use up the game's working memory a little at each play: a long attract loop no longer ends in a stop.
- A render resolution above the window's is now averaged down when it is shown, rather than one sample a pixel, so supersampling smooths the picture instead of shimmering.
- Changing the volume, or the game being muted when its window loses focus, no longer clicks.
- Saving over a save with the "recreate" modes clears the files the old save held, as the console does; quitting while a save is being written waits for it to finish.
- Buttons tapped between two of the game's pad reads are no longer missed.
- The sound device chosen by name is taken back when it is plugged in again, rather than staying on the default.
- The window fits the screen it opens on; Alt+Enter on the keypad toggles full screen too; a refresh-rate change on another display no longer rebuilds the picture.
- With variable refresh rate and vsync off, frames are presented without waiting.
- The menu's confirm and cancel buttons follow the "enter button" setting; resetting the settings asks first; identical controllers are numbered.
- "Original" in the settings restores the console's draw distance as well, and leaving it brings yours back.
- Screenshots are marked as sRGB, so viewers show their colours as the game did.
- Settings and saves written through a link, or over a read-only file, are written to the real file and keep its permissions.
- On Android: a phone with no file picker says so instead of closing; exporting the log works on storage that can't truncate; changing the system language or font size no longer restarts the game; a disc imported again is recognised by its program rather than by its file times.
- The build script asks for the game again when it has moved, rather than stopping, and remembers a relative game path as a whole one.
- Screenshots (F9) are compressed PNGs, a fraction of the 6 MB a 1080p picture took stored uncompressed.
- The window opens at the size it was left at, rather than 1280 by 720 every time.
- On Android, copying a disc and building the game go on while the player uses another app or the screen is off: they run as a foreground service with a notification, and keep the phone's processor awake.
- A film's or the music's frame that can't be decoded is now said in `ridgeracer7.log` (FFmpeg's own message, and for the music which track and where in its file); it went only to a console no player sees.
- Development aids: `RR7_ERRORS` logs the libraries' error codes too (the music decoder's, the films', saves', game data's), not only the kernel's; `RR7_SAVE_FRAME`'s pictures are written off the RSX's thread, so a slow disk no longer holds the game's flips while one is written.

## [0.17.7] - 2026-12-22

- Improve PS3 disc identification, runtime settings, and launcher stability.
- Keep the SPURS, audio, and launcher regression tests portable across supported Windows, Linux, and macOS builds.
- Redact local profile paths in crash reports and GPU captures.

## [0.17.6] - 2026-12-20

### Fixed

- Select the fragment shader that matches the texture bound by the game when a sampler switches between 2D and cubemap, avoiding the renderer stop reported in #43.
- On Android, export the latest or previous game session log alongside the build log. This helps diagnose the crash reported in #42.

## [0.17.5] - 2026-12-19

- Reduce CPU overhead in the RSX renderer, texture decoding and draw submission.
- Improve audio work, movie decoding and frame pacing.
- Apply the selected fullscreen refresh mode before creating the first swapchain and keep CRT scanlines aligned with the original raster.

## [0.17.4] - 2026-12-18

### Fixed

- Fix a GCC build error in the controller gyro sample check.

## [0.17.3] - 2026-12-18

### Fixed

- Tests: `qilin_padtest` runs on SDL's offscreen video driver by default, so a plain `ctest` on a desktop shows no window and takes no focus (skipped, exit 77, where Vulkan has no `VK_EXT_headless_surface`, as with most Windows drivers); a real window only with `QILIN_WINDOW_TESTS=1` or `QILIN_REQUIRE_GRAPHICS`, which CI's Test steps set.
- Scripts: the packaging scripts clear `CDPATH`, so with it set a relative `cd` no longer goes to a folder of that name elsewhere or prints the folder into a path (`$(cd ... && pwd)` held it twice); a new test, `ridgeracer7_shell_syntax_test`, parses every shell script with sh and bash (bash alone for bash scripts)
- Renderer: on a GPU without them, a draw with user clip planes is drawn unclipped, polygons drawn as lines or points are left out and stippled lines drawn solid (each said once in the log), instead of the game stopping; a texture border colour Vulkan has no standard one for is drawn with the nearest of black, white or transparent, and the border colour now applies to every clamp-to-border wrap mode; 32-bit float surfaces aren't blended, nor float textures filtered, where the GPU can't; a surface's picture copied into a texture whose image was a replacement's size is copied into one of its own size; kept vertices are written in place or copied by how their block was made (a later arena in other memory changed it for blocks made before); an arena grown for one large draw shrinks back after a minute unused; FSR 3's shared objects are freed when making them fails part way (the next frame wrote through a null mapping); a fragment program running off the end of memory is refused.
- Texture packs: a replacement larger than the GPU's images is left out with a note; replacements read are kept within 1 GB, those drawn longest ago read again when next drawn; a texture the game keeps rewriting (a film, a reflection) stops being dumped after a few, instead of a new PNG at every change.
- `ridgeracer7.ini` saved as UTF-16 (Notepad's "Unicode") or with CR line ends reads as written, instead of every line being refused and the defaults written over it; the `.bad` copy keeps the file's own bytes. The `match_refresh` checkbox is greyed out where it does nothing (vsync off, or variable refresh), as its comment now says.
- A save cut short (its description there, a file of it missing) is an error the game is told of, instead of stopping the game at every start.
- The system: thread-local storage of threads that have ended is used again (each thread, and the films' and callbacks' threads, took new memory for good), and none is lost on a thread refused for want of a stack; the 4 GiB of guest memory has a guard after it, so a read or write off its end stops with that said rather than reaching the host's memory; `cellSpursAttachLv2EventQueue` with a queue that isn't one, or a port past 63, answers an error; `cellFs` and the video and sound output calls refuse output pointers that run off the end of memory; the summer-time setting moves the clock an hour, not a minute; `cellGcmSetTile` answers a bad index or alignment with the library's errors; the RSX stops with a message on a command whose arguments run past the mapped memory, and the command-buffer callback's count no longer wraps.
- F9 twice in one second: the second capture gets a name of its own instead of "couldn't be written"; the capture and settings banners stay inside an iPad's safe area; the sound device list is asked again each time it opens (a headset plugged in later now shows); a font that is there but can't be read says so, not that it is missing; the Original display text says Original lasts until the game closes.
- `Play Ridge Racer 7.bat` remembers your game folder once it checks out (a build that then failed asked for it again), and no longer says "The build stopped" when the game itself ends with an error code.
- `qilin`: `dlc --to` or `--rpcs3` and `decrypt --rpcs3` with nothing after say so, and `decrypt` without its two folders says what it needs; `qilin data` names an unreadable folder or file. `ridgeracer7_shader_check` uses the renderer's pipeline layout (with the fragment programs' push constants) and skips (77) on a machine with no Vulkan 1.3 device. `tools/check/validate_shaders.py` says when its output folder can't be made or written.
- Development aids: `RR7_PROFILE=0` is off, and a range that doesn't read is said; `RR7_SAVE_SHOWN` counts flips, not interpolated frames; `RR7_FRAME_TIMES` no longer counts a gap of 0 outside its table.
- Documentation: the README says every gamepad plays together, where `--flash` works, and what texture packs keep; `docs/runtime.md` lists `QILIN_VULKAN_LAYERS`, `QILIN_NO_PRESENT_WAIT` and `QILIN_NO_DYNAMIC_BLEND`; the roadmap's settings-menu description matches the menu.
- Texture packs: reloading the packs, or changing their folders, while a draw had a replacement ready no longer copies a freed picture (a crash or garbage texture): the packs are updated before a draw takes its replacements.
- The renderer stops with a message instead of reading outside the game's memory for an index or vertex array past its end, or an index range of 2^32 vertices; a vertex attribute of more than four components is refused instead of writing past its run; a draw on a surface of no width or height draws nothing (a clear of one already did); FSR 3's motion vectors no longer keep a freed buffer when the draw arena grows; its motion pipeline's objects are freed when it can't be made; the log's "FSR 3 is off" reason reads right ("this GPU has vkCreateSampler" was said of a failed call).
- Start-up: `ridgeracer7 --help` and `--version` answer instead of taking `--help` for the game's folder; `--flash` goes before or after the game; an unknown option or `--flash` with nothing after it is named. A `--flash` folder without the PS3's two fonts is refused at once, and with none found the game says how to get them before its window opens (it stopped at its first text, pointing to a docs file a download hasn't).
- Settings menu: a controller turned on after the start can move around the menu; the Controls page says every connected controller plays (it said only the first); turning vsync on or off in full screen picks the full-screen mode again; Original says that the render resolution and widescreen shape change at the next start.
- Controllers: the triggers (L2/R2 as buttons) and the left stick as the D-pad press at half travel and let go a little below it, instead of at one line: a stick or trigger resting near half travel no longer chatters and skips a menu's cursor along.
- Keys are named by the keyboard's own layout in the settings menu, the start hint and the driving help (an AZERTY keyboard's key at Z's place shows as W, a QWERTZ one's as Y); `ridgeracer7.ini` still keeps the key's place, so the file reads the same on any keyboard.
- The log: the controller and display notes ("controllers: none found", a pad SDL can't use, the settings' display not connected) go into `ridgeracer7.log`, which F9's capture and bug reports carry, not only to a console a launched game hasn't.
- `ridgeracer7.ini`: a misspelt section's error says how many settings under it went back to the default (it said "1 line"); the comments put `anisotropy` under its own description, say the sharpness is below fsr3, and that full screen can switch to a multiple of 60 Hz.
- `qilin lift --out`: an SPU program's file left by an earlier lift that found more (`spu_pNN.cpp`) is removed like the PPU's, instead of being built; a folder it can't make is said at once; a refusal reason without ": " keeps its first letter.
- Tools: `tools/analyse-game.ps1` reads qilin's output as UTF-8 (the Japanese disc's title came out garbled), writes a step's file even when empty, and goes on after `shaders` says some programs can't be translated yet; `package-macos.sh` builds the iOS kit in its own folder (with `BUILD_DIR` set it configured the Mac's for iOS); the Android APK's version code reads `1.08.0` in base 10 and refuses parts over 999; its self-test clears the last run's log first (an old SELFTEST OK passed it) and says when no package was installed; the packaging scripts no longer ship an empty README when a template can't be read; `fsr3_sdk.py --pin` keeps the licence file in its table; `package-android.py` takes the NDK's Linux toolchain by name.
- The launcher's check (`qilin identify`): a game folder inside a folder whose own name has a parenthesis ("D:/Games (PS3)") holding two game folders named them wrongly ("(PS3) itself, and more than one ..."); a copy whose `PS3_GAME` has no `USRDIR` (cut short) is said to be incomplete, where it said to choose the folder holding `PS3_GAME`, which had been chosen; a disc file that can't be read (another program holds it, its permissions) is said so with the system's reason, not called empty; one folder entry that can't be looked at (a link to somewhere unreadable) no longer ends the search for `EBOOT.BIN`, `PARAM.SFO` or `USRDIR`; run wrongly with `--json`, it still answers in JSON.
- `qilin` given `EBOOT.BIN` or `.` from inside `USRDIR` found nothing beside it (EBOOT.elf, PARAM.SFO): their folder was taken to be "". A file given instead of the game folder is checked by its first bytes, not read whole (a 5 GB `RR7.DAT` was read into memory to say it isn't a program).
- `qilin dlc`: when RPCS3 can't be started, the encrypted copy is no longer left in the port's content folder, where the game found it and stopped on an encrypted file; one unreadable entry in RPCS3's content folder no longer ends the copy early.
- `qilin`: an option missing its value says so (it said "unknown argument --json"); an option the command doesn't use is refused instead of being ignored (`imports --json x.json` wrote nothing and said nothing); `qilin --help` prints the usage and exits 0; the usage lists `shaders --disasm --out` and `lift --pc --registers`; `shaders --out` reports a write that fails as the file is closed (a full disk), and a folder it can't make; `archive --files` lists the archive for a program given without `RR7.DAT` beside it, and a size that differs is said after the listing.
- `qilin` on damaged files: an SPU program whose name note is an empty (NOBITS) section is no longer read through its offset, past the end of the file; a sound bank with a byte rate of 0 is refused (`qilin data` printed "inf seconds"), as is a PCM format whose rate times block size wraps past 32 bits; a SELF whose two sizes wrap says the two sizes, not their wrapped sum.
- Loading a save the game answers "that's all" for (OK_LAST) no longer stops the game when the save isn't there, and saving with that answer writes the description without calling the game's file function with nothing set up.
- Films: a picture or sound decoder handle that isn't open (closed already) is answered with the library's argument error instead of stopping the game, and two closes of one decoder no longer join its thread twice. Each film's three threads give their guest stacks back when they end: every film kept 384 KB of the 254 MB for threads' stacks, so some 660 films (a long session) stopped the game with "no room for another thread's stack"; the threads the game makes and ends give theirs back too.
- Settings: a key whose name has a comma or a # (the comma key, Keypad , and the # keys) can't be bound from the menu any more, with a note saying why: it wrote a line that didn't read at the next start, and the control went back to its default; F9 can't be bound either (the capture key: the control never worked, and each press made a capture). A value that doesn't read, then the line put right below it, no longer has the second refused as "set twice"; `stick_deadzone` set twice is said, as every other setting is.
- Windows: the next start right after the game closes (a virus scanner or the indexer still holding the last lock file as Windows deletes it) waits for the lock as for a running copy, instead of going on without one and saying the folder can't be locked; a launcher that starts the game without `LOCALAPPDATA` in its environment no longer stops it (the profile's `AppData\Local` is used, by `qilin` too), and the message for no folder at all names the variables each system reads.
- Vulkan: a GPU unplugged during start-up no longer leaves null devices in the list given to the driver; a failed "can this queue show the window" query counts as no, not yes (on a laptop with two GPUs, one that couldn't show the window could be chosen); a driver listing the old "any format" (`VK_FORMAT_UNDEFINED`) for the window gets a real format instead of stopping with "the GPU can't use format 0"; a chosen graphics device that is there but can't be used says why, in the log (it said "isn't here", on standard error only).
- The window's picture shown again between flips is taken under the renderer's lock, as a new one is: a flip at a new size could destroy that picture while it was being shown.
- Sound: the log's note for a device unplugged or gone quiet no longer appends an unrelated SDL error, and says "opening it again" when it was already the default; Windows' `avrt.dll` is loaded from System32 only.
- The system: joining an SPU thread group that was never started answers that it isn't running, instead of waiting for ever; two threads joining one SPURS taskset no longer end the program; `sys_spu_thread_connect_event` refuses a queue that doesn't exist; a mailbox written while its group starts is no longer changed from two threads at once; `sys_initialize_tls` called again answers OK (it returned the thread id, read as an error); `sys_time_get_current_time`, `sys_ppu_thread_get_id` and `sys_ppu_thread_get_priority` answer a null pointer with EFAULT; a directory entry placed at the very end of guest memory and a path longer than the system's limit (it opened the path cut short) are refused; a game data folder with a file that can't be looked at (a sync client's) gives its size without it, not -1; the game's terminal output with no line ends is logged in lines of 4096 bytes instead of growing for the whole run.
- Development aids: `RR7_WATCH` and `RR7_ANSWER` that aren't numbers (or `RR7_ANSWER` other than 1 to 3) stop the run naming the variable: read as 0, the watch ended the run at once and the dialogs were answered with a button they don't have.
- `tools/build-ridgeracer7.ps1` on Linux and macOS compiles as many files at once as cores and memory allow (it compiled one at a time); `tools/make_pipeline_seed.py` without journals stops instead of writing an empty seed over the built-in one; `tools/check/validate_shaders.py` says a wrong folder or `spirv-val` path instead of a traceback.
- Documentation: the README says CI has seven configurations, where a build from the source puts the game with Clang (`build-game\ridgeracer7.exe`) and how much memory a file is counted, that the save history holds the five versions before each save's latest, the `qilin dlc` and `qilin decrypt` commands, and that the Mac download needs macOS 14.5; the players' READMEs say what F9 does; `docs/runtime.md` says `RR7_WATCH_WRITES` takes a hexadecimal address, which save-data functions are provided, and what an unknown system parameter or a missing glyph gets (an error, not a stop); the licence notes no longer call the project GPL-3.0 (it is all rights reserved); the settings menu's About names AMD FSR 3, FFmpeg and FreeType with FSR 1.

## [0.17.2] - 2026-12-18

### Fixed

- The Linux film decoder tests build with libstdc++ by storing function pointers in the test table.

## [0.17.1] - 2026-12-18

### Fixed

- Film decoders now reject invalid open and query arguments. Closing a decoder from its own callback returns a sequence error instead of waiting on itself.

## [0.17.0] - 2026-12-17

### Changed

- The log says, at start-up, the graphics driver (its maker's version, the Vulkan it gives and the loader's) and every Vulkan layer the loader offers, marking other programs' overlays and recorders (Steam's overlay and Fossilize, OBS, RivaTuner, Overwolf, Bandicam, ReShade, Epic's overlay, MangoHud), which load into the game unasked; `VK_INSTANCE_LAYERS` and the loader's layer switches too when they are set (#2's log had Steam's Fossilize in it and stopped with nothing said).
- `qilin identify` names another game's region from its title ID ("BLES00001, Europe, version 01.00"), and a file chosen instead of the game folder by what it is (a disc image `.iso`, a PlayStation Store `.pkg`, another file). The README's new "Your disc" section lists the four supported discs, what to choose and what the check says.

### Fixed

- Tests no longer fail only because other builds are loading the computer: the sound output test waits for SDL's dummy device to ask for samples (up to 30 s after the old minimum) instead of judging after a fixed 300 ms or 0.3-0.6 s of puts; ridgeracer7_audio_imports waits up to 30 s for the mixer thread instead of 200 tries of 1 ms (limit 60 s; 3.7 s measured under load).
- A start that shows nothing no longer stays black with nothing said (#2). With no picture from the game 20 s after it started (no dialog open), the window says so and where the log is, and the log says where each of the game's threads is. Such a start leaves `ridgeracer7.starting` in the data folder, and the start after it leaves other programs' Vulkan overlays out of the game (through the loader's own switches) and says so on screen and in the log; `QILIN_VULKAN_LAYERS=off` always leaves them out, `=on` never. A GPU that never finishes its work (a hung driver, or a layer that holds the queue) is said in the log after 5 s and stops the game with a message after 30 s, instead of a window that never changes again. A data folder that can't be written (full, read-only, a virus scanner's folder guard) is said on screen at the start: nothing of the run would be kept, the pipelines made included. A dialog of the system's brings the window forward (flashing it in the taskbar while another program has the focus), and one left unanswered for 20 s is said in the log.
- `RR7_PRESS` (a development aid) presses buttons as a controller pressing them all the way does, with their pressure (it gave none, where a controller gives one for each of the pressure-sensitive buttons).
- The game keeps its saves and settings where the launcher says: with the launcher's `QILIN_SAVE_DIR` set (its data folder moved), the game still wrote `dev_hdd0`, `ridgeracer7.ini` and its log to `%LOCALAPPDATA%\qilin\ridgeracer7`. `RIDGERACER7_SAVE_DIR` comes first, then `QILIN_SAVE_DIR`, then the usual place, as Punch-Out!!, Mario Kart: Double Dash!! and Billy Hatcher have it (`qilin`'s own look for the data folder too). `qilin_paths_launcher_test` checks it.
- RecompLauncher's game row named only the USA disc; it names the four supported discs (USA BLUS30001 01.02, Japan BLJS10001 01.02, Europe BCES00009 01.01, Asia BCAS20001 01.00).
- Nothing said which key accelerates (a player's report): the start hint says it beside how to open the menu, and the Controls page begins with how to drive, each with the keys and pad buttons bound now (a rebinding shows). Which buttons drive is the game's own choice, its Options, Controller (configurations A to E), and both follow the one its save holds: a new save's A accelerates with Cross (key Z) and brakes with Square (key A), with R2 and L2 as nitrous and R1 and L1 shifting; B brakes with Circle, C swaps Cross and Circle, D and E accelerate with R2 (key 2, a trigger part way for part throttle) and brake with L2 (key 1). Until the game has read its save (and for a release whose save isn't known) they name A and point to the game's options. (A first version said R2 and L2 whatever the game's choice: with a new save R2 only revs the engine on the grid.)
- Settings menu at 1280 by 720: the Controls page's notes (rumble, the dead zone's, the controls' footnotes) wrap at the window's edge and the dead zone's slider is narrower, where text ran off the right side.
- Settings changed in the menu are kept when the game is quit from the menu, or the window closed with it open: only Close saved them.
- A sound device chosen by name and then unplugged no longer leaves the game silent: SDL keeps feeding a removed device, so the silence check never fired; its removal is now watched for and the system's default opened.
- A settings file that can't be written (a full disk, the file held by a sync client or a virus scanner) is said on screen, not only in the log, so the player knows the menu's changes last only until the game closes.
- Android: after each rotation, resize or return to the app the swapchain is no longer rebuilt three more times (each with a wait for the GPU, a visible hitch): with the identity pre-transform Android calls every frame suboptimal, which is what is wanted.
- Settings menu: "Quit the game" asks first ("Keep playing" is focused; Esc or the controller's cancel button keeps playing), instead of quitting at once from a slip beside Close and losing what the game hadn't saved. Escape with one of the menu's drop-down lists open now closes the list, not the whole menu.
- Saving a replay no longer stops the game ("the game called cellSaveDataListSave ..., which this runtime doesn't provide yet"). The game keeps its replays through the save utility's list form, which a console shows as a list to pick from; this port has no such screen, so it takes the save the game puts the cursor on: a new replay while there is room for one, else the oldest, and the latest when loading one. The fixed form (`cellSaveDataFixedSave`) writes the save the game names, and the console's delete-saves screen (`cellSaveDataDelete`) answers that the player backed out (a save is deleted by removing its folder, `dev_hdd0/home/00000001/savedata/<name>` in the data folder). Each is written whole with its history, as the game's own save is. The structures' layouts were read off the game's own functions. Test `ridgeracer7_savedata_test`.
- The system's error dialog (`cellMsgDialogOpenErrorCode`), which the game opens when a save or a network step fails, and its taking a dialog away (`cellMsgDialogAbort`) are provided: each stopped the game. The error dialog shows the error's code with OK.
- The Japanese disc (and Asia's, which is Japan's program) no longer stops at start-up with widescreen on (21:9, 32:9, or Auto on a wider monitor): the cameras' 16:9 was looked for only where the USA's program keeps it. Japan's place is known now (the same camera functions, read off the disc), and a build whose place isn't known plays at 16:9 and says so in the log rather than stopping. The cameras are also widened only as far as the renderer draws: on a GPU whose images can't be that wide, the 3D was squeezed into a 16:9 picture.
- The game ending itself (its `exit`) no longer stops with "doesn't provide yet" and an error window: `sys_prx_exitspawn_with_level`, which its exit calls first, is provided (there are no modules of the game's to end).
- Text drawn with the console's fonts, such as the player's name on the first-run "Welcome to Ridge State" screen, is whole: each letter was placed a line too high and cut away, leaving a few specks.
- A save whose `PARAM.SFO` can't be read (a damaged save) no longer stops the game at start-up: it is logged and the game is told the save isn't there, so it makes a new one; the damaged files are kept in the save's history when it does.
- The launcher: a build that fails because the drive filled up says so, naming the drive and its free space (it said only "failed (exit code 1)", with "No space left on device" in build.log), and its text wraps only between words (a file type such as `.wbfs` was split as "(." and "wbfs").
- Windows: the data folder's `.lock` file is no longer left behind after the game closes. It is deleted when it is let go, by the game or by Windows however the game ends, as in Billy Hatcher; a player took the one left there for a sign the game hadn't closed properly.
- `qilin identify` (the launcher's check) says everything missing at once: with neither EBOOT.elf nor the PS3's fonts, both are named, with how an RPCS3 folder holding the system software, beside the game folder, does both. The fonts were named only once EBOOT.elf had been made.
- Choosing the folder above the game's (Downloads, or a folder of games) works: the game folder in it is used, by the launcher's check, the build and the game. It said "There's no PS3 game in that folder"; with more than one game folder there, it names them and asks for one.
- The README says that `recomplauncher.json` takes all four discs, where the controls are shown in the game (the F1 menu's Controls page, and the hint at the start, for the save's controller configuration: A, a new save's, accelerates with Cross / key Z and brakes with Square / key A), and that `QILIN_SAVE_DIR` names the data folder too.
### Added

- **Android**: every release now has an APK (`-android.apk`) that builds the game on the phone from your own disc folder (with your decrypted `EBOOT.elf` and the console's fonts), with no PC step: the recompiler and zig's Clang run on the phone, and the game is linked there. It's signed with the same key every release, so updates install over it; the earlier preview APK must be uninstalled first. The game is now linked without OpenGL ES on Android (it draws with Vulkan), which the phone's link was missing and couldn't finish without. CI builds the APK and runs its on-device toolchain in an Android emulator before each release (`.github/workflows/android-apk.yml`). See the README's "Android".

## [0.16.5] - 2026-12-16

### Added

- **AMD FSR 3** (FidelityFX Super Resolution 3.1.6, from AMD's FidelityFX SDK v2.4.0, MIT): temporal anti-aliasing and upscaling of the race's 3D scene before the bloom and the HUD (`fsr3 = native | quality | balanced | performance`, the settings menu's AMD FSR 3; off by default, not with SMAA), and frame generation (`fsr3_frame_generation`, the Frame rate's third choice: FSR 3's frame between each two of the game's, shown as the interpolated frames are). The scene's surface is the one most 3D draws go to; it is drawn with AMD's sub-pixel jitter, and 1.5, 1.7 or 2 times smaller in the upscaling modes, until the first draw that leaves it or reads it. Motion vectors come from the game's own vertex constants: each 3D draw whose constants differ from last frame's at the same draw is drawn again into the motion image with its vertex program's new motion form (`qilin shaders`: the program run on both frames' constants). The shaders are AMD's HLSL compiled once with DXC by `tools/fsr3_sdk.py` (pinned); the SPIR-V and AMD's licence aren't committed: CMake fetches them when it configures, each checked against its SHA-256 (`ridgeracer7/src/fsr3/third_party.txt`), and the downloads carry the licence in `LICENSES/FidelityFX-FSR3`. Not yet measured: frame and GPU times, frame generation's pacing, ghosting. See `docs/runtime.md`, "FSR 3".

### Performance

- Windows: the threads each frame waits on (the RSX's, its vertex workers', the vertical blank's, and the RSX's render thread with `RR7_RSX_SPLIT`) run above the game's other threads, as the sister recomps' render threads do, so that a machine busy with other programs at the game's own priority doesn't hold them up. Headless runs to a Lakeshore Drive race (`RR7_PRESS`), 16 busy threads at above-normal priority beside the game for the race's last 95 s, four runs each way: 18.5 to 31.8 flips a second (24.6 on average) before, 20.4 to 32.6 (29.0; three of the four at the 31 to 33 an idle machine gives) after; flips three or more blanks apart 27% before, 9% after (2% leaving out one run that hadn't reached the race), and the vertical blank's handler at worst 4.7 to 66 ms late before against 3.8 to 28 after. With nothing else busy, no change (32.0 and 32.9 flips a second). `RR7_PRIORITY=normal` leaves them normal too.

### Changed

- A key in `ridgeracer7.ini`'s `[controls]` that the window system doesn't know (a typo) no longer stops the game: it is left out, its control keeping its other inputs, and every such key is named over the game with the file's other problems and in the log, as any other line that doesn't read is.
- Clearer messages: a save that can't be written logs what refused and the system's reason (the history slot or file, a full disk, a file another program holds) rather than "the save history or a file refused"; a settings file that can't be read, and a disc or content file the host won't open, say the system's reason and what to do; texture packs log PNG files in `textures/load` whose names aren't `<width>x<height>_<hash>.png` (so not used), a search of the folder cut short, and why a dump folder can't be used.
- Development aids: `RR7_SECONDS`, `RR7_CAPTURE` and `RR7_PRESS`'s flips that aren't numbers stop the run, naming the variable (they were read as 0: a timed run ended at once); a `frame-<n>.bmp` that can't be written is logged with the reason. The README says where the data folder is on each system and what is in it (saves, their history, the log, texture packs, captures).
- The build's version and platform are now the first line of every log and crash report.
- Downloadable content (#9) and disc files (#2) are reported, not passed over in silence: a content folder the game can't use (no `PARAM.SFO`, one that can't be read, or not game data), which hides all of the content from the game, is said in the log with what to do; every listing of content is logged with how many files it found; and a disc file the game can't open is logged once a file (a missing one otherwise only left the window black).

### Fixed

- Holes in the scenery (#14): walls, cliffs, rock faces and tunnel beams missing triangles, showing the sky or the sea behind. A draw longer than 256 vertices or indices comes to the RSX as several ranges in a row (a method's count is a byte), and the RSX goes on with the one strip or fan across them; the renderer drew each range as a primitive of its own, so a strip lost the two triangles across every join and a fan's later ranges were fanned about the wrong vertex. Ranges that follow on are now one draw (those that don't stay apart, as RPCS3 has them). Over a Lakeshore Drive race the game's strips, fans and quads joined millions of ranges this way and sent none apart; the wall beside the start, cut by a slanted hole before, is whole. Test: `ridgeracer7_render_test`'s ranges.
- Double-precision `fmadd`, `fmsub` and their negatives round once on builds whose C library's `fma` doesn't: zig 0.17's (its MinGW and musl targets) returned frB unchanged for a power-of-two frB and a product of the other sign just over half the gap below it, one unit off (the differential test, on the zig Windows build). Without the FMA instruction, MinGW and non-glibc Linux builds now use `fp::soft_multiply_add` (`runtime/include/qilin/rt/fp.hpp`), exact in 128-bit integers; the differential test checks it against the reference's soft-float on every GCC and Clang build.
- The game's saves are written whole, with a history (as the sister recomps' saves): what the game writes while it saves is gathered and reaches the disk only once it says it is done, each file through a temporary that is flushed, synced and renamed over the old one, `PARAM.SFO` last. Before, each file was emptied and written in place, so a crash or a power cut part way through a save could leave one the game can't read. The save as it was is kept first in `save-history/<name>/1` to `5` beside the hard disk folder (the newest first); a save the game gives up part way changes nothing. The first save of a new data folder (830 KB) and the save after it took 58 and 56 ms with the history, on the guest thread that saves. Test `ridgeracer7_save_files_test`.
- The precise waits' timer floor (`timer_floor`, how long before a wait's end the host's timer gives way to yields) is no longer measured once for the session. Nine sleeps at start-up on a busy machine had measured it at 82 to 178 ms, after which every wait shorter than that, each frame's vertical blank's included, yielded the core in a loop for its whole length. It is now the upper quartile of the latest 16 timed waits' lateness (the start-up's nine sleeps first, then the precise waits' own), held to at most 4 ms (20 ms on Windows without a high-resolution timer), so a bad start-up costs a few frames of extra yields and is logged. Test `ridgeracer7_sched_timer-floor`, from made-up measures.
- The launcher on Windows, started by a `\\?\` path (as some frontends start it), builds the kit with plain paths (#13): the kit's paths went into the compiler's commands verbatim, where `/` is no separator, so the build could fail.
- A game folder whose name has `[ ]` in it (such as `Ridge Racer 7 [BLUS30001]`) is accepted and remembered, and a folder given with a separator at its end (`.../PS3_GAME/USRDIR/`) no longer loses `PARAM.SFO` and the disc folder.
- Windows: a write to a game file opened for reading and writing, after a read from it, wrote nothing.

## [0.16.4] - 2026-12-14

- Restore the Windows download build and include the launcher fixes for reopening kit files and using long paths (#13).

## [0.16.3] - 2026-12-14

- Handle long Windows launcher input and tool paths
- Fix Windows launcher reopening player kit files
- Keep paced audio timing consistent after stalls and rate changes

## [0.16.1] - 2026-12-10

### Performance

- Windows: the game runs at above-normal priority, so other programs busy on the machine no longer keep its threads (the precise waits yield their last stretch) waiting for a core; in Grabbed by the Ghoulies the same change took the worst frame under background load from 1.6 s to about 0.15 s. `RR7_PRIORITY=normal` keeps it normal.

## [0.16.0] - 2026-12-09

### Added

- Downloadable content: the PlayStation Store's music packs, stickers and events (#9). `qilin dlc <RPCS3 folder>` takes the content installed in RPCS3, has RPCS3 decrypt each `.edat` file (`rpcs3 --decrypt`: this project still has no PS3 keys), checks the result (a sound bank must read as one) and puts it in the port's `dev_hdd0/game/BLJS10001`. The runtime provides `sceNpDrmIsAvailable`, opens an EDAT (cellFsOpen's 8-byte argument holding 2) from its decrypted copy, and lists that copy under the EDAT's name. Content still encrypted stops the game with what to do.
- Every region's disc, each read, lifted whole and played here from start-up to a race, and pinned: the USA's, Japan's, Asia's (`BCAS20001` 01.00: Japan's code with data of its own) and Europe's (`BCES00009` 01.01: its own build on a newer SDK). For Europe's: `cellVdecEndSeq` and `cellAdecEndSeq`, a film's end (its decoders drained, then "sequence done": 2 for pictures, 3 for sound, whose 2 is an error: sent as 2, the film player stopped the game), and the names of the resolution converter's (`cellResc`) twelve functions, which the game calls only for a PAL television.
- The console's language: French, German, Spanish and Italian (the European disc's) beside English and Japanese, in the settings file and the menu; a disc without one shows its English.
- The Japanese release, `BLJS10001` version 01.02, read and played here: it lifts whole (a program of its own, every function at another address) and plays from start-up to a race, in English and in Japanese. Its hashes are pinned, as the USA disc's are (#10). The downloads' build is now named "Ridge Racer 7" and takes either disc ("Ridge Racer 7 (USA)" is still taken for the USA disc alone).
- Every other release is taken unchecked: another version of either disc, and any release whose `PARAM.SFO` names the game (Europe's, Asia's, a reprint's), with its `EBOOT.elf` checked against its `EBOOT.BIN`; `qilin identify` prints its hashes for a report.
- The launcher makes `EBOOT.elf` itself: when the game folder has none, `qilin identify` has the RPCS3 it finds with the PS3's fonts (a folder holding `rpcs3.exe` and `dev_flash`; `RPCS3.app` in Applications on a Mac) decrypt `EBOOT.BIN`, checks the result, and goes on; otherwise it says how to do it by hand, as before. No change to the shared launcher. `tools/build-ridgeracer7.ps1` (Play and Update Ridge Racer 7.bat) now checks the copy the same way before lifting it, so a source build gets the same messages and the same EBOOT.elf.
- The decrypted program is also found named `EBOOT.BIN.elf`, as decrypting tools other than RPCS3 name it (`EBOOT.elf` in any case, as before, first).
- `RR7_PRESS` holds a button over a range of flips, `<button>@<first>-<last>` (an accelerator through a race), for runs with nobody at the controller.
- `qilin decrypt <game folder> <RPCS3 folder> [--rpcs3 <program>]`: makes `EBOOT.elf` with RPCS3's command line (`rpcs3 --decrypt`) from a copy of the disc's `EBOOT.BIN`, checks it against `EBOOT.BIN`'s plain headers, and puts it beside `EBOOT.BIN`; one already there that matches is kept. The same as RPCS3's Utilities > Decrypt PS3 Binaries, for either release. (`qilin dlc` is now in the tool's usage text too.)
- Aspect ratio: Auto (the screen's shape, at least 16:9) and 21:9 now 64:27 (2560 by 1080, `64:27` read as `21:9`) as well as 16:9 and 32:9.
- The HUD on a wider picture (`hud`): at the screen's edges (the default), in the middle 16:9 or stretched. Each frame's 2D draws that touch are grouped, and a group wholly to one side of the picture's middle moves to that edge; menus on their backdrop stay together in the middle.
- HUD placement (`hud_placement`, `hud_inset_x`, `hud_inset_y`): Custom moves the race's HUD in from the screen's edges by 0 to 25% each way, as in the Simpsons Road Rage recomp.
- The settings menu's Frame rate: 60 (original) or 120 (interpolated frames, the `interpolate` key as before), and its sound on the Game page, worded as the sister recomps.

### Changed

- A game built from one copy and started on another names both ("built from Ridge Racer 7 (USA) ..., but ... is Ridge Racer 7 (Japan) ...'s program"): the two discs are different programs, and a build plays only its own.
- Launcher 16 (`tools/player-kit/launcher/`): the same launcher folder as every sister project, the union of their copies (Toy Commander's several games per download, Wii Play's Dolphin disc images, Road Rage's image extraction, shader preparation, disc library scan and crash report, Metropolis Street Racer's bounded file reads and safer program swaps, and the shared JSON, version and command parser tests). Each game-specific feature is a `game.txt` key, off by default, so nothing changes for this game's players beyond the shared fixes; ADOPTING.md lists the keys.

### Fixed

- A copy without all of the disc's data files no longer starts to a black window that never changes (#2): the game asked for the missing file forever. `qilin identify` (the launcher's check) and the game's start-up now check `RR7.DAT`, the two sound banks and the seven films, and say what is wrong: a file missing or empty; a file split in parts (`RR7.DAT.66600`, `.66601`, ...), as a PS3 or a copying tool leaves a file over 4 GB on a FAT32 drive, with the command that joins them; and an `RR7.DAT` shorter than the program's own directory of it says (a copy cut off at 4 GB).
- A film skipped while its picture was being decoded could stop the game ("cellDmuxReleaseAu with no access unit got"): the game resets the film's stream, which drops the picture, and then lets go of the picture it had. That release is now taken as done.
- The PS3's fonts are also found in an `RPCS3` folder beside the folder holding the game's folder (a folder of games, such as `ROM`, with RPCS3 beside it).
- The game-data utility now returns success when the game's callback answers `CELL_GAMEDATA_CBRESULT_OK_CANCEL`, leaving the data untouched. Returning `1` incorrectly reported a nonzero result to the game. A regression test covers absent and existing data, creation, and callback errors. This is a compatibility correction, not a demonstrated fix for issue #2: tracing the game's startup check-only caller shows that both `1` and `0` clear its busy flag and complete the check.

### Performance

- The audio mixer converts clamped samples to signed 16-bit PCM with native arithmetic while retaining rounding away from zero at ties and the same clipping count.
- Decoding A8R8G8B8 textures with the identity remap groups adjacent texels and walks the swizzled layout directly.

## [0.15.4] - 2026-12-08

### Fixed

- Keep compiler cache entries separate when source paths, compiler arguments, or environment overrides differ.
- Preserve complete launcher records during concurrent writes. Keep both streams when child output and errors share a log.
- Validate update names and sizes, honor cancellation before unpacking, and preserve files when a new launcher name is already in use.

## [0.15.3] - 2026-12-07

### Fixed

- Support RSX X32_FLOAT textures (format 28), the unsupported texture reported in #7 after the 0.15.2 video-write fix. Uploads preserve big-endian float32 values in native R32_SFLOAT images and apply channel remapping through the image view. Float textures bypass the RGBA8 PNG texture-pack path. Regression checks cover the reported format word, padded rows, exact float bits (including NaNs, infinities and subnormals), swizzled rectangles, cube faces, mip levels and output boundaries. Renderer integration tests check float image formats, remapped image views and upload bytes, including worker decoding.

## [0.15.2] - 2026-12-07

### Fixed

- Video output now holds a renderer guard through the entire YUV copy or ARGB conversion, including short-buffer output. This releases texture-page protection, resolves pending GPU write-backs and prevents either from being reinstated while the decoder writes the frame, addressing the film-buffer write fault reported in #5. Surface write-back respects the guard in both eager and lazy modes. Regression tests cover protected/unreadable destinations, zero and clipped capacity, all three YUV planes, odd and full-size frames, dropped frames, empty queues, concurrent rendering and guard release on return or unwinding.
- Apple hosts now request a 1 ms priority depression when yielding during short waits. The default yield delayed polling by about 100 ms on Intel Mac release checks, failing the existing wake-latency regression.

## [0.15.1] - 2026-12-07

- Driver cache snapshot errors are nonfatal and bounded. Failed asynchronous saves are throttled, and synchronous saves wait for in-flight writes and retry pending work.

- Pipeline cache persistence uses Road Rage's checked, synced, unique temporary replacement. Failed writes remain pending for retry without losing concurrent pipeline additions. Unchanged queued save requests no longer rewrite an already-persisted snapshot.

### Changed

- Updated the project code and documentation notices to all rights reserved.

## [0.15.0] - 2026-12-04

### Added

- Pipelines built into the game (`ridgeracer7/src/pipeline_seed.inc`), as Mario Kart Double Dash and Billy Hatcher have them: the 78 pipelines (the programs' keys and Vulkan state; no pictures, sound or game code, 5 KB in the program) seen in four scripted runs through the start-up, the title and its film, the menus, two Manufacturer's Trial races (Lakeshore Drive and Surfside Resort), the time running out and the results screen. The renderer's worker makes them ahead as the game starts, then those the data folder's `pipelines.keys` adds, so a first run makes none in play: from a new data folder to the Lakeshore Drive race, 78 made ahead and none when a draw needed them, where the same run without them made 60 then. The built-in ones a data folder hasn't recorded are written to it, with the driver's pipeline cache, once made, so the next start gives them to the driver from its cache (before, a run that made none for a draw left no cache). `tools/make_pipeline_seed.py` makes the seed from `pipelines.keys` files; `ctest` checks that it is whole and of the current key version.
- **The iPad, from the Mac** (`docs/platforms.md`), as the other QilinRecomp projects have it (Toy Commander's design): the macOS download's app now carries an iOS kit (`Contents/Resources/ios-kit`), so its launcher shows **Play on iPad**: it compiles the code lifted from your copy for iPadOS with Xcode, signs it with your team, installs it on your iPad and copies your game folder (about 6.7 GB) into the app's folder there, where the game finds it. **It needs a paid Apple Developer Program membership**: the PS3's 4 GiB of address space is reserved in one piece, for which the app asks iPadOS with the Extended Virtual Addressing capability, and Apple doesn't let a free Apple ID sign that (the launcher, shared with the other games, still says a free one works; with one the build stops at signing). The runtime builds for iPadOS and iOS 16 or newer with `QILIN_IOS` (the desktops are unchanged): SDL3 for UIKit, MoltenVK linked in statically with volk given its loader, a Metal layer's Vulkan surface, the window's thread on an 8 MB stack of its own, the data folder and logs in the app's Documents, a message for a fatal error and for a missing game folder or missing PS3 fonts, the game paused in the background with the GPU's queue kept, the settings menu inside the safe area, a controller to play; the data folder's lock isn't taken there (an iPad runs one copy of an app). `tools/player-kit/package-ios-kit.sh`, `ios.cmake` and the Xcode project in `tools/player-kit/ios/` make the kit; CI builds it for a device and the Simulator, links the app from each, and runs it in an iPad Simulator in its self test (`QILIN_IOS_SELFTEST=1`: the 4 GiB reserved and memory backed in it, the no-game message, MoltenVK's device, frames drawn).
- One copy of the game to a data folder, from Billy Hatcher QilinRecomp: a second one started on the same folder says the game is already running and closes, rather than both overwriting the saves, settings and log (`ridgeracer7.lock` in the folder). Test runs side by side each take their own folder with `RIDGERACER7_SAVE_DIR`.
- The picture can be anti-aliased (SMAA 1x) and, where it is shown larger than the game draws it, upscaled with AMD FSR 1 and its sharpening, as in the other Qilin recomps (their host layer's passes, from Mario Kart Double Dash's); and "low latency" can be turned off (with vsync, at most one frame waits for the display). In the settings menu and `ridgeracer7.ini`.
- Widescreen: `aspect_ratio` 21:9 or 32:9 (from the next start). The race is seen wider, not stretched: the game's own cameras are given the wider aspect (their projection keeps the height and sees wider, and what the game culls follows), and the display-sized surfaces are drawn that much wider. The game's 2D (the dashboard, menus, films) is kept in the middle at its own shape: a draw is 2D when its vertex program has no matrix to project with (fewer than four constants) or its w is 1, and textured 2D is kept within the middle, so what the game parks just off its edges stays hidden. Quads over the whole picture drawn from its surfaces, or untextured (effects, fades), still cover it all.
- Interpolated frames (`interpolate`, off by default): 120 frames a second for a display that refreshes that fast. The game's logic is a fixed step a frame, so it stays at 60; at each flip the renderer draws the game's frame again first, with each draw's vertex constants (the matrices that place the camera and everything in view) halfway between its own and its counterpart's in the frame before, on surfaces of its own that never reach the game's memory, and the window shows that frame half a frame before the game's. A draw's counterpart is the nth draw of its kind (its programs, vertices, surface and first texture) in the last frame; a draw with none is drawn as it is, and a frame too unlike the last (a new scene) has no frame before it. About twice the graphics work, and half a frame's more latency.
- A fault in the runtime's own code names its functions and source lines, where the program has symbols (Windows on x64).
- Texture packs, as the other recomps have: PNG files named `<width>x<height>_<hash>.png` in `textures/load` in the data folder (or folders in it) are drawn in their textures' place, at any size, mipmapped where the original is; `dump_textures` saves every texture drawn, so named, to `textures/dump`. Read and written on a thread of their own (a frame never waits for them; the original shows until its replacement is ready); Reload in the menu reads the folder again. 2D textures from the game's memory: not cube maps, nor pictures the game draws.
- F9 captures the next four frames, the log, the settings and the machine's details into one archive (`captures/` in the data folder) for a bug report, as the other recomps do; with the game paused or stuck, the picture as it is. The game now also writes its log to `ridgeracer7.log` there. `RR7_CAPTURE=<flip>` asks for one in a test run.
- Presets, as the other recomps have: original (the game's own picture), low-end (the same, for a Raspberry Pi 4-class board) and desktop (twice the game's resolution, 16x anisotropic filtering); keys after `preset` in the file override it.
- A higher render resolution, as the other recomps have: the game drawn 2 to 4 times its own 1920 by 1080 each way (`render_resolution`, from the next start). Surfaces go to and from the game's memory at its own size, blitted; a surface the game samples as a texture is filtered down to its size. Where the GPU can't blit the surfaces' formats, the game's own resolution. On Lakeshore Drive at 2x (3840 by 2160): the race at 60 frames a second, the GPU's time about 6 ms a frame on a GTX 1080 Ti.
- Anisotropic filtering (2x to 16x) for the game's mipmapped textures, where the game asks for less: the road and the walls stay sharp into the distance. The HUD and other flat pictures are left as the game draws them.
- Sound settings, as the other recomps have: the volume, the playback device (by name; the system's default otherwise, or if it's gone), and silence while another window has the keyboard. In the settings menu and `ridgeracer7.ini`'s new `[sound]`.
- The sticks' dead zone is a setting (0 to 50%, 25 as before), and round: a diagonal is no longer pulled towards an axis (the other recomps' `analog.hpp`).
- `RR7_SHOWN_SIZE=<w>x<h>` and `RR7_SAVE_SHOWN=<flips>`: a headless run's picture as a window that size shows it (scaled, SMAA, FSR, the look), written to `shown-<n>.bmp`.
- `RR7_TRACE=<first>-<last>` and `tools/frame_trace.py`: a record of every thread's time, flip by flip (calls into the system, core tokens, the RSX's waits, SPURS tasks, SPU groups), to find why a race frame is late. `RR7_FRAME_TIMES` adds the slowest second's flips and a draw's steps.
- `RR7_PROFILE` also samples the host's own threads (the RSX's, the vertical blank's, the vertex workers'), by their call stacks on Windows x64, and `RR7_PROFILE=<first>-<last>` limits it to those flips. CMake's `RR7_HOST_SYMBOLS` (MSVC) builds with the symbols that name every function in its report.
- `RR7_PROFILE` gives each host thread's share of a core, and with `RR7_PROFILE_LINES` the lines its innermost function was called from. `RR7_RSX_SPLIT=1` runs the RSX in two threads, a development aid off by default.
- A watchdog's lines in the log, as the other recomps have: when the game has shown no new frame for 10 s while not paused, when the main loop (input, the menu, presenting) has been stopped for 5 s, and when each goes again.

### Fixed

- Skipping a film could stop the game: `cellDmuxGetAu` with no access unit ready now answers "empty" as the library does, and a film's picture is never written past the end of the game's block (it is cut short and logged).
- A failure in the window, Vulkan or sound layer (a lost graphics device, memory run out) is written to `ridgeracer7.log` as every other stop is, not only to a console that closes with the game, names the Vulkan result (`VK_ERROR_DEVICE_LOST`, not a number) and says what a player can do about the commonest (Mario Kart Double Dash's host layer).
- macOS: the loader's `VK_KHR_portability_enumeration` is asked for only where it is offered, so the game also starts with MoltenVK's own library and no Vulkan loader, which is what the macOS download's app carries (Mario Kart Double Dash's and Punch-Out's fix).
- The window survives what used to end or stall the game (Mario Kart Double Dash's host layer): a lost Vulkan surface (the display driver restarted, the window moved to a display another adapter drives) is made again; waiting for a swapchain image is bounded at 250 ms, so a compositor that stops releasing images drops a picture instead of stopping the game; a swapchain that stays suboptimal is rebuilt three times, not at every present; a change of display or of its mode, and a restore, rebuild it; and minimised, a present waits as a 59.94 Hz display would, where the menu and repeated pictures spun a core.
- Moving the window to another display from the menu while in full screen takes it there even when full screen had chosen a mode of its own (a desktop not at a multiple of 60 Hz): the mode is now chosen on the display being moved to, where the old display's mode took the window back (Billy Hatcher's fix). Whole-multiple scaling no longer divides by zero for a picture too narrow to have a column, and a driver that offers no pixel format for the window is said so (both Billy Hatcher's).
- Every controller connected is played with, not only the first SDL lists: a wheel's base or a virtual pad listed ahead of the real controller left it doing nothing (fixed the same way in Punch-Out, Toy Commander and Mario Kart Double Dash). They are read as one: buttons together, each stick and trigger whichever is pushed furthest.
- A controller, the keyboard and the mouse used in another program no longer play the game: nothing is held while another window has the keyboard's focus, and a click on another window is not the game's (Punch-Out's and Mario Kart Double Dash's host layer).
- Rumble is asked of the controllers a quarter of a second at a time and renewed while it is on, so a game that stops no longer leaves a controller buzzing for up to a minute, and rumble held for longer than a minute no longer stops; it is off while another window has the focus (the other recomps' host layer).
- Full screen switched with F11 or Alt+Enter is remembered for the next start. Before, it was kept only if the settings menu was closed or F3 pressed afterwards (Mario Kart Double Dash's fix).
- Back and Start pressed on a controller while another program has the keyboard no longer open the settings menu and pause the game, and the menu takes no keys, clicks or controller input then (as in Toy Commander, Punch-Out and Mario Kart Double Dash).
- A mistake in `ridgeracer7.ini` (an edit, a setting from another version) no longer stops the game at start: the lines that read are kept, the others go back to their defaults, the file as it was is kept as `ridgeracer7.ini.bad`, and what was wrong is shown in the window for 20 seconds and written to the log (Mario Kart Double Dash's fix). A refused value no longer leaves part of itself behind (`anisotropy = 3`), and a control whose line does not read keeps its bindings.
- The settings file is flushed to the disk and closed before it takes the old one's place, so a full disk or a power cut cannot leave an empty file there; a settings file that is there but cannot be read stops the game with a message instead of being replaced by the defaults; a data folder that cannot be written no longer stops the game (the defaults, said in the log); a file saved with a byte-order mark reads; and a display, sound device or graphics device whose name has a `#` or a space at an end is written in quotes and read back whole, where it was cut at the `#` (Mario Kart Double Dash's and Punch-Out's settings code).
- The log of the run before is kept as `ridgeracer7.old.log`: starting the game again after a crash no longer wipes what the crash said (as the roadmap already described, and as Mario Kart Double Dash, Billy Hatcher and Punch-Out do).
- Windows: a user name or data folder with letters outside the system's code page no longer stops the game or loses its files. The log, the saves and the game data's description were opened by a narrow name (read in the code page, so in the wrong place or not at all), and messages naming a path went through `path::string()`, which throws for such a name; they now use the wide name and UTF-8 text (Mario Kart Double Dash's fix).
- A fault's report (the address, the thread, the game's functions it came through, the runtime's own) is written to `ridgeracer7.log` as well as the console, which on Windows closes with the game. An exception nothing catches (`std::terminate`) is reported the same way instead of ending the game without a word. Windows: every thread that runs the game's code keeps room to report a used-up stack, where only the first did (Mario Kart Double Dash's and Billy Hatcher's crash reporting).
- Sound no longer stops the game. A PC with no playback device (or a sound driver that will not start) used to stop it at the start: it now plays without sound and looks for a device every three seconds. A device chosen by name that is unplugged (or a Bluetooth headset that goes away) used to leave the game silent for good: after a second without the card asking for sound, the system's default device takes over. And a failed call into the sound system closes the output and opens it again, where each one stopped the game. What happened is written to the log (Toy Commander's, Mario Kart Double Dash's and Billy Hatcher's sound output, written for this one's queue).
- A pipeline the graphics driver refuses to make (its compiler turning down one of the game's translated programs) no longer stops the game: it is said in the log once, the two programs are saved as `failed_*.spv` beside the pipeline cache for a report, and the game goes on without the draws that need it (Wind Waker HD's recomp's way). Memory run out and a lost device still stop it, saying which.

### Changed

- **Play on iPad works with a free Apple ID's team as far as Apple allows**: the shared launcher (launcher 6, from Toy Commander) builds the app again without its entitlements (`QILIN_ENTITLEMENTS=`) when signing with a free team fails or Xcode refuses one, and tells the player the game may then not get the address space it asks for (the game says at start-up whether it did). It used to say a free Apple ID works and then stop with only "Building the iPad app failed".
- The race's vertices (20 to 60 MB a frame) are converted by worker threads beside the RSX's, finished before anything the game could see; draws with indices and no restart skip the search for one.
- New textures are decoded by the same workers, straight into the GPU's upload memory in one pass (no growing buffer copied level by level, no second copy): the hitch where new scenery comes into view.
- Textures' images share a few 64 MB blocks of the GPU's memory instead of each asking the driver for its own (a third of a millisecond to make one, as much to let one go; 17 made in the frame new scenery appears).
- The RSX's thread does 44% less work a race frame (9.3 ms to 5.2 ms on Lakeshore Drive, with 11.5 ms of each frame to spare where it had 7.4): strips that restart are drawn with Vulkan's primitive restart instead of being made into lists of triangles on the CPU; an inline transfer (one a draw or more) no longer goes through every texture kept, only those hashed in the batch, and waits for the vertex workers only when they are reading the bytes it writes; the workers spin a moment before they sleep and are woken only when asleep (waking them cost more than the work they took).
- Vertices are kept between draws: a run of them whose guest bytes are as they were when last drawn (nearly all of the 40 MB a race frame draws) is converted once into a place of its own, in the GPU's memory on a discrete GPU, and drawn from there while its pages stay unwritten, watched as textures' are. The vertex workers' half a core in a race goes to nothing, and the RSX's thread does about 0.5 ms less a frame.
- The SPU's conversions between singles and whole numbers (`csflt`, `cflts`) use the host's float unit, four lanes at once, instead of a call a lane at a time, and the float mode is read inline before every float instruction (MSVC had made each a call in the largest lifted functions): the sound core's time in a race 17% less. Both conversions are checked bit for bit against the whole-number forms (the differential test, and the ARM64 forms through SIMDe).
- The SPU lifter makes straight runs of float instructions *checked runs*: in the relaxed way each result's test (is it past the host's range?) is a running maximum, tested once at the run's end, and the run is done again the exact way only if a lane was; the results are the same. Within a run, a result only float instructions read isn't made +0 first. The sound core's reverb FFT, a third of its time, is 11% faster with the players' Clang and 5% with MSVC. The differential test runs 200 such programs in every way against its reference, through both copies.
- The RSX's thread does about 0.5 ms less a race frame: an inline transfer no longer looks through the batch's kept vertex runs (thousands) unless it lands on a page of theirs; a draw's indices are read, their restarts marked and their range found in one pass of SSE2 or NEON (a race-like draw's 500 in 260 ns, from 1,545); the kept runs are found by the last batch's order before a map, whose hash now spreads them (it had put up to 43 in a bucket); the index buffer is bound once a batch. Texture descriptor sets are kept between batches, freed with the textures they hold, instead of about 190 made and written again every frame.
- Old textures are let go a few at a flush, not hundreds at once: the flush where new scenery took the cache past its size went from 232 ms to 4 ms (Lakeshore Drive, the frame it happened in from 261 ms to 29 ms).
- CI: the Vulkan layer's and the controllers' tests run on the Linux jobs (under Xvfb with Mesa's software Vulkan, where a skip is a failure, as in Toy Commander); before, they were skipped on every runner. Every job has a time limit, a newer push to a branch takes the place of the run before it (never a tag's), downloads are tried again, compiler messages become annotations, the PowerShell scripts players start are parsed by a test, and a test covers the sound output without a device (the other recomps' workflows).
- The system's sound mixer and the like name the game "Ridge Racer 7", where SDL's default name showed (as in the Xbox recomps, Rhythm Heaven Fever and APB).

## [0.14.1] - 2026-11-29

### Added

- The launcher supports controller navigation. Use the D-pad or left stick to move and A/Cross to select Play, build options, or updates.
- `spu_report`: each SPU program's float lanes done again the exact way, and a group's thread's time between its waits for the game (the sound core's cost of a 5.33 ms period).
- `RR7_RSX_LATE=<us>`: the RSX's thread that late after each hold (a development aid); a timed run's end logs where the RSX is and what it last waited for. `ridgeracer7_sched_test hold`.

### Changed

- SPU single precision, relaxed way: a lane whose result has exponent 254 or 255 is made exact (the SPU's extended range and saturation; `0 * 0x7FFFFFFF` is 0, not a NaN), and a compare with a NaN to the host is exact. Lanes past the host's range, in both host ways, are done in double precision four at a time (`wide_lanes`, SSE2 and NEON): 10.7 ns for such an `fma` where the whole numbers took 24. `check_relaxed` adds 500,000 vectors of words of every kind.

### Fixed

- The RSX reading the next frame's commands at the end of the last: the game writes over the buffer the RSX is leaving as soon as it lets the RSX go from the semaphore at a frame's end, and the RSX's thread, if the host took its core then, read a word of the new frame (the rare stop for a command it can't read, `10030303`; suspected also the rare stop of the flips with the game running on). A guest thread's call into the system now waits until the RSX has gone on from a hold it let go, or a label it was just given (`Hold`, `docs/runtime.md`). With the RSX 150 us late after each hold the game stopped in its first second before; 3 ms late, it ran 150 seconds clean.
- A texture about to be watched has its pages made read-only before its bytes are hashed, not after (a write between the two went unseen).
- The race's sound: the SPU lifter took `brsl $126, .+4` (how SPU code reads its own address, about 140 sites in the 42 programs' soft-float routines) for a call, so the routine ran twice; the sound core's division of doubles gave infinity and its sound went NaN (relaxed) or fell behind on saturated numbers (exact: 912 blocks missed). Now a race plays 61,853 blocks with none missed or clipped. The differential test's random programs read the program counter so.
- **Game folders with any characters on Windows**: `qilin` and the game read their arguments in UTF-8 from the UTF-16 command line (`runtime/include/qilin/command_line.hpp` and `path.hpp`, Toy Commander's), not in the system's code page, so a folder named in Japanese, or with accents the code page lacks, is identified, lifted and played. Every argument that names a file (the game folder, `--flash`, `--out`, `--json`, `identify`'s folder) becomes a path from UTF-8; names found in the folder and paths in messages are UTF-8 (`path::string()` threw for them); the fonts open by their Unicode name; the data folder's environment (`LOCALAPPDATA`, `RIDGERACER7_SAVE_DIR`) is read as UTF-16, as `find_flash`'s already was. `qilin_command_line_test` runs the real `qilin identify`, `info --json` and `lift --out` on a folder with a Japanese and accented name.
- **The game's threads get an 8 MB host stack on every system** (`GuestThread`, `kGuestStackBytes` in `ridgeracer7/src/guest_thread.hpp`): the PPU threads (the first too), the SPU threads and SPURS tasks, and the vertical blank's and films' threads that call the game. `std::thread` took the system's default, 512 KB for a secondary thread on macOS and 1 MB with MSVC, while lifted calls nest as deeply as the guest's. Set once per thread: no cost per call. `ridgeracer7_runtime_io_stack` checks it.

## [0.14.0] - 2026-11-28

### Added
- `RR7_FRAME_TIMES=<n>`: every n flips, the flips a second, the vertical blanks between flips, where the RSX's thread's time went (busy and each wait), the renderer's parts and the vertical blank handler's lateness (`docs/runtime.md`). A stop for a command the RSX can't read now gives its last jumps and the words around it.
- Downloads for players (`tools/player-kit/`, `.github/workflows/player-kit*.yml`): Windows (x64, cross-compiled with LLVM-MinGW, which it bundles), Linux (x86-64 and ARM64, built with the zig it bundles) and macOS (universal, built with Apple's Clang, MoltenVK in the app). Each holds the launcher (`Play Ridge Racer 7`, Toy Commander's launcher 4, copied unchanged into `tools/player-kit/launcher/`), the recompiler, the game's runtime as archives and its licences; the launcher checks the player's disc folder, lifts their `EBOOT.elf`, translates its shaders and compiles the game on their computer. Tags `vX.Y.Z` attach them to a release.
- `qilin identify <disc folder> --json`, the launcher's check (`recomp/src/identify.*`, `qilin_identify_test`): `PARAM.SFO`'s title id and version, `EBOOT.BIN`'s hash, the decrypted `EBOOT.elf` by the hash of its loaded segments (what any correct decryption holds) and its headers, and the console's fonts; when `EBOOT.elf` or the fonts are missing it says what to do in RPCS3.
- The console's fonts are found without `--flash`: in the disc's folder, an `RPCS3` folder beside it, RPCS3's own folder (`RPCS3_CONFIG_DIR`, Linux's `~/.config/rpcs3` and the Flatpak's, macOS's `~/Library/Application Support/rpcs3`) and the data folder (`title.hpp`'s `find_flash`).
- `qilin lift --file-kb K` closes a file of lifted code once it holds K KiB (and `--per-file N` sets the 256 functions a file), and an earlier lift's surplus files are removed. With 2048 the largest compile with Clang peaks at 461 MB, not 1,115, while 27.7% of direct calls stay within a file (29.7% before).
- `ridgeracer7_main` (the game's program without the lifted code) and `ridgeracer7_link_check`, which links it with stand-ins for the lifted code on every CI configuration.
- Relaxed floating point for play (`QILIN_FP_EXACT`, 0 by default; the differential test runs 1, the exact mode): the host's float and double arithmetic and `std::fma`, VMX as SSE on x86-64 and NEON on ARM64 with a portable twin, the flush-to-zero mode set once per thread. `fmadds` x20 97 to 49 ns, the largest VMX leaf functions 2,237 to 610 and 972 to 318 (MSVC). The differential test bounds it against the exact mode (`docs/recompiler-core.md`, "Relaxed floating point").
- A direct call writes back and reads again only what its callee may read or write, from a whole-program analysis of each function's effects on the registers (`register_effects`): 25,833 of 60,340 calls; the lifted text 108 to 100 MB. 300 programs of three functions in the differential test.
- Condition fields that only compares set and only folded branches read are formed where they are written back, not at each compare: `memchr` 69 to 36 ns, `strlen` 46 to 33 (the `memchr` loss of the round before).
- `fctiw`, `fctiwz`, `fctid` and `fctidz` inline and exact without a library call.
- The lifter's dataflow (`docs/recompiler-core.md`, "Lifted code's speed"): a call, return or trap writes back only the registers, CR fields and XER bits that may have changed; a branch whose CR bit comes only from compares of one kind reads the compare's operands (`if (k7a == k7b)`); memory goes through a local base. The lifted text is 8% smaller; `lifted_022` compiles in 6.1 s and 400 MB with MSVC (13.4 s, 615 MB before), `lifted_020` in 21.2 s and 776 MB (33.8 s, 871 MB).
- Calls through a register find their function in a dense index (`runtime/include/qilin/rt/dispatch.hpp`): one load, where the binary search took about 35 ns.
- VMX's `vmaddfp` and `vnmsubfp` take four plain elements at once, rounded once by a halfway test (`fp::rounds_once_to_single`, also before the scalar fused forms' two-sum); `vperm` and `vsldoi` work on words. Bit-exact as before.
- The differential test runs 400 random programs with branches and calls, and 400,000 operands built to round on a halfway point; `qilin_tests` checks the dataflow's shapes.
- Pipelines made ahead: every pipeline the renderer makes is recorded in the data folder (`pipelines.keys`) with the driver's pipeline cache (`pipelines.cache`, checked against the device and driver that wrote it), and made by a worker thread at the next start while the game loads (`docs/runtime.md`).
- The file system (`cellFs...`): the console's mount points as folders of the host's, with the hard disk in the port's own data folder (`docs/runtime.md`).
- The game data utility (`cellGameDataCheckCreate2`), and a `PARAM.SFO` writer beside the reader.
- The start of SPURS: the instance, event-queue attachment, tasksets.
- The system's event callbacks, memory containers (system calls 341, 342), the sound output's description (stereo linear PCM at 48 kHz), and the network and PlayStation Network libraries as a console with no cable and not signed in.

- The sound ports (`cellAudio`), mixed by the host's clock and played through `host/`'s sound output.
- The SPU lifter's first slice: everything but floating point (`docs/recompiler-core.md`). 1,719 of the 42 programs' 2,332 functions lift; `qilin lift --out` writes each program's code beside the PPU's. Its own differential test (`qilin_spu_difftest`: 3,552 cases, 227,328 runs against a separately written reference) is in `ctest`.
- The SPU lifter's floating point, from IBM's public instruction-set document: single precision in its extended range (truncation, no denormals, NaNs or infinities, saturation) done exactly in whole numbers; `fi` exactly; the estimates by tables of this runtime's own, a stated choice checked against the document's bound; double precision on the host's doubles. 2,330 of 2,332 SPU functions lift; the test is 4,080 cases and 362,496 runs.
- SPU threads (system calls 170 to 194, `sys_spu_image_import`): a thread runs its program's lifted code on a host thread, with memory transfers, the atomic line pair, mailboxes, events to the game's queues and the system's stop codes as hooks (`docs/runtime.md`).
- A decoder for the RSX's vertex and fragment programs (`recomp/src/rsx_program.*`), checked against each program's own Cg tables: all 242 of the game's agree. `qilin shaders --disasm` prints them (`docs/recompiler-core.md`).
- The RSX's programs translated to SPIR-V at build time, by a SPIR-V writer of the project's own (`recomp/src/rsx_spirv.*`, `spirv.*`): all 242. `qilin shaders --out` writes them; `ridgeracer7_shader_check` gives them to the local Vulkan driver, which takes all 242, and `tools/check/validate_shaders.py` to Khronos' `spirv-val`, which passes all 242 (`docs/recompiler-core.md`).
- The RSX's drawing on Vulkan, in a first design that keeps guest memory the only truth (`docs/runtime.md`): vertex program and constant uploads, draws of arrays, clears, flips into the window. The window opens on the main thread, the game runs on a thread of its own. The game's frames reach the window (black: it is loading).
- `RR7_SAVE_FRAME`: a flip's picture written to a file.
- The save data utility's automatic load and save (`cellSaveDataAutoLoad`, `AutoSave`): saves as folders on the port's hard disk with their `PARAM.SFO`.
- The message dialog (`cellMsgDialogOpen`, `Close`), shown in a message box over the window, the player's answer passed to the game.
- The renderer draws in batches: surfaces stay on the GPU between the points where the game can look, and go back to guest memory there.
- Textures (A8R8G8B8, the 16-bit formats, DXT1/3/5; swizzled or linear; mipmaps; the remap) and their samplers; the alpha test, in the translated fragment programs; points, lines, fans, quads and polygons.
- The game draws its first screen (the Dolby Digital logo) in the window.
- The depth test (Z24S8, as D32S8 where the GPU has it) and culling; the game reaches its title screen.
- The renderer's speed: host-cached staging, surfaces not uploaded again while guest memory is unchanged, only written surfaces copied back, a texture cache checked by hash. About 33 flips a second on the title screen, from 26 a minute.
- Films: PAMF, the demultiplexer and the MPEG-2 decoder (`film.cpp`), with FFmpeg's libavcodec built from the files two decoders and a parser need (`cmake/ffmpeg.cmake`). The game plays its title film.
- B8 textures; `cellFontGetFontIdCode`. The game reaches its main menu.
- Films' sound: `cellAdec` with FFmpeg's ATRAC3plus decoder. The game reaches Ridge State Grand Prix.
- Textures hashed once a batch, not at every draw.
- SPURS event flags in guest memory, in the SDK's layout as the game's tasks use it.
- The race's 3D world: the clear's rectangle starts covering everything, as the game assumes. `RR7_DRAWLOG` and `RR7_SCENE_TEST` for finding such faults.
- Memory: an ended SPURS task's record (with its 256 KiB local store) is dropped, and the film decoder holds at most four pictures. The process peaked at 10 GB; now 1.3 GB. The game reaches its first race (heads-up display drawn, 3D world black).
- The music: `cellAtrac` on FFmpeg's ATRAC3plus decoder. An event flag's queue is freed when it is detached (the game does so every frame).
- Tasks made by other tasks (the taskset's records); the RSX's inline transfers (NV3062, NV308A), indexed draws, primitive restart, cube maps, polygon offset; a renderer arena that grows. `RR7_QUIET` for test runs. The game reaches the loading of its first race.
- A SPURS kernel for the tasks: its data in their local store, its calls (end, wait to be signalled), the taskset's masks in guest memory; `SpuHooks::native_call` for the lifted code's calls outside the program. The game reaches Machine Select.
- SPURS tasks, run as SPU programs on host threads, and SPURS event flags; tasksets joined and shut down.
- `RR7_SECONDS`: a timed run that saves its last picture and reports where the renderer's time went.
- The controller: the window's gamepad or the keyboard as the first port's DualShock 3. `RR7_ANSWER` and `RR7_PRESS` for runs with nobody there.
- `RR7_RSX_TRACE` logs every RSX method and its argument.
- `RR7_ERRORS` and `RR7_FILES`: logs of the error codes handed to the game and of its file reads. `RR7_CALLS`, `RR7_DUMP` and `qilin lift --registers`, for finding a fault (`docs/runtime.md`).
- The clock library (`cellRtc`).
- The stencil test (both faces) in the renderer.
- `Play Ridge Racer 7.bat` and `Update Ridge Racer 7.bat`, as the other recomps have: build the game from the player's own copy (pulling the latest code first, for Update) and start it. The build compiles as many files at once as free memory allows.
- The FPSCR on the PPU (`mffs`, `mtfsf`) and the SPU (`fscrrd`, `fscrwr`), with their differential test cases: every function of the game lifts, 14,294 on the PPU and 2,332 on the SPU. A rounding mode other than to nearest, or an exception enabled, stops the game by name (`CpuHooks::fpscr_mode`, the SPU's halt).
- State the renderer doesn't take is refused by name instead of ignored: flat shading, logic operations, the depth bounds test, two-sided vertex colours, user clip planes, polygon stipple, polygons drawn as points or lines, a window offset.
- The control-flow pass proves 293 of the 296 switches' sizes from the bound the code checks (264 before): the compare is found anywhere above its branch, stopping at anything else that writes the same CR field, and a switch's block may follow another's table or be entered by `bgt` then `b`. Every newly proven size equals the size found before; unit tests hold each rule.
- The depth bounds test, as Vulkan's (the stored depth against the bounds, which are part of the pipeline); a GPU without it stops the game by name. The game uses it on its way to a race.
- `RR7_SAVE_FRAME` takes a list of flips; `RR7_DRAWLOG` gives each draw's viewport, clip and scissor.
- The settings menu, the other Qilin recomps' (Dear ImGui, fetched and pinned at WindWakerHD's commit, v1.93.0): F1 or Esc (a controller: Back and Start) opens it over the game, which pauses; Close and Quit top right; closing saves `ridgeracer7.ini` in the data folder. Controls (press-to-bind each DualShock 3 button and stick direction to keys, a pad's buttons or the mouse), Display (full screen, the display, whole multiples, fit or fill, smooth or sharp, the CRT look, vsync, the refresh's matching, the graphics device, frame times on F3 with the display's refresh), Game (the console's language, English or Japanese, which button confirms, its nickname, the user's name and the time zone, which `cellSysutilGetSystemParamInt` and `String` now give the game). The enhancements the renderer can't do yet are shown greyed out (`docs/runtime.md`).
- The pause under the menu (`pause.*`): the RSX's thread at a flip, the vertical blank's before its handler and the sound mixer's are held, each where it holds no lock and runs none of the game's code; the vertical blank goes on from the next, not catching up.
- `ridgeracer7_settings_test` (in `ctest`): the settings file read and written, bad lines refused by number, the controller built from the bindings (the triggers' pressure, the sticks' keys), the pause holding a thread and letting it go.
- `host/`: `Display::pause_frame_times` and `refresh_hz`, from WindWakerHD's.
- The scheduler (`kernel_sched.*`, `docs/runtime.md`): guest PPU threads run guest code only while they hold one of two core tokens, handed out by priority, the longest ready first among equals; a thread gives its token up whenever it waits (the system's objects, sleeps, yields, joins, file reads and writes, joins of SPU and SPURS work, memory pools, the films' decoder threads, the RSX's command-buffer wait) and a thread of better priority takes one at the holder's next call into the system. A thread kept waiting while the holders run on without calling the system runs on a lent token (at once if it outranks one of them, as the console would have preempted it; after 250 us if it is as good as the worst, 50 ms if every holder is better), logged. Taking and giving back a token with nobody waiting is one compare-and-swap. `RR7_FREE_THREADS=1` turns the tokens off. Its game-free tests are `ridgeracer7_sched_test` in `ctest` (21 cases).
- C++ exceptions in the lifted code: the guest's unwinder can enter a landing pad (`docs/recompiler-core.md`, "C++ exceptions"). Its `__builtin_eh_return` epilogue (`add r1,r1,r10; blr`, found four times in the game and confirmed by shape: any other stack adjustment by a register is refused by name) throws `GuestUnwind`; the 932 functions with landing pads are lifted twice, from their start and from their pads, and run under the runtime's one `try` (`run_with_landing_pads`), which takes an exception for one of their pads in their own frame. A `GuestUnwind` nothing takes stops the game by name. The game's lifted code must be lifted again. The differential test runs a program that throws through the epilogue to a frame two calls up, against the reference.
- The control-flow pass finds the functions that never return (47 in the game: those whose every way ends in a call of one that doesn't, `sys_process_exit` and `sys_ppu_thread_exit` to begin with, a trap or a loop), and with them proves the last 3 switches' sizes: all 296.
- `ridgeracer7_render_test` (game-free, in `ctest`): each texture format's channel and byte order, the remap's slots and selectors, the swizzled layout, a colour surface's pixels as the renderer's image holds them (the same as a texture of those bytes, which the copy of a surface to a texture on the GPU relies on), vertex attributes and depth words, held to their definitions. Read against them, no texture format, the remap, the surfaces or the fragment programs' colour output had their channels exchanged: the colours seen exchanged in the first race were the fog's (the ADD fix below). The renderer's conversions between guest memory and the GPU are in `render_formats.*`.
- Polygons drawn as lines or points (Vulkan's polygon mode, with `fillModeNonSolid`, which the host layer now turns on where the GPU has it), with polygon offset by the mode's own enable; primitive restart for points and lines. Primitives are assembled by a tested pure function (`render_state.cpp`); a draw whose pieces were all too short for a triangle no longer hands the GPU restart indices.
- The window offset (`SET_WINDOW_OFFSET`): the window's origin on the surface, moving the viewport and the scissor alike (*a stated reading*), instead of a stop.
- Logic operations, as Vulkan's (in place of blending), where the GPU has `logicOp`; instead of a stop.
- Flat shading: a fragment program that reads a colour has a flat form, translated at build time beside the plain one (`qilin shaders` now writes a program's other forms for draw state; `validate_shaders.py` and `ridgeracer7_shader_check` take them too: 28, all passing), and primitives are made into lists with the RSX's provoking vertex first (its last, OpenGL's convention, or its first by `SET_FLAT_SHADE_OP`), their windings kept. `ridgeracer7_shader_forms_test` holds what each form declares.
- Two-sided colours: a fragment program's two-sided form reads the vertex program's back colours on back faces, made where some vertex program writes one (none of this game's does: a draw that needs one stops by name, as before but for the reason).
- User clip planes: a vertex program that writes a plane's distance (`FOGC` and `PSZ`'s y, z, w, a stated reading) has a clip form writing `ClipDistance`, each plane's test (off, LT, GE) a specialisation constant, used where the GPU has `shaderClipDistance` (the host layer turns it on where it is). None of this game's vertex programs writes one, so it has none and a draw with a plane on stops by name, as before but for the reason. Polygon stipple stays refused: Vulkan has none.
- Line stipple (`SET_LINE_STIPPLE`) is refused by name where lines are drawn (Vulkan 1.3 has none), instead of being ignored.
- Per draw, less work for the CPU and the driver: the constants are one descriptor set a batch with dynamic offsets, not a set allocated and written for every draw; a draw with the textures of the set bound reuses it; the pipeline, viewport, scissor, push constants and constant offsets are set only when they change; vertex attributes are bound in one call; a sampler is found without a vector allocated for its key, and a flush's reason without a string made. The RSX's thread finds a state method by a compile-time bitmap, not a scan of the table, for every command word.
- `renderer.cpp` split: the shader modules, pipelines and samplers (`renderer_pipelines.*`, a `PipelineCache`), the pure state (`render_state.*`) and conversions (`render_formats.*`) are files of their own; `renderer.cpp` keeps the batches, surfaces, write-back and presentation (1,833 lines to 1,584).
- SPU helpers in NEON on ARM64 (GCC and Clang): `shufb` as one `tbx`, the byte shifts by table, the element shifts, multiplies, compares, logic, `selb`, `cntb`, `sumb`, and single precision on the float unit with FPCR set for it (`docs/recompiler-core.md`). Checked by cross-compiling for the Pi 4 and macOS and by the differential test run through a lane-by-lane rendering of NEON's intrinsics on x86-64; not yet run on ARM64.
- A relaxed way of SPU single precision, the default for play: the host's float unit as it is (truncation and flush to zero, zeros made +0), without the SPU's range past 2^128; `QILIN_SPU_FLOAT=exact` or `whole` for the exact ways. The differential test checks both exact ways and bounds the relaxed one.
- `QILIN_FP_EXACT` (CMake, off by default): builds the runtime and the game in the exact floating-point mode the differential test uses; the default is the relaxed mode, for play.

### Changed
- The race at the game's own 60 flips a second for most of a lap, from about 31 (`docs/runtime.md`, "The race at 60"): a cube map whose six faces are surfaces the renderer holds is copied from them on the GPU (the race's reflections ended a batch and wrote six surfaces back on the RSX's thread each frame), and a texture is copied from a surface again only when the surface has changed; textures unchanged at two uses in a row have their guest pages made read-only and aren't hashed while no write faults there (30-37 MB a race frame, `RR7_HASH_TEXTURES=1` to hash them); at a vertical blank the RSX's thread waits for, the game's handler is called once the RSX has gone on from the flip (the game's thread, woken first, slept 5 ms polling for the flip's label). The RSX's thread is busy 8.7 to 11.4 ms a race frame, from 19.6 to 19.9.
- The window takes the GPU queue's lock only while it uses the queue (`Display::set_queue_lock`), not while it waits for the screen: the RSX's submissions no longer wait for the window's vsync.
- SPU lifter: a register's preferred word has a local of its own where it is read, made from the operands' words where that is cheaper, and a pointer followed (`lqd`, then `rotqby` by the same address) is one load: `SmokeCreateVertex_r.elf`'s benchmark from 4.1 ms to 2.4. The SPU's exact float ways are out of line (the largest lifted file compiles in 35 s and 0.54 GB, from 55 s and 1.1 GB); the mode is a process-wide value, not a thread-local; `cg`, `bg`, the multiplies, `avgb`, `absdb`, `sumb`, `xswd` and the whole-register bit shifts are SSE2, and `shufb` takes 12 SSSE3 instructions, from 18; the local store's copies swap sixteen bytes at a time.
- The sound mixer is paced by the sound card and waits for the game: its blocks follow the card's crystal on an absolute schedule trimmed by the card's queue (no resampling), it sleeps with a high-resolution timer at the host's highest priority (Windows' "Pro Audio" class), and a block the game hasn't written yet (a taken block is marked with a pattern, not zeroes) is waited for, up to 50 ms, instead of played empty. The game writes each block at the read index as it is when its sound core answers, so a late answer used to cost a gap and a lost block. Pausing fades the sound out and back in. Once a second the mixer logs late wake-ups, waits for the game, blocks missed, the card running dry and clipping when any happen (each second with `RR7_AUDIO_VERBOSE=1`), and their totals at the end of the run (`docs/runtime.md`, "The sound's timing").
- The controller's layout is the settings' (`[controls]`), its defaults the keyboard layout `main.cpp` had; L2 and R2 bound to a pad's triggers keep their pressure.
- `host/`: `present_again` no longer stops the frame times (as WindWakerHD's): showing the last picture again between the game's no longer drops the next frame time.
- README rewritten to the layout shared by the QilinRecomp projects: what works and how to build and play it, without the development history.
- SPURS tasks start for less: each SPU program's ELF is parsed once (checked against its headers at every use), local stores are kept zeroed between threads, a task's host thread is kept for the next task, the kernel's three calls are plain functions instead of `std::function`s, and a memory transfer no longer takes a lock to look through the (empty) list of forbidden ranges. Starting a task costs under 3 microseconds of its starter's time, from 45 to 80; a start and an end about 70, from 150 to 190 (`ridgeracer7_spu_test bench`). `ridgeracer7_spu_test` (in `ctest`) runs made-up SPU programs as tasks and as a thread group with no game.
- A film's pictures are converted to ARGB a row at a time, each pixel stored as one word: 3.8 ms for a 1280 x 720 picture with MSVC, from 8.2 (Clang's code was already as fast); the same bytes as before on 20,000 random pictures and every Y, U and V for both colour matrices. The demultiplexer keeps its list of streams from packet to packet instead of making one for each; the music decoder keeps its packet, frame and frame buffer (and frees its FFmpeg objects by RAII); the sound mixer reads each block from guest memory directly and keeps its list of queues to tell.
- A SPURS task waiting to be signalled is woken only by an atomic put to a taskset's line (only such a put can signal it), not by every SPU program's every atomic put. A thread group started again keeps its local store where it was (zeroed), as before the kept local stores, so `sys_spu_thread_read_ls` and `write_ls` never meet one given back.
- The SPU's `shufb` and its whole-register byte shifts and rotates (`rotqby`, `shlqby`, `rotqmby` and their forms), among the commonest instructions in the game's SPU code: `shufb` builds each word from its picks straight from the source words (about 35 ns to 20 a call, in a dependent chain, with MSVC and Clang), the byte shifts work on the register as two 64-bit halves (`rotqby` 35 ns to 8 with MSVC, 28 to 2 with Clang). `fsmbi` takes each word from a table of sixteen. The same results as before on 21 million random and exhaustive cases (every count, every control byte in every place, every `fsmbi` mask), and the SPU differential test passes.
- Mutexes, condition variables, lightweight mutexes, semaphores and event queues wake their waiters in the order their attribute asks for (`SYS_SYNC_FIFO`, or `SYS_SYNC_PRIORITY` and `_PRIORITY_INHERIT` by priority, the longest waiting first among equals), and hand what is let go (ownership, a count, an event) straight to the one woken. A protocol the runtime doesn't know stops the game by name.
- The RSX's side of a frame costs less CPU, measured without the game by `ridgeracer7_rsx_bench` (a synthetic frame of 2,000 draws through the command processing, the draws' gathering and the renderer with every Vulkan call stubbed; best frame, MSVC): 10.6 ms a frame to 6.5 with surfaces written back at every flush, 5.4 to 4.3 written back when touched, and the GPU given exactly the same (a digest of every draw's state, vertices, indices, constants and textures, and of the surfaces written back). A batch's texture sets are kept by what they hold and bound again, so such a frame no longer runs out of its 1,024 sets and flushes twice; commands' runs of state methods, vertex program words and constants are stored in one byte-swapping pass (276 to 206 us a frame); a draw's vertex program is made into bytes only when it changes and its fragment program copied at once (gathering 880 to 650 us); the pipeline of a draw like the one before is found without a look in the table; surfaces are hashed as they are copied, a surface a batch only read keeps the hash it was read with, and the hash runs eight lanes (12 to 21 GB/s); a depth surface's rows go back to guest memory in 1.16 ms from 1.83 (1280 by 720); put is read again only when get has caught up with it.
- The RSX's state table, vertex programs and constants and the gathering of a draw are `rsx_state.hpp`/`.cpp`, which need no game; `rsx.cpp` keeps the thread and the methods that act.
- The lifted SPU code is several times faster (`docs/recompiler-core.md`, "Speed"): a function's registers are locals, written back around calls and returns, in the host's vector registers (a register is a union with x86-64's `__m128i`); the common helpers are SSE2, `shufb` and the byte shifts SSSE3 (MSVC; the runtime stops by name on a processor without it); the single-precision float forms are the host's float unit inline; constants (`ilhu`/`iohl`, `fsmbi`) are folded and the compiler's moves are copies; the local store is kept in the host's word order, so a quadword's load or store is one 16-byte copy. On the game's programs, run from their entry on a made-up machine with the same results as before: `SmokeCreateVertex_r.elf` 31.1 ms to 4.1, `SmokeFrameMove_r.elf` 123 to 39 microseconds. The heaviest file to compile (`spu_p24`) takes MSVC 15 s and 0.6 GB, from 169 s and 4.2 GB.
- The sound core's SPU thread (`bnusCoreSpu.elf`) runs at the host's sound-worker priority: it runs every sound period (5.33 ms), on the sound's critical path.
- No waiting by spinning or by the host's coarse sleeps (`docs/runtime.md`, "Waiting"). `sys_timer_usleep` sleeps precisely (a high-resolution waitable timer on Windows, 1 ns timer slack on Linux): the game waits for the RSX to reach a reference (the SDK's finish, linked into the game, at `0x3a70dc`, called from its graphics code at `0xbc750`) by `sys_timer_usleep(30)` in a loop, which slept 1.5 ms a time with SDL's 1 ms timer and 15.5 ms without, and now sleeps 0.5 ms on Windows and about 30 to 90 us elsewhere. The vertical blank's thread and the RSX's wait for a flip to be shown sleep precisely too, and the timers' thread parks precisely until the next is due. A thread waiting for a lent core token no longer looks again every 250 us: it parks until it may borrow, and is woken sooner only when the holders or a priority change; an equal thread was lent a token after 15 ms on Windows (the condition variable's timeout), now after 0.5 ms, and each wait wakes once instead of every 250 us (200 times in 50 ms on Linux). The RSX's thread no longer spins (2,000 yields each time it ran dry, and a yield loop on a label or a jump to itself): it spins 20 us, then parks, woken by any guest thread's call into the system that finds what it waits for (put moved, a label written) and by the command buffer's callback, or after 0.1 ms (1 ms once idle for 2 ms). The command buffer's callback no longer yields in a loop while the RSX reads the piece it wants: the RSX wakes it at each jump.
- Waits shorter than the host's timer are precise too: the timer's floor is measured once (about 0.56 ms on Windows), a sleep uses the timer only for the part above it and then spins 5 us and yields the host core to the end. `sys_timer_usleep(30)` takes 30 us (512 us with the timer alone, 1.5 ms before this round), yielding about 100 times. The RSX's waits yield in a loop for their first 2 ms, looking each time, instead of parking 0.1 ms at a time: a store of the game's with no system call after it is seen within microseconds (0.5 ms or more before), at about 4,000 yields a millisecond; then they park a millisecond at a time, and each vertical blank pokes the RSX too.
- A thread waiting for a lent core token parks the same precise way (`Parker::park_until_precisely`: the timer to the floor before its time, then spin and yields, still woken early by a grant or `hurry_waiters`): an equal thread is lent its token after 252 us on Windows (517 us with the timer alone, 15 ms before this round), a worse one after 50.02 ms; the game's sound thread (priority 0) borrows at that patience every 5.33 ms block.
- The renderer for a tiler and for less CPU (`docs/runtime.md`): a pipeline fixes only what Vulkan 1.3 can't set per draw (depth, stencil, culling, depth bias and the topology within its class are extended dynamic state 1 and 2), 64 pipelines on the bench's frame against 128; a clear that begins a rendering instance is its load operation; texture uploads go ahead of the batch's draws instead of ending its rendering instance (the bench's first frame: 1 rendering instance against 52, no attachment loaded); the arenas are in memory the GPU and CPU share where there is enough of it; vertex attributes are given in their own formats (24 bytes a vertex against 48 on the bench, 0.35 ms against 0.96 for its 200,000), every format checked at the start; only the vertex constants a program reads are copied (`qilin shaders` records them: 9.5 MB a frame written to the arenas against 24.1). The bench's frame with lazy write-back: 4.4 ms to 3.6 (MSVC), its digest of what the GPU is given at every draw unchanged.
- `ridgeracer7_rsx_bench` digests the GPU state in effect at each draw (the pipeline's, with its dynamic state), the vertices as the GPU reads them through each pipeline's formats, and the constants each program reads; it counts pipelines made, rendering instances and their loads, and bytes written and copied, and takes `--pipelines FOLDER` (`ctest` runs it twice on one folder).
- The game builds with Clang on Windows (clang-cl, through Ninja, or Visual Studio's `-T ClangCL`), and `tools/build-ridgeracer7.ps1` takes it for a new build where clang-cl 19 or newer is installed (`-Compiler msvc|clang` to choose). Measured on the lifted code (`docs/toolchain.md`): the SPU programs run in 62% of MSVC's time, the PPU code is about level and a third to three quarters smaller, and files compile in a quarter of the memory or less (SPU programs three to four times faster). MSVC stays supported.
- GCC and Clang builds for x86-64 use SSSE3 (`-mssse3`), as MSVC's always has: without it `spu.hpp`'s shuffles fell back to plain C++, and a lifted SPU program ran 2.5 times slower than with MSVC.
- `cmake/toolchain.cmake`: processor presets (`QILIN_CPU`: `pi4`, `pi5`, `x86-64-v2`, `x86-64-v3`, `native`), the lifted code at `-O2` (`-O3` measured no faster; `QILIN_LIFTED_OPT`), link-time optimisation of the game (`QILIN_LTO`: ThinLTO, GCC's LTO or MSVC's `/LTCG`, off by default until a game run measures it) and profile-guided optimisation (`QILIN_PGO=GENERATE|USE`; a profiling build writes its counts when the game ends). `-ffp-contract=off` now reaches clang-cl too. No module scanning (the project has no C++ modules).

### Checked
- clang-cl builds the whole project with warnings as errors and passes all 48 tests, the differential tests included; the lifted code compiles for `aarch64-linux-gnu` with the Pi presets (`docs/toolchain.md`).
- The SPU differential test runs whole programs too: 200 random programs of two functions (a loop, branches over code, a call, a conditional return, a constant split by a label), lifted whole and run from 64 states each against the reference stepping through them; all 12,800 runs agree, with the vector helpers, SSE2 alone and plain C++ alike. Not reloading the registers after a call gave 64,220 disagreements; constants known across a label 29,611.
- `ridgeracer7_audio_test`: the mixer's pacing simulated between a fake sound card and a fake game that answers as Ridge Racer 7's sound thread does, jittery and sometimes late: no block lost or missed in 3,751, the card never dry, its queue on its target, with drift of 1000 parts in a million either way, a large card request, stalls of 40 and 300 ms; the old mixer loses a tenth of the same game's blocks with a 1 ms timer, and most of them with the system's 15.6 ms one.
- `ridgeracer7_sched_test` waits and wake-ups (`lend-wakes`, `lend-hurry`, `waking`; `bench` for costs): a thread lent a token after 50 ms wakes once (it took 57 to 63 ms and woke 4 to 5 times on Windows before; 200 times on Linux), an equal one after 517 us waking once (15 ms before), and one let borrow by a change of priority 23 us after it; `sys_timer_usleep(30)` takes 512 us on Windows; a doorbell rung 20 times wakes its waiter 20 times, 10 us after each ring; an unrung change is seen within 1.5 ms with 14 wake-ups in 10 ms. A token taken and given back costs 6 ns, a switch point or a yield with nobody waiting 2 ns, a token handed to an equal thread and back 5.3 us.
- On the owner's PC: the game starts its sound core (`bnusCoreSpu.elf`) as an SPU thread, which runs; it reads and unpacks its first packs of `RR7.DAT`, and runs on to its first drawing: it stops at the RSX method that loads a vertex program. 110 of its 248 imports and 54 of its 78 system calls are provided.

### Fixed
- FFmpeg's decoders were handed films' access units and the music's frames with nothing after their last byte, though they may read up to 64 bytes past a packet's end: each now has those bytes, zeroed.
- A film's sound stream reset (`cellDmuxResetEs`) while the demultiplexer's thread waited for room in the stream's ring left that thread reading past the end of what it had pending; it now drops it, as the reset meant.
- Building the game no longer needs 10 GB for one file: the SPU helpers that loop over sixteen bytes are left to MSVC's own inlining (`QILIN_SPU_BULKY`), which brings the heaviest file (`spu_p24`) to 4 GB and two minutes from six and a half. The build scripts count 5 GB per compiler.
- The renderer no longer writes every surface back each time the RSX briefly runs out of commands mid-frame: it waits 2 ms first (labels, waits and flips still flush at once).
- `sys_memory_allocate` could give the same address twice when blocks of both page sizes were allocated: the game's packs then overwrote one another, and it faulted going over one's table.
- The archive's directory: a record begins with its name, not ends with it. Every pack and file had its neighbour's name since v0.5.0 (`docs/data-files.md`).
- Trees, fence posts and banner frames were the fog's blue: a vertex program's ADD reads its second source from slot 2, and the translation and `qilin shaders --disasm` took slot 1 (unused, read as the position). `RR7_DRAWLOG` gives a draw's programs and vertex constants.
- Per draw, less work: the programs are found by comparing with the last eight drawn (a fragment program's constants left out) before any hashing; the vertex program's bytes are built a word at a time; a pipeline's key is a fixed array in a hash table, not a vector in an ordered map. A vertex attribute's array is converted in one call, its type chosen once (a template per type), a normal half built from its bits (the same floats: every half and 20,000 random arrays checked). A surface written back is hashed row by row as each row is written, while it is in the cache, not in a second pass over guest memory (rows only: the pitch's padding past them isn't part of the picture). One `Draw` is reused for every draw (`Draw::reset`), so its index list and programs no longer allocate each time. The draw's index list is no longer copied twice on the way to the GPU (spans over the game's list, or over a kept 0, 1, 2... list), and its other per-draw lists are fixed arrays (at most 16 each) or kept between draws. The texture cache is a hash table, as the pipelines are. The 468 vertex constants (7.5 KB) are copied into the batch's arena only when the game has changed them since the batch's last copy, not for every draw: less copying, and fewer batches ended for a full arena. Textures decode faster (the same texels, checked against the old decoder on 40,000 random textures): a swizzled texel's place from per-column and per-row tables, the remap as a table, and 32-bit texels kept as stored turned a word at a time (4.7 to 11.8 times as fast for large ones).
- Surfaces are written back to guest memory when something touches them, not at every flush. After a flush a drawn surface's guest pages are made unreadable; the first access to one (the game's code, an SPU, the RSX's own reads, a flip showing it) faults, and the fault writes that surface back from its staging buffer and lets the access go on. File reads and writes into such pages, which the host's system can't fault for, write them back first. A surface still waiting can't have changed in guest memory, so it is no longer hashed when the next batch draws to it. `RR7_EAGER_WRITEBACK=1` brings back writing everything at every flush (`docs/runtime.md`).
- Clears are done on the GPU, in the renderer's batch, not on guest memory after a flush (which wrote every surface back first): a clear of a whole surface doesn't read it in at all. And a surface waiting to be written back is copied off the GPU only when it is touched, not at every flush: the copies back were most of the GPU's time.
- A flip shows its picture from the GPU: the drawn surface is copied, on the GPU, to a picture of the renderer's own that the window shows (`renderer_flip`), not read back, converted on the CPU and uploaded again. Only a display buffer the CPU wrote goes the old way.
- Flushes no longer wait for the GPU: up to three batches are in flight, each with its own command buffer, arena, descriptor pool and timestamps, waited for only when their turn comes round again. Whatever touches a surface still drawing copies it out by a submission the queue runs after the batch.
- A texture that is a colour surface the renderer holds (2D, linear A8R8G8B8 with its channels as stored, at the surface's address with its size and pitch, drawn in the batch or not yet written back) is copied from the surface's image on the GPU: no flush, no write-back, no hash, no decode. A race's bloom and reflection passes read such pictures some 300,000 times in 20 minutes.
- The gamepad's triggers are L2 and R2 with their pressure (0 to 255 as pulled), not on or off at half way: a race's throttle and brake can be held part way.
- The RSX's inline transfers no longer flush the renderer's batch unless they write over a surface drawn in it: they were nearly all of the fly-by's flushes, at about a flip a second.
- SPURS: two SPUs' atomic puts to a taskset at once could both start the same task, whose second copy, ending, cleared the bits of a task made again with its number ("task 2 marked to run, and not enabled"). A task is now taken under the lock, and a task's end changes its bits and this runtime's record of it together.
- Surfaces are converted to and from guest memory a word at a time, not a byte (the same bytes, checked on every case against the old code): writing back took most of a race's time. A timed run's report counts flushes by what asked for them.
- Streamed music (`cellAtrac`) stopped the game in its first race: frames start after the file's header, so once the ring buffer had gone round, a frame ran over its end, and was read past it. Such a frame is now read in two parts. `RR7_DRAWLOG` gives a draw's fragment constants.
- The build scripts count 8 GB per compiler, not 5: four compilers at once ran a PC with 22 GB free critically low, though one measured alone peaks at 4 GB.

- A surface written back no longer puts back pixels nobody drew. Each surface keeps the rectangle drawn or cleared since it was last written back (draws' scissors, clears' rectangles), and only that goes back to guest memory and has its pages made unreadable. The rest of the image is a copy of guest memory from when a batch began; written back, it put old bytes over whatever the game had written there since. A surface declared larger than what is drawn on it reached over the game's command buffers, and the RSX then met zeroes: the rare stop at a jump to offset `0x1b00` (seen at about flip 4500, and again after flip 10,800).
- The PPU's `sync`, `lwsync`, `eieio` and `isync` are lifted as the host's fences, not as nothing (the compiler could move the game's stores past them, and an ARM host's memory reorders them); the RSX's thread fences after reading `put`.

- Flips wait for the vertical blank as the game's flip mode asks (2: at the next one). One flip may wait to be shown: the RSX goes past a flip and waits at the next until the last has been shown, so it is never more than a frame ahead of the display. Flips shown at once let the RSX's thread, once the renderer was fast, run ahead of the game: it reached the jump the game ends each frame's commands with (to `0x1b00`, in the default command buffer) before the game had written what follows there, and ran on through zeroes. That was the rare stop at a jump to `0x1b00`: a write watchpoint (`RR7_WATCH_WRITES`) showed that word is never wiped, only not yet written.
- A thread's stack is whole 64 KiB pages, however little the game asks for: one of its threads asks for 16 KiB and uses some 50 KB formatting a log line.
- An attribute a vertex program reads that the draw gives no array reads 0, 0, 0, 1 (its starting value: the game sends none of the methods that set one), instead of stopping.
- One image for a piece of memory drawn as surfaces of several sizes (by address, format and pitch): the game draws 256 by 128 passes in the corner of 1920 by 1080 buffers, which as separate surfaces flushed the batch, wrote one back and read the other in at each change (39,000 times in a 20-minute run).

- SPU single precision on the host's float unit (x86-64): each SPU thread sets its float unit to round toward zero with denormals zero in and out, under which an add, subtract or multiply gives the SPU's result bit for bit, and a fused multiply-add too, done in double precision; zeros are made +0 and lanes the host can't stand in for (an operand's exponent 255, a result's 254 or more) are done the exact way. 600 million lanes of the six operations, weighted to the hard cases, agree bit for bit with the exact way; an operation takes about a quarter of the time. ARM hosts, and the differential test, keep the exact way.
- A guest thread's record of where it is (`RR7_WATCH`, `RR7_PROFILE`, a fault's report) is reused once its thread has ended, not kept for ever: the game starts SPURS tasks, each a guest thread, every frame.
- `RR7_PROFILE`: every millisecond, where each guest thread is (which system call, which of the game's functions); a timed run logs each thread's commonest places, and the SPURS tasks' starts and running times by program. It showed the frame rate is set by the main thread waiting for the vertical blank and for the SPURS effects tasks.

### Known
- The heaviest lifted file (`spu_p24`) still takes MSVC 4 GB and about two minutes: its longest function is 2,500 lines.

## [0.13.1] - 2026-11-25

### Fixed
- Detaching a running PPU thread no longer detaches its host thread a second time at exit. Detached threads retire their bookkeeping; detaching a thread already claimed by a join is rejected.
- File reads keep their descriptor locked until the read completes, so another guest thread cannot close the host file underneath them.
- File creation and truncation check descriptor availability first. A full handle table leaves existing files intact and does not create new files.

### Tests
- Added game-free tests of the real file/thread syscalls: descriptor exhaustion, a controlled read/close race, detached-thread exit and a normal join. The first three fail against the previous code; they pass with the fixes.

## [0.13.0] - 2026-11-21

The game runs to the start of SPURS; the window layer is in.

### Added
- `host/`: the other Qilin recomps' host layer with this game's names: window and events on SDL3, Vulkan 1.3 through volk, presentation, frame times, with its tests. SDL3, the Vulkan headers and volk are fetched and pinned, as there. The game doesn't draw into it yet.
- The RSX's set-up (`cellGcmSys`) and the RSX itself: a thread that reads the commands the game writes, keeps the state they set, writes the labels, and stops at any method it doesn't know (`docs/runtime.md`). A vertical-blank thread calls the game's handler at 59.94 Hz.
- The video output (`cellVideoOut`): one display, taking 1080p, 720p and 480; the game configures 1920 by 1080.
- The font library (`cellFont`) on FreeType 2.13.3, fetched and pinned. The console's own fonts are the player's to supply from a PS3's system software (`--flash`, or an RPCS3 folder beside the game's): by the owner's decision of 2026-11-21, as is FreeType.
- `vrefp` and `vrsqrtefp`, as the correctly rounded values: a stated choice within the architecture's bound, checked against a whole-number reference (`docs/recompiler-core.md`). 14,292 of 14,294 functions now lift.
- A bad memory access is reported with the guest address, the thread and the lifted functions on the stack, where before the process ended silently. `qilin lift --pc` makes the report name the instruction.
- Development aids: `RR7_WATCH` (where each guest thread is) and `RR7_RSX_SURVEY` (the RSX methods not yet provided).

### Fixed
- A semaphore's post goes to the thread that has waited longest. The poster could take its own post back, which left the game's text thread drawing before its surface existed.
- `report.cpp` includes what it uses (macOS's build of v0.11.0 and v0.12.0 failed).

### Checked
- On the owner's PC: the game runs to `cellSpursInitialize`; the host layer's tests pass (Vulkan device, offscreen frame, virtual controller); the differential test agrees over 5,450 cases and 1,346,784 runs, and fails when either estimate is given a wrong last bit.

## [0.12.0] - 2026-11-21

The game runs to graphics initialisation.

### Added
- The first layer of the system, each function added when the game reached it (`docs/runtime.md`): thread-local storage; lightweight mutexes, mutexes, condition variables and semaphores; threads (create, exit, join, detach, priorities); event queues and ports; timers; memory in pages; memory pools; the clock and sleeping; the console's terminal; the console's settings and the disc's description; controllers and USB as a console with nothing plugged in. 40 of the 248 imports, 39 of the 78 system calls.
- What the game prints to the console's terminal appears in the log.

### Checked
- On the owner's PC: the game runs its start-up, loads its system modules, starts its force-feedback library (which prints its version), creates its event queues, timers and threads, and stops at `_cellGcmInitBody`: it wants the RSX.

### Not as designed yet
- The scheduler: guest threads run freely as host threads, and priorities decide nothing.

## [0.11.0] - 2026-11-21

The game's first instructions run.

### Added
- The game's machine (`ridgeracer7/src/`): the program loaded at its linked addresses in a 4 GiB guest address space, the first thread with the registers the system hands a process, calls through a register dispatched to the lifted functions, and the boundary with the system: every import and system call arrives by name or number, is run if the runtime provides it, and otherwise **stops the game with a line naming it and its caller**.
- `ridgeracer7`, the game's executable, built from the player's own copy: `qilin lift --out` now also writes a table of every function and, for the functions not lifted yet, ones that stop the game if called. It checks at start-up that the program it is given is the one it was built from.
- `tools/build-ridgeracer7.ps1`: lifts your copy and builds the game in one go. `qilin lift` rewrites only files that changed.
- The runtime's messages and its way of stopping (`rt::log`, `rt::fatal`).
- The first import provided natively: `sys_initialize_tls`.
- `docs/runtime.md`; the planned shape of exception landing pads, in the roadmap.

### Checked
- On the owner's PC: the game builds (14,294 functions, a 40 MB executable), loads, runs its entry point and start-up code natively, and stops at `sys_lwmutex_create`, the first system function not provided.

## [0.10.0] - 2026-11-21

The lifter's third slice: VMX.

### Added
- VMX in the PPU lifter, the part the game uses, and its runtime (`runtime/include/qilin/rt/vmx.hpp`): vector loads and stores, logical operations, select, permute, shifts by bytes, merges, splats, word add and compare, and single-precision add, subtract, fused multiply-add, maximum, minimum, compare and conversions, element by element and bit-exact. Portable C++, no host intrinsics.
- The reference's VMX (`recomp/tests/difftest/ref_vmx.cpp`), on bytes and the integer soft-float.

### Checked
- On the game: 14,196 of 14,294 functions lift (1,016,630 of 1,059,387 instructions).
- The differential test: 5,403 cases, 1,327,632 runs, all agree. A fault put into `vmaxfp` on purpose was caught.

### Not done, and why
- `vrefp` and `vrsqrtefp` (96 functions): estimates whose exact values are the hardware's. Left unlifted until there is a source for them.
- Assumed from public descriptions, to be confirmed against RPCS3: VMX's non-Java mode (denormals as zeros), and the order of operands in a NaN's choice.

## [0.9.0] - 2026-11-21

The lifter's second slice: floating point, bit-exact.

### Added
- Floating point in the PPU lifter, and its runtime (`runtime/include/qilin/rt/fp.hpp`): loads and stores, arithmetic in both precisions, the fused forms, conversions, compares, `fsel`. PowerPC's NaN results, single-precision results rounded once whatever the operands, and the architecture's own conversions of singles in memory.
- The time base (`mftb`), through a hook.
- The reference's floating point (`recomp/tests/difftest/ref_fp.cpp`): integers only, exact in 128 bits, rounded once.

### Checked
- On the game: 13,732 of 14,294 functions lift (914,967 of 1,059,387 instructions). VMX (560 functions) and two functions that use the FPSCR are left.
- The differential test: 4,765 cases, 1,085,808 runs, all agree. Floating-point arithmetic runs from 1,200 states a case.

### Fixed
- Found by the reference on its first run, before any release had it: the slow path of the single-precision fused forms rounded a tie the wrong way when the product underflowed in double.

## [0.8.0] - 2026-11-21

The PPU lifter's first slice, and the differential test.

### Added
- The PPU lifter (`recomp/src/lift.*`): a guest function to a C++ function over `qilin::rt::Cpu`, registers in host locals, written back around calls. Slice 1: integer arithmetic and logic in both widths, rotates and shifts, compares and the condition register, loads and stores, LR, CTR and XER, traps, system calls, and every branch, call and switch. A function with anything else is not lifted, and counted under the reason.
- The runtime's first parts (`runtime/`): the CPU state and the helpers lifted code calls (`cpu.hpp`), and the guest's 4 GiB address space (`memory`).
- `qilin lift` (with `--out` to write the lifted code).
- The differential test (`recomp/tests/difftest/`): a reference interpreter written separately from the lifter, a generator of cases, and `qilin_difftest`, in `ctest`.

### Checked
- On the game: 11,873 of 14,294 functions lift (641,755 of 1,059,387 instructions); the rest wait for floating point (2,053), VMX (363) and the time base (5). All the lifted code compiles with Visual Studio 2022.
- The differential test: 3,602 cases, 172,896 runs, the lifted code and the reference agree on every register, flag and byte. A fault put into a helper on purpose was caught.

### Not done
- Floating point, VMX, the time base; entering a function at an exception landing pad; the SPU lifter. Nothing runs yet.

## [0.7.0] - 2026-11-21

The SPU control-flow pass.

### Added
- Control-flow pass for the SPU programs (`recomp/src/spu_cfg.*`, `qilin spu-cfg`): functions from the entry point, calls, tail calls, addresses in `ila` and in data, and unreferenced code at clean boundaries; the one switch; the channels each program uses; word-by-word coverage.

### Checked
- On the game's 42 SPU programs: 2,332 functions (730 of them called by nothing: library functions the linker kept); **209,492 words: 208,634 code, 4 jump-table entries, 854 padding, 0 unknown**, and no function reaches a word that isn't an instruction.

### Fixed
- The SPU programs' code was counted with each program's 16-byte `.SpuGUID`, which is marked executable but is an identifier: 209,492 words of code, not the 209,660 of v0.3.0 and v0.6.0.

## [0.6.0] - 2026-11-21

The SPU decoder.

### Added
- SPU decoder (`recomp/src/spu.*`, `qilin::spu`): 199 instructions, in the PPU decoder's table shape, reserved bits required to be zero (`docs/recompiler-core.md`).
- `qilin spu-insns`, `spu-profile` and `spu-disasm`.
- `tools/check/verify_spu_decoder.py`, and a CI job that builds its reference: objdump from binutils 2.31.1 for `spu-elf` (pinned by hash, cached), since no current binutils has the SPU.

### Checked
- Against binutils 2.31.1 in CI: 1,664,400 words swept, 1,476,288 valid and identical, 151,494 invalid for both, 36,618 that differ only in reserved bits binutils ignores, none unexplained. The first run found no fault in any opcode or field.
- On the game's 42 SPU programs: 209,656 of 209,660 words decode; the other four are a jump table. 147 of the 199 instructions are used; floating point is single precision but for two programs.

## [0.5.0] - 2026-11-21

The archive's directory, the shaders, and names for the system calls.

### Added
- `qilin archive` and its reader (`recomp/src/archive.*`): `RR7.DAT`'s directory, which is in the program's data, found by its shape and checked relation by relation. `--files` lists every pack and file.
- `qilin shaders` and its reader (`recomp/src/shaders.*`): the compiled Cg programs in the program's data.

### Checked
- The directory on the owner's program and disc: 12,810 files in 2,088 packs (908 compressed, 4.70 GB stored and 10.22 GB unpacked; 1,180 plain), running from sector 0 to the archive's last with no gap, **5,231,794,176 bytes: `RR7.DAT`'s size exactly**. Compressed packs sit at the end of their sectors, which accounts for the zero bytes the survey found.
- 242 compiled shader programs in the program: 121 vertex, 121 fragment. The shaders are a closed set known at build time, as the plan needed.

### Not done
- The archive's compression is not decoded.

### Added
- Names for the 78 system calls the game makes directly (`recomp/src/syscall_names.*`); `qilin cfg` lists them. 68 are confirmed by PSL1GHT's headers; 10 are flagged as unconfirmed.
- `import_id` and `qilin id <name>`: the id of a system function, computed from its name (SHA-1 of the name and the scheme's fixed suffix). The unit tests now recompute all 248 ids in the table of names, so it is checked on every push. The suffix is a constant of the naming scheme, not a key; it is in the repository by the owner's decision.

## [0.4.0] - 2026-11-21

The control-flow pass: every word of the game's code accounted for.

### Added
- Control-flow pass for the PPU code (`recomp/src/cfg.*`, `qilin cfg`): functions from the program's descriptors, unwinding tables, import stubs and calls; recursive descent bounded by each function's unwinding entry; GCC's in-code jump tables, their addresses read through the TOC and the per-file constant tables and their sizes proven by the code's own bound check where it is in reach; the C++ exception tables' landing pads as entry points; the number of every system call, by following the constant in `r11` along every path; word-by-word coverage (`docs/recompiler-core.md`).
- Readers for `.eh_frame` and the exception tables (`.gcc_except_table`).
- Names for all 248 imported functions (`recomp/src/import_names.*`): the SDK's own names, each confirmed by computing its id from the name. `qilin imports` prints them and `qilin info` counts them. `docs/elf-analysis.md` says what they show: SPURS tasksets, the system's ATRAC3plus, audio and video decoders, a USB driver of the game's own, saves and hard-disk data.

### Checked
- On the game: 14,294 functions; 296 switches with 5,634 entries, 264 sized by proof and 32 by where their targets begin; 2,845 landing pads in 932 functions; all 502 system-call sites numbered (78 different calls); **1,065,028 words: 1,059,387 code, 5,634 jump-table entries, 3 padding, 4 dead, 0 unknown**, and no function reaches a word that isn't an instruction.

### Found
- Every function has a descriptor, so the descriptors alone list the functions.
- The game uses C++ exceptions: the lifter has to make every landing pad an entry into its function.

### Changed
- **Links and mentions of the sister projects follow their new names** (WindWakerHD--QilinRecomp, PunchOutWii--QilinRecomp, GBTGhoulies--QilinRecomp, ApbArcade--QilinRecomp, and RhythmHeavenFever--QilinRecomp for Beat the Beat: renamed by the owner; GitHub redirects the old names).

## [0.3.0] - 2026-11-21

The decrypted program, read at last.

### Added
- `qilin spu` and the reader behind it (`recomp/src/spu_image.*`): the SPU programs a PS3 program carries in its data, each a whole ELF file, found and validated, with its name, segments and code. `qilin info` counts them, and says when the file has no section names.
- The decrypted program's hash among the known builds.
- `Analyse game.bat` writes the SPU programs' list.

### Checked
- **The ELF loader on the real program: nothing to fix.** Made with RPCS3 0.0.43 (`rpcs3.exe --decrypt`), it loads, matches `EBOOT.BIN`'s plain headers, and every table is as the loader expected: 22 libraries, 248 functions, every slot holding its stub's address, no exports.
- The decoder on the real code: 1,065,028 words, 99.47% decode. The 5,603 that don't are jump tables (291 of the 303 runs follow a `bcctr`) and a few constants. The game uses 151 of the decoder's 383 instructions: no atomic sequences, no cache instructions but `dcbt`, a narrow floating-point part of VMX, and none of the instructions whose presence on the PPU was in doubt.
- 502 `sc` instructions, 78 different system calls found at 477 of them.
- 42 SPU programs, 209,660 words of code: particles (23), collision (5), the car's dynamics (12, with the bulk of the code), sound (2). Built with GCC 4.0.2.

### Found
- RPCS3 writes zeros for the sections outside every segment, so the decrypted file has no section names and no `.comment`: the names in `docs/elf-analysis.md` stay inferred.

### Not checked
- The decoder against objdump over the game's code: no PowerPC objdump where the game is.

## [0.2.0] - 2026-11-21

The PPU decoder, and the first look inside the data files.

### Added
- PPU decoder (`recomp/src/ppu.*`, `qilin::ppu`): the Cell's PowerPC core, in the table shape of the other Qilin recompilers. 383 instructions: the 64-bit PowerPC architecture, VMX, and the Cell's own vector loads and stores. Reserved bits set and invalid forms decode as invalid; the supervisor's instructions are left out (`docs/recompiler-core.md`).
- `qilin insns` (every word of the program's code), `profile` (how often each instruction is used, and what doesn't decode) and `disasm` (a file of raw words).
- `tools/check/verify_decoder.py`: the decoder against GNU objdump (`-M cell,raw`), word by word, over the game's code or a sweep of the encoding space. CI runs the sweep.
- Readers for the headers of the sound banks (`.nub`) and the films (`.pam`) (`recomp/src/media.*`), and `qilin data`, which lists the game's files with what those headers say. `Analyse game.bat` writes it, and the code's profile once there is a decrypted program.
- `docs/data-files.md`: what the data files are, and what that decides.

### Checked
- The decoder against binutils 2.42 in CI: 4,931,891 words swept, 4,266,210 valid and identical, 539,096 invalid for both, the rest reviewed differences (binutils accepting what the PPU lacks or ignoring reserved bits), none unexplained. The sweep's first run found one fault, fixed: `mftb` accepted any register number.
- On the owner's PC, for the first time: the build with Visual Studio 2022 (17.14), the unit tests, and `Analyse game.bat`'s script, which had never been run. It stops where it should, saying how to decrypt the program.
- On the owner's disc: the seven films are PAMF with **MPEG-2 video** (1280 × 720; one at 320 × 176), three with an ATRAC3plus sound stream; `BGM.nub` holds 43 pieces of **ATRAC3plus in 5.1** at 48 kHz (three and a half hours); `Game_DJ.nub` holds 714 sounds of 16-bit PCM. `RR7.DAT` has no directory of its own, and at least some of its files are compressed.

### Not checked
- Anything that needs the decrypted program: the ELF loader on the real file, `insns` and `profile` on the game's code, the decoder over every word of it.

## [0.1.0] - 2026-11-21

The start of the project: the tools that read the game. Nothing runs yet.

### Added
- The project's requirements, scope and roadmap, the same as the other Qilin recomps' and applied to the PS3 (`docs/roadmap-and-design-targets.md`), with the naming rules (`docs/naming.md`) and the prior art (`docs/prior-art.md`). The licence is GPL-3.0, as in all the QilinRecomp projects.
- The game found however the player holds it (`recomp/src/title.*`): the disc's folder, `PS3_GAME` or `USRDIR`, `EBOOT.BIN`, or the decrypted `EBOOT.elf`. A decrypted program that isn't its `EBOOT.BIN`'s is refused; with only `EBOOT.BIN`, the message says how to make the decrypted program with RPCS3.
- SELF reader (`recomp/src/self.*`): what `EBOOT.BIN`'s header leaves plain, with nothing decrypted: the copy of the ELF header, the program and section headers, where each segment is stored, and the list of SDK libraries the program was linked from.
- PS3 program loader (`recomp/src/elf.*`): the 64-bit big-endian ELF with the PS3's additions: the entry point's descriptor, the process and PRX parameters, the imports by library with each function's id, slot and stub, the exports, thread-local storage. Every table is validated when the file is opened. Tested on a synthetic program (`docs/elf-analysis.md`).
- `PARAM.SFO` reader (`recomp/src/sfo.*`).
- The `qilin` tool: `info` (with `--json`), `imports`, `exports`, `sfo`.
- `Analyse game.bat` (Windows): builds `qilin` and writes the first analysis of your copy to `analysis-out\`.
- CI on six configurations (Linux x64 with GCC 14 and Clang 19, Linux ARM64, macOS ARM64 and x64, Windows x64), warnings as errors.

### Checked
- On the owner's disc (USA, `BLUS30001`, version 01.02): `PARAM.SFO` and the SELF's plain header read, and `EBOOT.BIN` recognised by its SHA-256. The results are in `docs/elf-analysis.md`: 4.25 MB of code, 14,046 function descriptors, 248 functions imported from 22 system libraries, C++ unwinding tables, SPURS, and a 1 MB section that is probably the SPU programs. The program was built with SDK 1.02 from `libc`, `libm`, `libstdc++` and the graphics library's command writers.

