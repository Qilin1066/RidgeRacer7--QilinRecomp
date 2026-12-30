# Shared lessons

How the Qilin ports find faults, judge improvements, and what each fault taught. The same file is in all 18 repositories, so that whoever works on any of them next, person or AI, looks for the same causes and measures an improvement by the same yardstick.

It holds reasons, not addresses. A game's own facts are in that repository's other documents. "Model" names the repository, file and symbol that solve a thing best today: read that code before writing your own, and carry the function, not the whole file. Line numbers are left out because they move; search for the symbol. If a symbol is gone, search its idea in the same file, then correct this document.

The repositories, with the short names used below:

| Short | Repository | Machine | Runtime's own folder |
|---|---|---|---|
| Billy | BillyHatcher | GameCube | `billyhatcher/src` |
| MKDD | MarioKartDD | GameCube | `mkdd/src` |
| AVF | AV-Flipper | GameCube, Triforce | `flipper/src` |
| Punch | PunchOutWii | Wii | `punchout/src` |
| Fit | WiiFit | Wii | `fit/src` |
| Party | WiiParty | Wii | `party/src` |
| Sports | WiiSports-WiiPlay | Wii | `rp/src` |
| RHF | RhythmHeavenFever | Wii | `recomp/runtime` |
| Toad | CaptainToad | Switch | `runtime` |
| RR7 | RidgeRacer7 | PlayStation 3 | `ridgeracer7/src` |
| GBTG | GBTGhoulies | Xbox | `recomp/runtime` |
| Road | SimsponsRoadRage | Xbox | `recomp/runtime` |
| Barbie | BarbieWildHorseRescue | Xbox | `recomp/runtime` |
| APB | ApbArcade | arcade board | `recomp/runtime` |
| Toy | ToyCommander | Dreamcast | `dreamcast/src` |
| 18W | 18Wheeler | Dreamcast | `dreamcast/src` |
| MSR | MetropolisStreetRacer | Dreamcast | `dreamcast/src` |
| Bus | TokyoBusGuide | PlayStation 2 | `tokyobus/src` |

Related code, which decides how a fix travels:

