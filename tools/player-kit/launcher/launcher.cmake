# The launcher's CMake side, the same in every project (ADOPTING.md): include
# this file from the project's CMakeLists.txt, then call
# qilin_launcher_program() where SDL3, Dear ImGui and volk are known.
#
#   include(tools/player-kit/launcher/launcher.cmake)
#       qilin_launcher_core   the build engine, processes, input check, updates
#       qilin_launcher_test   its portable parts (ctest: qilin_launcher_<part>_test)
#       qilin_launcher_stub, qilin_launcher_build_test
#                             the build with stand-in children (not when
#                             cross-compiling); QILIN_LAUNCHER_QILIN names the
#                             project's recompiler target (default qilin), whose
#                             `identify` the test runs too
#   qilin_launcher_program(IMGUI_DIR <imgui source> LIBRARIES <imgui> <volk> <SDL3> ... [SPEECH <speech.cpp>])
#       qilin_launcher        the program (Windows: launcher.rc where the
#                             option QILIN_WINDOWS_RESOURCES, defined here, is
#                             on; macOS: the Apple side and "Play on iPad").
#                             SPEECH: the project's speech.cpp, its speech.hpp
#                             beside it (qilin::platform::say, stop_saying,
#                             can_say, screen_reader_runs), for "Read this
#                             window aloud"; without it that isn't offered
#
# Optional from the project: a qilin_warnings target (linked to each target)
# and a qilin_tool(<target>) function (called for each).
set(QILIN_LAUNCHER_DIR ${CMAKE_CURRENT_LIST_DIR})
set(qilin_launcher_version_file "${QILIN_LAUNCHER_DIR}/LAUNCHER_VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${qilin_launcher_version_file}")
file(READ "${qilin_launcher_version_file}" QILIN_LAUNCHER_VERSION)
string(STRIP "${QILIN_LAUNCHER_VERSION}" QILIN_LAUNCHER_VERSION)
if(NOT QILIN_LAUNCHER_VERSION MATCHES "^[0-9]+$")
    message(FATAL_ERROR "${QILIN_LAUNCHER_DIR}/LAUNCHER_VERSION must hold a number")
endif()
if(NOT DEFINED QILIN_LAUNCHER_QILIN)
    set(QILIN_LAUNCHER_QILIN qilin)
endif()
if(WIN32)
    # launcher.rc (and the project's own resources, the game's icon): off only
    # where there's no resource compiler (zig as the compiler).
    option(QILIN_WINDOWS_RESOURCES "Compile the launcher's and the game's icon and file details (needs windres or rc)" ON)
    if(QILIN_WINDOWS_RESOURCES)
        enable_language(RC)  # at file scope: CMake allows it nowhere else
    endif()
endif()

function(qilin_launcher_target target)
    if(TARGET qilin_warnings)
        target_link_libraries(${target} PRIVATE qilin_warnings)
    endif()
    if(COMMAND qilin_tool)
        qilin_tool(${target})
    endif()
endfunction()

# The portable parts (the JSON reader, versions and the releases list, the
# kit's text files and commands, SHA-256, what "Play on iPad" reads from
# Apple's tools), tested everywhere.
add_executable(qilin_launcher_test ${QILIN_LAUNCHER_DIR}/launcher_test.cpp)
target_compile_definitions(qilin_launcher_test PRIVATE QILIN_LAUNCHER_SOURCE="${QILIN_LAUNCHER_DIR}")  # its sources, for the translations
qilin_launcher_target(qilin_launcher_test)
foreach(part IN ITEMS json version kit ios words)
    add_test(NAME qilin_launcher_${part}_test COMMAND qilin_launcher_test ${part})
endforeach()
# The track sheet cases every reader of a .cue or .gdi is held to (disc_sheet.hpp; the Android
# app's test reads the same file).
add_test(NAME qilin_launcher_sheet_test COMMAND qilin_launcher_test sheet ${QILIN_LAUNCHER_DIR}/disc_sheet_vectors.txt)

# The build engine, process handling, input check and updates, on every
# desktop system: what the system provides is platform_win.cpp,
# process_win.cpp and shortcut_win.cpp on Windows, the _posix.cpp ones on
# Linux and macOS.
if(WIN32)
    set(qilin_launcher_system win)
else()
    set(qilin_launcher_system posix)
