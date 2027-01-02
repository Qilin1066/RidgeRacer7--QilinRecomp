cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/pinned_sources.cmake")
# macOS: what players run (the runtime) is built for macOS 10.15, the oldest
# macOS a Vulkan 1.3 MoltenVK runs on; so runtime code avoids std::format,
# which Apple's libc++ only has from 13.3. The developer tools (qilin, the
# tests) need 13.3 and are built for it.
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 10.15 CACHE STRING "oldest macOS the runtime runs on")
endif()
# iPadOS and iOS (-DCMAKE_SYSTEM_NAME=iOS, tools/player-kit/ios.cmake): iOS 16, the oldest the iOS kit is built for
# (docs/platforms.md, the iPad).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 16.0 CACHE STRING "oldest iOS the runtime runs on")
endif()
# The single source of the version number (see CHANGELOG.md for the scheme).
project(RidgeRacer7QilinRecomp VERSION 0.20.0 LANGUAGES C CXX)

# ---- Language: C++23 everywhere (recompiler, runtime, generated code) ----
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Minimum compilers for the C++23 language and library features we use:
# GCC 14, Clang 19, Xcode 16 (AppleClang 16), Visual Studio 2022 17.10
# (std::expected, std::print, std::ranges, std::string::contains).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
    message(FATAL_ERROR "GCC ${CMAKE_CXX_COMPILER_VERSION} is too old: C++23 <print> needs GCC 14 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
    # Clang 18 lacks the C++20 concepts level libstdc++ requires for std::expected.
    message(FATAL_ERROR "Clang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Clang 19 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "AppleClang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Xcode 16 or newer")
elseif(MSVC AND MSVC_VERSION LESS 1940)
    message(FATAL_ERROR "MSVC ${MSVC_VERSION} is too old: needs Visual Studio 2022 17.10 or newer")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "64-bit hosts only (see docs/roadmap-and-design-targets.md)")
endif()

option(QILIN_WERROR "Treat warnings in our own code as errors" OFF)
# iPadOS and iOS: the game's runtime only (the iOS kit), for a device or the Simulator, as Toy Commander's. QILIN_IOS is
# defined for every compile: the host layer's iOS side (host/src/ios.cpp), the game's folder from the app's Documents
# (ridgeracer7/src/main.cpp).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(QILIN_IOS ON)
    add_compile_definitions(QILIN_IOS=1)
else()
    set(QILIN_IOS OFF)
endif()

# The compiler's settings for speed and exactness: floating point bit-exact with the guest (no contraction), the
# processor presets (QILIN_CPU: pi4, pi5, ...), the lifted code's level, LTO and PGO of the game. docs/toolchain.md.
include(cmake/toolchain.cmake)

# ---- The players' downloads (tools/player-kit) ----
# The player kit: the game's runtime without the lifted code, as archives the launcher links the player's own lifted code
# with (the section near the end). Windows: cross-compiled with llvm-mingw; Linux: with the zig it bundles; macOS:
# universal (arm64 and x86_64), with Apple's clang.
option(QILIN_PLAYER_KIT "Build the player kit (tools/player-kit): the game's runtime as archives, for the downloads" OFF)
option(QILIN_REQUIRE_LAUNCHER_TESTS "Require the launcher's build test (CI): a native build, not a cross-compile" OFF)
if(QILIN_REQUIRE_LAUNCHER_TESTS AND CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "the launcher's build test needs a native build")
endif()
if(APPLE AND QILIN_PLAYER_KIT AND "x86_64" IN_LIST CMAKE_OSX_ARCHITECTURES)
    # A universal build is neither processor to cmake/toolchain.cmake: its x86-64 half gets the SSSE3 every Intel Mac has.
    add_compile_options("SHELL:-Xarch_x86_64 -mssse3")
endif()

# ---- Warnings for our own targets ----
add_library(qilin_warnings INTERFACE)
if(MSVC)
    target_compile_options(qilin_warnings INTERFACE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    if(QILIN_REAL_MSVC)
        target_compile_options(qilin_warnings INTERFACE /Zc:preprocessor)  # (clang-cl's preprocessor is standard already)
    endif()
    # fopen/strerror etc. are standard C++; MSVC's "use the _s variants" advice is not.
    target_compile_definitions(qilin_warnings INTERFACE _CRT_SECURE_NO_WARNINGS)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(qilin_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE -Werror)
    endif()
endif()
if(MINGW)
    # Windows 10's API: MinGW's headers default to an older Windows, MSVC's SDK to the newest.
    target_compile_definitions(qilin_warnings INTERFACE _WIN32_WINNT=0x0A00 WINVER=0x0A00)
endif()

# Developer tools on macOS: macOS 13.3 or later (std::format).
function(qilin_tool target)
    if(APPLE)
        target_compile_options(${target} PRIVATE -mmacosx-version-min=13.3)
        target_link_options(${target} PRIVATE -mmacosx-version-min=13.3)
    endif()
endfunction()

# ---- UTF-8 paths and command lines (runtime/include/qilin/path.hpp, command_line.hpp) ----
add_library(qilin_paths INTERFACE)
target_include_directories(qilin_paths INTERFACE runtime/include)
if(WIN32)
    target_link_libraries(qilin_paths INTERFACE shell32)  # CommandLineToArgvW: the UTF-16 command line
endif()

# ---- The game's files: runtime code too (no std::format) ----
# The program (ELF), the disc's encrypted copy of it (SELF, its plain header
# only), PARAM.SFO, and finding them in the player's copy.
add_library(qilin_game STATIC
    recomp/src/elf.cpp
    recomp/src/import_names.cpp
    recomp/src/media.cpp
    recomp/src/self.cpp
    recomp/src/sfo.cpp
    recomp/src/sha256.cpp
    recomp/src/spu_image.cpp
    recomp/src/syscall_names.cpp
    recomp/src/title.cpp
)
target_include_directories(qilin_game PUBLIC recomp/src)
target_link_libraries(qilin_game PUBLIC qilin_paths PRIVATE qilin_warnings)

# ---- The recompiler's own parts: tools only (std::format is fine) ----
add_library(qilin_recomp STATIC
    recomp/src/archive.cpp
    recomp/src/cfg.cpp
    recomp/src/content.cpp
    recomp/src/disc_image.cpp
    recomp/src/identify.cpp
    recomp/src/lift.cpp
    recomp/src/lift_files.cpp
    recomp/src/ppu.cpp
    recomp/src/shaders.cpp
    recomp/src/spu.cpp
    recomp/src/spu_cfg.cpp
    recomp/src/spu_lift.cpp
    recomp/src/rsx_program.cpp
    recomp/src/rsx_spirv.cpp
    recomp/src/spirv.cpp
)
target_include_directories(qilin_recomp PUBLIC recomp/src)
target_link_libraries(qilin_recomp PUBLIC qilin_game PRIVATE qilin_warnings)
qilin_tool(qilin_recomp)

# ---- The runtime: what lifted code compiles against (no std::format) ----
add_library(qilin_rt STATIC
    runtime/src/memory.cpp
    runtime/src/report.cpp
    runtime/src/thread_name.cpp
    runtime/src/unwind.cpp
)
target_include_directories(qilin_rt PUBLIC runtime/include)
# Floating point (fp.hpp, vmx.hpp): relaxed for play by default, by the owner's decision of 2026-11-28; ON builds the
# runtime and the game in the exact, bit-for-bit mode the differential test uses.
option(QILIN_FP_EXACT "Build the game's PPU floating point in the exact mode (default: relaxed, for play)" OFF)
if(QILIN_FP_EXACT)
    target_compile_definitions(qilin_rt PUBLIC QILIN_FP_EXACT=1)
endif()
target_link_libraries(qilin_rt PRIVATE qilin_warnings)

# ---- The qilin tool ----
add_executable(qilin recomp/src/main.cpp)
target_link_libraries(qilin PRIVATE qilin_game qilin_recomp qilin_warnings Threads::Threads)
qilin_tool(qilin)
target_compile_definitions(qilin PRIVATE QILIN_VERSION="${PROJECT_VERSION}")

enable_testing()
    add_executable(qilin_cache_file_test host/tests/cache_file_test.cpp host/src/cache_file.cpp)
    target_include_directories(qilin_cache_file_test PRIVATE host/include)
    target_link_libraries(qilin_cache_file_test PRIVATE qilin_warnings)
    add_test(NAME qilin_cache_file_test COMMAND qilin_cache_file_test)

# A steering wheel's layout, the sound's cushion and the controller's way into the menu: no window, no device.
foreach(name wheel audio_cushion audio_shape menu_shortcut)
    add_executable(qilin_${name}_test host/tests/${name}_test.cpp)
    target_include_directories(qilin_${name}_test PRIVATE host/include)
    target_link_libraries(qilin_${name}_test PRIVATE qilin_warnings)
    add_test(NAME qilin_${name}_test COMMAND qilin_${name}_test)
endforeach()

find_package(Threads REQUIRED)
# How the runtime stops, and the memory and threads it asks for again.
add_executable(ridgeracer7_report_test ridgeracer7/tests/report_test.cpp)
target_link_libraries(ridgeracer7_report_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_report_test COMMAND ridgeracer7_report_test)
set_tests_properties(ridgeracer7_report_test PROPERTIES TIMEOUT 60)
add_test(NAME ridgeracer7_report_pipes COMMAND ridgeracer7_report_test pipes)
set_tests_properties(ridgeracer7_report_pipes PROPERTIES TIMEOUT 150)
# (report.cpp is in it: its own insides are what is broken there.)
add_executable(ridgeracer7_report_stop_test ridgeracer7/tests/report_stop_test.cpp)
target_include_directories(ridgeracer7_report_stop_test PRIVATE runtime/include)
target_link_libraries(ridgeracer7_report_stop_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_report_stop_test COMMAND ridgeracer7_report_stop_test)
set_tests_properties(ridgeracer7_report_stop_test PROPERTIES TIMEOUT 180)
add_test(NAME ridgeracer7_report_fatal COMMAND ridgeracer7_report_test fatal)
add_test(NAME ridgeracer7_report_times COMMAND ridgeracer7_report_test times)
set_tests_properties(ridgeracer7_report_times PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION
    "^The test QilinRecomp 1[^\n]*\n\\[ +0\\.[0-9][0-9][0-9]\\] a line\r?\n  under it\r?\nstopped: as it is\r?\nthe process ended with code 0\r?\nnamed: the test")
set_tests_properties(ridgeracer7_report_fatal PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION "stopped: the reason 7\r?\n  what is known")
# The limit over the program's end: a last step that hangs, and a file still being written.
add_executable(ridgeracer7_exit_limit_test ridgeracer7/tests/exit_limit_test.cpp ridgeracer7/src/exit_limit.cpp host/src/writes_under_way.cpp)
target_include_directories(ridgeracer7_exit_limit_test PRIVATE ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_exit_limit_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_exit_hang COMMAND ridgeracer7_exit_limit_test hang)
add_test(NAME ridgeracer7_exit_files COMMAND ridgeracer7_exit_limit_test files)
add_test(NAME ridgeracer7_exit_stop COMMAND ridgeracer7_exit_limit_test stop)
set_tests_properties(ridgeracer7_exit_hang ridgeracer7_exit_files ridgeracer7_exit_stop PROPERTIES TIMEOUT 30)
set_tests_properties(ridgeracer7_exit_stop PROPERTIES PASS_REGULAR_EXPRESSION "the stop was told whole" FAIL_REGULAR_EXPRESSION "the end took longer")
set_tests_properties(ridgeracer7_exit_hang PROPERTIES PASS_REGULAR_EXPRESSION "the end took longer than 1 s[^\n]*\n[^\n]*the process ended with code 0")
set_tests_properties(ridgeracer7_exit_files PROPERTIES PASS_REGULAR_EXPRESSION "the save is whole[^\n]*\n[^\n]*the end took longer than 1 s")
add_executable(ridgeracer7_watch_test ridgeracer7/tests/watch_test.cpp ridgeracer7/src/computer.cpp)
target_include_directories(ridgeracer7_watch_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_watch_test PRIVATE qilin_game qilin_warnings)
add_test(NAME ridgeracer7_watch_test COMMAND ridgeracer7_watch_test)
# The guest's clock: time the computer slept left out of it.
add_executable(ridgeracer7_guest_clock_test ridgeracer7/tests/guest_clock_test.cpp)
target_include_directories(ridgeracer7_guest_clock_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_guest_clock_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_guest_clock_test COMMAND ridgeracer7_guest_clock_test)
add_executable(ridgeracer7_trace_test ridgeracer7/tests/trace_test.cpp ridgeracer7/src/trace.cpp host/src/cache_file.cpp)
target_include_directories(ridgeracer7_trace_test PRIVATE recomp/src ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_trace_test PRIVATE qilin_rt qilin_game qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_trace_concurrent COMMAND ridgeracer7_trace_test)
set_tests_properties(ridgeracer7_trace_concurrent PROPERTIES ENVIRONMENT "RR7_TRACE=4294967297-4294967298;RR7_TRACE_EVENTS=1024" TIMEOUT 60)
add_test(NAME ridgeracer7_trace_bad_range COMMAND ridgeracer7_trace_test invalid)
set_tests_properties(ridgeracer7_trace_bad_range PROPERTIES ENVIRONMENT "RR7_TRACE=1-2omitted" WILL_FAIL TRUE TIMEOUT 60)
add_test(NAME ridgeracer7_trace_bad_capacity COMMAND ridgeracer7_trace_test invalid)
set_tests_properties(ridgeracer7_trace_bad_capacity PROPERTIES ENVIRONMENT "RR7_TRACE=1-2;RR7_TRACE_EVENTS=-1" WILL_FAIL TRUE TIMEOUT 60)
add_test(NAME ridgeracer7_trace_empty_capacity COMMAND ridgeracer7_trace_test invalid)
set_tests_properties(ridgeracer7_trace_empty_capacity PROPERTIES ENVIRONMENT "RR7_TRACE=1-2;RR7_TRACE_EVENTS=0" WILL_FAIL TRUE TIMEOUT 60)
add_executable(ridgeracer7_gamedata_test ridgeracer7/tests/gamedata_test.cpp ridgeracer7/src/gamedata.cpp host/src/cache_file.cpp)
target_include_directories(ridgeracer7_gamedata_test PRIVATE runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_gamedata_test PRIVATE qilin_game qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_gamedata_test COMMAND ridgeracer7_gamedata_test)
set_tests_properties(ridgeracer7_gamedata_test PROPERTIES TIMEOUT 60)
add_executable(ridgeracer7_sysutil_test ridgeracer7/tests/sysutil_test.cpp
    ridgeracer7/src/sysutil.cpp ridgeracer7/src/net.cpp ridgeracer7/src/np.cpp runtime/src/report.cpp)
target_include_directories(ridgeracer7_sysutil_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_sysutil_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_sysutil_test COMMAND ridgeracer7_sysutil_test)
add_executable(ridgeracer7_pad_import_test ridgeracer7/tests/pad_import_test.cpp ridgeracer7/src/pad.cpp)
target_include_directories(ridgeracer7_pad_import_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_pad_import_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_pad_import_test COMMAND ridgeracer7_pad_import_test)
# When a second controller is player two's (two_players_test.cpp).
add_executable(ridgeracer7_two_players_test ridgeracer7/tests/two_players_test.cpp ridgeracer7/src/two_players.cpp)
target_include_directories(ridgeracer7_two_players_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_two_players_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_two_players_test COMMAND ridgeracer7_two_players_test)
add_executable(ridgeracer7_memory_import_test ridgeracer7/tests/memory_import_test.cpp
    ridgeracer7/src/memory.cpp ridgeracer7/src/mempool.cpp ridgeracer7/src/kernel_sched.cpp runtime/src/thread_name.cpp ridgeracer7/src/computer.cpp
    runtime/src/memory.cpp runtime/src/report.cpp)
target_include_directories(ridgeracer7_memory_import_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_memory_import_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_memory_import_test COMMAND ridgeracer7_memory_import_test)
set_tests_properties(ridgeracer7_memory_import_test PROPERTIES TIMEOUT 60)
# The heap index against the walk it shortens, on a synthetic heap (heap_index_test.cpp).
add_executable(ridgeracer7_heap_index_test ridgeracer7/tests/heap_index_test.cpp ridgeracer7/src/heap_index.cpp runtime/src/report.cpp)
target_include_directories(ridgeracer7_heap_index_test PRIVATE runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_heap_index_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_heap_index_test COMMAND ridgeracer7_heap_index_test)
set_tests_properties(ridgeracer7_heap_index_test PROPERTIES TIMEOUT 60)
# The game's table of textures by id under two threads (resource_table_test.cpp).
add_executable(ridgeracer7_resource_table_test ridgeracer7/tests/resource_table_test.cpp ridgeracer7/src/resource_table.cpp)
target_include_directories(ridgeracer7_resource_table_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_resource_table_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_resource_table_test COMMAND ridgeracer7_resource_table_test)
set_tests_properties(ridgeracer7_resource_table_test PROPERTIES TIMEOUT 30)
# Its lists of textures, likewise (texture_lists_test.cpp).
add_executable(ridgeracer7_texture_lists_test ridgeracer7/tests/texture_lists_test.cpp ridgeracer7/src/texture_lists.cpp)
target_include_directories(ridgeracer7_texture_lists_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_texture_lists_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_texture_lists_test COMMAND ridgeracer7_texture_lists_test)
set_tests_properties(ridgeracer7_texture_lists_test PROPERTIES TIMEOUT 30)
# The free voices of its sound library, likewise (sound_voices_test.cpp).
add_executable(ridgeracer7_sound_voices_test ridgeracer7/tests/sound_voices_test.cpp ridgeracer7/src/sound_voices.cpp)
target_include_directories(ridgeracer7_sound_voices_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_sound_voices_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_sound_voices_test COMMAND ridgeracer7_sound_voices_test)
set_tests_properties(ridgeracer7_sound_voices_test PROPERTIES TIMEOUT 30)
# Its countdown of half-rate frames after a late one (late_frame_test.cpp).
add_executable(ridgeracer7_late_frame_test ridgeracer7/tests/late_frame_test.cpp)
target_include_directories(ridgeracer7_late_frame_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_late_frame_test PRIVATE qilin_warnings)
add_test(NAME ridgeracer7_late_frame_test COMMAND ridgeracer7_late_frame_test)
set_tests_properties(ridgeracer7_late_frame_test PROPERTIES TIMEOUT 30)
# Days of play on a clock of the test's own (long_play_test.cpp).
add_executable(ridgeracer7_long_play_test ridgeracer7/tests/long_play_test.cpp)
target_include_directories(ridgeracer7_long_play_test PRIVATE ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_long_play_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_long_play_test COMMAND ridgeracer7_long_play_test)
set_tests_properties(ridgeracer7_long_play_test PROPERTIES TIMEOUT 60)
# Its cars in the menus, the next put in before the last is destroyed (car_scene_test.cpp).
add_executable(ridgeracer7_car_scene_test ridgeracer7/tests/car_scene_test.cpp ridgeracer7/src/car_scene.cpp)
target_include_directories(ridgeracer7_car_scene_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_car_scene_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_car_scene_test COMMAND ridgeracer7_car_scene_test)
set_tests_properties(ridgeracer7_car_scene_test PROPERTIES TIMEOUT 30)
# The next car held back on a disc whose program isn't known (load_hold.hpp).
add_executable(ridgeracer7_load_hold_test ridgeracer7/tests/load_hold_test.cpp)
target_include_directories(ridgeracer7_load_hold_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_load_hold_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_load_hold_test COMMAND ridgeracer7_load_hold_test)
set_tests_properties(ridgeracer7_load_hold_test PROPERTIES TIMEOUT 30)
# The disturber of the game's timing, for test runs (disturb.hpp): off, though asked for, outside a timed run.
add_executable(ridgeracer7_disturb_test ridgeracer7/tests/disturb_test.cpp)
target_include_directories(ridgeracer7_disturb_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_disturb_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_disturb_test COMMAND ridgeracer7_disturb_test)
add_test(NAME ridgeracer7_disturb_on_test COMMAND ridgeracer7_disturb_test on)
set_tests_properties(ridgeracer7_disturb_test PROPERTIES ENVIRONMENT "RR7_DISTURB=7;RR7_DISK_SPEED=100" TIMEOUT 30)
set_tests_properties(ridgeracer7_disturb_on_test PROPERTIES ENVIRONMENT "RR7_SECONDS=1;RR7_DISTURB=7:read;RR7_DISK_SPEED=100" TIMEOUT 30)
# Which faults on a protected page are made again (fault_retry_test.cpp).
add_executable(ridgeracer7_fault_retry_test ridgeracer7/tests/fault_retry_test.cpp)
target_include_directories(ridgeracer7_fault_retry_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_fault_retry_test PRIVATE qilin_warnings)
add_test(NAME ridgeracer7_fault_retry_test COMMAND ridgeracer7_fault_retry_test)
set_tests_properties(ridgeracer7_fault_retry_test PROPERTIES TIMEOUT 30)
add_executable(ridgeracer7_timer_test ridgeracer7/tests/timer_test.cpp ridgeracer7/src/timers.cpp
    ridgeracer7/src/events.cpp ridgeracer7/src/kernel_sched.cpp runtime/src/report.cpp runtime/src/thread_name.cpp)
target_include_directories(ridgeracer7_timer_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_timer_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_timer_test COMMAND ridgeracer7_timer_test)
set_tests_properties(ridgeracer7_timer_test PROPERTIES TIMEOUT 60)

add_executable(ridgeracer7_usbd_test ridgeracer7/tests/usbd_test.cpp ridgeracer7/src/usbd.cpp ridgeracer7/src/guest_thread.cpp)
target_include_directories(ridgeracer7_usbd_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_usbd_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_usbd_test COMMAND ridgeracer7_usbd_test)
set_tests_properties(ridgeracer7_usbd_test PROPERTIES TIMEOUT 60)
add_executable(ridgeracer7_logitech_force_test ridgeracer7/tests/logitech_force_test.cpp)
target_include_directories(ridgeracer7_logitech_force_test PRIVATE ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_logitech_force_test PRIVATE qilin_warnings)
add_test(NAME ridgeracer7_logitech_force_test COMMAND ridgeracer7_logitech_force_test)
add_executable(ridgeracer7_rtc_test ridgeracer7/tests/rtc_test.cpp ridgeracer7/src/rtc.cpp)
target_include_directories(ridgeracer7_rtc_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_rtc_test PRIVATE qilin_warnings)
add_test(NAME ridgeracer7_rtc_test COMMAND ridgeracer7_rtc_test)
# What the game asks only on its rarest ways (seldom.cpp), no game.
add_executable(ridgeracer7_seldom_test ridgeracer7/tests/seldom_test.cpp ridgeracer7/src/seldom.cpp runtime/src/report.cpp)
target_include_directories(ridgeracer7_seldom_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_seldom_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_seldom_test COMMAND ridgeracer7_seldom_test)
# A test run's commands (RR7_DRIVER), no game.
add_executable(ridgeracer7_test_driver_test ridgeracer7/tests/test_driver_test.cpp)
target_include_directories(ridgeracer7_test_driver_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_test_driver_test PRIVATE qilin_warnings)
add_test(NAME ridgeracer7_test_driver_test COMMAND ridgeracer7_test_driver_test)
# The downloads' launcher (tools/player-kit/launcher, the same files in every QilinRecomp project, copied unchanged from
# Toy Commander's: ADOPTING.md there): its core and tests here, its program in the host section below (where SDL3, Dear
# ImGui and volk are known). Its build test runs the real build with stand-in children, and qilin's identify.
set(QILIN_LAUNCHER_QILIN qilin)
include(tools/player-kit/launcher/launcher.cmake)
add_executable(ridgeracer7_runtime_io_test ridgeracer7/tests/runtime_io_test.cpp
    ridgeracer7/src/fs.cpp ridgeracer7/src/np.cpp ridgeracer7/src/threads.cpp ridgeracer7/src/guest_thread.cpp ridgeracer7/src/kernel_sched.cpp runtime/src/thread_name.cpp ridgeracer7/src/tty.cpp host/src/cache_file.cpp)
target_include_directories(ridgeracer7_runtime_io_test PRIVATE recomp/src runtime/include host/include ridgeracer7/src)
target_link_libraries(ridgeracer7_runtime_io_test PRIVATE qilin_game qilin_warnings Threads::Threads)  # (qilin_game: title.hpp's content helpers, for fs.cpp)
foreach(case open read-close read-other files content disc disc-unreadable disc-retries read-ahead threads stack tty)
    add_test(NAME ridgeracer7_runtime_io_${case} COMMAND ridgeracer7_runtime_io_test ${case})
    set_tests_properties(ridgeracer7_runtime_io_${case} PROPERTIES TIMEOUT 60)
endforeach()
# SPU threads and SPURS tasks (spu.cpp) with made-up programs, no game.
add_executable(ridgeracer7_spu_test ridgeracer7/tests/spu_test.cpp ridgeracer7/src/spu.cpp ridgeracer7/src/guest_thread.cpp
    ridgeracer7/src/host_profile.cpp runtime/src/thread_name.cpp)
if(WIN32)
    target_link_libraries(ridgeracer7_spu_test PRIVATE dbghelp)
endif()
target_include_directories(ridgeracer7_spu_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_spu_test PRIVATE qilin_game qilin_host qilin_warnings Threads::Threads)  # (qilin_host: the sound core's thread priority)
foreach(case tasks group refused no-threads)
    add_test(NAME ridgeracer7_spu_${case} COMMAND ridgeracer7_spu_test ${case})
    set_tests_properties(ridgeracer7_spu_${case} PROPERTIES TIMEOUT 60)
endforeach()
set_tests_properties(ridgeracer7_spu_no-threads PROPERTIES TIMEOUT 90 PASS_REGULAR_EXPRESSION "the host won't start a thread[^\n]*1 SPU tasks wait")
add_executable(ridgeracer7_spurs_test ridgeracer7/tests/spurs_test.cpp ridgeracer7/src/spurs.cpp)
target_include_directories(ridgeracer7_spurs_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_spurs_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_spurs_capacity COMMAND ridgeracer7_spurs_test)
add_test(NAME ridgeracer7_spurs_marks COMMAND ridgeracer7_spurs_test marks)
set_tests_properties(ridgeracer7_spurs_capacity ridgeracer7_spurs_marks PROPERTIES TIMEOUT 60)
# The scheduler and the synchronisation objects' waking orders, with guest memory stood in.
add_executable(ridgeracer7_sched_test ridgeracer7/tests/sched_test.cpp
    ridgeracer7/src/kernel_sched.cpp runtime/src/thread_name.cpp ridgeracer7/src/sync.cpp ridgeracer7/src/sync_calls.cpp ridgeracer7/src/events.cpp ridgeracer7/src/video.cpp)
target_include_directories(ridgeracer7_sched_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_sched_test PRIVATE qilin_warnings Threads::Threads)
foreach(case fast priority two-tokens switch-point yield blocking sleep lend lend-wakes lend-hurry waking behind timer-floor free mutex-fifo mutex-priority semaphore-fifo
        semaphore-priority lwmutex-fifo lwmutex-priority cond-priority cond-timeout sync-edges events-fifo events-priority events-cancel events-attributes stress hold stuck poll-loops raised wait-spans video)
    add_test(NAME ridgeracer7_sched_${case} COMMAND ridgeracer7_sched_test ${case})
    set_tests_properties(ridgeracer7_sched_${case} PROPERTIES TIMEOUT 60)
endforeach()
set_tests_properties(ridgeracer7_sched_stuck PROPERTIES PASS_REGULAR_EXPRESSION "where the others are\r?\nunexpected fatal: a thread was let go")
# The sound mixer's pacing against a fake sound card and a fake game, and its ports' blocks: no window, card or game.
add_executable(ridgeracer7_audio_test ridgeracer7/tests/audio_test.cpp)
target_include_directories(ridgeracer7_audio_test PRIVATE host/include ridgeracer7/src)
target_link_libraries(ridgeracer7_audio_test PRIVATE qilin_warnings)
foreach(case blocks restart jittery old coarse drift big-request stall)
    add_test(NAME ridgeracer7_audio_${case} COMMAND ridgeracer7_audio_test ${case})
    set_tests_properties(ridgeracer7_audio_${case} PROPERTIES TIMEOUT 60)
endforeach()
# The renderer's pure parts (textures' channel orders, surfaces' pixels, vertex attributes, primitives, SET_BEGIN_END's ranges, rasterisation): no
# GPU, no game.
add_executable(ridgeracer7_render_test ridgeracer7/tests/render_test.cpp ridgeracer7/src/textures.cpp ridgeracer7/src/render_formats.cpp
    ridgeracer7/src/render_state.cpp)
target_include_directories(ridgeracer7_render_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_render_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_render_test COMMAND ridgeracer7_render_test)
add_executable(ridgeracer7_texture_safety_test ridgeracer7/tests/texture_safety_test.cpp ridgeracer7/src/textures.cpp)
target_include_directories(ridgeracer7_texture_safety_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_texture_safety_test PRIVATE qilin_warnings)
add_test(NAME ridgeracer7_texture_safety_test COMMAND ridgeracer7_texture_safety_test)
add_executable(ridgeracer7_texture_queue_test ridgeracer7/tests/texture_queue_test.cpp ridgeracer7/src/texture_packs.cpp)
target_include_directories(ridgeracer7_texture_queue_test PRIVATE ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_texture_queue_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_texture_queue_test COMMAND ridgeracer7_texture_queue_test "${CMAKE_CURRENT_BINARY_DIR}/packs-queue-ridge-$<CONFIG>")
set_tests_properties(ridgeracer7_texture_queue_test PROPERTIES TIMEOUT 60)

# The translated programs' other forms for draw state (rsx_spirv.hpp's Variant), on synthetic programs.
add_executable(ridgeracer7_shader_forms_test ridgeracer7/tests/shader_forms_test.cpp)
target_link_libraries(ridgeracer7_shader_forms_test PRIVATE qilin_recomp qilin_warnings)
target_include_directories(ridgeracer7_shader_forms_test PRIVATE ridgeracer7/src)
qilin_tool(ridgeracer7_shader_forms_test)
add_test(NAME ridgeracer7_shader_forms_test COMMAND ridgeracer7_shader_forms_test)
add_executable(qilin_tests recomp/tests/tests.cpp)
target_link_libraries(qilin_tests PRIVATE qilin_game qilin_recomp qilin_warnings)
qilin_tool(qilin_tests)
add_test(NAME qilin_tests COMMAND qilin_tests)
# The host's copy standing in for the guest's memcpy, through a read-only and an unreadable page (the renderer's
# guards): it faults as the lifted body would, is let through and finishes (recomp/tests/native_copy_fault_test.cpp).
add_executable(qilin_native_copy_fault_test recomp/tests/native_copy_fault_test.cpp)
target_link_libraries(qilin_native_copy_fault_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME qilin_native_copy_fault_test COMMAND qilin_native_copy_fault_test)
set_tests_properties(qilin_native_copy_fault_test PROPERTIES SKIP_RETURN_CODE 77)
# The archive's unpacker as host code (runtime/include/qilin/rt/native_unpack.hpp) against a plain byte-at-a-time decoder.
add_executable(qilin_native_unpack_test recomp/tests/native_unpack_test.cpp)
target_link_libraries(qilin_native_unpack_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME qilin_native_unpack_test COMMAND qilin_native_unpack_test)
# The files lifted code is laid out in, and the lift's threads (recomp/src/lift_files.hpp, parallel.hpp).
add_executable(qilin_lift_files_test recomp/tests/lift_files_test.cpp)
target_link_libraries(qilin_lift_files_test PRIVATE qilin_recomp qilin_warnings Threads::Threads)
qilin_tool(qilin_lift_files_test)
add_test(NAME qilin_lift_files_test COMMAND qilin_lift_files_test)
# How lifted functions are called (cpu.hpp's QILIN_GUEST_FN), with the options the lifted code has.
add_executable(qilin_guest_abi_test recomp/tests/guest_abi_test.cpp)
target_link_libraries(qilin_guest_abi_test PRIVATE qilin_rt qilin_warnings)
if(NOT MSVC)
    target_compile_options(qilin_guest_abi_test PRIVATE ${QILIN_LIFTED_OPTIONS})
endif()
add_test(NAME qilin_guest_abi_test COMMAND qilin_guest_abi_test)
# qilin identify, the players' launcher's check of their game folder (recomp/src/identify.hpp), on synthetic folders.
add_executable(qilin_identify_test recomp/tests/identify_test.cpp)
target_include_directories(qilin_identify_test PRIVATE recomp/tests)
target_link_libraries(qilin_identify_test PRIVATE qilin_game qilin_recomp qilin_warnings)
qilin_tool(qilin_identify_test)
add_test(NAME qilin_identify_test COMMAND qilin_identify_test)
# qilin extract, a PS3 disc image to a game folder (recomp/src/disc_image.hpp), on synthetic images.
add_executable(qilin_disc_image_test recomp/tests/disc_image_test.cpp)
target_include_directories(qilin_disc_image_test PRIVATE recomp/tests)
target_link_libraries(qilin_disc_image_test PRIVATE qilin_game qilin_recomp qilin_warnings)
qilin_tool(qilin_disc_image_test)
add_test(NAME qilin_disc_image_test COMMAND qilin_disc_image_test)
# The real qilin on a game folder named in Japanese and accents (no ANSI code page holds both).
add_test(NAME qilin_command_line_test COMMAND qilin_identify_test --qilin $<TARGET_FILE:qilin>)
# qilin's exit codes: a usage error is 2, a missing file 1, the version 0. Each test below checks the exit status as
# well as the output (tools/tests/expect_output.cmake): PASS_REGULAR_EXPRESSION alone ignores the exit code, so a
# command that printed the right words and then failed, or failed with the wrong code, passed.
function(qilin_cli_test name status expect)
    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} "-DEXPECT=${expect}" "-DSTATUS=${status}"
             -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/expect_output.cmake -- $<TARGET_FILE:qilin> ${ARGN})
