// The rest of what the game's textures are kept in, under two threads (recomp/src/main.cpp's cmd_lift puts the calls in
// the lifted functions; resource_table.hpp has the table by id). The game takes no lock for any of it, though its main
// thread loads the loading screen's own pictures while 0100000b loads the course's and the cars'.
//
// 1. The list of cells (at 1049cea4): every texture's cell comes out of one free list and goes into one list in use.
//    000BFBD4 takes a cell out, and gives it back if the id is already in the table; 000BF8A4 gives one back. Two threads
//    there at once can take the same cell, and then two ids share one texture.
// 2. The list of groups (at 106c7c3c): one packed array of {group, id}, sorted by group, with each group's start and count
//    beside it. An insertion moves everything after the place, then writes its entry and adds to the
//    counts (functions 002C9FA4, 002CA2A0 and 002CA408). Two at once lose an entry or leave a group's start one off, and
//    a texture is then never freed, or another group's is.
// 3. The number a car's textures' ids are marked with (at 1049cea0). 000BF0B4 sets it before a pack's textures are put
//    in or looked up and clears it after them, and 000BF0D8 and 002C9FA4 put it into every id they are given. It is an
//    argument the game passes in a global: what one thread sets is meant for its own calls. Another thread's texture, put
//    in while it changes, is kept in the table under one id and in its group under another, so it can't be freed, and the
//    next time it is loaded it is refused. Here each thread reads back what it set itself.
//
// Nothing is called under the two locks but the C library's memmove, and neither is taken under the other or under the
// table's: no thread waits in here for longer than one insertion.
#pragma once

#include <cstdint>

namespace rr7 {

void texture_cells_enter();
void texture_cells_leave();  // (nothing, if this thread isn't in: some of the lifted functions' exits are shared)
void texture_groups_enter();
void texture_groups_leave();
void texture_id_mark_set(uint64_t mark);
uint64_t texture_id_mark();

}  // namespace rr7