endif()
add_library(qilin_launcher_core STATIC ${QILIN_LAUNCHER_DIR}/kit.cpp ${QILIN_LAUNCHER_DIR}/input.cpp ${QILIN_LAUNCHER_DIR}/build.cpp
                                       ${QILIN_LAUNCHER_DIR}/disc_image.cpp ${QILIN_LAUNCHER_DIR}/dolphin_fetch.cpp
                                       ${QILIN_LAUNCHER_DIR}/crash_report.cpp ${QILIN_LAUNCHER_DIR}/extras.cpp ${QILIN_LAUNCHER_DIR}/files_folder.cpp
                                       ${QILIN_LAUNCHER_DIR}/update.cpp ${QILIN_LAUNCHER_DIR}/tidy.cpp
                                       ${QILIN_LAUNCHER_DIR}/own_crash.cpp
                                       ${QILIN_LAUNCHER_DIR}/platform_${qilin_launcher_system}.cpp
                                       ${QILIN_LAUNCHER_DIR}/process_${qilin_launcher_system}.cpp
                                       ${QILIN_LAUNCHER_DIR}/shortcut_${qilin_launcher_system}.cpp)
target_include_directories(qilin_launcher_core PUBLIC ${QILIN_LAUNCHER_DIR})
# PUBLIC: every target built on the core (the program, its tests) has the same number,
# and the build test checks build.log and the crash report carry it (not "unknown").
target_compile_definitions(qilin_launcher_core PUBLIC QILIN_LAUNCHER_VERSION="${QILIN_LAUNCHER_VERSION}")
if(WIN32)
    target_link_libraries(qilin_launcher_core PUBLIC winhttp ole32 uuid shell32)
    # The 7z decoder of the LZMA SDK (public domain: the C folder of 7-Zip
    # 25.01, fetched and pinned), for Dolphin's Windows release, which
    # dolphin_fetch.cpp unpacks (Windows 10's tar.exe can't read LZMA2).
    include(FetchContent)
    FetchContent_Declare(qilin_7zip
        URL https://github.com/ip7z/7zip/archive/refs/tags/25.01.tar.gz
        URL_HASH SHA256=8772e4ef86540c98bf4c23a6d9e13b3a25794d4bb30986ef0b1b9f20075b34c9
        SOURCE_SUBDIR no-cmake)
    FetchContent_MakeAvailable(qilin_7zip)
    set(qilin_7z_dir ${qilin_7zip_SOURCE_DIR}/C)
    add_library(qilin_7z STATIC)
    foreach(source IN ITEMS 7zAlloc 7zArcIn 7zBuf 7zCrc 7zCrcOpt 7zDec 7zFile 7zStream Bcj2 Bra Bra86 BraIA64 CpuArch Delta Lzma2Dec LzmaDec)
        target_sources(qilin_7z PRIVATE ${qilin_7z_dir}/${source}.c)
    endforeach()
    target_include_directories(qilin_7z SYSTEM PUBLIC ${qilin_7z_dir})
    if(MSVC)
        target_compile_options(qilin_7z PRIVATE /W0)  # third-party code: its warnings aren't ours
    else()
        target_compile_options(qilin_7z PRIVATE -w)
    endif()
    target_link_libraries(qilin_launcher_core PRIVATE qilin_7z)
endif()
qilin_launcher_target(qilin_launcher_core)

# The build test runs the real build with stand-in children (test_stub.cpp)
# on every system it is built for (not a cross-compile), and the project's
# recompiler's `identify`.
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(qilin_launcher_cleanup_test ${QILIN_LAUNCHER_DIR}/cleanup_regression_test.cpp ${QILIN_LAUNCHER_DIR}/update_swap_test.cpp)
    target_link_libraries(qilin_launcher_cleanup_test PRIVATE qilin_launcher_core)
    qilin_launcher_target(qilin_launcher_cleanup_test)
    add_test(NAME qilin_launcher_cleanup_test COMMAND qilin_launcher_cleanup_test "${CMAKE_CURRENT_BINARY_DIR}/cleanup-check")
    # The Update button's whole swap. (The limit only catches a hang; the test has its own of 90 seconds an update.)
    add_test(NAME qilin_launcher_update_test COMMAND qilin_launcher_cleanup_test "${CMAKE_CURRENT_BINARY_DIR}/cleanup-update" --update)
    set_tests_properties(qilin_launcher_update_test PROPERTIES TIMEOUT 600)
    add_executable(qilin_launcher_stub ${QILIN_LAUNCHER_DIR}/test_stub.cpp)
    add_executable(qilin_launcher_build_test ${QILIN_LAUNCHER_DIR}/launcher_build_test.cpp)
    target_link_libraries(qilin_launcher_build_test PRIVATE qilin_launcher_core)
    if(WIN32)
        target_link_libraries(qilin_launcher_stub PRIVATE shell32)
        target_link_libraries(qilin_launcher_build_test PRIVATE shell32)
    endif()
    qilin_launcher_target(qilin_launcher_stub)
    qilin_launcher_target(qilin_launcher_build_test)
    add_test(NAME qilin_launcher_build_test
             COMMAND qilin_launcher_build_test "$<TARGET_FILE:qilin_launcher_stub>" "$<TARGET_FILE:${QILIN_LAUNCHER_QILIN}>"
                     "${CMAKE_CURRENT_BINARY_DIR}/launcher-check/$<CONFIG>")
    # It starts several hundred child processes: a minute or two on CI, eight
    # minutes or more on a loaded Windows machine (half a second a process
    # start there). The limit only catches a hang.
    set_tests_properties(qilin_launcher_build_test PROPERTIES TIMEOUT 1500)