endfunction()
qilin_cli_test(qilin_version 0 "qilin [0-9]" --version)
qilin_cli_test(qilin_missing_file 1 "no-such-folder" info no-such-folder)
qilin_cli_test(qilin_usage 2 "qilin identify" )
# Asked for, the usage is no error; an option the command doesn't take, or one missing its value, is said as such
# (a usage error); and identify --json answers the launcher in JSON even when it is run wrongly.
qilin_cli_test(qilin_help 0 "qilin identify" --help)
qilin_cli_test(qilin_option_not_taken 2 "doesn't take it" imports no-such-folder --json x.json)
qilin_cli_test(qilin_option_without_value 2 "--json needs a value" info no-such-folder --json)
qilin_cli_test(qilin_dlc_option_without_value 2 "--to needs a folder after it" dlc no-such-folder --to)
qilin_cli_test(qilin_extract_without_out 2 "needs --out" extract no-such-image.iso)
qilin_cli_test(qilin_extract_missing 1 "isn't a file" extract no-such-image.iso --out no-such-folder)
qilin_cli_test(qilin_identify_bad_argument 2 "ok.: false.*run wrongly: unknown argument --nonsense" identify no-such-folder --json --nonsense)

# The pinned sources' downloads (cmake/pinned_sources.cmake), with files of this computer: tried again, checked, stopped.
add_test(NAME qilin_pinned_sources_test COMMAND ${CMAKE_COMMAND} "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/pinned-sources-test"
         -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/pinned_sources_test.cmake)

