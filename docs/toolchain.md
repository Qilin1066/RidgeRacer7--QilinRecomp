# The toolchain: how the game is compiled for speed

Which compiler builds the lifted code, with what options, and why: the measurements behind `cmake/toolchain.cmake` and
`tools/build-ridgeracer7.ps1`'s choice of compiler. Item 3 of `docs/efficiency-research.md` asked for Clang (clang-cl on
Windows), ThinLTO, profile-guided optimisation and the Raspberry Pi's processor flags; this page is what was measured on
the owner's PC on 2026-11-28 and what was made of it.

## What a build gets

| Setting | Where | What |
| --- | --- | --- |
| Floating point | every build | `-ffp-contract=off` for GCC and Clang, clang-cl included (it was skipped for clang-cl before, as CMake calls it MSVC). MSVC doesn't contract under `/fp:precise`. No `-ffast-math`: the relaxed mode for play is the runtime's own switch, not the compiler's. |
| SSSE3 | x86-64 with GCC or Clang | `-mssse3`, as MSVC's build assumes (`spu.hpp`'s byte shuffles); `spu.cpp` checks it before the first SPU program runs. |
| `QILIN_CPU` | a preset | `pi4`: `-mcpu=cortex-a72 -moutline-atomics` (runs on a Pi 5 too, using its LSE atomics); `pi5`: `-mcpu=cortex-a76` (not for a Pi 4); `x86-64-v2`, `x86-64-v3`; `native`. A preset that doesn't fit the target stops CMake. |
| `QILIN_LIFTED_OPT` | the lifted files | `O2` (default) or `O3`, GCC and Clang. CMake's Release is `-O3` for GCC and Clang; the lifted files are now `-O2`. |
| `QILIN_LTO` | the game's targets | OFF by default. ThinLTO with Clang (lld; `QILIN_LTO_JOBS` back ends at once, a cache in the build folder), LTO with GCC, `/GL` and `/LTCG` with MSVC. |
| `QILIN_PGO` | the game's targets | `OFF`, `GENERATE` or `USE`, with `QILIN_PGO_PROFILE` (below). |
| Module scanning | every build | off (`CMAKE_CXX_SCAN_FOR_MODULES`): the project has no C++ modules, and Ninja would otherwise preprocess every file twice. |

The game's targets are `ridgeracer7`, `ridgeracer7_machine` and `ridgeracer7_window`; the tools and tests are never built
for LTO or PGO.