endif()

# The program, `Play <Title>` (Windows: .exe; macOS: the app's program): Dear
# ImGui over SDL_Renderer (its Vulkan or software driver).
function(qilin_launcher_program)
    cmake_parse_arguments(L "" "IMGUI_DIR;SPEECH" "LIBRARIES" ${ARGN})
    if(NOT L_IMGUI_DIR OR NOT EXISTS "${L_IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp")
        message(FATAL_ERROR "qilin_launcher_program needs IMGUI_DIR, Dear ImGui's source folder")
    endif()
    add_library(qilin_imgui_sdlrenderer STATIC ${L_IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp)
    target_link_libraries(qilin_imgui_sdlrenderer PUBLIC ${L_LIBRARIES})
    if(MSVC)
        target_compile_options(qilin_imgui_sdlrenderer PRIVATE /W0)  # third-party code
    else()
        target_compile_options(qilin_imgui_sdlrenderer PRIVATE -w)
    endif()
    add_executable(qilin_launcher WIN32 ${QILIN_LAUNCHER_DIR}/main.cpp ${QILIN_LAUNCHER_DIR}/vulkan_check.cpp)
    target_link_libraries(qilin_launcher PRIVATE qilin_launcher_core qilin_imgui_sdlrenderer ${L_LIBRARIES})
    qilin_launcher_target(qilin_launcher)
    if(L_SPEECH)
        get_filename_component(speech_dir "${L_SPEECH}" DIRECTORY)
        target_sources(qilin_launcher PRIVATE ${L_SPEECH})
        target_include_directories(qilin_launcher PRIVATE ${speech_dir})
        target_compile_definitions(qilin_launcher PRIVATE QILIN_LAUNCHER_SPEECH)
    endif()
    # The program itself as a frontend's setup and `--setup` start it, with the stand-ins: no window opens.
    if(TARGET qilin_launcher_build_test)
        add_test(NAME qilin_launcher_front_test
                 COMMAND qilin_launcher_build_test --front "$<TARGET_FILE:qilin_launcher>" "$<TARGET_FILE:qilin_launcher_stub>"
                         "${CMAKE_CURRENT_BINARY_DIR}/launcher-front/$<CONFIG>")
        set_tests_properties(qilin_launcher_front_test PROPERTIES TIMEOUT 300)
        # Enter and a controller's A at its buttons. (Built with the build test: projects' CI names that one.)
        add_executable(qilin_launcher_press_test ${QILIN_LAUNCHER_DIR}/first_press_test.cpp)
        target_link_libraries(qilin_launcher_press_test PRIVATE ${L_LIBRARIES})
        qilin_launcher_target(qilin_launcher_press_test)
        add_dependencies(qilin_launcher_build_test qilin_launcher_press_test)
        add_test(NAME qilin_launcher_press_test COMMAND qilin_launcher_press_test)
        set_tests_properties(qilin_launcher_press_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
    if(WIN32 AND QILIN_WINDOWS_RESOURCES)
        # Its icon, file details and manifest.
        target_sources(qilin_launcher PRIVATE ${QILIN_LAUNCHER_DIR}/launcher.rc)
        if(MSVC)
            target_link_options(qilin_launcher PRIVATE /MANIFEST:NO)  # the manifest is launcher.rc's
        endif()
    endif()
    if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        # Apple's compiler checked before a build, the game started so that it
        # finds the app's MoltenVK (apple_tools.hpp), and "Play on iPad" where
        # the app carries an iOS kit (ios_install.hpp).
        target_sources(qilin_launcher PRIVATE ${QILIN_LAUNCHER_DIR}/apple_tools.cpp ${QILIN_LAUNCHER_DIR}/ios_install.cpp)
    endif()
endfunction()