- **One recompiler, seven copies:** Billy, MKDD, AVF, Punch, Fit, Party, Sports (`recomp/src/lift.cpp`, `cfg.cpp`, `idle.cpp`). RHF has its own PowerPC lifter, RR7 one for the Cell.
- **One renderer line, three copies:** GBTG, Road, Barbie (`recomp/runtime/gfx/renderer.cpp`), and the x86 decoder.
- **One `host/` in evolved copies:** the seven, Toad and RR7. Window, Vulkan, presentation, sound output. They have drifted: compare functions, never replace files.
- **One `host/`, truly shared:** Toy is the master; 18W, MSR and Bus carry it unchanged ([shared-code.md](https://github.com/Qilin1066/ToyCommander--QilinRecomp/blob/main/docs/shared-code.md) in those four). Toy, 18W and MSR also share `dreamcast/`; MSR is the master of `recomp/` and `shinobi/` for itself and 18W.
- **One launcher in all 18:** `tools/player-kit/launcher/`, the same bytes everywhere; every change raises its version.

Contents: [1 How we work](#1-how-we-work) · [2 How an improvement is judged](#2-how-an-improvement-is-judged) · [3 Lessons by area](#3-lessons-by-area) · [4 Checklists](#4-checklists)

## 1 How we work

### 1.1 Find the cause in the code, not the symptom

- A report says what a player saw. Before changing anything, write the course of events down to the line that is wrong: what the player did, what the program did next, which value or order was wrong, what that led to. If a step in that chain is a guess, it is the next thing to find out.
- "It no longer happens" is not a cause. A fault that goes away after an unrelated change is still there.
- Ask what the design believed that isn't true: "the callback goes silent when the device is gone", "a close sends one event", "the clock stands still while the computer sleeps". Most faults in part 3 are one false belief, repeated wherever it was believed.
- Read the library's source when its behaviour matters. SDL sends two events for one close of the last window, keeps a removed sound device's stream alive, and keeps back a few samples in its resampler. None of the three can be seen in our own code.
- Say how sure you are, in these words: *certain* (read in the code or reproduced), *likely* (the course is certain, how often it happens isn't), *a lead* (looks wrong, no path to a player shown). Never let a lead become a fact by being repeated.
- A workaround is allowed only with the cause named beside it and the reason why the cause itself can't be cured (a driver's fault, a system's rule).

### 1.2 Ask where else this cause can exist

A cause found in one repository is a question to the other 17. The largest single finding of the December review was not a new fault: it was that most serious faults had already been cured in a sister and never carried.

1. State the cause without the game's name: "the rename is refused when the target is read-only".
2. Search for the belief, not for the fixed function's name. Sisters name things differently, and some have no such function because they have the fault.
3. Look in the same repository first: the same mistake is often in the next function (a save's close was cured, the settings' write uses the same rename).
4. Go through the families above, then through everybody else. A fault in presentation, sound output, files or start-up belongs to all 18.
5. Look the other way too. If the sister's version is stricter, take that one home.
6. For each repository write down one of three: *has it* (with the place read, never from a name alone), *done*, or *doesn't apply, because…*. "No time" is not a reason; it is an open item.
7. Half a fix is worse than none, because it stops the search. Party had taken the line that makes the copy of a read-only save writable, but not the one that lets the rename replace the read-only original: every save still failed, one step later.

### 1.3 Measure before you claim speed

- Measure first where the time goes (a profile, F3, the "frame … took … ms" line), then change it, then measure the same scene the same way. A guess about what is slow is wrong about as often as right.
- Give figures with their conditions: scene, resolution, machine, before and after. "9 to 10% fewer cycles per call on the draw path" says something; "faster" doesn't.
- Look at the worst frame as well as the average. Players feel a 60 ms frame once a second, not a mean that moved by 2%.
- A change that measures nothing is taken out again, however good the idea, unless it makes the code simpler. Write down that it was tried, so nobody tries it a second time.
- If it can't be measured here (a phone, a Raspberry Pi, a slow disk), the changelog may say what the change does, not how much it gains.
- A run that saves pictures, traces calls or checks results is slow. Don't judge speed by it.
- In code the recompiler writes, compare the machine code of a few lifted files before and after. The text of the C++ says little.

### 1.4 What a claim needs before it goes into the changelog

- It describes something a player can notice, in the player's words, or it is marked as being for developers.
- The code is in the tree, on the branch the release is made from. "Committed" is not "released": before saying that a fix is out, check that the tag holds its commit and that the downloads were made from that tag.
- It was checked, and its words promise no more than that check showed. Changelog, README and release page say what is new, never what wasn't tried: that goes to the owner, in the report, as *tested* (a test covers it), *built* (compiles with warnings as errors, no test) or *not tried* (needs a device, a system or a scene we haven't got).
- It doesn't contradict an older line in the same section. When a default changes, search the unreleased section for the old one.
- It stands under *Unreleased*. A released version's section is never touched again: it must equal the one at its tag.
- No count, no percentage and no "all" that wasn't counted.

### 1.5 Code first, then one short test

- Write the whole change, with its unit test, then test once. Building and running after every line costs the day and finds the same faults.
- The cheapest check that can fail comes first: syntax with a second compiler, then the unit test, then the whole test set before a commit, then CI, then a short run of the game only if nothing less can show it.
- Put the rule into a small pure function (a decision, a count, a parser, a time limit) and test that. The part that needs a window, a device or a driver stays as thin as possible. `ShowWatch`, `AudioCushion`, `game_buttons`, `compute_lacks` and `wheel_mapping` are of this kind: no SDL and no Vulkan in them, so every case can be tested on any machine.
- A test must be able to fail. Check it once against the code without the fix.
- Runs of a game are headless or off-screen, without a sound device, and never take the desktop's focus or its input.
- A fault that can't be made to happen gets a switch that pretends it: a refused allocation, a lost device, a slow open, a held file. The switch stays in the code.

### 1.6 What isn't tested is said, to the owner

- The report to the owner holds every gap. It names failing tests with their output, skipped steps as skipped, and a test that failed once and passed again as exactly that. "Nobody has found out why" is a useful sentence.
- Mocks, synthetic code and software Vulkan prove what they prove. A lifter change that passes on made-up code has not been tried on a game.
- Missing evidence is not a pass: a check with nothing to compare must fail or say *skipped*.
- When you leave something, write what is left and why, where the next worker will look, not where players read.

### 1.7 Fail loudly

- An unknown instruction, register, command or disc stops the program with a message naming it. Never answer with something plausible to get further: the wrong answer comes out hours later somewhere else.
- The exception is the player's surroundings. A missing sound device, a full disk, an unplugged pad, a graphics card short of memory or a server that answers 503 are ordinary events: wait, try again within a limit, go on with less, and say so.
- Decide for each error which of the two it is. Both mistakes are in this document: games that ended because a headset was unplugged, and code that went on after an unknown.

## 2 How an improvement is judged

### 2.1 Worth to players, in this order

1. **Lost data and games that don't start:** saves, settings, a start that fails every time.
2. **Stops and hangs** in play, and anything that looks like one.
3. **Wrong picture, sound, timing or controls** against the original.
4. **Hitches**, then average speed. Low-end hardware counts most: a Raspberry Pi 4-class board is the yardstick, not the floor.
5. **Time to the first picture:** download, first build, updates that don't compile everything again.
6. **Being able to answer a report:** a log that names the driver, the settings and the reason saves the player three questions.
7. **Comfort and extras.**

Within one line, count how many players meet it and how often. A rare lost save goes before a daily annoyance.

### 2.2 Risk and cost

- Who could be worse off? An existing player must notice nothing worse: the same saves, settings, file names, folders, controls and defaults keep working. A new behaviour that changes how the game feels is a setting. It starts at today's behaviour unless the owner decides otherwise.
- Old files stay readable, and an older version given a newer file must start (it may rebuild a cache; it may not crash or erase).
- A change to what the recompiler writes, or to the header lifted code includes, makes every player compile the whole game again. Collect such changes into one release, and compare the list of functions, tables and loops before and after.
- Size it honestly: under 30 lines, a day, or a rework. A big rework with a large measured gain is welcome; pilot it in one repository, prove it, then carry it.
- Prefer the smallest version that takes the cost away. Shared memory blocks took most of the cost of making textures, and with that the reason to make them on another thread was mostly gone in some games.
- Two threads where one did the work need: an owner for every object, an answer to "what if the thread can't be started", a wait at every way out, and a switch to turn it off.
- A key that misses an input gives a wrong result without a word: a cache key, a build stamp, a pipeline key. Name all the inputs before you write a cache.
- Leave out what costs more to keep right than it gives. Write one line why, so it isn't proposed again every month.

### 2.3 What is never done

- **Vulkan below 1.3.** No fallback renderer, no relaxed check, no "try anyway". A device that lacks something is told what it has, what it lacks and that its driver may need an update.
- **Open-source licences for our own code, or GPL code in it.** All rights are reserved: nobody uses this work without the owner's written permission. Third-party parts keep their own notices, complete.
- **Reading Dolphin's or another emulator's source to write ours.** An emulator is run as a black box, for comparison. Facts come from public hardware documents, from measurements, and from the game's own code; each is recorded with its source (`docs/provenance.md` or `docs/prior-art.md`). A file format's published description is a fact; the code that reads it is somebody's.
- **An interpreter, a JIT or an emulator** as a way out for code that didn't lift.
- **Keys, firmware or system files** in a repository, a download or a log, and no copy protection removed. Say what the player has to bring, and refuse the rest in plain words.
- **Game data** in a repository: no disc files, disassembly, lifted code, screenshots of its data or anything made from them. Addresses, sizes, counts and hashes are fine.
- **Personal data in what players send:** user names, home folders, serial numbers and device paths are cut out of logs, captures and reports.
- **Resetting a player's settings or saves without asking.** Offer it, and keep the old file.

### 2.4 When a sister's solution is not the right one

- Timed inputs: holding Back and Start for up to 150 ms so that the menu's shortcut never reaches the game is right in a racing game and wrong in Rhythm Heaven Fever.
- One main thread that also runs the lifted code: "the game goes on while the window is moved" needs a frame that can be stepped from inside the window system's callback. APB and the Xbox three can't do that safely.
- A pattern of another processor or library: x87 rules, GameCube memory cards, the Wii's power button.
- A game that shows a problem the sister's never had: motion between frames for textures that turn is carried only where a scene needs it.
- "Doesn't fit" always has a reason from the code. If the reason is the display, the phone or the wheel we haven't got, do the part that can be tested and name the rest in the report to the owner.

## 3 Lessons by area

Each lesson: what went wrong and why, the rule, how to look for it in another project, and the model. Figures are the model repository's own, on its machine and its scene: they show the size of a thing, not what another game will gain.

### 3.1 Recompiler

**Whole-program facts are proved, never assumed.** A function's register use, "nobody writes r2", "this overflow bit is never set", "this page is read-only" make lifted code much cheaper, and wrong without a word when they don't hold.
- Rule: prove the fact over all the code that is really lifted, modules included; check it once at start-up or map the page read-only, so a wrong one stops by name. Take facts from lifted functions only: a debugger routine dropped from the build once still counted as a writer, and the fast form never applied.
- Look: hand-kept tables of what natives touch; optimisations whose count nobody prints. Zero uses is a finding.
- Model: Billy `recomp/src/lift.hpp` `xer_sticky_zero`, `small_data_fixed`; Toy `recomp/src/layout.cpp` `native_footprints`, checked from `tools/check/`.

**A call saves and reloads only what the callee touches.** Calls cost more than the work when every register is written back around them.
- Rule: compute each function's footprint and narrow direct calls by it. Functions reached by pointer keep the full set, because their callers are unknown. Toy went from 33.8 to 23.7 statements a call. On AArch64, call-heavy functions were faster with registers left in the CPU struct.
- Look: long runs of stores to the context around calls in the generated code.
- Model: RR7 `docs/recompiler-core.md`, "Calls narrowed"; Toad `recomp/emit.py` `CALL_HEAVY`.

**The hottest function's machine code shows what to fix.** Removing 40% of the context's loads and stores changed nothing (they sit in the first-level cache); halving the 4,751 instructions of one matrix product, and then using the same pattern everywhere, gave 4 to 6%.
- Rule: take the top function of a profile, read what the host compiler made of it, remove what the lowering repeats, then measure the whole game. A micro-benchmark alone never decides: one form was 40% faster alone and made the main thread 60% slower.
- Look: a profile by processor time used (wall time blames blocked threads), then the disassembly.
- Model: Road `docs/recompiler-core.md`, the rounds of speed work and the list of what was dropped.

**An inline fast path for a mode this game never uses.** The x87 fast case was for 24-bit precision, taken over from a sister; this game stays at 53 bits, so each operation tested, missed, and did the plain one.
- Rule: count the mode at run time before choosing which case is inline. Keep the other case out of line, not absent.
- Look: every rounding, precision or mode branch that came with a sister's code.
- Model: Road `recomp/runtime/guest.hpp` `x87_binop`, `QILIN_X87_24`.

**The "rare" slow path that runs every frame.** Games ask for the sine of exactly 90°, which lands in the slow, correctly rounded case (3% of a race). They skin vertices in the locked cache, which one port treated as "maybe hardware" on every access. In one sport 38% of the vertices had a layout without a fast decoder.
- Rule: count how often each slow path is taken and with what, then specialise those cases. Remember the last few exact results; send only the true hardware range to the slow access.
- Look: any "general" fallback without a counter.
- Model: Road `recomp/runtime/x87_math.hpp` `remembered`; Sports `rp/src/gpu.cpp` `count_unfused_layouts`.

**The host compiler changes guest arithmetic.** It folds `x - 0`, `x * 1` or known constants with its own rounding, fuses `a * b + c`, moves arithmetic across a change of rounding mode, and treats tiny numbers by the host's flags. The results differ only in optimised builds or only on one platform.
- Rule: values made from constants pass through an opaque step; operands are pinned after a mode change and results before the next one; `-ffp-contract=off` sits on the lifted target itself; where the guest compares denormals exactly, compare bits.
- Look: control-register writes beside plain float code; the real command line of one lifted file in `compile_commands.json`; every library target that does guest or sound maths.
- Model: Toy `recomp/runtime/guest.hpp` `opaque`; Billy `runtime/include/qilin/rt/cpu.hpp` `from_words`; RR7 `runtime/include/qilin/rt/spu_fp.hpp` `pinned`.

**The compiler players use can miscompile what yours doesn't.** Two such cases were met in Clang: upper register halves lost after a function with a special calling convention in AVX builds, and upper bits lost after a byte load. Neither showed in development builds.
- Rule: run the differential tests with the player kit's compiler and exactly its flags, AVX2 included. Put the workaround into the build and into the kit's flags.
- Look: `preserve_all`, `-march=native`, partial registers rebuilt as `(x & ~0xFF) | byte`.
- Model: Billy `cpu.hpp` `QILIN_RARE` and the `lifted-avx2` job in `ci.yml`; Road `guest.hpp` `set_lo8`, `QILIN_MERGE_OPAQUE`.

**Large functions break inlining both ways.** In lifted functions thousands of lines long, MSVC turned tiny helpers into real calls (15,000 places), and `std::isnan` is a library call there. Force-inlining big helpers elsewhere took 10 GB of memory and minutes of compile time.
- Rule: force-inline what is a few instructions long, move the rare part out of line, never force the big ones, and test NaN by its bits. In per-vertex code look at whether lambdas were inlined.
- Look: names of one-line helpers in a profile; files that compile far longer than their size explains.
- Model: Road `guest.hpp` `QILIN_HOT`, `QILIN_COLD`; RHF `recomp/runtime/guest.hpp` `QILIN_RARE_PATH`; RR7 `spu.hpp` `QILIN_SPU_BULKY`.

**Dispatch: one dense table or one cache line.** Binary search for indirect calls took 1 to 2% of the processor; keys in one array and targets in another cost three cache lines a hit.
- Rule: a slot per instruction word where the code range is compact, otherwise a hash with key and target side by side. Functions the runtime takes over are called through dispatch, by every way of building, the player kit's included.
- Look: `lower_bound` in the call dispatcher; the lift command lines of build, kit and Android side by side.
- Model: RR7 `runtime/include/qilin/rt/dispatch.hpp`; RHF `recomp/runtime/dispatch.cpp` `g_call_cache`; Toad `recomp/emit.py` `dispatched`.

**A poll loop is proved, not guessed.** A loop taken for idle by mistake sleeps while the game wants to work; one missed burns a core. Loops on the clock itself, on a counter register, or with a write on only one path are the traps.
- Rule: prove that the loop only reads and waits, and that everything it reads can wake it. Whatever a loop can poll publishes its next change as a deadline: a sound start-up that times one step of a sample counter gave 5 to 40 s of black because the counter had none. That was cured four times in four repositories.
- Look: the list of loops before and after a change; every free-running counter; a start with all cores busy.
- Model: Sports `recomp/src/idle.cpp`, `rp/src/dsp.cpp` `ai_counter_next_step`; Toy `guest.hpp` `idle_wait` (3.92 to 0.90 billion cycles a second).

**The host compiler may hoist a load out of a polling loop.** The game then spins for ever, in optimised builds only.
- Rule: a compiler-only fence at loop heads; the guest's synchronising instructions become real fences.
- Look: a loop on a plain guest load that another thread changes.
- Model: RR7 `recomp/src/lift.cpp`, `atomic_signal_fence` at `loop_heads_`.

**Switch tables read right.** The bound of a table is believed only if its branch really leaves, its condition field wasn't changed since, no call stands between, and no loop head was crossed on the way back. A table's base may be the other operand; a masked index is bounded by its mask.
- Rule: every condition checked, and a table that can't be proved stops the lift. A wrong one cuts a switch short or takes data for code.
- Look: the list of tables (`qilin cfg`) before and after; a stop at a jump nobody lifted is usually this.
- Model: Sports `recomp/src/cfg.cpp` `leaves`; Party `cfg.cpp` `attempt`; RHF `cfg.cpp` `mask_count`.

**False functions hide real ones, and real ones are given up too early.** A data word that looks like an address starts a "function" whose misread instructions push out the real one. The other way round, a candidate was rejected because something it reaches wasn't known yet, and it was never looked at again.
- Rule: rank evidence, let strong evidence throw out weak, look at rejected candidates again until nothing changes, but try each failing one once a run so the loop ends. An entry declared by hand that isn't one afterwards stops the lift. Callbacks that run on into the next function are functions.
- Look: the list of dropped candidates with the reason; those that decode cleanly on a second look.
- Model: Road `recomp/src/cfg.cpp` `evict_misaligned`, `seed_declared`; Barbie `cfg.cpp` `settle_state`; MSR `cfg.cpp` `enters_next_as_called`.

**A link to the next instruction isn't a call.** It only reads the program counter. Lifted as a call, the rest of the routine ran twice: sound turned to NaN in one mode and fell behind in the other. Two symptoms, one cause.
- Rule: such a link sets the register and goes on.
- Look: call targets equal to the next instruction in the lifter (`bcl 20,31`, `brsl .+4`, `bal .+8`, `call $+5`).
- Model: RR7 `recomp/src/spu_lift.cpp`.

**Constants the game writes to.** Literal pools and code pointers were baked in as constants, but the game patches them.
- Rule: load such a word at run time if any code can write it; guard direct calls made through it.
- Look: store targets that fall inside literal pools.
- Model: MSR `recomp/src/lifter.cpp` `writable_target`.

**NaN, infinity and estimates.** `fabs(x) < limit` is false for NaN, so sine and tangent took the "out of range, push nothing" way and every later x87 register was off by one, in all three Xbox ports. Reciprocal estimates lifted as an exact division are "too good" for the refinement steps that follow.
- Rule: for each range test decide what NaN and infinity must do, and test both. Estimates give the table's bits, from the processor's manual.
- Look: comparisons in float helpers whose false branch changes state; estimate instructions mapped to a division.
- Model: Road `guest.hpp` `x87_trig_in_range`; Toad `runtime/include/nx/cpu.h` `frecpe`; Billy `cpu.hpp`.

**A fallback chosen at compile time must be seen.** A build without `-mssse3` silently used the portable shuffle and ran one program 2.5 times slower. A software `fma` cost 17 ns instead of 1.8.
- Rule: say in the build's output which path was taken, or test for it.
- Look: `#if defined(__SSSE3__)` and the like against the real flags; `std::fma` on MinGW.
- Model: RR7 `cmake/toolchain.cmake`.

**Lifted files cost every player compile time.** Debug information nobody asked for took up to a third of the time and two fifths of the memory; headers and declarations a file didn't need took more. Road went from 341 to 172 s. Sources of one name in several folders make MSBuild compile them one at a time.
- Rule: `-g0` in the kit's flags on every platform; include next to nothing; share files out by instructions, not by the number of functions; unique file names; leave unchanged files untouched and delete those the new lift no longer makes. Then measure `compile_memory_mb` again, or small computers go on using one core.
- Look: time and peak memory of the largest generated file.
- Model: Road `guest.hpp` `QILIN_SLIM` and `CMakeLists.txt` `QILIN_KIT_CXXFLAGS`; AVF `recomp/src/main.cpp` `file_ends`; Party `CMakeLists.txt`.

**Tests of the lifter need another author's arithmetic.** Reference and lifted code called the same helpers, or shared the same misreading, so both were wrong together. One-instruction tests can't see a missing write-back between instructions.
- Rule: the reference shares no code with what it tests and is written from the manual; random programs with branches, calls and loops as well as single instructions; an emulator used as reference is itself corrected by the manual, never by loosening the comparison. A function of one 32-bit value is tested on all 2^32.
- Look: the reference's includes; whether any test spans two instructions.
- Model: Billy `recomp/tests/fp/fp_check.py`, `recomp/tests/difftest/seqgen.cpp`; Road `tools/difftest/insns.py` (assembled bytes run on the real processor).

**Tried and dropped, so don't start here.** `-O3` for lifted code (under 0.5%); link-time optimisation in RHF (nothing); more registers passed in host registers (0 to 1% for more code); `__restrict` on the context; prefetching vertex data (slower: primitives average under five vertices); checking floats once at the end of a run (a few percent at best); skipping write-backs that look dead at a return (the best test would have to be blinded for it). Figures: `docs/recompiler-core.md` in Road, RR7 and MKDD, `docs/graphics.md` in MKDD, `docs/runtime.md` in RHF.

**Another region's library has more functions.** The European console's library has `OSGetLanguage`; the American one, which the port was made from, hasn't. It lay in a replaced range without a native: the game was built, and would have ended at the first call.
- Rule: a new region means every function in the replaced ranges is accounted for: it has a native, or a list says that nothing refers to it.
- Look: gaps between functions that are wider in one region than in the other.
- Model: MKDD `tools/analysis/region_natives.py`; Billy `recomp/src/sdk_match.cpp` `pal_settings`.

### 3.2 Runtime, threads and clocks

**The computer sleeps, the game's clock must not notice.** Windows' steady clock goes on through sleep: a countdown runs out, one enormous frame, timers run once for every period missed. Linux' stands still, which hides the gap.
- Rule: take a gap longer than a running game can leave between two looks off the clock, as for a pause, for every reader and every deadline at once. After a sleep the menu is open (`pause_asleep`, on by default by the owner's decision).
- Look: every direct use of `steady_clock`; more than one place means they must share the offset.
- Model: Billy `billyhatcher/src/guest_clock.hpp`; GBTG `recomp/runtime/host/tsc.cpp` `boot_clock_ahead`; Road `recomp/runtime/host/tsc.cpp` `take_off_sleep`.

**Clock arithmetic that drifts or overflows.** Dividing by 1000 before the rate is applied loses ticks; nanoseconds times 44,100 overflows 64 bits after 4.8 days; a float sum of small steps runs fast, then stands still, after hours.
- Rule: split into seconds and remainder, keep long sums in a double or an integer, and test at six days.
- Look: `/ 1000` and `* rate` on guest time; `time += dt` cells that are never reset.
- Model: Toy `dreamcast/src/clock.hpp` `samples_at`; GBTG `recomp/runtime/host/time_actors.cpp`.

**Devices faster than the console's break games.** Disc reads done in 1 ms gave a black screen for good: the game reuses a slot an older archive still names. Saves written at once left a thread waiting for a busy flag it never saw set. The second was found again in two sisters.
- Rule: model the drive's and the memory's time (access plus rate, one request at a time). A synchronous call puts the guest thread to sleep for that time, except in interrupts. Completions arrive in the order the drive would give.
- Look: completions posted at once or after a tiny fixed time.
- Model: RHF `recomp/runtime/dvd.cpp` `kDriveAccess`; Sports `rp/src/threads.cpp` `io_wait`, `rp/src/nand.cpp` `write_ticks`.

**Ticks and interrupts lost or out of order.** A host that looks late merges several timer passes into one bit; an interrupt raised and cleared within a slice vanishes when only its level is read; two threads doing `|=` on one status word lose bits; after a stall, periodic interrupts were delivered first and completions last.
- Rule: count edges and passes. Deliver what is due in the order it fell due, across all sources. Leave merged what the guest itself had masked. Flags and mask live in one atomic word, and unmasking a set flag raises it.
- Look: `|=` on status registers that a worker writes; the count of sound frames against the count of sound interrupts.
- Model: RHF `recomp/runtime/interrupts.cpp` `deliver`; Bus `tokyobus/src/intc.cpp` `raise_events`; APB `nmi_edges_`; Toy `dreamcast/src/pvr.cpp` `g_external_status`.

**A thread at another program's priority waits for its turn.** On a full computer a woken main thread came 14 to 34 ms late: at the same level Windows lets a busy thread use up its 16 ms first. Joining the multimedia class and then calling SetThreadPriority took the class's level back.
- Rule: the threads that pace the picture one level above what other games ask for (class above normal, thread highest: 12). Leave out the multimedia class: it puts a thread that works most of a frame at priority 1 for 2 ms in 10.
- Look: `AvSetMmThreadCharacteristics` next to `SetThreadPriority`; two test runs at once on one computer.
- Model: MKDD `mkdd/src/priority.cpp`.

**Exact wake-ups are expensive; most aren't needed.** Every timer woke to the microsecond by spinning, which kept a core half busy in a sleeping game. In a sister, one 150 Hz speaker alarm still did after the cure.
- Rule: only the picture's retrace and slow or one-shot alarms are exact; sound and pads may come 0.2 to 0.5 ms late. Learn the system's own lateness from real waits and cap what is learned, so that the wait that corrects it still happens. Sleep to that point, then spin the last stretch at raised priority with a pause instruction, not a yield: a yield gives the core away for 10 to 20 ms on a busy computer.
- Look: time spent yielding per frame, by the source that asked for it; `yield()` in the pacer.
- Model: Billy `billyhatcher/src/os.cpp` `add_timer_source`; Sports `rp/src/threads.cpp` `streaming`; RR7 `ridgeracer7/src/kernel_sched.cpp` `sleep_until_precisely`; GBTG `recomp/runtime/host/precise_wait.cpp`.

**Bounded by tries instead of time.** "Give up after 10,000 polls" ends sooner on a faster computer and cut a save short; "stop after N equal requests" ended a legitimate screen.
- Rule: bound waits and guards by guest time.
- Look: loops with a fixed count around a status read.
- Model: Billy `billyhatcher/src/os.cpp`.

**Queues and threads made again at the same address.** Stack objects are initialised twice: a sleeper of the old queue must not be woken by the new one, and a sender that slept must read the queue's size again.
- Rule: in natives of thread calls, wake first and switch at the end; a wake readies only threads still asleep on that very queue; read again after every sleep what another thread may have changed. Take edge rules (alarms due together, "start equals now") from the SDK's own code, not from the documentation's idea of them.
- Look: values read once before a blocking loop.
- Model: Punch `punchout/src/threads.cpp`, `OSInitThreadQueue` and the message queues.

**Blocking host work holds the guest's processor.** File reads, waits and formats done while holding the one guest processor stop sound and picture. Found one call at a time, over weeks.
- Rule: list every host call that can block, and give the guest's processor up round all of them; take it back only after your own lock is let go. The same for pauses under the menu.
- Look: `sleep_for`, file reads and condition waits in the runtime that don't go through the scheduler.
- Model: Barbie `recomp/runtime/host/kernel_io.cpp`; RR7 `ridgeracer7/src/kernel.hpp` `ScopedBlocking`; Road `recomp/runtime/host/d3d.cpp` `guest_pause`.

**Schedulers have rules the game relies on.** Without the priority boost a woken thread gets on NT, loading read one block per 20 ms. A thread that yielded to a lower one stayed out for a whole quantum. One shared condition variable woke 13 threads for each switch (9% of the processor).
- Rule: carry over boost and decay, look for a higher ready thread at each clock tick, and give each guest thread its own condition variable.
- Look: loads that take a multiple of the quantum; `notify_all` in the scheduler.
- Model: Road `recomp/runtime/host/sched.cpp`; RHF `recomp/runtime/threads.cpp` `g_turn`.

**A thread is not a gain by itself.** Sound microcode on its own thread saved 0.6 ms with a free core, and made the game wait nearly always when all cores were busy. Splitting the GPU thread won at first and lost after other work.
- Rule: a protocol of many short exchanges per frame stays on one thread. Judge by the whole game's speed, on a full machine as well as an idle one, and again after other work. Tiny jobs cost more to wake for than to do. Helpers that compile or pack run at the lowest priority (worst frame 45.9 to 4.5 ms in Toad).
- Look: waits between the two threads per frame; worker pools without a priority call.
- Model: MKDD `docs/audio.md` and the switch `MKDD_DSP_THREAD`; RR7 `ridgeracer7/src/rsx.cpp` `RenderThread`; Toad `runtime/render/src/pipeline_prebuild.cpp` `lower_this_thread`.

**The queue to the GPU's thread must not outgrow the hardware's lag.** The decoder fell whole frames behind memory the game was already rewriting: corrupt draws, "unknown command", once in 14,500 frames.
- Rule: bound the queue, copy lists when they are called, and let a load or a released hold wait until the GPU has read what it was given.
- Look: any guest pointer read later than the command that names it. An injected delay makes the rare crash certain, and proves the cure.
- Model: AVF `flipper/src/ar.cpp` `gpu_has_read`; Punch `punchout/src/gpu.cpp` `g_copy_lists`; RR7 `ridgeracer7/src/gcm.hpp` `rsx_wait_word`, switch `RR7_RSX_LATE`.

**Guest data is changed on the game's thread only, and never by the kernel.** A camera widened from the renderer's thread gave split-screen halves of different shapes. A file read straight into a write-protected guest page fails with an error instead of raising our fault.
- Rule: change guest data at one fixed point of the game's frame; everybody else reads a snapshot. Copy out of a ring before handing the entry back. Read files into a host buffer, then copy.
- Look: guest writes in renderer and recorder files; `fread`, `ReadFile`, `pread`, `recv` with a guest pointer.
- Model: MKDD `mkdd/src/enhance.cpp` `frame_drawn`; Billy `billyhatcher/src/gpu.cpp` `take_tag`; Sports `runtime/include/qilin/rt/file.hpp` `read_file_to_guest`.

**Threads refused, stacks too small.** `std::thread` throws when the system has none to give; uncaught, the game ends at its first save. Threads that run guest code overflow the default 512 KB of macOS or 1 MB of Windows.
- Rule: a helper that can't start does its work in place; one the game needs is tried again, then stops with the reason. Every thread that can reach guest code gets 8 MB, and its own crash handlers where the system keeps them per thread.
- Look: `std::thread(` with nothing round it; which of them reach a guest call.
- Model: AVF `runtime/include/qilin/rt/thread.hpp` `try_thread`, `needed_thread`; RR7 `ridgeracer7/src/guest_thread.hpp` `kGuestStackBytes`.

**Memory short for a moment.** Another program takes the memory for a second, and an allocation ends the game. So did one on a helper's thread: the copy of the pipeline cache, tens of megabytes, threw where nobody caught it.
- Rule: wait and try again for up to two seconds, keep a reserve for the report, and let code that can do without say so. A helper's thread catches it itself: that save failed, the next one is tried later.
- Look: no `set_new_handler` in the program.
- Model: GBTG `recomp/runtime/host/short_memory.hpp` `watch_memory`, `MayFail`; AVF `runtime/src/report.cpp` `wait_for_memory`.

**Whose fault is this fault?** The handler for watched pages tried a refused store again for a tenth of a second, then called it a crash: on a busy phone the other thread took longer. Others took every fault in guest memory for a refused store and repeated a real crash for ever.
- Rule: no time limit in a fault handler. Ask what happened to the page since (a count of its openings), and take only a refused store for your own; the rest is a crash to report.
- Look: clocks and counters of tries in signal handlers; an answer of "mine" without a look at the kind of access.
- Model: AVF `runtime/include/qilin/rt/memory_fault.hpp` `write_refused`; RR7 `ridgeracer7/src/fault_retry.hpp`.

**The way out is a feature.** Static objects die while threads still use them (a crash at quitting); on Linux a destroyed condition variable with a waiter blocks for ever; saves, settings and caches wait on threads nobody waits for.
- Rule: one function that finishes saves, settings, captures, pipeline keys and the log, called by *every* way out, then `_Exit`. Locks of detached threads are never destroyed.
- Look: every `_Exit`, `std::exit` and `return` from `main`, and the game's own restart and power-off; file-scope `condition_variable`.
- Model: Punch `punchout/src/os.hpp` with `finish_saves`; Sports `rp/src/dvd.cpp` `g_jobs_cv`; Toy `dreamcast/src/program.cpp`.

**A stub that does nothing is a suspect.** A movie stayed black because "enable the cache" did nothing and "which field is next" was constant; music ended for good because the library took one late frame for lost time and shut itself down; a pool of voices ran dry because the status always said "playing"; unknown system calls answered "success" and failed much later.
- Rule: status answers are real state; an unknown call gets the console's own error and one log line; count dropped calls by name and print the list at the end. A free that finds nothing says so. When something stops for good, look at suspended threads and full pools first.
- Look: natives whose body is one `return`; default cases that return 0.
- Model: MKDD `docs/runtime.md`, "Two faults stood between"; Toad `runtime/src/loader.cpp`, the stub report.

**Hardware that ignores a thing is not an unknown.** Failing loudly is right for what we don't understand. An interrupt without a handler, a display list outside memory or a write to a read-only bit is known: the console passes over it.
- Rule: do what the console does and say so once per source. Bound every guest pointer: `address + size` can wrap past 2^32, and an uncached address names the same memory.
- Look: fatal stops in the device files, each with the question "what does the console do?".
- Model: Punch `punchout/src/dsp.cpp`, `punchout/src/gpu.cpp`; Party `party/src/dsp.cpp`.

**The guest's thread rules inside an interrupt.** Sleep, yield or suspend in a handler must not switch there; the end of the interrupt does it. A lock initialised again while held must leave its old owner's list. An interrupt already pending is delivered when it is enabled.
- Look: natives that switch without asking whether they are in a handler.
- Model: Fit `fit/src/threads.cpp` `in_interrupt`; Party `party/src/threads.cpp` `OSInitMutex`; Punch `punchout/src/gpu.cpp`.

**Checking too often.** Reading the clock at every native call took 7%, a walk over all saved points at every coroutine switch 60%, a `dynamic_cast` over every object of a pool 20 to 30 ms.
- Rule: check every 16th call, or at once when something is queued; keep counts as things come and go instead of collecting; compare a type tag.
- Look: clock reads per call or per primitive; loops over everything on a switch.
- Model: RHF `recomp/runtime/native.cpp`; Party `party/src/coroutines.cpp` `collect`; Toad `runtime/src/nvn/objects.hpp` `type_tag`.

**More frames than the console: what breaks.** Decay factors, chances, counters, "average of the last N", rounded emitter counts and minimum thresholds are per frame. A timer that lands on exactly zero never ends. A cap hidden in the game shows each frame twice.
- Rule: where the game has a time step, hook each such place by time and keep the console's own rate bit-identical. Where it counts frames, keep its logic and draw between two frames. Physics keeps its step: scaled constants never matched, and only a hash per step proves it.
- Look: constants just under 1 multiplied into a stored field; loops that load one step per frame; hangs at 1/60, 1/120 and 1/240.
- Model: Road `recomp/runtime/host/game_hooks.cpp`, `frame_share.hpp`; GBTG `recomp/runtime/host/game_fixes.cpp`; MSR `msr/src/frame_rate.cpp`.

### 3.3 Graphics

**State remembered across command buffers.** Shadows flickered for some twenty releases: the depth bias was set only when the first draw of a buffer had one, and later draws took it for set. A larger bias was "the cure" three times. Many drivers keep the old value, which hid it.
- Rule: the first draw of a command buffer sets everything it depends on. Trace what was recorded, not what was asked for. Never tune a value before proving that it is applied.
- Look: draw-state trackers that aren't emptied at a new command buffer; the index buffer has the same trap.
- Model: GBTG `recomp/runtime/gfx/renderer.cpp` `record_draw`, `gfx/state_guard.hpp` (`QILIN_CHECK_DRAW_STATE`).

**Short graphics memory ends the game.** 4x to 8x resolution, a texture pack or another program eats the card's memory, and with the setting saved the game stops again at every start.
- Rule: make the new targets first and keep the old ones if refused; turn an effect off with one line in the log; use the game's own texture when a replacement doesn't fit; say it in the menu, and don't write the lower setting over the player's.
- Look: a hard check round `vkAllocateMemory` and image creation.
- Model: Road `recomp/runtime/gfx/renderer.cpp` `set_resolution_scale`; GBTG `ran_out`, with a switch that refuses the n-th allocation.

**Half made is worse than not made.** A helper object existed, its buffer didn't, and the second try took the first for complete.
- Rule: publish an object only when all its parts stand; undo on failure. This holds for a renderer that failed to start and left its thread running, too.
- Look: `if (already) return true` at the head of a function that makes several things.
- Model: RR7 `ridgeracer7/src/fsr3/fsr3_upscale.cpp` `make_shared`.

**A shader instruction nobody switched on.** glslang writes `discard` as `OpTerminateInvocation` for Vulkan 1.3. Every 1.3 device has the feature, but `shaderTerminateInvocation` has to be asked for; 15 of 18 repositories used it without. Drivers mostly let it pass, which is why nobody noticed.
- Rule: walk the built SPIR-V instruction by instruction (a search for the word also finds data) and compare its capabilities and instructions with the features the device is made with.
- Look: the feature structures given to `vkCreateDevice`.
- Model: GBTG `recomp/runtime/gfx/renderer.cpp`, `f13`.

**A lost graphics device.** A driver update or reset costs the unsaved game.
- Rule: make window, device and renderer again and go on, but stop after repeated losses. Everything that owns a Vulkan object must be able to be made again. The new device must be Vulkan 1.3 too.
- Look: `VK_ERROR_DEVICE_LOST` that only prints a hint.
- Model: AVF `flipper/src/main.cpp` `draw_again` (`AVF_TEST_DEVICE_LOST`); GBTG `gfx/device_lost.hpp` `LossWatch`.

**The window's surface goes away and comes back.** Screens are switched off, remote sessions take over, Android takes the surface before the app hears of it. "Five losses in a row" was a tenth of a second.
- Rule: count by time, not by tries; about 30 s of tries with a pause between them; begin anew after a quiet spell; time in which nothing was tried doesn't count. With no surface, show nothing and ask again.
- Look: counters of lost surfaces or refused swapchains; what happens when the surface can't be created.
- Model: Road `gfx/renderer.cpp` `recreate_surface`, `gfx/device_rules.hpp`; AVF `host/src/display.cpp` `recreate_surface`.

**Waits without an end.** A hung driver freezes the window for good; behind a covered window each picture waited its full 250 ms again.
- Rule: bound the frame fence (30 s) and name the likely causes: overlays, driver. After one timed-out acquire only ask, until an image comes. Let the window's own exposure event draw while Windows holds the message loop, where a frame can be stepped from there.
- Look: `UINT64_MAX` at `vkWaitForFences` and `vkAcquireNextImageKHR`.
- Model: RR7 `host/src/vulkan.cpp` `wait_fence`; Billy `host/src/display.cpp` `acquire_stuck`; Punch `host/src/display.cpp` `set_live_resize`.

**"Black window with sound" can't be answered.** Overlays, drivers and colour spaces differ on the player's computer, and the log says nothing.
- Rule: log the driver's name and version, other programs' Vulkan layers, the swapchain's form, and the fact that no picture reached the window; make the swapchain again after two seconds of that. After a start that showed no picture, leave overlays out at the next one.
- Look: read your own log as if you had only that.
- Model: GBTG `gfx/show_watch.hpp` `ShowWatch`; RR7 `host/src/vulkan.cpp` `overlay_layer`, `ridgeracer7/src/main.cpp` `starting_file`.

**The wrong graphics card, or one that won't start.** A software renderer tied with an integrated chip; a laptop with one broken driver didn't start at all.
- Rule: rank software last; try the next device when one refuses, and say in log and menu which draws and why; number cards of equal name; explain what a device below Vulkan 1.3 has and lacks, and refuse it.
- Look: the scoring line for "everything else"; a hard check at `vkCreateDevice`.
- Model: Road `gfx/renderer.cpp` `pick_device`; GBTG `gfx/card_choice.hpp`; Toy `host/src/vulkan.cpp` `older_than_1_3`.

**Reading outside the picture is undefined.** FSR 1's sharpening pass read beyond the edge: a wrong line of pixels on some cards. A new image shows another image's old texels: FSR 3 read histories nobody had cleared, and a picture test failed on one machine only. FSR 3's passes need limits small devices haven't got.
- Rule: clamp every fetch by the texture's own size; clear new targets; check device limits before an effect is offered, and give the reason when it is off.
- Look: `texelFetch` without a clamp; images made UNDEFINED and then loaded. Fill "don't care" contents with magenta in a debug mode, or a desktop card hides the mistake; in a test, fill every new storage image with a loud value and ask for the same pictures.
- Model: Sports `host/shaders/post/fsr.comp`; Road `gfx/device_rules.hpp` `compute_lacks`; Toad `runtime/render/src/renderer.cpp` `zero_image`; GBTG `gfx/loud.hpp`; Barbie `recomp/runtime/gfx/gfx_tests.cpp` `LeftOvers`.

**Scaling down with one tap throws the extra pixels away.** 4x to 8x on a small screen shimmered as before.
- Rule: average the area, in linear light, when the drawn picture is larger than the window.
- Look: the last pass's sampler; a one-pixel chequer must shrink to flat grey.
- Model: Toy `host/shaders/plain.frag`.

**The pipeline cache.** Written half, it can crash the driver at every start; written only at quiet moments, it loses the last pipelines when the player quits; on a full disk it was written over and over; its temporaries stayed for ever; padding bytes in the key made every pipeline new.
- Rule: seal it with length and hash, one file per card, still reading old files; write it on every way out; after a failed write wait about a minute; remove stale temporaries; assert that keys have no padding (`has_unique_object_representations_v`); range-check each record of append-only files and stop at the first bad one.
- Look: `memcmp` and hashes over whole structs; what runs at exit.
- Model: AVF `host/src/cache_file.cpp` `write_sealed`, `unsealed`; Sports `cache_file.cpp` `remove_stale_temporaries`; Toad `runtime/render/src/pipeline_key.hpp`.

**A draw is never skipped because its pipeline isn't ready.** The skipped draw filled a texture once, and the world stayed black for the level.
- Rule: wait, or let a nearly equal pipeline stand in; record the state for the next start; ship known pipelines; compile in the background at low priority.
- Look: a "not ready, skip" path in the draw code.
- Model: Toad `runtime/render/include/nx/render/pipelines.hpp` `MissingPipeline`; Sports `rp/src/pipeline_seeds.cpp`.

**Has this texture changed?** Hashing every texture every frame took up to 61% of a core. A shortcut that compared a few words was seen by a player. Hashing before protecting the page loses a write between the two. Only the first 4 KB under a copy were checked.
- Rule: protect the page first, then hash; use the system's page size (16 KB on Apple and new Android); let one fault open the whole run; pages written every frame are hashed once a frame, only the shared part. Or follow the console's own coherency calls. Ship an exact scheme with a mode that compares everything and stops.
- Look: faults per frame as well as bytes hashed; `4096` near `mprotect`; hash calls with a fixed cap.
- Model: Billy `billyhatcher/src/texture.hpp` `protect` (0.40 to 0.016 ms a frame); Sports `rp/src/texture.hpp` `PageWatch`; RHF `recomp/runtime/coherence.cpp`; Road `host/d3d.cpp` `QILIN_CHECK_TRACKING`.

**Copies of the frame that overlap.** A small copy over part of an older, bigger one threw the whole older one away, so the texture came from memory that was never written.
- Rule: drop an older copy only when the new one covers it wholly; otherwise compose the two.
- Look: the erase loop where frame copies are registered.
- Model: Party `party/src/texture.cpp`; Sports composes them (`rp/src/texture.cpp`).

**Caches without a bound, or with a cliff.** A colour cycle made a new texture per palette state and filled gigabytes. Throwing everything unused out at once was a 232 ms hitch; sweeping the whole cache for every draw that found no room made frames quadratic.
- Rule: bound by count and bytes, never drop what the last frame drew, evict a few at a time, and sweep at most once a frame.
- Look: maps keyed by a hash; "evict and retry" on a per-draw path.
- Model: Sports `rp/src/texture.hpp` `kCacheBytes`; RR7 `ridgeracer7/src/renderer.cpp` `kEvictedPerFlush`; GBTG `host/d3d.cpp` `vertex_pressure_sweep`.

**Many small allocations.** One `vkAllocateMemory` per texture is 0.5 to 1 ms and can hit the driver's limit of 4,096.
- Rule: textures share blocks (16, 16, 32, 32, then 64 MB); render targets keep their own memory.
- Look: allocations counted in a scene's first frame (120 textures took 62 ms).
- Model: Sports `host/src/vulkan.cpp` `ImagePool`.

**Memory of the wrong kind.** The processor read from write-combined memory: 20 ms a frame in one copy. A compute pass wrote vertices into host-side memory: 9 to 11 ms of GPU time instead of under one. Buffers placed once by size stayed in the wrong place after a heavy scene.
- Rule: what the processor reads is HOST_CACHED; what a shader writes for the GPU is device-local; place by bytes really written, with two thresholds and a log line.
- Look: `memcpy` from mapped memory; storage buffers in host-visible memory. Measure the emptiest live scene too: there the card idles and writes across the bus are slow, which a benchmark on captures hides.
- Model: Fit `host/src/vulkan.cpp` (`HOST_CACHED`); Toad `runtime/render/src/memory_pool.cpp`; Billy `billyhatcher/src/renderer.cpp`, "bytes a frame writes".

**What is in flight is counted by frames, not by window images.** The menu's vertex buffers were a ring as long as the swapchain (two) while three frames were in flight: a lost device on opening a list. Data written before the ring rolled over went into the old slot.
- Rule: size rings by frames in flight, reserve all a draw needs before writing, free on completion.
- Look: arrays sized by the number of swapchain images; `.empty()` as a test for "is it mine".
- Model: Road `gfx/renderer.cpp`.

**Fewer draws, shaders and passes.** One draw per guest primitive made 1,522 draws; a general shader looping over texture stages took 80% of the GPU's time; each silhouette ended and restarted the picture's pass on tiled GPUs.
- Rule: join neighbours of equal state, with a switch to compare; specialise shaders per configuration; record independent passes ahead of the frame.
- Look: draws divided by state changes; the time of a trivial shader as the floor.
- Model: Sports `rp/src/recorder.cpp` `g_join`; RHF `docs/runtime.md`, "The TEV shader is specialised"; GBTG `gfx/renderer.cpp` `begin_early`.

**Pictures between frames.** Matrices averaged number by number shrink wheels (0.71 of their size at a quarter turn), also inside sheared parents. Objects paired by address didn't pair, as the addresses were new every frame. "Nothing moved" forgot a scrolling texture. Preparing a frame twice swapped the game's double-buffered data back.
- Rule: split off the rotation and turn by the angle; log how many objects pair before choosing the key; run the game's preparation once per drawn frame; no blending across spawns, cuts or resets; a still-frame shortcut needs a test per kind of motion.
- Look: paired and total per frame; does a generated frame appear at all? In one game only 1 in 20 did.
- Model: MKDD `mkdd/src/interp.cpp` `polar_of`, `texture_turned`; Sports `rp/src/interp.cpp` `stirred`; MSR `msr/src/frame_rate.cpp` `put_back`.

**The right picture at the wrong moment.** Each batch of pictures between frames was shown from "now" on, whatever the phase of its first. At 90 Hz the motion went on by 0.33, 0.33 and 1.33 frames instead of 0.67 each time. At 120 Hz it was right, and that is where it was tested.
- Rule: a picture is due at the flip plus its own phase; a new batch doesn't throw away what is still due. Test phases and moments together, at 75, 90, 144 and 165 Hz.
- Model: RR7 `ridgeracer7/src/picture_schedule.hpp`.

**Full screen on another monitor.** The mode chosen for the first screen stayed, and the pictures came unevenly until full screen was switched off and on.
- Rule: choose the mode again when the window's display or the desktop's mode changes.
- Model: Punch `host/src/display.cpp` `rechoose_mode`.

**Where the 3D scene ends.** Upscaling cut off characters and misplaced shadows, because "the first draw without a depth test" is also a stencil shadow or a full-screen pass.
- Rule: leave those out, take the lens most draws use since the last depth clear, and have a trace that names the draw that ended the scene.
- Look: effects that differ between 3D and HUD, in mirrors, at cuts.
- Model: GBTG and Road `host/scene_motion.hpp` `ends_scene`.

**Wide pictures.** Culling must widen with the camera. HUD pieces placed one by one fall apart, and a guessed margin stretched a dialogue box over the whole screen.
- Rule: log the real extents of the HUD's parts, then write the rule; group a strip, a fan or a line of text as one; keep the side a piece belongs to over time.
- Look: things popping in at the sides; numbers whose digits jump.
- Model: Road `host/hud_placement.hpp`; Bus `tokyobus/src/gs.cpp` `flush_pending`; Billy `billyhatcher/src/hud.cpp` `BILLY_HUD_LOG`.

**Hardware behaviour from reading alone.** The bits of narrow indirect textures were "corrected" one way and back again days later, in several repositories.
- Rule: a correction of hardware behaviour names its source beside the code, marks what is only a guess, and has a test per case. Fill registers with the console's reset values and log reads of those never written. Mark a guess as one: a wrong sound bit went from one repository into two others.
- Look: the same function in two sisters that disagree.
- Model: Punch `punchout/shaders/gx.frag` `moved_coordinate`; Toy `dreamcast/tests/sound_test.cpp` `DAC18B`.

**Maths the console does differently.** Its zero times infinity is 0; its reciprocal of 0 is a huge finite number. Two programs that must reach equal depth don't, if the host compiler fuses them differently.
- Rule: model both in the shader; invariant position, no contraction and a fixed order of sums where two passes meet; a slope bias grows with the render scale.
- Look: black pixels, one-frame spikes to the screen's middle, shadows missing in patches on real cards only.
- Model: GBTG and Road `gfx/nv2a_vs.cpp`.

**Values wrong in several unrelated places: suspect the decoder.** Blue trees were blamed on channel order, a shared surface and vertex colours. The cause was one shader instruction reading its second operand from the wrong slot; decoder and disassembler shared the mistake.
- Rule: print a draw's programs, constants and first vertex. A second, simple renderer says in one run whether the GPU's side is at fault.
- Look: faults that agree with your own tools.
- Model: RR7 `recomp/src/rsx_spirv.cpp` `kVecAdd`; Bus `tokyobus/src/gs.cpp`, the software path.

**Vsync, variable refresh, waits.** With vsync off, mailbox turns variable refresh off on desktop drivers. Uploads waited for the display because the acquire's wait stage was "all commands".
- Rule: immediate mode when variable refresh is chosen; the wait stage is colour output, after checking that the image's first barrier covers it. Try a change of pipeline stages with synchronisation validation on.
- Look: the order of present modes; `ALL_COMMANDS` at the acquire semaphore.
- Model: AVF `host/src/display.cpp` `present_mode`; RR7 `host/src/display.cpp`.

### 3.4 Sound

**An unplugged device keeps "playing".** A device chosen by name and pulled out left the game silent until a restart: SDL goes on calling back for the removed device's stream, so "the callback went silent" never came true.
- Rule: listen for the removal event of the stream's own device and open the default one. Only an atomic is touched in the event's callback.
- Look: a check for silence as the only sign of a lost device.
- Model: AVF `host/src/audio.cpp` `removal_watch`.

**Crackling that never ends.** On a busy or power-saving computer the queue runs dry again and again. In one repository the queue that grows existed and never grew: it waited for a length of exactly 0, and SDL's resampler keeps a few samples back.
- Rule: three dry moments in ten seconds add 10 ms, a calm minute takes it off again, and long stalls don't count. Dry means "a few samples", or ask what is *available*. Force the condition in a test for every fallback.
- Look: `queued == 0` round an SDL stream.
- Model: RHF `recomp/runtime/audio_health.hpp` `AudioCushion`; GBTG `platform/audio_out.hpp` `GrownCushion`.

**Opening a device takes half a second.** A Bluetooth headset wakes up, and the game stands still, at every reconnect. A device that refuses was asked again each second for ever.
- Rule: open on a thread of its own and drop sound until it is there; ask a refusing device ever more rarely; start and stop SDL's sound from one thread at a time; read the new device's buffer size again.
- Look: `SDL_OpenAudioDeviceStream` on the game's thread; `SDL_QuitSubSystem` in two places.
- Model: GBTG `platform/audio_out.cpp` `Opening`; AVF `host/src/audio.cpp` `DeviceReturn`; Punch `host/src/audio.cpp` `g_audio_subsystem`.

**Clicks.** Dropped sound, mute, volume steps, pauses and a change of sample rate each click.
- Rule: crossfade over 5 ms, ramp the gain over 10 ms in the callback, fade at pause and close, and change the rate without emptying the queue. A steady run must come out byte for byte as before.
- Look: `SDL_SetAudioStreamGain`; places that clear the queue.
- Model: AVF `host/include/qilin/host/audio.hpp` `AudioGain`, `set_crossfade`.

**Behind after a hitch, or gone for good.** A queue owned by the audio library was 110 to 200 ms late for minutes, as a 0.5% correction is slow. Dropping a late DMA buffer jumps the music, playing on too early repeats old sound.
- Rule: own the queue and drop to the target at once when it is twice as long. Play a late buffer late, restart the period from now, and wait until the game's handler has ended. A robust queue is the default, exclusive low latency a choice.
- Look: queue length after a forced 200 ms stall, and whether there is music a minute later.
- Model: Punch `host/include/qilin/host/audio.hpp` `AudioQueue`; AVF `flipper/src/dsp.cpp` `unanswered`.

**Pace by the card, answer by the game.** A mixer that followed a timer or the sound card's requests lost blocks.
- Rule: follow the card's average, but wait a bounded time for the game's block. Simulate it in virtual time with a card that is 300 ppm off.
- Look: `sleep_for` in a mixer.
- Model: RR7 `host/include/qilin/host/audio_pacer.hpp` (0 of 3,751 blocks lost, 219 to 2,465 before).

**A lifted sound processor eats a host core.** It polled its channels 37 times faster than the chip could.
- Rule: give it the chip's cycle budget, sleep when ahead, and stamp register writes with its own time, so that a late wake doesn't move a note. The mixer's thread runs above the game's. Idle voices are looked at, not copied.
- Look: a sound thread at 100% in a silent menu.
- Model: MSR `shinobi/src/sound_cpu.cpp` (1.12 to 0.17 cores).

**Loudness is shaped before the volume.** Night mode worked on absolute levels after the volume: at 10%, where it is wanted, it held nothing down.
- Rule: mono, balance and night mode first, the volume last. Test at a low volume too.
- Model: RR7 `host/src/audio.cpp` `gained`.

**The same mix on every platform.** ARM fused multiply-adds because the flag never reached the sound library's target; maths libraries differ in the last bit; one unstable filter's NaN silenced everything.
- Rule: set the flag on each target, bring your own exp, pow and log, turn non-finite values into silence per voice, and hash a battery of voices in CI.
- Look: flags set as INTERFACE options nobody links.
- Model: GBTG `recomp/runtime/audio/audio_math.cpp`.

**Formats and tables.** Streamed music was white noise although other sounds were right; clicks came after loud passages from a wrongly clipped predictor; the subwoofer got a surround channel; a sister chip's table was copied.
- Rule: test each format alone against a separate decoder, with a stream that clips; one tone per channel; check the chip's name on every table; check the unit of every count the game asks for (frames or samples).
- Look: "one format works" taken as proof for the rest.
- Model: MKDD `mkdd/src/dsp_core.hpp`; MSR `msr/src/adx.cpp`; RR7 `ridgeracer7/src/atrac.cpp`.

### 3.5 Input

**The shortcut that opens the menu also plays.** Back + Start paused the game, skipped a scene or dropped a coin.
- Rule: the game sees neither button on the way to the menu. The first of the two is held back up to 150 ms, so leave it out where they are timed inputs. After the menu closes, what is still held reaches the game only once it is let go, the press that closed the menu included: control by control, and for 1.5 seconds at most, or one pedal that rests off zero blocks everything.
- Look: where the shortcut is tested, and what the game reads in that frame.
- Model: Toy `host/include/qilin/host/menu_shortcut.hpp` `game_buttons`; MKDD `mkdd/src/input.hpp` `LetGo`.

**Presses shorter than a frame.** At 30 frames a second a quick tap fell between two reads.
- Rule: keep a bit per control, set by the press, cleared once a read has shown it; not across a closed menu or lost focus.
- Look: `SDL_GetKeyboardState` or `SDL_GetGamepadButton` at the read.
- Model: Toy `host/src/display.cpp` `tapped_keys`; Road `platform/quick_presses.hpp`.

**A mode that takes the controllers away from the menu.** The controller test couldn't test A and Start, as they closed it. Once the menu ignored them, closing it with the keyboard left it deaf to controllers for good.
- Rule: such a state ends in the one function every way of closing goes through, and is asked for anew by each frame that draws the page. Hold a button for a second to leave, and say so on the page.
- Look: a flag set by a page of the menu. Leave that page by Escape, F1, a touch, a lost controller and a restart.
- Model: Barbie `recomp/runtime/ui/menu.hpp` `stop_trying`.

**A key that works once.** `on && !exchange(was, on)` never sees the key let go, so the mute key silenced the game and never brought the sound back.
- Rule: note the state on every pass, then decide. The test presses twice.
- Model: MKDD `mkdd/src/main.cpp` `mute_was_held`.

**Controllers that are there and do nothing.** Linux may not let the account read them; SDL doesn't know the pad; a wheel has no gamepad layout; the menu listens to the first pad only.
- Rule: say "install steam-devices, connect it again" on screen; read `gamecontrollerdb.txt` from beside the game; give wheels a mapping; ask for all pads in the menu.
- Look: the log line for a joystick that isn't a pad.
- Model: GBTG `platform/linux_pads.hpp`; Billy `host/src/display.cpp`; MKDD `host/include/qilin/host/wheel.hpp` `wheel_mapping`; Road `ui/menu.cpp`.

**Letters or positions.** On pads lettered like Nintendo's, A and B are swapped.
- Rule: Nintendo games go by the letter, all others by the place under the thumb.
- Look: how a face button's name is chosen for each kind of pad.
- Model: MKDD `host/include/qilin/host/pad.hpp` `face_buttons`.

**A cure that breaks the normal case.** A 250 ms lease stopped rumble that hung, and also every long rumble.
- Rule: renew the lease while the game's value stands; test long, short and lost focus.
- Look: time-outs added against something that hangs.
- Model: Toy `host/include/qilin/host/rumble.hpp`.

**A test that holds the wrong button passes.** Pedals were bound to buttons the game doesn't read, and the test pressed the same ones. A tap that wakes a remote was played, and the test demanded it; so did one for a rumble that ended after a sixth of its time.
- Rule: assert the effect (the vehicle moved), and find out what the console does before writing the test.
- Look: tests that share their table with the code.
- Model: Bus `tokyobus/src/pad_wheel.cpp`; RHF `recomp/runtime/wpad.cpp` `wake`.

### 3.6 Files and saves

**Leaving while the game saves.** The change to a card or the rename of a save waits on a timer or a thread. Closing the window, Quit, a restore's restart, the game's own reset, or Home on a phone ended the program first. A save is several calls: ended between two of them, it is half made. And a menu left open for half a second made a save look done, as the quiet was measured by the host's clock.
- Rule: every way out finishes the save (up to a few seconds, the menu closed and no pause left on, so that the game can go on), then ends. Whether one is under way is told by the game's own clock. On a phone the save ends before the app parks. Where the console has a power button, press it.
- Look: list the ways out, and for each what is still queued: main loop, menu, restart, `OSReturnToMenu`, fatal stop, going into the background.
- Model: Billy `billyhatcher/src/card.cpp` `card_finish_now` and `leave` in `main.cpp`; AVF `flipper/src/menu.cpp` `restart_when_saved`; Punch `finish_saves`; Fit `press_power_button`.

**One close counted as two.** SDL sends "window closed" and then "quit" for the last window. The second was taken for the player's impatience and ended the three seconds of grace.
- Rule: flush the echo after the first.
- Look: "a second close ends at once" beside `SDL_EVENT_QUIT`.
- Model: Sports `host/src/display.cpp`, `SDL_FlushEvent`.

**Read-only files.** A save copied from a disc or a backup keeps the attribute: the copy can't be opened, the rename is refused, and every save fails or every start stops.
- Rule: make the staged copy writable, clear the attribute on the target, try again, put it back if it still fails, and say that saving failed.
- Look: `copy_file` of a save; the rename's early return on "access denied".
- Model: Sports `runtime/src/file.cpp` `rename_file`; Fit `fit/src/nand.cpp`.

**The last copy is deleted before the new one stands.** A staged history copy was read into memory, deleted, then written anew, and the disk was full.
- Rule: rename, publish, and remove the stage only after success. A file that is there but can't be read is left alone. For several files that belong together: write all, flush, rename to a name from which a crash can be completed, then swap.
- Look: `remove` before the write that replaces it. Test by stopping after every step and starting again.
- Model: GBTG `host/kernel_io.cpp` (`taken.bin`); Toad `runtime/save/include/nx/save/commit.hpp`.

**A save cut in its middle.** The game empties its save as it opens it, then writes. A full disk, a crash or a power cut in between left half a save where the good one was; the copy lay unused in the history.
- Rule: leave a note while a save is being changed, with a whole state of it and a checksum: the old one while the game writes, the new one once it is closed. It goes only after a sync that worked. If the close fails, or the next start finds the note and the save is a piece, put that state back and keep the piece. On a nearly full disk make the copy before the change, not beside it.
- The mend can do worse than the fault: a note left behind put an older save over a newer, shorter one. Every way a save becomes whole or goes (closed, put back, renamed, deleted, open twice, unreadable for a moment) ends the note too. Test each.
- Look: who puts something back without being asked?
- Model: Road `recomp/runtime/host/kernel_io.cpp` `SaveNotes`, `recover_cut_saves`; GBTG `recomp/runtime/platform/saves.cpp` `mend_noted`.

**The save fits, its copy doesn't.** In a long data folder on Windows the first save was written and every later one refused: the names in the history are 30 to 100 characters longer and passed 260. Eight repositories had it; in three more the history stayed empty. `longPathAware` helps only where the system has long paths switched on, and it comes with them off.
- Rule: from about 100 characters on, use the data folder in the `\\?\` form, everywhere the same. That form takes no `/`: join part by part. Take it off for texts and for Explorer.
- Look: the longest name the program makes itself; `+ "/` behind a folder. Test with a folder of 180 characters and save twice.
- Model: Road `recomp/runtime/path.hpp` `long_folder`; Punch `runtime/include/qilin/path.hpp`, with `in_folder`.

**A request that fails at every start, or works at every start.** A queued restore couldn't be carried out, stayed, and stopped each later start. Another was carried out, its request couldn't be deleted (a scanner held it), and each start put the old save over what had been played since.
- Rule: take a request once, by a rename *before* the save is touched, and recognise one that was cut short; set it aside as `.failed`, say so, start the game. Check the restored file once the whole start is done: a later step had copied the old one back.
- Look: files read at start-up that can end the start.
- Model: Punch `punchout/src/save_history.cpp` (`restore-save.failed.txt`), `mii_db.cpp` `restored_from_history`; RR7 `ridgeracer7/src/save_files.cpp` `apply_save_restores`.

**Keep enough history, and don't lose the copy being asked for.** Five newest copies of a save are minutes of play in a game that saves often. A full disk stopped new copies; pruning removed the one just chosen.
- Rule: beside the newest, one copy a day for a week; on a full disk drop the oldest; choosing and pruning share a lock; a restore is claimed before it is applied, so it can't run twice.
- Look: what decides which copy goes, and its order for names with a suffix.
- Model: Fit `fit/src/save_history.cpp`; MKDD `mkdd/src/save_history.cpp` `claim_restore`.

**Held files and flaky renames.** Antivirus, cloud clients and the program's own predecessor hold a file for a moment.
- Rule: retry for up to a second, at one layer only (a retry round a function that retries took 26 s), only for access, sharing and lock errors, and fail at once if a folder is in the way. A file test that fails on another drive isn't flaky.
- Look: nested retries; logs opened for writing by the restarted game.
- Model: Billy `runtime/src/file.cpp` `rename_file`; Barbie `rename_held`.

**The disk's work on the game's thread.** Reads stalled the game 60 to 160 ms, a save's close 110 to 183 ms, closing the menu 10 to 150 ms.
- Rule: a reader thread answers in the drive's order and time; saves and settings go to a writer whose newest version wins and which every way out waits for; failures still reach the game and the screen; one lock per file; one flush per save, not per block.
- Look: `fsync`, `fclose`, `rename` and `fread` on the guest's thread.
- Model: Sports `rp/src/dvd.cpp` `reader_thread`; Punch `punchout/src/nand.cpp`; Billy `host/include/qilin/host/file_worker.hpp` `FileWorker`.

**On the disk or only in a cache.** On a Mac, `fsync` hands data to the drive, no more.
- Rule: `F_FULLFSYNC` on Apple, then `fsync`. On one stream, seek between a read and a write.
- Look: `fsync(`; streams opened `"r+b"`.
- Model: Toad `runtime/include/qilin/rt/file.hpp`; Sports `rp/src/nand.cpp`.

**The settings file belongs to the player.** It was rewritten at every visit to the menu, a hand edit was lost, an unreadable file (held by a sync client) was taken for an empty one, and closing the window lost what the open menu had changed.
- Rule: don't write when nothing changed; keep a version edited meanwhile as `.edited`; tell missing from unreadable; follow links; read UTF-16; keep unknown keys; save on every way out.
- Look: what the load returns when `open` is refused.
- Model: Road `platform/settings.cpp` `save_settings`; APB `recomp/runtime/app/input.cpp` `save_settings_text`.

**A round-trip test with a hand-made list.** New settings weren't saved, and the test passed.
- Rule: walk every key of the *written* file and fail if one still has its default. Assert that the number of controls fits its mask. Try `,`, `#`, `=` as bound keys.
- Look: does the list in the settings test grow by itself?
- Model: Billy `billyhatcher/tests/settings_test.cpp`; Sports `rp/src/settings.cpp` `input_items`.

**Damaged or hostile disc images.** A size field out of a broken file led to gigabytes of memory or a hang.
- Rule: check every count against the disc's largest size before allocating; short fuzz tests with a fixed seed; a damaged spot during play is the console's drive error with a message.
- Look: `resize` and `reserve` with a number from the file.
- Model: AVF `disc/src/compressed_disc.cpp` `kMaxDisc`, `disc/tests/fuzz_test.cpp`.

**Paths.** `path::string()` throws on Windows for names outside the code page; PowerShell takes `[ ]` as wildcards; an output folder equal to the input under another spelling was emptied; "not a directory" also means missing.
- Rule: convert to UTF-8 yourself, use `-LiteralPath`, compare folders with `equivalent` before clearing one, and test in a folder with spaces, accents, Japanese letters and brackets.
- Look: `.string()` on paths; scripts without `-LiteralPath`.
- Model: RR7 `utf8_path`; Bus `recomp/src/main.cpp`; Toy `host/src/file_store.cpp`.

### 3.7 Menus and texts

**A label that isn't true.** Settings that work at once said "from the next start"; a slider was offered for a multiple that sets nothing.
- Rule: a label promises exactly what the code does. When a setting starts to work at once, change its text in the same commit. Something that can't work now is greyed out with its reason, not hidden.
- Look: every "from the next start", held against the place the value is read.
- Model: Barbie `recomp/runtime/ui/menu.cpp`; Party `party/src/menu.cpp`, which says why a chosen card isn't used.

**A button that sets more than it says.** "Balanced" also changed the frame rate and switched vsync back on, undoing "Least delay"; "Original", for comparing, took away the aid for colour-blind eyes.
- Rule: the line under a button names all it sets. It leaves alone what another button set, and an aid somebody needs.
- Model: Fit `fit/src/settings.cpp` `apply_preset`.

**Refused once, refused for the whole run.** A resolution that didn't fit was remembered as refused. Going back and choosing it again did nothing, and the smoothing stayed lowered at every size.
- Rule: asking for another value clears the refusal.
- Look: `refused` flags, and who sets them back.
- Model: Toy `dreamcast/src/renderer.cpp`; Billy `billyhatcher/src/renderer.cpp`.

**The key shown isn't the key bound.** Hints named the default key after the player had changed it, or a keyboard key to someone holding a pad.
- Rule: hints read the binding and the last device used; the hint about the menu appears at the first start only.
- Look: key names inside string literals.
- Model: APB `recomp/runtime/app/menu.cpp`; Road `recomp/runtime/ui/menu.cpp`.

**Translations left behind by new texts.** A new line stays English in every other language, and nobody notices.
- Rule: one table of phrases, and a test that finds each text of the menu in it. Placeholders must agree in every language.
- Look: a menu string that isn't in the table; a caption translated once and set again in English while the game runs; question marks where accents were.
- Model: AVF `flipper/src/menu_text.hpp`, `menu_phrases.inc`; GBTG `recomp/runtime/ui/menu_phrases.inc`.

**Error texts are for the person reading them.**
- Rule: say what happened, what it means for the save, and one thing to try. Show it in a window as well as the log, because a program started by a double click has no console. A software renderer in use is said in plain words: "slow, the graphics driver is missing".
- Look: fatal messages that hold only a code.
- Model: Road `recomp/runtime/host/crash.cpp` `show_stop_reason`.

### 3.8 Launcher, first build and updates

The launcher is one program in all 18. Change it in one place, copy it everywhere, raise its version: the highest version replaces older ones, so two different builds of one number must not exist.

**An update that compiles everything again.** The toolchain's files got new dates in packaging, and the build took every object for old: many minutes on every update.
- Rule: keep dates when packaging, and key kept objects by content, compiler and flags.
- Look: an update over an installed copy, counting compiled files.
- Model: GBTG `tools/player-kit/trim-toolchain.sh` (`cp -p`); AVF Android `ObjectCache`.

**Tidying up what isn't ours.** A clean-up by name pattern can take a player's file, or the folder the player chose.
- Rule: delete only names from a list the program wrote itself. Compare folders by identity, not by spelling. Never touch the disc image.
- Look: every recursive delete and wildcard in the kit.
- Model: Bus `recomp/src/main.cpp` `equivalent`.

**A header missing from the kit.** Development builds have the whole tree, so only a player's build fails.
- Rule: check that every header the generated code asks for is packed; compile and link a small stand-in with the packed toolchain, on a clean machine.
- Look: does CI ever use the *unpacked download*?
- Model: Fit `tools/player-kit/check-kit-includes.py`; RR7 `tools/player-kit/link_check.cpp`; APB `tools/player-kit/check-windows.ps1`.

**Small computers.** Compiling as many files as there are cores runs out of memory: the compiler is killed with exit 137, and the player reads "error".
- Rule: choose the number of jobs from free memory and measured peak use. A killed compile is tried again alone, and the message says "memory". Check for room before copying and before building.
- Look: a fixed `/MP` or `-j`.
- Model: GBTG `CMakeLists.txt` (memory and processors); Barbie Android `Compiles`.

**Long paths.** A game deep in a folder tree fails on Windows, although the launcher works.
- Rule: the game needs its own manifest with `longPathAware`; the launcher's doesn't count for it. Where Windows has long paths switched off, only the `\\?\` form helps (3.6).
- Look: the manifest in the *built* game.
- Model: Toad `tools/player-kit/game.manifest`.

**Native functions must be taken over in every way to build.** The list of functions the runtime replaces was passed in development and not in one kit, which then ran the console's own code.
- Rule: one file holds the list and every script reads it. Compare the lift's command lines across desktop, kit and Android.
- Look: options spelled out in more than one script.
- Model: Toad `recomp/emit.py` `dispatched`, with the kit's scripts.

### 3.9 Systems

**Windows: signing out ends the game in the middle of a save.** A program with a window never gets the console's shutdown events. It must answer `WM_QUERYENDSESSION` and `WM_ENDSESSION`, which SDL 3.4 doesn't pass on. This was found by reading the documentation, not by a report. The answer is a hidden top-level window on a thread of its own (a message-only window doesn't get the broadcast), made after the game's window, which asks for the ordinary quit and holds Windows a few seconds until the saves are down. Closing a console window is a different event with its own few seconds.
- Rule: every way the system can end us leads to the same finishing function, bounded in time.
- Look: `SetConsoleCtrlHandler` as the only handler.
- Model: Sports `rp/src/main.cpp` `on_console_event` for the console's events; Toy `host/src/quit_request.cpp` `watch_session_end`, `quit_done` for signing out.

**A crash cut the save it fell upon.** The crash's report ended the process while another thread was writing.
- Rule: count writes under way in an atomic; the crash waits for them with ONE deadline by the clock, takes no lock (the crashed thread may hold it) and doesn't wait for itself. Counting short sleeps is no deadline: Windows sleeps 15 ms for 1.
- Look: `_exit`, `abort` and the exception filter, and what they wait for.
- Model: Toy `host/src/writes_under_way.cpp`; Barbie and Road, the closer's and writer's `looks_idle`.

**Windows: a second program, a scanner or a sleeping screen.** Modern standby doesn't show as a gap between two clocks on every machine; above-normal priority helps sound on a busy computer but must be switchable; system libraries are loaded from the system folder by full path.
- Look: `LoadLibrary` with a bare name.
- Model: GBTG `recomp/runtime/platform/window.cpp` `GUID_SESSION_DISPLAY_STATUS`.

**Crash reports that don't arrive.** A second crashing thread ended the process in the middle of the first one's report; handlers aren't installed on fibers or on new threads; the C library's own handler came first; the log's thread held the last lines.
- Rule: the first thread claims the report, others wait. The report gives module and offset, writes only with what is safe in a handler, takes along the lines still queued, and finishes a save under way for two seconds at most, but never waits for itself.
- Look: `SA_RESETHAND`; a log written by a thread without a flush at the fatal stop. Cause a crash on a second thread and read the file.
- Model: Sports `runtime/src/report.cpp` `begin_report`; RR7 `runtime/src/report.cpp` `write_waiting_locked`; APB `recomp/runtime/app/crash.cpp` `report_crashes`.

**"It hung" without a line in the log.**
- Rule: a watch that says once when no picture came for ten seconds and what the main loop and the guest's threads are doing, and again when pictures return.
- Look: does the log of a frozen game end with something useful?
- Model: GBTG `watch_frames`.

**Linux.** A closed pipe ends the program with SIGPIPE; a terminal that closes sends SIGHUP; "not a directory" also means "missing"; two sound systems and two window systems exist; controllers need rules.
- Rule: ignore SIGPIPE, treat SIGHUP and SIGTERM as a quit, name the package that is missing.
- Look: run it from a terminal, close the terminal, and see whether the save is whole.
- Model: Toy `host/src/quit_request.cpp`; GBTG `platform/linux_pads.hpp`.

**macOS and iPad.** Threads get 512 KB of stack, pages are 16 KB, `fsync` isn't enough, the system's shell is Bash 3.2 (an apostrophe inside `$( … )` with a here-document breaks it), and library features depend on the oldest system aimed at: `std::atomic::wait` needs macOS 11.
- Rule: write the oldest supported system once and check it in the finished app, so that Finder refuses before a build does.
- Look: the README's version against `LSMinimumSystemVersion` and the compiler's target.
- Model: Billy `tools/player-kit/package-macos.sh`; Toad `runtime/include/qilin/rt/file.hpp`.

**Android: a call newer than the oldest phone allowed.** `Path.of` came with Android 14 while the apps allow 13; the compiler has the newest SDK and doesn't mind, and D8 doesn't replace it.
- Rule: the check that compiles the app also refuses calls newer than `minSdk`.
- Look: `Path.of`, `List.of` and friends against the SDK's `api-versions.xml`.
- Model: Toy `tools/player-kit/check-java.sh`.

**Android: a permission that is missed in silence.** Rumble needs `VIBRATE` in the manifest; 14 apps drove a motor they were not allowed to use.
- Model: AVF `AndroidManifest.xml`.

**Android ends what isn't in front.** A build of many minutes stopped when the player looked at something else; with the screen off the processor slept; a phone was refused for "no room" that the system would have freed; a cloud folder was read while still loading.
- Rule: build and import run in a foreground service with a wake lock and an answer to its time limit; ask for room with `getAllocatableBytes`; wait while the folder says it is loading.
- Look: long work on a plain thread of an activity.
- Model: AVF Android `WorkService`; APB Android `DeviceBuild`, `DocumentTree`.

**Android: two processes, one file.** App and game each keep preferences in memory, and the last writer wins with old values. The old game's process may still be alive at the next start, with all its globals.
- Rule: one writer per file; end the old game's process before starting anew and before restoring saves, after its own save is finished; say why the game ended when the player is back.
- Look: the same preferences name in two activities with different `android:process`.
- Model: Fit Android `GameActivity` `GAME_CONTROLS`; Toy Android `endGameProcess`; AVF Android `GameExit`.

**Android: another language or text size ends the game.** Changed while the game is in the background, they make a new activity, and SDL ends the process.
- Rule: name every kind of change in the game activity's `configChanges`, `fontScale`, `locale`, `layoutDirection`, `fontWeightAdjustment` and `grammaticalGender` too.
- Model: Party `AndroidManifest.xml`.

**Android: uninstalling loses the saves.**
- Rule: `hasFragileUserData` in the manifest, so that Android offers to keep them. Back up and restore in the app. A restore keeps what it replaces, and puts everything back if one file fails.
- Look: an import that writes over the present save.
- Model: Billy and MSR Android `SaveArchive`.

**Android: 16 KB pages and system bars.** A library aligned to 4 KB doesn't load on new phones; from Android 15 the app draws under the system's bars.
- Rule: check each library in the finished APK; keep the app's own screens clear of the bars.
- Look: the APK, not the build folder.
- Model: AVF `tools/player-kit/build-android-apk.sh`, which runs `check-android-libs.py`; APB Android `LauncherActivity`.

### 3.10 CI, tests and method

**A copy is not the end of a fix.** The one who carries a fix reads it with fresh eyes: Barbie found that GBTG's cure for read-only saves missed files opened to write in place; Party found that AVF's import didn't put back what it had replaced when it failed half way; Punch found that a page watch it shares with five others could fault without end.
- Rule: after carrying a fix, ask what the donor missed and take that back to the donor and to all who had copied it. A round of sharing ends only when that second pass is done.

**A shared file changed in one place.** One copy mended without its master and its record made every job red; a patch applied with fuzz put lines into the wrong function without a word.
- Rule: change the master, then carry it. Carry by exact text.

**Lifted code changed: prove it on the disc.** A change to the recompiler that passes its unit tests can still lose a jump table in a real game.
- Rule: translate the real disc with the old and the new version and explain every kind of difference: functions, jump tables, refused instructions, loops that now sleep.

**A sanitizer has its own `operator new`.** A test that asks for an impossible size to see it refused ends the process under ASan and TSan.
- Model: Toy `host/tests/crash_report_test.cpp`.

**An empty vector's `data()` is null.** `memcpy(p, v.data(), 0)` is undefined and stops a sanitizer run. A damaged disc image said "entries of 0 bytes" and got that far: refuse the size where it is read.
- Model: Party `recomp/src/compressed_disc.cpp`.

**A test that isn't run is green.** Unregistered tests, a filter that matches nothing, a graphics test that skips itself for want of a device, a comparison with no reference.
- Rule: `--no-tests=error`; `QILIN_REQUIRE_GRAPHICS` where CI has a device; print the number of tests and look at it. Plant a bug once to see the test fail.
- Look: test sources against the registered list.
- Model: Toy `.github/workflows/ci.yml`; AVF `.github/workflows/ci.yml`, which names the failed tests in the summary.

**"Flaky" is a finding.** Among the tests called flaky were a real rename fault, a race between a quick failure and its poll, temporary files of one name used by two tests at once, and sound tests that allow 100 ms on a machine that stalls for 200.
- Rule: find the cause before running it again. Process number in temporary names; virtual time instead of sleeping; limits that a loaded machine keeps, or a test of order instead of time.
- Look: `sleep_for` and fixed file names in tests.
- Model: AVF `host/tests/audio_transition_test.cpp`; RR7 `host/include/qilin/host/audio_pacer.hpp`, tested in virtual time.

**A test in the player's own folder.** The tests wrote their caches into the real data folder and crashed where a real save lay.
- Rule: every test gets a data folder of its own from the build file.
- Model: MKDD `CMakeLists.txt`.

**All tests pass, and the renderer isn't among them.** A plain configure left out everything that needs the launcher's option, the whole renderer too. Elsewhere a test for the European console was written and never registered.
- Rule: after a change, see that the changed file was compiled and that a test which touches it ran.
- Look: test programs without an `add_test`; options that are off in a plain configure.
- Model: MKDD `CMakeLists.txt`, `--pal-sram`.

**A job that always ends just in time.** A sanitizer job took 72 to 89 of its 90 minutes; on a slow runner it was stopped, and no test was at fault.
- Rule: keep a third free. Before raising the limit: two files at a time, compiled files kept between runs, line numbers alone for generated tests.
- Look: the longest job's time against its limit, also when it is green.
- Model: Billy `.github/workflows/ci.yml`, `linux-x64-asan-ubsan`.

**Compilers and sanitizers differ.** GCC 14 warns where Clang doesn't, and warnings are errors; MSVC folds a constant signalling NaN; the sanitizers' `operator new` ends the process at an impossible size instead of throwing.
- Rule: check with a second compiler before pushing. Sanitizer jobs for what needs no game. Skip only the one case the sanitizer can't do, and say why there.
- Look: which repository has no address or thread sanitizer job.
- Model: Toy `host/tests/crash_report_test.cpp`; RHF `.github/workflows/ci.yml`.

**Downloads fail.** One refused download cost a release a whole system, more than once.
- Rule: pin by hash, try again with pauses, but only for network errors: a compile error repeated three times hides nothing and costs an hour. A wrong hash may be a saved error page, so fetch again.
- Look: plain `FetchContent` URLs and Gradle calls without a second try.
- Model: Fit `cmake/fetch_file.cmake` `qilin_fetch_file`; RR7 `tools/player-kit/try-again.sh`.

**CI runs on GitHub's own machines, and their queue is the bottleneck.** Bundle pushes. Skip builds for text-only changes. Keep compiler caches. A concurrency group also drops runs that are waiting, so the commit you wanted tested may have none.
- Look: the runs of the exact commit, not the branch's last green mark.

**A workflow nobody starts goes stale.** The app's Java was compiled only for a release, and an error in it cost a version; a Mac workflow that was switched off left releases without Mac files.
- Rule: everything a release needs is built on ordinary pushes, or at least once on the main branch before the tag.
- Model: Barbie `.github/workflows/android-java.yml`; Billy `.github/workflows/player-kit.yml`, one release job that names what is missing.

**A release for some systems only.** Four quick versions carried files for one or two systems and were marked as the latest: a new player with another computer found nothing, and not a word where to look. Their tags lay outside the main branch, on commits that switch the other systems off.
- Rule: tag on main, for every system. If it must be one system only, don't mark it as the latest, and link the last complete release in its text.
- Look: the newest tag against the version in `CMakeLists.txt` and the changelog's sections.

**Make the rare thing certain.** A delay put into one thread turned a crash of one in 14,500 frames into one at once. A refused allocation, a held file and a lost device are switches in the same way.
- Look: can the test bring the fault about without luck?
- Model: RR7 `RR7_RSX_LATE`; AVF `AVF_TEST_DEVICE_LOST`.

**Compare like with like.** Two builds measured on two days differed more than the change did; memory running past its rating produced "bugs"; a script timed by the host's clock pressed the button in another scene.
- Rule: old and new in turn in one session, inputs timed by guest frames, a digest of the output so that "faster" is also "the same". When faults make no sense, suspect the machine.
- Model: RR7 `ridgeracer7/tests/rsx_bench.cpp`; Billy `billyhatcher/src/main.cpp` `bench-record`.

## 4 Checklists

### 4.1 A new project

Before the first line of runtime:

- [ ] Choose the nearest sister (section "Related code") and note the commit it was taken from. Copy functions with their tests.
- [ ] Rights: all rights reserved, the same wording as the sisters; third-party notices whole; `docs/provenance.md` started.
- [ ] The check against game data in the repository runs in CI from the first push.
- [ ] Identify the disc by hash and refuse others in plain words. No keys, no firmware.

Recompiler:

- [ ] Unknown instructions stop the lift by name. Differential tests against an independent reference, with the players' compiler and flags.
- [ ] `-ffp-contract=off` on the lifted target; rounding, NaN and estimate cases tested.
- [ ] The lists of functions, tables and poll loops can be printed and compared.
- [ ] Time and peak memory of the largest generated file are known.

Runtime:

- [ ] One clock with one offset for pause and sleep; nobody else reads the host's clock.
- [ ] Drive, saves and sound answer in the console's time and order.
- [ ] 8 MB stacks, a plan for a refused thread, a plan for short memory.
- [ ] One finishing function for every way out: close, Quit, restart, power-off, signals, sign-out, crash, going into the background.
- [ ] Stubs log their name once; unknown calls give the console's own error.

Graphics, sound, input:

- [ ] Vulkan 1.3 required, with a message that says what is missing.
- [ ] Every new command buffer sets its whole state; validation is clean, synchronisation included.
- [ ] Refused memory, a lost surface, a lost device and a refused swapchain each have an answer and a switch to pretend them.
- [ ] Fences and acquires have limits. Caches are sealed, bounded and swept.
- [ ] Sound: own queue, growing cushion, opening aside, removal event, crossfade.
- [ ] Input: short presses kept, the menu's shortcut hidden from the game, wheels mapped, Linux rights explained.

Player's side:

- [ ] Settings: atomic writes, hand edits kept, unreadable told from missing, a test that walks every written key.
- [ ] Saves: history, restore claimed once, read-only and held files, full disk, a save cut in its middle, a data folder of 180 characters.
- [ ] Log: version, system, card, driver, layers, settings that differ from the default; no personal data.
- [ ] The unpacked download is run in CI on Windows, Linux and Mac, and the APK's libraries are checked.
- [ ] A row in the table of this document, in all repositories.

### 4.2 A release

Before the tag:

- [ ] The main branch holds everything meant to go out, merged and pushed; no fix left on another branch.
- [ ] Every sister's fix that applies is in, or its absence has a written reason.
- [ ] The whole test set passed once on this commit, and CI is green on **this** commit. A tag publishes even if CI failed.
- [ ] The workflows of all systems are switched on and have run on the main branch lately, the app's Java and the Mac app included.
- [ ] Version higher than every tag there is, those outside main included, and equal in `CMakeLists.txt`, the changelog's heading and the tag; `check-tag.sh` runs in every release workflow.
- [ ] Changelog: *Unreleased* moved under the new version with its date, an empty *Unreleased* above, older sections equal to their tags, no two lines that contradict each other.
- [ ] Nothing in changelog, README or release text about what wasn't tried. Faults that never were in a release aren't listed as mended.
- [ ] README and in-game texts agree with the defaults and the oldest supported systems.
- [ ] If lifted code changed, the changelog says that this update compiles the whole game once.
- [ ] Settings, saves and caches of the last release load. The last release starts with files written by this one.
- [ ] Launcher: same bytes in all 18, version raised if it changed.
- [ ] No game data, keys, private paths or names in the tree; notices complete, in the downloads as well.

After the tag:

- [ ] Count the files: Windows zip, Linux x86-64 and ARM64, Mac dmg and zip, Android APK (it needs the signing secrets in the repository). The iPad kit is inside the Mac app.
- [ ] Missing file: run that workflow again on the tag. If the workflow stored in the tag is itself broken, make a new version; never move a tag.
- [ ] Unpack one download and start it from a folder with a space and an accent in its name.
- [ ] The launcher of the last release finds the update and compiles only what changed.
- [ ] With many repositories, release two or three at a time and count before the next: a full queue makes jobs give up.
- [ ] Tell the owner what wasn't tried: phones, wheels, cards and systems nobody had at hand. It doesn't go on the release page.