**The downloads** add `-g0` everywhere and, for Linux on x86-64, `-fomit-frame-pointer` (zig's `c++` has it the other way);
the Android build adds `-fvisibility=hidden` and links with `-Bsymbolic` (below, "The lifted files").

**Windows.** `tools/build-ridgeracer7.ps1` builds a new `build-game` with Clang when it finds clang-cl 19 or newer
(Visual Studio's "C++ Clang Compiler for Windows" component, or LLVM's installer), through Ninja (Visual Studio's CMake
tools bring it) in Visual Studio's developer environment, with lld-link; otherwise with Visual Studio's own compiler as
before. `-Compiler msvc` or `-Compiler clang` chooses; a build folder stays with the compiler it was set up with. By
hand:

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER=lld-link
```

from a "x64 Native Tools" prompt, or `-T ClangCL` with the Visual Studio generator (CI's `windows-x64-clang-cl` job).
MSVC stays supported and in CI.

**A Raspberry Pi.** `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DQILIN_CPU=pi4` (or `pi5`), with Clang 19 or GCC 14.
The largest lifted file took 1.6 GB to compile for ARM64 (below): on a 4 GB Pi, compile two files at a time at most.

## Measurements

The PC: the owner's (16 hardware threads), shared with other builds at the time, so times are the best of several
runs. MSVC 19.44 (Visual Studio 2022 17.14, `/O2 /Ob2`) against Clang 22.1.8 as clang-cl (`/O2`, which is `-O2`; zig
0.17.1's Clang, since Visual Studio's Clang component isn't installed here: the same compiler, an LLVM newer than
Visual Studio's 19). The lifted code is v0.13.1's lift of the game (14,294 PPU functions in 56 files, 42 SPU programs),
in a scratch folder; none of it is in the repository.

### Compiling

One file at a time; peak memory is the compiler's committed memory.

| File | Source | MSVC time | MSVC memory | Clang time | Clang memory | `.text`, MSVC | `.text`, Clang |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `lifted_020` (PPU, the largest) | 13.0 MB | 33 s | 0.89 GB | 33 s | 0.66 GB | 2.78 MB | 1.86 MB |
| `lifted_022` (PPU) | 3.4 MB | 14 s | 0.61 GB | 13 s | 0.24 GB | 2.62 MB | 0.72 MB |
| `spu_p41` (the largest SPU program) | 1.2 MB | 51 s | 1.12 GB | 12 s | 0.14 GB | 0.84 MB | 0.84 MB |
| `spu_p24` | 0.3 MB | 15 s | 0.60 GB | 5 s | 0.08 GB | 0.32 MB | 0.30 MB |

Clang compiles the SPU programs three to four times faster and every file in a quarter of the memory or less, and its
PPU code is a third to three quarters smaller: what a Pi's 48 KB (A72) or 64 KB (A76) instruction cache needs most.
For `aarch64-linux-gnu` (Clang 22 through zig, `-O2`), `lifted_020` took 44 s and 1.6 GB, `lifted_022` 17 s and 0.7 GB,
`spu_p26` 9 s and 0.4 GB, the same with `pi4`'s and `pi5`'s flags.

### The lifted files

Measured on 2026-12-25 with zig 0.17.1's Clang 22, one compile at a time on a PC busy with other builds: processor time
(user and system, every process of the compile), not the clock, and peak memory. The lift is v0.18's: 101.4 MB of PPU code.

**What a lifted file includes.** Each file used to include `functions.hpp`, which declared all 14,294 functions: 0.3 s
of every file's compile for Clang, and any change of the lifter that added or removed one function changed it, and with it
every file's key in the launcher's cache, so everything was compiled again. Each file now declares just the functions it
calls, and there is no shared generated header.

**How functions are spread over files** (`recomp/src/lift_files.cpp`). The program's addresses are halved, and halved
again, until a range holds at most 3 MiB of C++ (`--file-kb`) and 4,096 functions (`--per-file`); a file is named by the
range's first address. A function that grows or shrinks changes its own file only; filled in order, as before, it moved
the border of every file after it. By simulation on the same lift:

| Split | Files | Largest | Direct calls inside a file |
| --- | --- | --- | --- |
| in order, 256 functions | 56 | 11.9 MB | 29.7% |
| in order, 2 MiB or 256 functions (the downloads') | 69 | 2.1 MB | 32.9% |
| halves, 2 MiB | 76 | | 33.5% |
| **halves, 3 MiB** | 43 | 3.1 MB | 39.8% |

(29.7% was measured on an earlier lift.) A call inside a file is one Clang can inline.

**Debug information.** zig's `c++` makes it unless told not to, and nobody reads it on a player's PC: `-g0` in the kit's
flags. This concerns the Linux download; LLVM-MinGW, Apple's Clang and the phone's compiler never made it. The code is the same:

| File | With | `-g0` | Memory with | `-g0` | Object with | `-g0` |
| --- | --- | --- | --- | --- | --- | --- |
| a PPU file, 3.4 MB | 16.1 s | 12.2 s | 304 MB | 157 MB | 4.4 MB | 0.6 MB |
| a PPU file | 9.3 s | 6.9 s | 188 MB | 109 MB | 3.1 MB | 0.3 MB |
| `spu_p41` | 31.1 s | 21.6 s | 483 MB | 160 MB | 8.2 MB | 1.3 MB |

**Frame pointers.** zig also keeps one in every function on x86-64 (`-mframe-pointer=all`), a register fewer for the code:
`-fomit-frame-pointer`, as Clang's own `-O2`. Compile time and size stay within 2%; what the game gains isn't measured.

**The translated shaders** were 23 MB of numbers in braces. As string literals they are 14 MB, and `shaders.cpp` takes 1.1 s instead of 2.9 s (Visual Studio: 1.2 s instead of 2.5 s), but 403 MB instead of 227 MB, now the largest compile
of all with Clang: within what the launcher allows for (`COMPILE_MEMORY_MB`, `tools/player-kit/games.sh`).

**The largest compiles now**: a 3.1 MB PPU file 13.6 s and 170 MB for x86-64, 16.4 s and 188 MB for ARM64, 58 s and 427 MB with Visual Studio; `spu_p41` 20.0 s and 191 MB for ARM64, 121 s and 1,033 MB with Visual Studio.

**Tried and not taken**: no vectorisers (11.2, 6.3 and 21.1 s for the three files above, against 11.9, 7.2 and 21.2 s; the SPU program's code 5% larger, its speed not measured); `-O1` (6.7 s, larger code); `-fno-math-errno` (nothing); one copy of the SPU
programs' common functions (2,294 of 2,332 are different).

**Where the time goes** (`-ftime-report`, a PPU file): reading the C++ 24%, making LLVM's code 7%, optimising 44%, the
processor's code 24%. The standard headers `cpu.hpp` and `spu.hpp` bring cost 0.6 to 1.4 s a file; `<immintrin.h>` alone was 0.8 s of that, and Clang no longer reads it for a lifted file.

**qilin itself** lifts on every processor. On this busy PC a lift went from 30.9 s to 16.0 s by the clock and from 19.5 s to 15.2 s of processor time, though only the second wrote its files; 226 MB instead of 215 MB. The last line `qilin lift`
prints says where the time went: 0.8 s for finding the functions, 9.2 s for what each call must keep (`register_effects`, which has since come to read
each function on every processor), 2.2 s for the code, 4.7 s for the files.

**The SPU programs' files.** A small program's file spent 0.8 s of its 2 s on the headers. The small ones now share files, ranges of
program numbers halved until they hold at most 1.5 MiB (`split_programs`): 13 files instead of 42. The first 36 programs took 64.8 s of processor
time instead of 91.6 s with the Windows download's compiler, compiled one after the other in the same quarter of an hour.

### What a player waits for

Measured on 2027-01-01 with the Windows download (llvm-mingw 20261104, Clang 23.1.5), the disc's folder (6.8 GB) on a USB
SSD, on a PC that other builds used too; one run each unless a range is given.

| Step of the first build | Launcher 48, 4 processors | Launcher 49, 4 processors | 48, 16 threads | 49, 16 threads |
| --- | --- | --- | --- | --- |
| The input's identity | 2 min 42 s | 0 s | 2 min 35 s | 0 s |
| Lift, with the shaders (0.5 s) | 11 s | 13 s | 9 s | 11-16 s |
| Compile, 57 files | 1 min 37 s | 1 min 44 s | 1 min 7 s | 38-58 s |
| Link | 1 s | 1 s | 1 s | 1 s |
| Whole | 4 min 32 s | 2 min 1 s | 3 min 54 s | 53 s - 1 min 23 s |

- **The input's identity** was the contents of every file in the game's folder, at the first build and at every update.
  The steps read four of them (`input_program` in the kit's `game.txt`); the game reads the others itself as it plays.
- **An update** that leaves the lifted text and the headers it includes as they were takes 11 to 15 s (14 to 24 s held
  to four processors), most of it the lift. An object's key (`compile_lifted` in `tools/player-kit/launcher/build.cpp`)
  holds the contents of the source, of every file it can read (headers, through the toolchain's own too, and those in
  other `-I` folders or reached by `../`), and of every file of the toolchain, with the flags, the arguments, the
  environment set for the compiler and what the compiler says of itself. A developer's `CPATH` and its kin are kept from
  it. The toolchain went in by its files' dates and by the folder it lay in, so the same one unpacked by another program
  or elsewhere compiled everything again; and every header counted for every file, so v0.17.5, which changed the SPU's
  only, had all the PPU code compiled again. Where a text doesn't plainly say what it includes, everything in `gen` and
  the kit's headers counts (`included_names`): so it is for the SPU files, whose `spu.hpp` includes a test's header by a
  macro. Objects of launcher 48 and earlier are taken over until the first build is whole, and only with the toolchain
  that build began with: their keys knew it by sizes and dates.
- **Memory**: the largest compiler takes 194 MB (`shaders.cpp`), the largest of the lifted files measured 150 MB, so a
  computer with 8 GB has room for one a processor.
- **Not taken**: no flag made compiling faster by more than the spread without slower code (no SLP vectoriser: about 9% of
  the processor time, and slower code; no loop vectoriser, no unrolling, `-O1`, `-Os`, other register allocators and
  schedulers: nothing). The kit's headers cost 0.16 s a PPU file and 0.7 s an SPU file, 14 s of processor time in all,
  of which a precompiled header would save a part at most.

**Loading in the game**, timed with `RR7_FILES` and a picture each second: the files are hardly waited for. All that the
start needs is read by 1.1 s after Play. Between "Start Race" and the course's first picture 4.8 s pass: 3.1 s in which
the menu's page has emptied and only a sound is read, then 1.7 s of the loading screen with its film, in the first 0.35 s
of which the course and the cars are read. The logos before the title take 9 s with Start pressed, 12 s without. Those
are the game's own times, seen on the screen, and stay as they are.

### The version Windows players run

Measured on 2026-12-25 with the Windows download's own compiler (llvm-mingw 20261104, Clang 23.1.5), its flags
(`build-flags.txt`: `-O2 -march=native`, a Ryzen 7 5800X) and the runtime built as `package.sh` builds it, on a PC busy with other builds: processor
time, never the clock.

**The first build** is 414 s of processor time: 265 s for the 40 PPU files (4.2 to 9.3 s and at most 148 MB each), 146 s for the 42 SPU programs, 0.7 s
for the shaders, and 2 to 5 s by the clock for the link. With the SPU programs' shared files, 391 s. By a simulation of the launcher's order from these times that is 6% less waiting on 2 or
4 threads, 3% on 8 and nothing on 16, where the longest files decide.

**Two benchmarks** of the whole lifted game, linked as the game is: every PPU function (3,674 cases that finish) and every SPU function (5,284) that runs on
made-up arguments, the PPU's with the game's own data loaded; the best of three alternating rounds, every end state compared (registers, and the memory
the arguments point into). Every variant below gave the same end states. The first column is the geometric mean over the cases of 1,000 cycles or more, the second over the short ones:

| PPU code | Long cases | Short cases | Compile time |
| --- | --- | --- | --- |
| `-O2` | 1 | 1 | 265 s |
| `-O3` | 1.01 | 1.01 | 266 s |
| no SLP vectoriser | 1.00 | 1.04 | 226 s |
| `preserve_none` for the lifted functions (not taken) | 0.90 | 0.87 | 280 s |
| the same with ThinLTO | 0.88 | 0.86 | 327 s, 181 s of it in the link |

| SPU code | Long cases | Short cases | Compile time |
| --- | --- | --- | --- |
| `-O2` | 1 | 1 | 146 s |
| functions `static` | 1.01 | 0.99 | 159 s |
| no vectorisers | 1.01 | 1.02 | 153 s |
| `preserve_none` and `static` | 1.01 | 1.04 | 149 s |

A difference of 1 to 2% is this PC's noise: the same program against itself gave as much. How often the game calls each function isn't in these numbers, and no game was run.

- **`preserve_none`** (`QILIN_GUEST_FN`): tried, not taken. In the race the main thread went only from 11% to 10% of a core (2026-12-25), for a longer
  first build and a runtime tied to the kit's compiler version. The lifted functions have the platform's ordinary convention. The idea: on Windows a
  function must save eight general and ten vector registers for its caller before it uses them. Lifted callers hold next to nothing in registers
  across a call, as the guest's registers go back to the `Cpu` around it, so that work was for nobody. Clang's convention without saved registers
  would leave it out; the code came out 8% larger. Each lifted file declares its functions with `QILIN_GUEST_FN`, which is nothing, as `cpu.hpp`
  doesn't define it (to try it, define it there together with `GuestFn`'s type: a pointer of the other kind doesn't compile). The convention may
  change between two versions of Clang, so it could only serve builds where one compiler makes both the runtime and the lifted code: not a Mac (the
  player's own Xcode) nor a phone (the NDK's Clang 21 and zig's 22).
- **ThinLTO** gains 1% on top, and costs 16% more processor time on every build: not taken.
- **The linker's section removal and folding** (`--gc-sections`, `--icf=all`) take 0.9 of 38 MB off the program: not taken.
- `-fno-semantic-interposition` and `-fno-plt` are for ELF libraries: a Windows program has neither.

### Running: the SPU programs

A scratch benchmark runs one lifted SPU program from its entry on a synthetic machine (guest memory of pseudo-random
words, a small MFC), over and over, and hashes the end state: local store, registers and guest memory. Nine programs
that do real work on that input (2.5 to 200 ms a run); the best of 5 to 60 runs, in microseconds:

| Program | MSVC | Clang, no SSSE3 | Clang `-O2` | Clang `-O3` | Clang `x86-64-v2` | Clang `x86-64-v3` | MSVC `/arch:AVX2` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `spu_p03` | 3,888 | | 2,754 | 2,754 | 2,717 | 2,498 | 3,811 |
| `spu_p08` | 9,270 | | 6,882 | 6,895 | 6,845 | 6,192 | 8,869 |
| `spu_p10` | 51,753 | | 22,188 | 22,147 | 21,863 | 22,968 | 51,491 |
| `spu_p12` | 20,204 | | 15,579 | 15,509 | 15,455 | 14,542 | 19,272 |
| `spu_p14` | 12,023 | | 5,359 | 5,345 | 5,674 | 5,062 | 9,787 |
| `spu_p16` | 14,620 | | 9,330 | 9,347 | 9,152 | 8,348 | 13,278 |
| `spu_p18` | 4,238 | 10,775 | 3,691 | 3,683 | 3,810 | 3,823 | 4,072 |
| `spu_p22` | 4,087 | | 3,705 | 3,699 | 3,857 | 3,806 | 3,974 |
| `spu_p26` | 207,320 | | 68,367 | 68,512 | 68,271 | 61,788 | 206,765 |
| **Geometric mean, against MSVC** | 1.00 | | **0.62** | 0.62 | 0.62 | 0.59 | 0.95 |

- **Clang runs the SPU programs in 62% of MSVC's time** (1.6 times as fast; `spu_p26` three times, `spu_p10` 2.3 times).
- **SSSE3 matters**: built without it, Clang took 2.5 times MSVC's time on `spu_p18`, since `spu.hpp` then uses its
  plain C++ shuffles. This was every GCC and Clang build until now (Linux and macOS included).
- **`-O3` gains nothing over `-O2`** (within 0.5% everywhere): the lifted code is `-O2`.
- `x86-64-v2` gains nothing; `x86-64-v3` (AVX2) another 5%, so it is offered as a preset, not the default.
- Every variant gave the same end state for each program: the compilers agree to the bit.

### Running: the PPU code

A second scratch benchmark runs each function of `lifted_022` on a synthetic machine (a 256 KB arena of pseudo-random
words, registers pointing into it, the functions of other files as no-ops), timed by the time-stamp counter. 244 of its
256 functions finish on that input:

- The 243 short ones (most return early on random input, about 700 cycles each): **Clang 3% faster** than MSVC (172,600
  against 178,200 cycles summed, best of 5 rounds), which is within the PC's noise. `-O3` the same as `-O2`.
- One long loop (`fn_001CEE70`: a call in a loop, each call writing back and reloading 17 registers and the flags):
  **MSVC 14% faster** (1.96 against 2.29 billion cycles). Turning off Clang's SLP vectoriser didn't change it. *Why is
  open*; the write-back around calls is what the lifter's register caching (`docs/recompiler-core.md`) works on, and it
  is where LTO and PGO would help.
- Every compiler gave the same end state.

So the PPU code is about level between the two; the SPU programs, which the game runs on six SPUs' worth of work, are
much faster with Clang, and the PPU code is much smaller. Clang is the build script's choice where it is installed.

### Link-time optimisation

The four files above as one DLL exporting all their functions (18 MB of source, 14% of the game's 125 MB):

| | Compile (four files) | Link | Link memory |
| --- | --- | --- | --- |
| Clang | (as above) | 0.1 s | 0.01 GB |
| Clang ThinLTO, 2 back ends | 38 s | 21 s | 0.19 GB |
| MSVC | (as above) | 0.3 s | 0.01 GB |
| MSVC `/GL` and `/LTCG`, 2 threads | 8 s (front end only) | 136 s | 1.41 GB |

- **ThinLTO** moves the code generation to the link, in parallel back ends that each take about what a compile takes:
  the whole game's link would take the compile's time divided by the back ends, with `QILIN_LTO_JOBS` (default 2) times
  a file's memory (0.7 GB at most) plus the index. Its cache makes a relink after a small change cheap. Affordable.
- **MSVC's `/LTCG`** generates the whole program in one link: scaled to the whole game, *an estimated 10 GB and a
  quarter of an hour for every link*, and every change to any file redoes it. Not recommended; offered for measurement.
- **What LTO gains at run time**: 1% in the PPU benchmark of "The version Windows players run", not measured in the game.
  `QILIN_LTO` stays OFF by default, and the build script doesn't turn it on, until a game run measures it
  (`-DQILIN_LTO=ON` with clang-cl and lld-link, one configure).

### Profile-guided optimisation

Plumbing only: no profile has been made (that needs a game run).

1. Configure with `-DQILIN_PGO=GENERATE` and build `ridgeracer7`. With Clang the game counts what runs
   (`-fprofile-instr-generate`, atomic counters for the game's threads); clang-cl's profile runtime
   (`clang_rt.profile`, part of LLVM and Visual Studio's Clang) is linked in, and CMake stops if it isn't there. With
   MSVC, `/GL` and `/GENPROFILE` into `build/ridgeracer7.pgd` (or `QILIN_PGO_PROFILE`); with GCC, `-fprofile-generate`
   into `build/pgo`.
2. Run a race with the scripted presses (`RR7_PRESS`, `RR7_QUIET=1`, `RR7_ANSWER=1`, `RR7_SECONDS=<n>`, from a copy
   of the save): the run ends through `exit_process`, which writes the counts, as the runtimes' own exit handlers would
   (the game ends with `std::_Exit`, which runs none). Clang writes `default.profraw` in the working folder
   (`LLVM_PROFILE_FILE=rr7-%p.profraw` names it per process); MSVC writes `.pgc` files beside the executable.
3. Merge: `llvm-profdata merge -o rr7.profdata *.profraw` (Clang), or `pgomgr /merge` into the `.pgd` (MSVC).
4. Configure with `-DQILIN_PGO=USE -DQILIN_PGO_PROFILE=<rr7.profdata or the .pgd>` and build again.

A profile is the game's own (it says what the game's code does); it stays on the PC like the lifted code. It goes stale
as the lifter changes the code: Clang ignores the functions whose shape changed (warnings off), MSVC's must be made again.

## Checks

- The whole project (tools, tests, the machine, SDL3, FFmpeg's part, FreeType) builds with clang-cl and
  `QILIN_WERROR=ON` through Ninja, and all 48 of `ctest`'s tests pass, the PPU and SPU differential tests included.
- MSVC as before (Visual Studio's generator).
- `machine.cpp` and `main.cpp` with zig's Clang for `x86_64-linux-gnu`, `aarch64-macos` and `aarch64-linux-gnu` with
  `pi4`'s flags; the runtime's sources with `pi4`'s and `pi5`'s; `lifted_020`, `lifted_022` and `spu_p26` cross-compiled
  for `aarch64-linux-gnu` with both.
- Configure-time: each preset, a preset for the wrong processor (stops), LTO with clang-cl (its options in the build),
  PGO `USE` without a profile (stops).
- Not checked here: `-T ClangCL` (Visual Studio's Clang component isn't installed on this PC: CI's job checks it), the
  PGO GENERATE build with a real LLVM's profile runtime, any LTO or PGO build of the game itself.