# ---- The game ----
# Its machine (memory, the first thread, the boundary with the system) is
# built always, so that CI compiles it. The executable itself needs the lifted
# code, which is made from the player's own copy and is never in the
# repository: `qilin lift <game> --out <folder>`, then configure with
# -DQILIN_GEN_DIR=<folder> (tools/build-ridgeracer7.ps1 does both).
# ---- The host platform: window, input and audio (SDL3), Vulkan ----
# The other Qilin recomps' host layer (host/), with this game's names. Fetched at
# configure time, pinned, built statically: SDL3, the Vulkan headers and volk
# (which loads Vulkan at run time, so no SDK is needed to build or run).
option(QILIN_HOST "Build the host platform layer (window, Vulkan, input, audio)" ON)
if(QILIN_HOST)
    include(FetchContent)
    set(FETCHCONTENT_QUIET ON)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)  # synthetic input: not needed
    if(QILIN_IOS)
        # Not used on iPadOS: OpenGL ES (no OpenGL anywhere), the camera, and HIDAPI, whose Bluetooth controllers would
        # need a Bluetooth permission; controllers come through Apple's GameController.
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
        set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
        set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
    elseif(ANDROID)
        # The game draws with Vulkan. SDL's OpenGL ES renderer would need libGLESv2 and libEGL in the link the phone
        # makes of the game (DeviceBuild.java), which the APK's kit doesn't carry.
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
    endif()
    FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL GIT_TAG release-3.4.20 GIT_SHALLOW ON)
    FetchContent_Declare(VulkanHeaders GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers
                         GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON)
    # volk is one C file: fetched without its own CMake project (SOURCE_SUBDIR points nowhere).
    FetchContent_Declare(volk GIT_REPOSITORY https://github.com/zeux/volk GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON
                         SOURCE_SUBDIR no-cmake)
    FetchContent_MakeAvailable(SDL3 VulkanHeaders volk)
    # SDL's Wayland protocol headers, made from its own XML, before the system's (as Toy Commander's): SDL adds them as a
    # system folder, and zig's compiler (the Linux download's) searches the system's /usr/include first, whose older
    # wayland-client-protocol.h (Ubuntu 22.04's) lacks what SDL uses. SDL includes them in quotes, and -iquote folders
    # come before every -I and -isystem one.
    if(TARGET SDL3-static AND EXISTS "${sdl3_BINARY_DIR}/wayland-generated-protocols" AND NOT MSVC)
        target_compile_options(SDL3-static BEFORE PRIVATE "-iquote${sdl3_BINARY_DIR}/wayland-generated-protocols")
    endif()
    add_library(qilin_volk STATIC ${volk_SOURCE_DIR}/volk.c)
    target_include_directories(qilin_volk PUBLIC ${volk_SOURCE_DIR})
    target_link_libraries(qilin_volk PUBLIC Vulkan::Headers ${CMAKE_DL_LIBS})
    target_compile_definitions(qilin_volk PUBLIC VK_NO_PROTOTYPES)
    if(QILIN_IOS)
        # MoltenVK is linked in statically (iOS has no dlopen for it), and its library defines every Vulkan function
        # under its own name: volk's pointers of the same names go into namespace volk (VOLK_NAMESPACE, which compiles
        # volk.c as C++), and volk is given MoltenVK's vkGetInstanceProcAddr (host/src/moltenvk.cpp). The window's
        # surface is a Metal layer's (VK_EXT_metal_surface).
        set_source_files_properties(${volk_SOURCE_DIR}/volk.c PROPERTIES LANGUAGE CXX)
        target_compile_definitions(qilin_volk PUBLIC VOLK_NAMESPACE VK_USE_PLATFORM_METAL_EXT)
    endif()
    # (The launcher, `Play Ridge Racer 7`, below, once Dear ImGui is there.)

    # Dear ImGui (MIT) for the settings menu, as the other Qilin recomps draw
    # theirs: the same commit (v1.93.0), its core and its SDL3 and Vulkan
    # backends, fetched and pinned. Its Vulkan backend loads its functions
    # through volk (no prototypes).
    qilin_declare_archive(imgui https://github.com/ocornut/imgui/archive/c1aaac65e896a45f81f47a4d68f9959e0f86c859.tar.gz
        b3d8f99838bb3ff05e14185562345f85e00c032da4d8fc277608d7898d847114)
    FetchContent_MakeAvailable(imgui)
    add_library(qilin_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
    target_include_directories(qilin_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
    target_compile_definitions(qilin_imgui PUBLIC IMGUI_IMPL_VULKAN_NO_PROTOTYPES VK_NO_PROTOTYPES IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
    target_link_libraries(qilin_imgui PUBLIC SDL3::SDL3-static Vulkan::Headers)
    if(MSVC)
        target_compile_options(qilin_imgui PRIVATE /W0)  # third-party code: its warnings aren't ours
    else()
        target_compile_options(qilin_imgui PRIVATE -w)
    endif()

    # The downloads' launcher, `Play Ridge Racer 7` (Windows: .exe; macOS: the app's program), which reads kit/game.txt
    # (tools/player-kit/launcher).
    qilin_launcher_program(IMGUI_DIR ${imgui_SOURCE_DIR} LIBRARIES qilin_imgui qilin_volk SDL3::SDL3-static Threads::Threads)
    if(WIN32)
        # The launcher's icon for the game too, which the player's PC links (the player kit's icon.o;
        # QILIN_WINDOWS_RESOURCES is launcher.cmake's).
        if(QILIN_WINDOWS_RESOURCES)
            add_library(qilin_game_icon OBJECT tools/player-kit/game_icon.rc)
        elseif(QILIN_PLAYER_KIT)
            message(FATAL_ERROR "the player kit needs QILIN_WINDOWS_RESOURCES=ON (the game's icon)")
        endif()
    endif()

    # SMAA's tables and AMD FSR 1's constants (both MIT), for the passes before the picture is shown
    # (host/src/post.cpp, as Mario Kart Double Dash's recomp has them): the files named in
    # host/shaders/post/third_party.txt, each fetched once and checked against its SHA-256.
    set(QILIN_POST_SOURCES ${CMAKE_BINARY_DIR}/_deps/qilin_post)
    qilin_fetch_pinned_sources("${CMAKE_CURRENT_SOURCE_DIR}/host/shaders/post/third_party.txt" "${QILIN_POST_SOURCES}")

    add_library(qilin_host STATIC host/src/vulkan.cpp host/src/display.cpp host/src/post.cpp host/src/fsr_constants.cpp host/src/audio.cpp
                host/src/paths.cpp host/src/capture.cpp host/src/image.cpp host/src/png_read.cpp host/src/png_write.cpp)
    target_include_directories(qilin_host PUBLIC host/include PRIVATE ${QILIN_POST_SOURCES})
    target_link_libraries(qilin_host PUBLIC qilin_volk qilin_paths PRIVATE SDL3::SDL3-static qilin_warnings)
    if(QILIN_IOS)
        target_sources(qilin_host PRIVATE host/src/ios.cpp host/src/moltenvk.cpp)  # (host/include/qilin/host/ios.hpp)
        set_source_files_properties(host/src/ios.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
    # Vulkan structures are written {sType} with the rest zeroed: that's the idiom, not a mistake.
    # (On the sources, so it comes after -Wextra on the command line.)
    if(NOT QILIN_REAL_MSVC)  # (clang-cl too)
        set_source_files_properties(host/src/vulkan.cpp host/src/display.cpp host/src/post.cpp host/src/audio.cpp host/src/paths.cpp
                                    host/tests/vktest.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
    # AMD's header, built for the CPU: its warnings aren't ours.
    set_source_files_properties(host/src/fsr_constants.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")

    # The Vulkan layer's own test: a device, an offscreen frame, read back. Skips
    # (exit 77) where there's no Vulkan 1.3 device; CI's Linux jobs have Mesa's and
    # set QILIN_REQUIRE_GRAPHICS, which makes a skip a failure.
    add_executable(qilin_vktest host/tests/vktest.cpp)
    target_link_libraries(qilin_vktest PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_vktest COMMAND qilin_vktest)
    set_tests_properties(qilin_vktest PROPERTIES SKIP_RETURN_CODE 77)
    # A window's surface lost before a graphics card is chosen: made again. The window stays hidden.
    add_executable(qilin_first_surfaces_test host/tests/first_surfaces_test.cpp)
    target_link_libraries(qilin_first_surfaces_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    if(NOT QILIN_REAL_MSVC)
        set_source_files_properties(host/tests/first_surfaces_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
    add_test(NAME qilin_first_surfaces_test COMMAND qilin_first_surfaces_test)
    set_tests_properties(qilin_first_surfaces_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 ENVIRONMENT "QILIN_LOSE_FIRST_SURFACES=3")
    # A computer without a graphics driver (the loader is pointed at none): the player is told what to install.
    add_test(NAME qilin_vktest_no_driver COMMAND qilin_vktest --no-driver)
    set_tests_properties(qilin_vktest_no_driver PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60
        ENVIRONMENT "VK_DRIVER_FILES=no-such-driver.json;VK_ICD_FILENAMES=no-such-driver.json")
    if(WIN32 OR (UNIX AND NOT APPLE AND NOT ANDROID))
        # A window's surface lost, its device lost, and its screen gone to another device: made again each time. The window is
        # never shown. (Skipped where there is none to be had, or no device that draws to one.)
        add_test(NAME qilin_vktest_window COMMAND qilin_vktest --window)
        set_tests_properties(qilin_vktest_window PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60
            ENVIRONMENT "QILIN_TEST_HIDDEN_WINDOW=1;QILIN_TEST_SURFACE_LOST=3,4")
    endif()

    # The memory of the renderer's surfaces, on the GPU: what is drawn into them stays (ridgeracer7/src/image_pool.hpp).
    add_executable(ridgeracer7_image_pool_test ridgeracer7/tests/image_pool_test.cpp)
    target_include_directories(ridgeracer7_image_pool_test PRIVATE ridgeracer7/src)
    target_link_libraries(ridgeracer7_image_pool_test PRIVATE qilin_rt qilin_host qilin_warnings)
    if(NOT QILIN_REAL_MSVC)
        set_source_files_properties(ridgeracer7/tests/image_pool_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
    add_test(NAME ridgeracer7_image_pool_test COMMAND ridgeracer7_image_pool_test)
    set_tests_properties(ridgeracer7_image_pool_test PROPERTIES SKIP_RETURN_CODE 77)

    # The host layer's small rules: names, Linux's device list, turned screens, FSR 3's needs. No window, no GPU.
    add_executable(qilin_host_rules_test host/tests/host_rules_test.cpp)
    target_include_directories(qilin_host_rules_test PRIVATE host/include host/src ridgeracer7/src)
    target_link_libraries(qilin_host_rules_test PRIVATE qilin_volk qilin_warnings)
    add_test(NAME qilin_host_rules_test COMMAND qilin_host_rules_test)

    # A controller reaches the game (SDL's virtual gamepad). Needs a window:
    # skips where there's no display (CI's Linux jobs run it under Xvfb, required).
    add_executable(qilin_padtest host/tests/padtest.cpp)
    target_link_libraries(qilin_padtest PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_padtest COMMAND qilin_padtest)
    set_tests_properties(qilin_padtest PROPERTIES SKIP_RETURN_CODE 77)

    # The sound output with no sound system, then one, and a device that stops taking sound: none of it stops the
    # program. SDL's "dummy" driver stands for the card: no sound card needed, nothing heard.
    add_executable(qilin_audio_out_test host/tests/audio_out_test.cpp)
    target_link_libraries(qilin_audio_out_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_audio_out_test COMMAND qilin_audio_out_test)
    set_tests_properties(qilin_audio_out_test PROPERTIES TIMEOUT 120)
    # The sound on a device of 16 kHz: audio.cpp built once more, told so by the test (never heard).
    add_executable(qilin_low_rate_device_test host/tests/low_rate_device_test.cpp host/src/audio.cpp)
    target_compile_definitions(qilin_low_rate_device_test PRIVATE SDL_GetAudioDeviceFormat=low_rate_device_format)
    # (Without qilin_host: it has audio.cpp too, and clang-cl's linker takes both and stops.)
    target_include_directories(qilin_low_rate_device_test PRIVATE host/include)
    target_link_libraries(qilin_low_rate_device_test PRIVATE SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_low_rate_device_test COMMAND qilin_low_rate_device_test)
    set_tests_properties(qilin_low_rate_device_test PROPERTIES TIMEOUT 60)
    add_executable(qilin_audio_band_limit_test host/tests/audio_band_limit_test.cpp)
    target_include_directories(qilin_audio_band_limit_test PRIVATE host/include)
    target_link_libraries(qilin_audio_band_limit_test PRIVATE qilin_warnings)
    add_test(NAME qilin_audio_band_limit_test COMMAND qilin_audio_band_limit_test)

    add_executable(qilin_image_test host/tests/image_test.cpp)
    target_link_libraries(qilin_image_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_image_test COMMAND qilin_image_test)

    # The data folder from RIDGERACER7_SAVE_DIR named in Japanese and with accents: created where it says, a file
    # written and read back there (Mario Kart Double Dash's test).
    add_executable(qilin_paths_test host/tests/paths_test.cpp)
    target_link_libraries(qilin_paths_test PRIVATE qilin_host qilin_game qilin_warnings)
    add_test(NAME qilin_paths_test COMMAND qilin_paths_test)
    # QILIN_SAVE_DIR, as the player kit's launcher passes the data folder (RIDGERACER7_SAVE_DIR unset).
    add_test(NAME qilin_paths_launcher_test COMMAND qilin_paths_test launcher)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME qilin_paths_xdg_relative COMMAND qilin_paths_test xdg-relative)
    endif()
    # One copy of the game to a data folder (paths.hpp's lock; Billy Hatcher's test).
    add_executable(qilin_folder_lock_test host/tests/folder_lock_test.cpp)
    target_link_libraries(qilin_folder_lock_test PRIVATE qilin_host qilin_warnings)
    add_test(NAME qilin_folder_lock_test COMMAND qilin_folder_lock_test)
    if(WIN32)
        add_test(NAME qilin_folder_lock_long_path COMMAND qilin_folder_lock_test long)
    endif()
endif()
add_executable(qilin_layout_test host/tests/layout_test.cpp)
target_include_directories(qilin_layout_test PRIVATE host/include)
target_link_libraries(qilin_layout_test PRIVATE qilin_warnings)
add_test(NAME qilin_layout_test COMMAND qilin_layout_test)
add_executable(qilin_frame_times_test host/tests/frame_times_test.cpp)
target_include_directories(qilin_frame_times_test PRIVATE host/include)
target_link_libraries(qilin_frame_times_test PRIVATE qilin_warnings)
add_test(NAME qilin_frame_times_test COMMAND qilin_frame_times_test)
# The sticks' dead zone and the buttons' thresholds (analog.hpp), and a capture's files, the PNG and tar writers
# (capture.cpp): no window, no GPU. Mario Kart Double Dash's tests of the same files.
add_executable(qilin_analog_test host/tests/analog_test.cpp)
target_include_directories(qilin_analog_test PRIVATE host/include)
target_link_libraries(qilin_analog_test PRIVATE qilin_warnings)
add_test(NAME qilin_analog_test COMMAND qilin_analog_test)
# Whose a controller is where two play (player_places.hpp).
add_executable(qilin_player_places_test host/tests/player_places_test.cpp)
target_include_directories(qilin_player_places_test PRIVATE host/include)
target_link_libraries(qilin_player_places_test PRIVATE qilin_warnings)
add_test(NAME qilin_player_places_test COMMAND qilin_player_places_test)
# The controllers' other rules (pad_rules.hpp), and the game's words on them.
add_executable(qilin_pad_rules_test host/tests/pad_rules_test.cpp)
target_include_directories(qilin_pad_rules_test PRIVATE host/include ridgeracer7/src)
target_link_libraries(qilin_pad_rules_test PRIVATE qilin_warnings)
add_test(NAME qilin_pad_rules_test COMMAND qilin_pad_rules_test)
add_executable(qilin_capture_test host/tests/capture_test.cpp host/src/capture.cpp host/src/png_write.cpp)
target_include_directories(qilin_capture_test PRIVATE host/include)
target_link_libraries(qilin_capture_test PRIVATE qilin_warnings qilin_paths Threads::Threads)  # (F9's PNGs made on a thread, as the file worker does)
add_test(NAME qilin_capture_test COMMAND qilin_capture_test)
# The PowerShell scripts players start parse (no game files): on every machine that has PowerShell. Windows
# PowerShell 5.1 first, as the .bat files run them (pwsh 7 takes syntax 5.1 refuses, ?? and && among it).
find_program(QILIN_POWERSHELL NAMES powershell pwsh NAMES_PER_DIR)
if(QILIN_POWERSHELL)
    add_test(NAME ridgeracer7_powershell_syntax_test COMMAND ${QILIN_POWERSHELL} -NoProfile -ExecutionPolicy Bypass
             -File ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/powershell_syntax_test.ps1)
endif()
find_package(Python3 COMPONENTS Interpreter QUIET)
# The shell scripts (the build script, the packaging and checks) parsed by sh and bash: bash once
# failed to parse a quote inside ${...} that sh took (Simpsons Road Rage's build script).
if(Python3_Interpreter_FOUND)
    # The pinned files' downloads, against a server of the test's own: refused, wrong, gone.
    # The Android app's texts: every one has a phrase in each language (tools/player-kit/android, Say.java).
    add_test(NAME qilin_android_text_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/android_text_test.py)
    add_test(NAME qilin_fetch_file_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fetch_file_test.py --cmake ${CMAKE_COMMAND})
    set_tests_properties(qilin_fetch_file_test PROPERTIES TIMEOUT 300)
    # The headers a kit gives the player's compiler: every one the lifted code reads, and no other.
    add_test(NAME qilin_kit_headers_test COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/player-kit/check-kit-includes.py)
    add_test(NAME ridgeracer7_shell_syntax_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/shell_syntax_test.py)
    set_tests_properties(ridgeracer7_shell_syntax_test PROPERTIES SKIP_RETURN_CODE 77)
    # Every library function the game calls has a handler (one without ends the game when it is called).
    add_test(NAME ridgeracer7_imports_provided COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/imports_provided_test.py)
    # The headers the downloads carry for the lifted code (tools/player-kit/check-kit-includes.py --copy), without their comments.
    add_test(NAME ridgeracer7_kit_headers_test COMMAND Python3::Interpreter -B ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/kit_headers_test.py)
endif()

# FreeType (the FreeType Licence), for the system's font library, which is built on it on the console
# too: fetched, pinned, built statically, with none of its optional parts.
include(FetchContent)
set(FETCHCONTENT_QUIET ON)
foreach(part ZLIB BZIP2 PNG HARFBUZZ BROTLI)
    set(FT_DISABLE_${part} ON CACHE BOOL "" FORCE)
endforeach()
# (Savannah's file, or SourceForge's copy of the same when Savannah is down: every CI job failed on its 504s on
# 2026-12-02. The hash is checked whichever answers.)
qilin_declare_archive(freetype https://download.savannah.gnu.org/releases/freetype/freetype-2.13.3.tar.xz
    0550350666d427c74daeb85d5ac7bb353acba5f76956395995311a9c6f063289
    https://sourceforge.net/projects/freetype/files/freetype2/2.13.3/freetype-2.13.3.tar.xz/download)
set(qilin_saved_shared ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
FetchContent_MakeAvailable(freetype)
set(BUILD_SHARED_LIBS ${qilin_saved_shared})
include(cmake/ffmpeg.cmake)

add_executable(ridgeracer7_font_test ridgeracer7/tests/font_test.cpp ridgeracer7/src/font.cpp runtime/src/report.cpp)
target_include_directories(ridgeracer7_font_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_include_directories(ridgeracer7_font_test SYSTEM PRIVATE $<TARGET_PROPERTY:freetype,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(ridgeracer7_font_test PRIVATE freetype qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_font_test COMMAND ridgeracer7_font_test)

add_executable(ridgeracer7_atrac_test ridgeracer7/tests/atrac_test.cpp ridgeracer7/src/atrac.cpp)
target_include_directories(ridgeracer7_atrac_test PRIVATE recomp/src runtime/include ridgeracer7/src)
target_link_libraries(ridgeracer7_atrac_test PRIVATE qilin_ffmpeg qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_atrac_test COMMAND ridgeracer7_atrac_test)

add_executable(ridgeracer7_film_test ridgeracer7/tests/film_test.cpp ridgeracer7/src/guest_thread.cpp)
target_include_directories(ridgeracer7_film_test PRIVATE runtime/include recomp/src ridgeracer7/src)
target_link_libraries(ridgeracer7_film_test PRIVATE qilin_ffmpeg qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_film_test COMMAND ridgeracer7_film_test)
set_tests_properties(ridgeracer7_film_test PROPERTIES TIMEOUT 60)

add_library(ridgeracer7_machine STATIC
    ridgeracer7/src/events.cpp
    ridgeracer7/src/audio.cpp
    ridgeracer7/src/computer.cpp
    ridgeracer7/src/exit_limit.cpp
    ridgeracer7/src/fault.cpp
    ridgeracer7/src/font.cpp
    ridgeracer7/src/fs.cpp
    ridgeracer7/src/gamedata.cpp
    ridgeracer7/src/gcm.cpp
    ridgeracer7/src/guest_thread.cpp
    ridgeracer7/src/heap_index.cpp
    ridgeracer7/src/host_profile.cpp
    ridgeracer7/src/imports.cpp
    ridgeracer7/src/kernel.cpp
    ridgeracer7/src/kernel_sched.cpp
    ridgeracer7/src/machine.cpp
    ridgeracer7/src/memory.cpp
    ridgeracer7/src/mempool.cpp
    ridgeracer7/src/net.cpp
    ridgeracer7/src/np.cpp
    ridgeracer7/src/seldom.cpp
    ridgeracer7/src/pad.cpp
    ridgeracer7/src/pause.cpp
    ridgeracer7/src/renderer.cpp
    ridgeracer7/src/renderer_pipelines.cpp
    ridgeracer7/src/fsr3/fsr3_fg.cpp
    ridgeracer7/src/fsr3/fsr3_inputs.cpp
    ridgeracer7/src/fsr3/fsr3_upscale.cpp
    ridgeracer7/src/render_formats.cpp
    ridgeracer7/src/render_state.cpp
    ridgeracer7/src/textures.cpp
    ridgeracer7/src/rtc.cpp
    ridgeracer7/src/savedata.cpp
    ridgeracer7/src/save_files.cpp
    ridgeracer7/src/save_zip.cpp
    ridgeracer7/src/settings.cpp
    ridgeracer7/src/film.cpp
    ridgeracer7/src/atrac.cpp
    ridgeracer7/src/resource_table.cpp
    ridgeracer7/src/texture_lists.cpp
    ridgeracer7/src/sound_voices.cpp
    ridgeracer7/src/late_frame.cpp
    ridgeracer7/src/car_scene.cpp
    ridgeracer7/src/heap_guard.cpp
    ridgeracer7/src/two_players.cpp
    ridgeracer7/src/rsx.cpp
    ridgeracer7/src/rsx_state.cpp
    ridgeracer7/src/texture_packs.cpp
    ridgeracer7/src/spu.cpp
    ridgeracer7/src/spurs.cpp
    ridgeracer7/src/sync.cpp
    ridgeracer7/src/sync_calls.cpp
    ridgeracer7/src/syscalls.cpp
    ridgeracer7/src/sysutil.cpp
    ridgeracer7/src/threads.cpp
    ridgeracer7/src/timers.cpp
    ridgeracer7/src/trace.cpp
    ridgeracer7/src/tty.cpp
    ridgeracer7/src/usbd.cpp
    ridgeracer7/src/video.cpp
)
target_include_directories(ridgeracer7_machine PUBLIC ridgeracer7/src)
# AMD FSR 3's compiled passes (fsr3_upscale_spirv.inc, fsr3_fg_spirv.inc) and AMD's licence: the files named in
# ridgeracer7/src/fsr3/third_party.txt, each fetched once into the build folder and checked against its SHA-256.
set(RR7_FSR3_SOURCES ${CMAKE_BINARY_DIR}/_deps/fsr3)
qilin_fetch_pinned_sources("${CMAKE_CURRENT_SOURCE_DIR}/ridgeracer7/src/fsr3/third_party.txt" "${RR7_FSR3_SOURCES}")
# The upscaler also runs FSR 1's RCAS (host/src/fsr_constants.hpp) for its sharpening.
set_source_files_properties(ridgeracer7/src/fsr3/fsr3_upscale.cpp PROPERTIES INCLUDE_DIRECTORIES
                            "${CMAKE_CURRENT_SOURCE_DIR}/host/src;${RR7_FSR3_SOURCES}")
set_source_files_properties(ridgeracer7/src/fsr3/fsr3_fg.cpp PROPERTIES INCLUDE_DIRECTORIES "${RR7_FSR3_SOURCES}")
# Vulkan structures are written {sType} with the rest zeroed: the idiom, not a mistake (as host/'s sources).
if(NOT QILIN_REAL_MSVC)
    set_source_files_properties(ridgeracer7/src/renderer.cpp ridgeracer7/src/renderer_pipelines.cpp
                                ridgeracer7/src/fsr3/fsr3_inputs.cpp ridgeracer7/src/fsr3/fsr3_upscale.cpp ridgeracer7/src/fsr3/fsr3_fg.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()
if(NOT TARGET qilin_host)
    message(FATAL_ERROR "the game's machine needs the host layer: configure with -DQILIN_HOST=ON")
endif()
target_link_libraries(ridgeracer7_machine PUBLIC qilin_game qilin_rt qilin_host PRIVATE qilin_warnings freetype qilin_ffmpeg)
# The whole machine, a program made for the test in the game's place: what ended the game and no longer does, and the stops that
# are left as a report has them.
add_executable(ridgeracer7_machine_test ridgeracer7/tests/machine_test.cpp)
target_link_libraries(ridgeracer7_machine_test PRIVATE ridgeracer7_machine qilin_warnings Threads::Threads)
set(RR7_MACHINE_CASES calls commands lost exit list leaf)
if(WIN32)
    list(APPEND RR7_MACHINE_CASES null heap)
endif()
# (Where the system says which function of the program an address is in, or the code between two shows it: not Apple's, nor
# Windows on ARM64.)
if(NOT APPLE AND NOT (WIN32 AND QILIN_ARM64))
    list(APPEND RR7_MACHINE_CASES native)
endif()
foreach(case ${RR7_MACHINE_CASES})
    add_test(NAME ridgeracer7_machine_${case} COMMAND ridgeracer7_machine_test ${case})
    set_tests_properties(ridgeracer7_machine_${case} PROPERTIES TIMEOUT 60 ENVIRONMENT "RR7_QUIET=1")
endforeach()
set_tests_properties(ridgeracer7_machine_lost PROPERTIES PASS_REGULAR_EXPRESSION "stopped: The game's list of what to draw was damaged[^\n]*deadbeef")
# (The second list: nothing has moved since the first. Where a thread is in the game's own code is known on Windows alone.)
if(WIN32)
    set(RR7_IN_GAME " at 00010010, under 00010030")
endif()
set_tests_properties(ridgeracer7_machine_list PROPERTIES PASS_REGULAR_EXPRESSION
    "thread 00000077 .waiter., 1 calls to the system .0 since the last list.; inside system call 92 .sys_semaphore_wait. on 96000012, called from 12345678.*thread 00000078 .runner.[^\n]*in the game's own code${RR7_IN_GAME}.*the RSX: get [0-9a-f]+, put [0-9a-f]+")
set_tests_properties(ridgeracer7_machine_leaf PROPERTIES PASS_REGULAR_EXPRESSION
    "stopped: a[^\n]*guest address 50000000[^\n]*the first[^\n]*\n(  [^\n]*\n)*  in the game's function 00010020\r?\n  called from the game's function 00010030\r?\n(  [^\n]*\n)*  host:[^\n]*.50000000.")
if(TEST ridgeracer7_machine_native)
set_tests_properties(ridgeracer7_machine_native PROPERTIES PASS_REGULAR_EXPRESSION
    "in the runtime's own code, called by the game's.\r?\n  in ridgeracer7_machine_test[^\n]*\n  called from the game's function 00010030")
endif()
if(WIN32)
    set_tests_properties(ridgeracer7_machine_null PROPERTIES PASS_REGULAR_EXPRESSION "stopped: running code[^\n]*\n(  [^\n]*\n)*  called from the game's function 00010030")
    set_tests_properties(ridgeracer7_machine_heap PROPERTIES PASS_REGULAR_EXPRESSION
        "stopped: the program's own memory .its heap. was found damaged(.*)  called from the game's function 00010000(.*)no message could be shown")
endif()
set_tests_properties(ridgeracer7_machine_exit PROPERTIES
    PASS_REGULAR_EXPRESSION "stopped: the game ended itself with code 1[^\n]*\n.*  after 0:00:.*the computer had refused the game memory before"
    FAIL_REGULAR_EXPRESSION "stopped: .*stopped: ;refused the game memory.*refused the game memory;after 0:00:.*after 0:00:")
add_executable(ridgeracer7_audio_import_test ridgeracer7/tests/audio_import_test.cpp ridgeracer7/src/audio.cpp)
target_include_directories(ridgeracer7_audio_import_test PRIVATE recomp/src ridgeracer7/src)
target_link_libraries(ridgeracer7_audio_import_test PRIVATE qilin_rt qilin_host qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_audio_imports COMMAND ridgeracer7_audio_import_test)
add_test(NAME ridgeracer7_audio_without_output COMMAND ridgeracer7_audio_import_test failed-output)
add_test(NAME ridgeracer7_audio_quick_pause COMMAND ridgeracer7_audio_import_test quick-pause)
add_test(NAME ridgeracer7_audio_long_pause COMMAND ridgeracer7_audio_import_test long-pause)
add_test(NAME ridgeracer7_audio_stalled_test COMMAND ridgeracer7_audio_import_test stalled-test)
set_tests_properties(ridgeracer7_audio_quick_pause ridgeracer7_audio_long_pause ridgeracer7_audio_stalled_test PROPERTIES ENVIRONMENT "SDL_AUDIODRIVER=dummy")
# Up to 3.7 s measured (2026-12-17) while a parallel build loaded every core; it waits up to 30 s for the mixer thread
# (a bound on a hang), so the limit covers that.
set_tests_properties(ridgeracer7_audio_imports ridgeracer7_audio_without_output ridgeracer7_audio_quick_pause ridgeracer7_audio_long_pause ridgeracer7_audio_stalled_test PROPERTIES TIMEOUT 60)
if(WIN32)
    target_link_libraries(ridgeracer7_machine PRIVATE dbghelp)  # (RR7_PROFILE's host threads' names: host_profile.cpp)
endif()
# RR7_PROFILE names the host's functions by the program's symbols: with RR7_HOST_SYMBOLS (MSVC), the runtime is compiled
# with them and the game linked with a PDB, as fast as without (references and identical functions still folded).
option(RR7_HOST_SYMBOLS "MSVC: symbols for the runtime and a PDB for the game (RR7_PROFILE's host threads)" OFF)
# FreeType's headers are not ours to warn about.
target_include_directories(ridgeracer7_machine SYSTEM PRIVATE $<TARGET_PROPERTY:freetype,INTERFACE_INCLUDE_DIRECTORIES>)
# The settings menu (Dear ImGui over the window): built always, so that CI compiles it.
add_library(ridgeracer7_window STATIC ridgeracer7/src/menu.cpp)
target_link_libraries(ridgeracer7_window PUBLIC ridgeracer7_machine qilin_host qilin_imgui SDL3::SDL3-static PRIVATE qilin_warnings)
target_compile_definitions(ridgeracer7_window PRIVATE RIDGERACER7_VERSION="${PROJECT_VERSION}")
qilin_game_target(ridgeracer7_machine)
qilin_game_target(ridgeracer7_window)
# Structures written {sType} with the rest zeroed: on the sources, so it comes after qilin_warnings' -Wextra (a target
# option comes before it, and Clang's -Wextra turned it back on; GCC kept it).
if(NOT QILIN_REAL_MSVC)
    set_source_files_properties(ridgeracer7/src/menu.cpp ridgeracer7/src/main.cpp ridgeracer7/tests/rsx_bench.cpp
                                PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()
# The RSX's side of a frame timed on the CPU: a synthetic frame of 2,000 draws through the command processing, the draws'
# gathering and the renderer, every Vulkan call a stub that digests what the GPU would be given. No GPU, no game.
add_executable(ridgeracer7_rsx_bench ridgeracer7/tests/rsx_bench.cpp ridgeracer7/src/rsx_state.cpp ridgeracer7/src/renderer.cpp ridgeracer7/src/computer.cpp
    ridgeracer7/src/renderer_pipelines.cpp ridgeracer7/src/fsr3/fsr3_fg.cpp ridgeracer7/src/fsr3/fsr3_inputs.cpp ridgeracer7/src/fsr3/fsr3_upscale.cpp ridgeracer7/src/render_formats.cpp ridgeracer7/src/render_state.cpp ridgeracer7/src/textures.cpp
    ridgeracer7/src/host_profile.cpp ridgeracer7/src/texture_packs.cpp ridgeracer7/src/kernel_sched.cpp)
target_include_directories(ridgeracer7_rsx_bench PRIVATE recomp/src ridgeracer7/src)
target_link_libraries(ridgeracer7_rsx_bench PRIVATE qilin_host qilin_rt qilin_warnings)
if(WIN32)
    target_link_libraries(ridgeracer7_rsx_bench PRIVATE dbghelp)
endif()
# Blend constants (on the CPU), then polygon offset drawn on the GPU into a float depth image and read back
# (tests/draw_state_test.cpp): with and without
# VK_EXT_depth_bias_control. Skipped where there's no Vulkan 1.3 GPU (CI).
add_executable(ridgeracer7_draw_state_test ridgeracer7/tests/draw_state_test.cpp ridgeracer7/src/renderer_pipelines.cpp ridgeracer7/src/render_formats.cpp
    ridgeracer7/src/render_state.cpp ridgeracer7/src/textures.cpp)
target_include_directories(ridgeracer7_draw_state_test PRIVATE recomp/src ridgeracer7/src)
target_link_libraries(ridgeracer7_draw_state_test PRIVATE qilin_host qilin_rt qilin_warnings)
# Vulkan structures written {sType}: on the source, so it comes after qilin_warnings' -Wextra (a target option comes before it).
if(NOT QILIN_REAL_MSVC)
    set_source_files_properties(ridgeracer7/tests/draw_state_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()
# The cameras' constants found in any build, what a GPU's image size allows, depth surfaces resized, a stopped driver remembered.
add_executable(ridgeracer7_picture_rules_test ridgeracer7/tests/picture_rules_test.cpp)
target_include_directories(ridgeracer7_picture_rules_test PRIVATE recomp/src ridgeracer7/src)
target_link_libraries(ridgeracer7_picture_rules_test PRIVATE qilin_recomp qilin_host qilin_rt qilin_warnings)
if(NOT QILIN_REAL_MSVC)
    set_source_files_properties(ridgeracer7/tests/picture_rules_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()
add_test(NAME ridgeracer7_picture_rules_test COMMAND ridgeracer7_picture_rules_test)
add_test(NAME ridgeracer7_draw_state_test COMMAND ridgeracer7_draw_state_test)
add_test(NAME ridgeracer7_draw_state_fallback COMMAND ridgeracer7_draw_state_test)
set_tests_properties(ridgeracer7_draw_state_test ridgeracer7_draw_state_fallback PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
set_tests_properties(ridgeracer7_draw_state_fallback PROPERTIES ENVIRONMENT QILIN_NO_DEPTH_BIAS_CONTROL=1)
# Textures in their native forms (B8 as R8, DXT1/3/5 as BC1/2/3) on the CPU, then uploaded and read back against the
# CPU's RGBA8 decode (tests/texture_native_test.cpp). The GPU part skipped (77) with no Vulkan 1.3 GPU or no BC textures.
add_executable(ridgeracer7_texture_native_test ridgeracer7/tests/texture_native_test.cpp ridgeracer7/src/textures.cpp)
target_include_directories(ridgeracer7_texture_native_test PRIVATE ridgeracer7/src)
target_link_libraries(ridgeracer7_texture_native_test PRIVATE qilin_host qilin_rt qilin_warnings)
# Vulkan structures written {sType}: on the source, so it comes after qilin_warnings' -Wextra (a target option comes before it).
if(NOT QILIN_REAL_MSVC)
    set_source_files_properties(ridgeracer7/tests/texture_native_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
endif()
add_test(NAME ridgeracer7_texture_native_test COMMAND ridgeracer7_texture_native_test)
set_tests_properties(ridgeracer7_texture_native_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
add_test(NAME ridgeracer7_rsx_bench COMMAND ridgeracer7_rsx_bench --frames 2)
# (A GPU whose memory the CPU can't reach, its kept vertices copied; draws in groups sharing textures and constants.)
add_test(NAME ridgeracer7_rsx_bench_discrete COMMAND ridgeracer7_rsx_bench --frames 2 --discrete --lazy)
add_test(NAME ridgeracer7_rsx_bench_groups COMMAND ridgeracer7_rsx_bench --frames 2 --groups --lazy)
# Surfaces sampled, copied, flipped and written back: what each draw samples and the barriers between the uses, by a model
# of the images' contents and layouts; the same pictures with the surfaces sampled as they are and copied.
add_test(NAME ridgeracer7_rsx_surfaces COMMAND ridgeracer7_rsx_bench --surfaces)
set_tests_properties(ridgeracer7_rsx_surfaces PROPERTIES TIMEOUT 30)
add_test(NAME ridgeracer7_rsx_copied_reflections COMMAND ridgeracer7_rsx_bench --surfaces)
set_tests_properties(ridgeracer7_rsx_surfaces PROPERTIES ENVIRONMENT "RR7_COPY_REFLECTION_CUBES=0")
set_tests_properties(ridgeracer7_rsx_copied_reflections PROPERTIES ENVIRONMENT "RR7_COPY_REFLECTION_CUBES=1" TIMEOUT 15)
# A race's frames with a game's thread writing over each as its label allows: the same work given to the GPU by the RSX in
# one thread and in two (rsx_render_thread.hpp), again and again.
add_test(NAME ridgeracer7_rsx_race COMMAND ridgeracer7_rsx_bench --race --frames 2 --repeat 10)
# Twice the resolution and widescreen on a GPU that blits to no depth format, as AMD's drivers say (#53).
add_test(NAME ridgeracer7_rsx_scaled COMMAND ridgeracer7_rsx_bench --scaled)
# The graphics device lost in the middle of it, over and over: the renderer let go of and made again, and the frames going on.
add_test(NAME ridgeracer7_rsx_lost COMMAND ridgeracer7_rsx_bench --race --lost --repeat 10
    --pipelines "${CMAKE_CURRENT_BINARY_DIR}/rsx_bench_recovery_cache")
set_tests_properties(ridgeracer7_rsx_race PROPERTIES TIMEOUT 60)
# The first time the device is lost the log says what was drawn last (the GPU is only asked where it was from then on).
add_test(NAME ridgeracer7_rsx_loss_told COMMAND ridgeracer7_rsx_bench --race --lost --repeat 1)
set_tests_properties(ridgeracer7_rsx_loss_told PROPERTIES PASS_REGULAR_EXPRESSION "among the last given to the GPU: pass [0-9]+ of batch" TIMEOUT 60)
# Scenes seen for the first time, written over by the game between frames and by the RSX between draws.
# The same with draws that are left out among the others, before and after the device is made again: what is drawn is the same.
add_test(NAME ridgeracer7_rsx_lost_left_out COMMAND ridgeracer7_rsx_bench --race --lost --left-out --repeat 3)
set_tests_properties(ridgeracer7_rsx_lost_left_out PROPERTIES TIMEOUT 120)
add_test(NAME ridgeracer7_rsx_cold COMMAND ridgeracer7_rsx_bench --cold)
add_test(NAME ridgeracer7_rsx_cold_discrete COMMAND ridgeracer7_rsx_bench --cold --discrete)
# The same with pages of 16 KB, as Macs with Apple's processors and some phones have: more of what is drawn shares a page.
add_test(NAME ridgeracer7_rsx_cold_16k COMMAND ridgeracer7_rsx_bench --cold --page-size 16384)
add_test(NAME ridgeracer7_rsx_cold_discrete_16k COMMAND ridgeracer7_rsx_bench --cold --discrete --page-size 16384)
# The system out of memory: that of textures long unused goes back to it.
add_test(NAME ridgeracer7_rsx_low_memory COMMAND ridgeracer7_rsx_bench --low-memory --discrete)
# Memory refused for what the game can go on without: kept vertices' blocks, the pictures between its own.
add_test(NAME ridgeracer7_rsx_short_memory COMMAND ridgeracer7_rsx_bench --short-memory)
# Textures let go of by their bytes, and where too much is in use a few at a time; a texture pack's pictures a few a flip.
add_test(NAME ridgeracer7_rsx_texture_bytes COMMAND ridgeracer7_rsx_bench --texture-bytes --discrete)
add_test(NAME ridgeracer7_rsx_pack_bytes COMMAND ridgeracer7_rsx_bench --pack-bytes "${CMAKE_CURRENT_BINARY_DIR}/packs-bytes-$<CONFIG>")
set_tests_properties(ridgeracer7_rsx_texture_bytes ridgeracer7_rsx_pack_bytes PROPERTIES TIMEOUT 60)
# The pipelines made are on the disk ten seconds later, with the game still running.
add_test(NAME ridgeracer7_rsx_keys_kept COMMAND ridgeracer7_rsx_bench --pipelines "${CMAKE_CURRENT_BINARY_DIR}/rsx_bench_keys_kept" --keys-kept)
set_tests_properties(ridgeracer7_rsx_keys_kept PROPERTIES TIMEOUT 60)
# Races one after another, each loaded over the last: right, and no more read from guest memory in the tenth than in the first.
add_test(NAME ridgeracer7_rsx_session COMMAND ridgeracer7_rsx_bench --session)
add_test(NAME ridgeracer7_rsx_session_16k COMMAND ridgeracer7_rsx_bench --session --page-size 16384)
add_test(NAME ridgeracer7_rsx_flip_readback COMMAND ridgeracer7_rsx_bench --flip-readback)
add_test(NAME ridgeracer7_depth_bounds COMMAND ridgeracer7_rsx_bench --frames 1 --depth-bounds)
add_test(NAME ridgeracer7_depth_bounds_fallback COMMAND ridgeracer7_rsx_bench --frames 1 --depth-bounds-fallback)
add_test(NAME ridgeracer7_draws_left_out COMMAND ridgeracer7_rsx_bench --frames 1 --left-out)
add_test(NAME ridgeracer7_optional_features COMMAND ridgeracer7_rsx_bench --frames 1 --optional-features)
add_test(NAME ridgeracer7_optional_features_fallback COMMAND ridgeracer7_rsx_bench --frames 1 --optional-features-fallback)
add_test(NAME ridgeracer7_float_texture COMMAND ridgeracer7_rsx_bench --frames 2 --float-texture)
add_test(NAME ridgeracer7_float_textures COMMAND ridgeracer7_rsx_bench --frames 2 --float-textures)
add_test(NAME ridgeracer7_float_textures_workers COMMAND ridgeracer7_rsx_bench --frames 2 --float-textures)
add_test(NAME ridgeracer7_texture_pack_toggle
    COMMAND ridgeracer7_rsx_bench --texture-pack-toggle "${CMAKE_CURRENT_BINARY_DIR}/packs-toggle-$<CONFIG>")
set_tests_properties(ridgeracer7_texture_pack_toggle PROPERTIES TIMEOUT 60)
add_test(NAME ridgeracer7_rsx_sampler_reuse COMMAND ridgeracer7_rsx_bench --sampler-reuse)
add_test(NAME ridgeracer7_rsx_cube_shader COMMAND ridgeracer7_rsx_bench --cube-shader)
set_tests_properties(ridgeracer7_float_textures_workers PROPERTIES ENVIRONMENT "RR7_VERTEX_JOB_BYTES=0;RR7_VERTEX_JOBS=2")
set_tests_properties(ridgeracer7_float_textures ridgeracer7_float_textures_workers PROPERTIES TIMEOUT 60)
add_test(NAME ridgeracer7_native_write_eager COMMAND ridgeracer7_rsx_bench --frames 2 --native-write)
add_test(NAME ridgeracer7_native_write_lazy COMMAND ridgeracer7_rsx_bench --frames 2 --lazy --native-write)
set_tests_properties(ridgeracer7_native_write_eager ridgeracer7_native_write_lazy PROPERTIES TIMEOUT 60)
# The same with every vertex attribute's run converted off the RSX's thread (renderer.cpp: VertexJobs): the same digest.
add_test(NAME ridgeracer7_rsx_bench_vertex_jobs COMMAND ridgeracer7_rsx_bench --frames 2)
set_tests_properties(ridgeracer7_rsx_bench_vertex_jobs PROPERTIES ENVIRONMENT "RR7_VERTEX_JOB_BYTES=0;RR7_VERTEX_JOBS=2")
# The pipelines a run makes recorded in a folder, and made ahead by the next run from there: none made for a draw.
set(rsx_bench_pipelines "${CMAKE_CURRENT_BINARY_DIR}/rsx_bench_pipelines")
add_test(NAME ridgeracer7_rsx_bench_pipelines_clean COMMAND ${CMAKE_COMMAND} -E rm -rf "${rsx_bench_pipelines}")
add_test(NAME ridgeracer7_rsx_bench_pipelines_record COMMAND ridgeracer7_rsx_bench --frames 1 --pipelines "${rsx_bench_pipelines}")
add_test(NAME ridgeracer7_rsx_bench_pipelines_ahead COMMAND ridgeracer7_rsx_bench --frames 1 --pipelines "${rsx_bench_pipelines}" --expect-ahead)
# The graphics memory full while they are made ahead: the game goes on, each made when a draw needs it.
add_test(NAME ridgeracer7_rsx_bench_pipelines_no_memory COMMAND ridgeracer7_rsx_bench --frames 1 --pipelines "${rsx_bench_pipelines}" --no-memory-ahead)
set_tests_properties(ridgeracer7_rsx_bench_pipelines_no_memory PROPERTIES FIXTURES_REQUIRED rsx_bench_pipelines_recorded
                     DEPENDS ridgeracer7_rsx_bench_pipelines_ahead)  # (it writes the record anew, with those it could make)
set_tests_properties(ridgeracer7_rsx_bench_pipelines_clean PROPERTIES FIXTURES_SETUP rsx_bench_pipelines_clean)
set_tests_properties(ridgeracer7_rsx_bench_pipelines_record PROPERTIES FIXTURES_REQUIRED rsx_bench_pipelines_clean FIXTURES_SETUP rsx_bench_pipelines_recorded)
set_tests_properties(ridgeracer7_rsx_bench_pipelines_ahead PROPERTIES FIXTURES_REQUIRED rsx_bench_pipelines_recorded)
# The pipelines built in (pipeline_seed.inc): whole, and of the key version the renderer reads (else they go unused).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME ridgeracer7_fsr3_sdk_regressions COMMAND Python3::Interpreter -B
             ${CMAKE_CURRENT_SOURCE_DIR}/tools/check/fsr3_sdk_test.py)
    add_test(NAME ridgeracer7_pipeline_seed_regressions COMMAND Python3::Interpreter -B
             ${CMAKE_CURRENT_SOURCE_DIR}/tools/check/pipeline_seed_test.py)
    add_test(NAME ridgeracer7_frame_trace_reader COMMAND Python3::Interpreter -B
             ${CMAKE_CURRENT_SOURCE_DIR}/tools/check/frame_trace_test.py)
    add_test(NAME ridgeracer7_validation_inputs COMMAND Python3::Interpreter -B
             ${CMAKE_CURRENT_SOURCE_DIR}/tools/check/validation_inputs_test.py)
    add_test(NAME ridgeracer7_bench_arguments COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/check/bench_arguments_test.py
             "$<TARGET_FILE:ridgeracer7_rsx_bench>")
    add_test(NAME ridgeracer7_pipeline_seed COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_pipeline_seed.py
             --check ${CMAKE_CURRENT_SOURCE_DIR}/ridgeracer7/src/pipeline_seed.inc)
endif()
# The settings file and the controller from its bindings, and the pause's holding and letting go: no game, no window.
add_executable(ridgeracer7_settings_test ridgeracer7/tests/settings_test.cpp ridgeracer7/src/settings.cpp ridgeracer7/src/pause.cpp
               ridgeracer7/src/kernel_sched.cpp host/src/cache_file.cpp)
target_include_directories(ridgeracer7_settings_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_settings_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_settings_test COMMAND ridgeracer7_settings_test)
set_tests_properties(ridgeracer7_settings_test PROPERTIES TIMEOUT 60)
# A save of the settings still under way as the program leaves main. (The test's own file first: its static goes last.)
add_executable(ridgeracer7_settings_exit_test ridgeracer7/tests/settings_exit_test.cpp ridgeracer7/src/settings.cpp
               host/src/cache_file.cpp host/src/file_worker.cpp host/src/writes_under_way.cpp)
target_include_directories(ridgeracer7_settings_exit_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_settings_exit_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_settings_exit_test COMMAND ridgeracer7_settings_exit_test)
set_tests_properties(ridgeracer7_settings_exit_test PROPERTIES TIMEOUT 60)
# The controls on a phone's screen and the menu under a finger: no window needed.
add_executable(ridgeracer7_touch_test ridgeracer7/tests/touch_test.cpp ridgeracer7/src/settings.cpp ridgeracer7/src/pause.cpp
               ridgeracer7/src/kernel_sched.cpp host/src/cache_file.cpp)
target_include_directories(ridgeracer7_touch_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_touch_test PRIVATE qilin_rt qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_touch_test COMMAND ridgeracer7_touch_test)
set_tests_properties(ridgeracer7_touch_test PROPERTIES TIMEOUT 60)
# The settings menu in its languages: every text has its phrase (menu_text.hpp), and every page fits a
# computer's window and, drawn as a phone or tablet has it, theirs. No window and no graphics card.
if(NOT QILIN_IOS AND NOT ANDROID)
    add_executable(ridgeracer7_wheel_force_test host/tests/wheel_force_test.cpp)
    target_include_directories(ridgeracer7_wheel_force_test PRIVATE host/include)
    target_link_libraries(ridgeracer7_wheel_force_test PRIVATE SDL3::Headers qilin_warnings)
    add_test(NAME ridgeracer7_wheel_force_test COMMAND ridgeracer7_wheel_force_test)
    add_executable(ridgeracer7_wheel_player_test host/tests/wheel_player_test.cpp)
    target_include_directories(ridgeracer7_wheel_player_test PRIVATE host/include)
    target_link_libraries(ridgeracer7_wheel_player_test PRIVATE SDL3::Headers qilin_warnings)
    add_test(NAME ridgeracer7_wheel_player_test COMMAND ridgeracer7_wheel_player_test)
    add_executable(ridgeracer7_menu_text_test ridgeracer7/tests/menu_text_test.cpp)
    target_include_directories(ridgeracer7_menu_text_test PRIVATE ridgeracer7/src)
    target_link_libraries(ridgeracer7_menu_text_test PRIVATE qilin_imgui qilin_warnings)
    add_test(NAME ridgeracer7_menu_text_test COMMAND ridgeracer7_menu_text_test ${CMAKE_CURRENT_SOURCE_DIR}/ridgeracer7/src ${CMAKE_CURRENT_SOURCE_DIR}/host ${CMAKE_CURRENT_SOURCE_DIR}/runtime)
    set_tests_properties(ridgeracer7_menu_text_test PROPERTIES TIMEOUT 60)
    foreach(test ridgeracer7_menu_layout_test ridgeracer7_menu_layout_phone_test)
        add_executable(${test} ridgeracer7/tests/menu_layout_test.cpp ridgeracer7/src/settings.cpp ridgeracer7/src/save_files.cpp
            ridgeracer7/src/save_zip.cpp)
        target_include_directories(${test} PRIVATE recomp/src runtime/include ridgeracer7/src)
        target_link_libraries(${test} PRIVATE qilin_game qilin_host qilin_rt qilin_imgui SDL3::SDL3-static qilin_warnings Threads::Threads)
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES TIMEOUT 60)
    endforeach()
    target_compile_definitions(ridgeracer7_menu_layout_phone_test PRIVATE QILIN_MENU_HANDHELD=1)
    if(NOT QILIN_REAL_MSVC)
        set_source_files_properties(ridgeracer7/tests/menu_layout_test.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
endif()
# A save's files changed whole, with its history (save_files.hpp). No game.
add_executable(ridgeracer7_save_files_test ridgeracer7/tests/save_files_test.cpp ridgeracer7/src/save_files.cpp
    ridgeracer7/src/save_zip.cpp host/src/cache_file.cpp host/src/png_read.cpp)
target_include_directories(ridgeracer7_save_files_test PRIVATE runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_save_files_test PRIVATE qilin_game qilin_warnings)
add_test(NAME ridgeracer7_save_files_test COMMAND ridgeracer7_save_files_test)
set_tests_properties(ridgeracer7_save_files_test PROPERTIES TIMEOUT 60)
add_executable(ridgeracer7_savedata_test ridgeracer7/tests/savedata_test.cpp ridgeracer7/src/savedata.cpp ridgeracer7/src/save_files.cpp
    host/src/cache_file.cpp host/src/writes_under_way.cpp runtime/src/report.cpp)
target_include_directories(ridgeracer7_savedata_test PRIVATE recomp/src runtime/include ridgeracer7/src host/include)
target_link_libraries(ridgeracer7_savedata_test PRIVATE qilin_game qilin_warnings Threads::Threads)
add_test(NAME ridgeracer7_savedata_test COMMAND ridgeracer7_savedata_test)
set_tests_properties(ridgeracer7_savedata_test PROPERTIES TIMEOUT 60)
# The game's own program (main.cpp: its window, the settings menu, the game's thread), all but the lifted code. Linked
# with stand-ins for that code (tools/player-kit/link_check.cpp) it shows that everything the game needs is built and
# links, on every system CI builds (and the player kit is this library and what it links).
add_library(ridgeracer7_main STATIC ridgeracer7/src/main.cpp ridgeracer7/src/phone.cpp)
target_link_libraries(ridgeracer7_main PUBLIC ridgeracer7_machine ridgeracer7_window qilin_host SDL3::SDL3-static PRIVATE qilin_warnings)
# (The version for the log's first line, main.cpp's set_build: in the kit's library too, built with the release.)
target_compile_definitions(ridgeracer7_main PRIVATE RIDGERACER7_VERSION="${PROJECT_VERSION}")
qilin_game_target(ridgeracer7_main)
set(QILIN_GEN_DIR "" CACHE PATH "The folder `qilin lift <game> --out` wrote: the lifted code of your own copy")
if(QILIN_PLAYER_KIT AND QILIN_GEN_DIR)
    message(FATAL_ERROR "the player kit is built without lifted code: leave QILIN_GEN_DIR empty")
endif()
if(NOT QILIN_GEN_DIR)
    add_executable(ridgeracer7_link_check tools/player-kit/link_check.cpp)
    target_link_libraries(ridgeracer7_link_check PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,ridgeracer7_main>" qilin_rt qilin_warnings)
    if(MINGW)
        target_link_options(ridgeracer7_link_check PRIVATE -static)
    endif()
    # Started with no game folder it stops at once with its usage (exit 2), having loaded everything it links.
    add_test(NAME ridgeracer7_link_check COMMAND ridgeracer7_link_check)
    set_tests_properties(ridgeracer7_link_check PROPERTIES WILL_FAIL TRUE)
endif()
if(QILIN_GEN_DIR)
    if(NOT EXISTS "${QILIN_GEN_DIR}/table.cpp" OR NOT EXISTS "${QILIN_GEN_DIR}/spu_table.cpp")
        message(FATAL_ERROR "QILIN_GEN_DIR (${QILIN_GEN_DIR}) holds no lifted code: run `qilin lift <game> --out ${QILIN_GEN_DIR}` first")
    endif()
    file(GLOB qilin_lifted CONFIGURE_DEPENDS "${QILIN_GEN_DIR}/*.cpp")
    # The translated shaders (`qilin shaders <game> --out`) are their own file, and have a check of their own.
    if(NOT EXISTS "${QILIN_GEN_DIR}/shaders.cpp")
        message(FATAL_ERROR "QILIN_GEN_DIR (${QILIN_GEN_DIR}) holds no translated shaders: run `qilin shaders <game> --out ${QILIN_GEN_DIR}` first")
    endif()
    add_executable(ridgeracer7_shader_check ridgeracer7/src/shader_check.cpp "${QILIN_GEN_DIR}/shaders.cpp")
    target_link_libraries(ridgeracer7_shader_check PRIVATE qilin_host qilin_rt qilin_warnings)
    if(MSVC)
        set_source_files_properties("${QILIN_GEN_DIR}/shaders.cpp" PROPERTIES COMPILE_OPTIONS "/w;/bigobj")
    else()
        set_source_files_properties("${QILIN_GEN_DIR}/shaders.cpp" PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    if(NOT QILIN_REAL_MSVC)
        set_source_files_properties(ridgeracer7/src/shader_check.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
    add_executable(ridgeracer7 ${qilin_lifted})
    target_include_directories(ridgeracer7 PRIVATE "${QILIN_GEN_DIR}")
    target_link_libraries(ridgeracer7 PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,ridgeracer7_main>" qilin_warnings)
    # Lifted code is generated: its unused labels and the like are not warnings worth reading.
    if(MSVC)
        set(qilin_lifted_flags /w /bigobj ${QILIN_LIFTED_OPTIONS})
    else()
        set(qilin_lifted_flags -w ${QILIN_LIFTED_OPTIONS})
    endif()
    set_source_files_properties(${qilin_lifted} PROPERTIES COMPILE_OPTIONS "${qilin_lifted_flags}")
    if(QILIN_REAL_MSVC)
        target_compile_options(ridgeracer7 PRIVATE /MP)  # the lifted files side by side (Ninja runs clang-cl's in parallel itself)
    endif()
    qilin_game_target(ridgeracer7)
    if(RR7_HOST_SYMBOLS AND MSVC)
        target_compile_options(ridgeracer7_machine PRIVATE /Zi)
        target_link_options(ridgeracer7 PRIVATE /DEBUG /OPT:REF /OPT:ICF)
    endif()
endif()

# ---- The player kit: everything the game needs but the code lifted and translated from the player's EBOOT.elf ----
# For the downloads (tools/player-kit), as Toy Commander's and Rhythm Heaven Fever's:
#   kit/lib/libridgeracer7_kit.a   the game's program (ridgeracer7_main: main.cpp), linked whole
#   kit/lib/libridgeracer7_libs.a  what it links: the machine and the settings menu, the host layer, the runtime, the
#                                  game's files' readers, volk, Dear ImGui, SDL3, FreeType and FFmpeg's libavcodec
#   kit/lib/icon.o                 (Windows) the game's icon
#   kit/include/                   the runtime's headers the lifted code includes (kit-headers.txt; check-kit-includes.py --copy)
#   kit/qilin                      the recompiler (identify, lift, shaders)
#   kit/build-flags.txt            how the launcher (tools/player-kit/launcher, build.cpp) compiles and links the code
#                                  `qilin lift` and `qilin shaders` make from the player's own EBOOT.elf
# Windows: cross-compiled on Linux with llvm-mingw (package.sh). Linux: built with the zig the download bundles, so the
# archives' libc++ is the one the player's compiles link with (package-linux.sh). macOS: universal, with Apple's clang
# (package-macos.sh, tools/player-kit/macos.cmake).
# What the lifted code is compiled with, in build-flags.txt: as the game's own build compiles it (cmake/toolchain.cmake:
# -O2, no contraction, SSSE3 on x86-64), with no warnings. The launcher adds -Igen and this computer's processor.
# No debug information: zig, the Linux download's compiler, adds it of its own accord, and the player's build took a
# quarter to a third longer for it, twice the memory and objects seven times the size (docs/toolchain.md).
set(kit_lifted_options -ffp-contract=off -g0)
if(QILIN_FP_EXACT)
    list(APPEND kit_lifted_options -DQILIN_FP_EXACT=1)
endif()
# The iOS kit (iPadOS and iOS, a device or the Simulator) is the macOS download's too, but built for iOS:
# tools/player-kit/ios.cmake.
if(QILIN_IOS)
    include(tools/player-kit/ios.cmake)
elseif(APPLE)
    include(tools/player-kit/macos.cmake)
endif()
if(QILIN_PLAYER_KIT)
    if(NOT TARGET SDL3-static)
        message(FATAL_ERROR "the player kit needs SDL3 built statically")
    endif()
    if(MSVC)
        message(FATAL_ERROR "the player kit is built with llvm-mingw, zig or Apple's clang (tools/player-kit), not ${CMAKE_CXX_COMPILER_ID} with MSVC's options")
    endif()
    set(kit_whole ridgeracer7_main)
    set(kit_libraries ridgeracer7_machine ridgeracer7_window qilin_host qilin_rt qilin_game qilin_volk qilin_imgui SDL3-static freetype qilin_ffmpeg)
    set(kit_runtime "${CMAKE_BINARY_DIR}/kit/libridgeracer7_kit.a")
    set(kit_archive "${CMAKE_BINARY_DIR}/kit/libridgeracer7_libs.a")
    if(QILIN_IOS)
        string(JOIN " " lifted_text ${kit_lifted_options})
        qilin_player_kit_ios()  # tools/player-kit/ios.cmake: one archive with MoltenVK, linked by the kit's Xcode project
    elseif(APPLE)
        # Each half of the universal archives' lifted code also gets x86-64's SSSE3 (build-flags.txt's native.x86_64).
        string(JOIN " " lifted_text ${kit_lifted_options})
        qilin_player_kit_macos()  # tools/player-kit/macos.cmake
    else()
        if(QILIN_X86_64)
            list(APPEND kit_lifted_options -mssse3)
        endif()
        if(WIN32)
            # (Lifted files hold more sections than a plain COFF object may.)
            list(APPEND kit_lifted_options -Wa,-mbig-obj)
        endif()
        string(JOIN " " lifted_text ${kit_lifted_options})
        set(mri "CREATE ${kit_archive}\n")
        foreach(library IN LISTS kit_libraries)
            string(APPEND mri "ADDLIB $<TARGET_FILE:${library}>\n")
        endforeach()
        string(APPEND mri "SAVE\nEND\n")
        file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/kit/ridgeracer7_libs.mri" CONTENT "${mri}")
        add_custom_command(OUTPUT "${kit_archive}" "${kit_runtime}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/kit"
            COMMAND "${CMAKE_COMMAND}" "-DAR=${CMAKE_AR}" "-DMRI=${CMAKE_BINARY_DIR}/kit/ridgeracer7_libs.mri" "-DOUT=${kit_archive}"
                    -P "${CMAKE_SOURCE_DIR}/tools/player-kit/merge.cmake"
            COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:${kit_whole}>" "${kit_runtime}"
            DEPENDS ${kit_libraries} ${kit_whole} "${CMAKE_BINARY_DIR}/kit/ridgeracer7_libs.mri"
            COMMENT "Merging the player kit's libraries" VERBATIM)
        add_custom_target(ridgeracer7_kit ALL DEPENDS "${kit_archive}" "${kit_runtime}")
        if(WIN32)
            # The system libraries SDL3 and the runtime need (MinGW's names; dbghelp for RR7_PROFILE's names of the host's own
            # functions, host_profile.cpp). The game's threads take the program's stack size (8 MB, as on Linux): lifted calls
            # nest as deeply as the guest's.
            set(kit_system_libraries -lm -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid -ladvapi32
                -lsetupapi -lshell32 -ldinput8 -lwinspool -lcomdlg32 -ldwmapi -lsynchronization -ldbghelp)
            set(kit_ldflags "-static -O2 -Wl,--stack,8388608")
            set(kit_icon " $kit/lib/icon.o")
            set(kit_native "")  # the launcher's default, -march=native
        elseif(ANDROID)
            set(kit_system_libraries android log OpenSLES dl m)
            set(kit_ldflags "")
            set(kit_icon "")
            set(kit_native "")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            # SDL3 loads X11, Wayland, the sound servers and Vulkan at run time: the game links only glibc's own
            # libraries (and zig's libc++).
            set(kit_system_libraries -lm -ldl -lpthread -lrt)
            set(kit_ldflags "-O2")
            # -g0: zig c++ writes debug information of its own accord. It took 27 to 35 % of a compile's
            # time and made its object 7 to 14 times as large (measured on lifted code, zig 0.17.1).
            string(PREPEND lifted_text "-g0 ")
            set(kit_icon "")
            # (zig keeps a frame pointer in every function on x86-64, where Clang and GCC on their own keep none at -O2: a
            # register less for the lifted code, and three instructions more in each of its 14,000 functions.)
            if(QILIN_X86_64)
                string(APPEND lifted_text " -fomit-frame-pointer")
            endif()
            # x86-64: for the player's processor. ARM64: for any.
            # Portable, as the packaged runtime is: -mcpu=native can turn on SVE on ARM cores (Snapdragon's) whose
            # firmware or kernel doesn't provide it. zig builds its C++ libraries at link time, so the link gets the
            # same target (MetropolisStreetRacer--QilinRecomp#4).
            if(QILIN_ARM64)
                set(kit_native "native = -mcpu=generic\n")
                string(APPEND kit_ldflags " -mcpu=generic")
            else()
                set(kit_native "native = -march=native\n")
            endif()
            # The system the game is compiled for, named: the C library this kit was built on, not the player's. Left
            # out, zig looks at the player's system (/usr/bin/env, its libc, /usr/include) at each call, and the game
            # asks for that C library's newest parts: it then stops starting where another one is in place (a Flatpak's
            # or Steam's container, Bazzite and Silverblue gone back to an earlier image).
            if(CMAKE_CXX_COMPILER MATCHES "zig")
                execute_process(COMMAND getconf GNU_LIBC_VERSION OUTPUT_VARIABLE kit_glibc ERROR_QUIET)
                if(NOT kit_glibc MATCHES "^glibc ([0-9]+\\.[0-9]+)")
                    message(FATAL_ERROR "getconf names no glibc version (${kit_glibc}): the player kit's compiler needs it")
                endif()
                string(REPLACE arm64 aarch64 kit_target "-target ${CMAKE_SYSTEM_PROCESSOR}-linux-gnu.${CMAKE_MATCH_1}")
                string(PREPEND lifted_text "${kit_target} ")
                string(PREPEND kit_ldflags "${kit_target} ")
            endif()
        else()
            message(FATAL_ERROR "no player kit for ${CMAKE_SYSTEM_NAME}")
        endif()
        string(JOIN " " kit_system_text ${kit_system_libraries})
        # Read by the launcher (tools/player-kit/launcher/build.cpp): `name = value` lines, $kit the kit's folder. The
        # game's program is linked whole (its main).
        set(kit_whole_flags "-Wl,--whole-archive $kit/lib/libridgeracer7_kit.a -Wl,--no-whole-archive")
        file(WRITE "${CMAKE_BINARY_DIR}/kit/build-flags.txt"
            "# Written by CMake for the player kit (QILIN_PLAYER_KIT).\n"
            "cxxflags = -O2 -DNDEBUG -std=c++23 -w ${lifted_text} -I$kit/include\n"
            "${kit_native}"
            "ldflags = ${kit_ldflags}\n"
            "libs = ${kit_whole_flags} $kit/lib/libridgeracer7_libs.a${kit_icon} ${kit_system_text}\n")
        # Linked with stand-ins for the lifted code: the kit is complete.
        if(ANDROID)
            add_library(ridgeracer7_kit_link_check SHARED tools/player-kit/link_check.cpp)
            target_link_options(ridgeracer7_kit_link_check PRIVATE -Wl,--no-undefined -Wl,-z,max-page-size=16384)
        else()
            add_executable(ridgeracer7_kit_link_check tools/player-kit/link_check.cpp)
        endif()
        target_include_directories(ridgeracer7_kit_link_check PRIVATE runtime/include)
        target_link_libraries(ridgeracer7_kit_link_check PRIVATE -Wl,--whole-archive "${kit_runtime}" -Wl,--no-whole-archive
                              "${kit_archive}" ${kit_system_libraries})
        add_dependencies(ridgeracer7_kit_link_check ridgeracer7_kit)
        if(WIN32)
            target_link_options(ridgeracer7_kit_link_check PRIVATE -static)
            # The game's icon (the launcher's), linked into it on the player's PC.
            add_dependencies(ridgeracer7_kit qilin_game_icon)
            install(FILES $<TARGET_OBJECTS:qilin_game_icon> DESTINATION kit/lib RENAME icon.o COMPONENT ridgeracer7)
        endif()
        install(TARGETS qilin RUNTIME DESTINATION kit COMPONENT ridgeracer7)
        install(FILES "${kit_runtime}" "${kit_archive}" DESTINATION kit/lib COMPONENT ridgeracer7)
        install(FILES "${CMAKE_BINARY_DIR}/kit/build-flags.txt" DESTINATION kit COMPONENT ridgeracer7)
    endif()
    include(${CMAKE_SOURCE_DIR}/tools/player-kit/kit-headers.cmake)
    qilin_install_kit_headers(ridgeracer7)
endif()

# ---- The differential test of the lifter ----
# qilin_difftest_gen lifts random encodings of every instruction in the
# lifter's slice; its output is compiled into qilin_difftest, which runs each
# against a separately written reference interpreter (recomp/tests/difftest).
add_executable(qilin_difftest_gen recomp/tests/difftest/gen.cpp)
target_include_directories(qilin_difftest_gen PRIVATE recomp/tests/difftest)
target_link_libraries(qilin_difftest_gen PRIVATE qilin_recomp qilin_rt qilin_warnings)
qilin_tool(qilin_difftest_gen)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp
    COMMAND qilin_difftest_gen ${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp
    DEPENDS qilin_difftest_gen
    COMMENT "Lifting the differential test's cases")
add_executable(qilin_difftest
    recomp/tests/difftest/run.cpp
    recomp/tests/difftest/ref.cpp
    recomp/tests/difftest/ref_fp.cpp
    recomp/tests/difftest/ref_vmx.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp)
target_include_directories(qilin_difftest PRIVATE recomp/tests/difftest)
target_link_libraries(qilin_difftest PRIVATE qilin_recomp qilin_rt qilin_warnings)
qilin_tool(qilin_difftest)
# Lifted code is generated: its unused labels and the like are not warnings worth reading.
if(MSVC)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp PROPERTIES COMPILE_OPTIONS "/w")
else()
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/difftest_cases.cpp PROPERTIES COMPILE_OPTIONS "-w")
endif()
add_test(NAME qilin_difftest COMMAND qilin_difftest)

# The same for the SPU lifter (recomp/tests/spu_difftest): single instructions against its own reference.
add_executable(qilin_spu_difftest_gen recomp/tests/spu_difftest/gen.cpp)
target_link_libraries(qilin_spu_difftest_gen PRIVATE qilin_recomp qilin_rt qilin_warnings)
qilin_tool(qilin_spu_difftest_gen)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/spu_difftest_cases.cpp
    COMMAND qilin_spu_difftest_gen ${CMAKE_CURRENT_BINARY_DIR}/spu_difftest_cases.cpp
    DEPENDS qilin_spu_difftest_gen
    VERBATIM)
add_executable(qilin_spu_difftest
    recomp/tests/spu_difftest/run.cpp
    recomp/tests/spu_difftest/ref.cpp
    recomp/tests/spu_difftest/ref_fp.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/spu_difftest_cases.cpp)
target_include_directories(qilin_spu_difftest PRIVATE recomp/tests/spu_difftest)
target_link_libraries(qilin_spu_difftest PRIVATE qilin_recomp qilin_rt qilin_warnings)
qilin_tool(qilin_spu_difftest)
if(MSVC)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/spu_difftest_cases.cpp PROPERTIES COMPILE_OPTIONS "/w")
else()
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/spu_difftest_cases.cpp PROPERTIES COMPILE_OPTIONS "-w")
endif()
add_test(NAME qilin_spu_difftest COMMAND qilin_spu_difftest)
# The host versions of SPU loops (qilin/rt/spu_loops.hpp) against the same loops written plainly.
add_executable(qilin_spu_loops_test recomp/tests/spu_loops_test.cpp)
target_link_libraries(qilin_spu_loops_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME qilin_spu_loops COMMAND qilin_spu_loops_test)


# Checked cache persistence is part of the host archive shipped in player kits.
if(TARGET qilin_host)
    target_sources(qilin_host PRIVATE host/src/cache_file.cpp host/src/file_worker.cpp host/src/writes_under_way.cpp host/src/quit_request.cpp)
endif()
# The file worker the settings and F9's captures are written on (off the main loop's thread): order, newest-wins, waits.
add_executable(qilin_file_worker_test host/tests/file_worker_test.cpp host/src/file_worker.cpp host/src/writes_under_way.cpp)
target_include_directories(qilin_file_worker_test PRIVATE host/include)
target_link_libraries(qilin_file_worker_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME qilin_file_worker_test COMMAND qilin_file_worker_test)
# The system asking the game to end, Windows' sign-out among it (its messages go to the test's own hidden window only).
add_executable(qilin_quit_request_test host/tests/quit_request_test.cpp host/src/quit_request.cpp)
target_include_directories(qilin_quit_request_test PRIVATE host/include)
target_link_libraries(qilin_quit_request_test PRIVATE qilin_warnings Threads::Threads)
add_test(NAME qilin_quit_request_test COMMAND qilin_quit_request_test)
add_test(NAME qilin_session_end_test COMMAND qilin_quit_request_test session)

# Requested texture dumps survive normal shutdown of the asynchronous worker.
add_executable(qilin_texture_shutdown_test ridgeracer7/tests/texture_shutdown_test.cpp ridgeracer7/src/texture_packs.cpp runtime/src/report.cpp)
target_include_directories(qilin_texture_shutdown_test PRIVATE ridgeracer7/src ridgeracer7/runtime runtime/include host/include)
target_link_libraries(qilin_texture_shutdown_test PRIVATE qilin_warnings Threads::Threads)
qilin_tool(qilin_texture_shutdown_test)
add_test(NAME qilin_texture_shutdown_test COMMAND qilin_texture_shutdown_test "${CMAKE_CURRENT_BINARY_DIR}/packs-shutdown-check-$<CONFIG>")
set_tests_properties(qilin_texture_shutdown_test PROPERTIES TIMEOUT 60)
