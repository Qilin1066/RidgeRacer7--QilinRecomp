// One thread at a time in the game's table of textures by id (recomp/src/main.cpp's cmd_lift puts the calls in its three
// lifted functions: look-up at 000C05F4, removal at 000C06C4, insertion at 000C07F0).
//
// The table, as the game keeps it in guest memory (every word big-endian): 101 trees from +32 on, by the id's remainder;
// a node is {greater, not greater, id, value}, 16 bytes; every branch that ends points at one node in the table itself, at
// +16. Each of the three functions first writes the id it looks for into that node (+24), so that its walk always ends
// at an equal one. The game takes no lock for it, though two of its threads come here: the main one as it draws, and
// 0100000b as it loads a course or a menu's pictures. Two at once, even two look-ups, and the second's id is where the
// first expects its own: that walk goes on through the end node's links, which nothing ever sets, and reads its next id at
// address 8. On a console that takes both threads within the same few dozen instructions; here the host may also take a
// thread off its processor in the middle of a walk for milliseconds, while the other goes on drawing.
//
// So each function runs whole before another begins. None of them calls anything or waits, so the lock is never held for
// longer than one walk, and no other lock of the game's or the runtime's is ever taken under it.
#pragma once

namespace rr7 {

void resource_table_enter();
void resource_table_leave();

}  // namespace rr7
