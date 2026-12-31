// The car shown in the menus, taken away and put in again faster than the game expects (GitHub issues 49 and 54).
//
// The game keeps the parts of the cars it shows in one object, the scene (USA: 000C4664 gives it). In guest memory, every
// word big-endian: +0 a countdown to its destruction, in frames; +4 how many parts it has room for (a halfword); +8 the
// parts; +0x10 and +0x18 four view lists; +0x28 a table of what the parts are made of, 8 bytes each, as many as there is
// room for. A viewer that lets go of its car (000C7224) sets the countdown to 4, because the graphics chip still draws the
// last frames, and the frame function (002C2C70) counts it down and then destroys the scene (002C2A90).
//
// The viewer puts its next car in (000C7188) as soon as that is read from the disc: it makes the scene again (002C27F0),
// which refuses while the old one is still there, and then puts the car's part in without looking at the answer. The old
// scene's table is full, and the game's search for a free place in it then gives -1: the part is written over the 8 bytes
// before the table, the C library's own mark of that block. When the countdown ends, freeing the scene's memory finds the
// mark spoiled and calls abort(). A PS3's disc drive never read a car in 4 frames. A computer does it in about 38 ms from a
// warm disk cache: exactly 4 frames at 60 a second, and 3 where the load is a little quicker or a frame a little late (as
// disturb.hpp makes them: RR7_DISTURB=2@16:blank). A disc whose program isn't known has load_hold.hpp instead. The program's own fault, on every disc.
//
// The scenes share one more table: 28 models by number (USA: 106C2F10), the wheels among them. A viewer sets its car's there
// (002BFAC4) just before it makes the scene, and a scene's destruction empties it. So the old car's go aside with the old
// scene, or the new car loses its wheels when the old one is destroyed.
//
// Here the old scene is set aside as it is and finishes its countdown there (car_scene_frame), so the next is made at once
// in its place, as after the longer load of a console. qilin lift puts the calls in (recomp/src/main.cpp).
#pragma once

#include <cstddef>
#include <cstdint>

#include "qilin/rt/cpu.hpp"

namespace rr7 {

// Before a shared model is set (in 002BFAC4, `models` the table): the last car's go aside with its scene, if that is waiting
// to be destroyed.
void car_models_set(uint8_t* m, uint64_t models);
// Before the scene is made (002C27F0's first instruction, r3 the scene): one waiting to be destroyed is set aside.
void car_scene_create(uint8_t* m, uint64_t scene);
// Before a viewer makes it for its one car (in 000C7188): one still there with no countdown is given one, and so is set
// aside too. (The viewer's car is always put in, so the old one's table would be written past. The models set by now are the
// new car's, and stay.)
void car_viewer_create(uint8_t* m, uint64_t scene);
// Around the frame's countdown (002C2C70) and the destruction (002C2A90), r3 the scene: those set aside first.
void car_scene_frame(qilin::rt::Cpu& c, qilin::rt::GuestFn lifted);
void car_scene_destroy(qilin::rt::Cpu& c, qilin::rt::GuestFn lifted);
// Where a part's material is noted in the table (002C0D70, before its two stores): `index` the free place the game found, or
// -1 for none. For none, 8 bytes nobody reads, in the function's own stack frame.
uint64_t car_part_place(uint64_t index, uint64_t place, uint64_t stack);

size_t car_scenes_aside();  // how many are set aside now (the tests')

}  // namespace rr7
