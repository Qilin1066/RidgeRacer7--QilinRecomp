// One thread at a time in the free places among the voices of the game's sound library (recomp/src/main.cpp's cmd_lift puts
// the calls in the lifted functions: a voice taken at 0038FDAC, one given back at 00390A74 for 0038FF14).
//
// The library keeps its voices in one array (at +176 of its state; 400 bytes each), a byte of each (+64) saying whether it is
// in use. A voice is taken by looking for the first that isn't (003904DC), which is then filled with zeroes (0039045C) and
// gets back what belongs to its place: where its settings are (+388) and its decoder's record (+392), read from it just before.
// The game takes no lock for it, though three of its threads come here: the main one for an effect (a collision, an engine), a
// stream's own thread for the announcer or the music (0038CDE8), and the library's own, which gives the ended ones back.
//
// Two at once find the same voice free, and then own it both. Each fills it with zeroes as the other has begun to use it, and
// whoever reads the record's address in that moment starts its sound at address 0 ("a read at guest address 00000000" in
// 00390C48). Each start also clears the record and puts its first word back; one that reads the word while the other has it at zero
// leaves it so for good ("a write at guest address 00000000" in 00391E28, now or whenever the voice is next used). Issue 58 had
// both. And if the second reads the voice's two addresses while the first has them at zero, it goes on to clear the settings
// at address 0 itself. The record's word is lost too where a voice is given back: 00390A74 says it is free (+64) before it
// has put the word back. On a console this has to fall within some dozen instructions of two hardware threads, as here; but
// here the host may also take a thread off its processor in the middle, for milliseconds.
//
// So a voice is taken whole before another is, and is free only once it is whole: its record's word back, and the request to
// stop it (+65, which 0038FF14 clears after 00390A74 returns: a new owner's would be lost with it). Nothing but the C library's
// memset is called under the lock (an ended voice's decoder is closed before it, which may wait for a thread), no other lock
// is taken under it, and no thread waits for anything with it held.
#pragma once

namespace rr7 {

void sound_voices_enter();
void sound_voices_leave();

}  // namespace rr7
