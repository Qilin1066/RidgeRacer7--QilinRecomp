# The game's details for the packaging scripts (sourced), as Toy Commander's and Rhythm Heaven Fever's games.sh.
# Everything game-specific in a download comes from here: the README templates' @NAME@ places (fill) and kit/game.txt
# (write_game_txt), which is all the launcher knows about the game (tools/player-kit/launcher/ADOPTING.md).
#
# `game` is the per-user data folder's name, qilin/ridgeracer7, which the game itself uses (host/src/paths.cpp): the
# launcher's remembered folder and build cache sit beside the player's saves and settings.
game=ridgeracer7
REPO="Qilin1066/RidgeRacer7--QilinRecomp"
TITLE="Ridge Racer 7"; PACKAGE="RidgeRacer7--QilinRecomp"; EXE="ridgeracer7.exe"; BOOT="EBOOT.elf"
# `build` is identify.cpp's downloads' name, which takes every supported release (each SupportedBuild's `download`).
BUILD_TITLE="Ridge Racer 7"; PRODUCT="BLUS30001, BLJS10001, BCAS20001 or BCES00009"; DISC_VERSION=""
RELEASE="any region's disc: the USA's (BLUS30001), Japan's (BLJS10001), Asia's (BCAS20001) or Europe's (BCES00009)"
STUDIO="Namco Bandai Games, PlayStation 3, 2006"
FULL_TITLE="Ridge Racer 7"
# The oldest macOS and iOS the Mac download is for (its README, its Info.plist, and what check-macos.sh holds its programs to).
MACOS_MINIMUM=14.5
IOS_MINIMUM=16.0
# How much lifted code goes to a file (qilin lift --file-kb) and what one compile needs at its peak: see write_game_txt.
FILE_KB=3072
COMPILE_MEMORY_MB=700
# Fills a template's @NAME@ places with the game's details.
fill() (
    export FILL_GAME="$game"
    export FILL_FULL_TITLE="$FULL_TITLE"
    export FILL_TITLE="$TITLE"
    export FILL_PACKAGE="$PACKAGE"
    export FILL_EXE="$EXE"
    export FILL_BOOT="$BOOT"
    export FILL_BUILD_TITLE="$BUILD_TITLE"
    export FILL_RELEASE="$RELEASE"
    export FILL_STUDIO="$STUDIO"
    export FILL_REPO="$REPO"
    export FILL_COMPILE_MEMORY_MB="$COMPILE_MEMORY_MB"
    awk '
        function subst(line,   out, i, rest, j, name) {
            out = ""
            while ((i = index(line, "@")) > 0) {
                rest = substr(line, i + 1)
                j = index(rest, "@")
                if (j == 0) break
                name = substr(rest, 1, j - 1)
                if (name ~ /^[A-Z][A-Z0-9_]*$/ && ("FILL_" name) in ENVIRON) {
                    out = out substr(line, 1, i - 1) ENVIRON["FILL_" name]
                    line = substr(rest, j + 1)
                } else {
                    out = out substr(line, 1, i)
                    line = rest
                }
            }
            return out line
        }
        { print subst($0) }
    ' "$1"
)
# Writes kit/game.txt, one name=value a line:
#   write_game_txt <file> <exe> <compiler> [<compiler_args>]
# with Windows line ends where GAME_TXT_CRLF=1. Every key is written, the launcher's defaults too, so the file says the
# whole story: the game's names, the data it builds from (a decrypted disc image, which `qilin extract` unpacks to the
# folder it is then played from; or the disc's folder, the one holding PS3_GAME, with the EBOOT.elf
# the player decrypts with RPCS3 in USRDIR; `build` is recomp/src/identify.cpp's supported build, which
# `qilin identify --build` checks, together with the console's fonts), how it is recompiled, what a compile needs, how
# the game starts (ridgeracer7 <folder>: main.cpp finds the fonts itself, title.hpp's find_flash), and where releases are
# published (tags vX.Y.Z).
#
# The steps, as tools/build-ridgeracer7.ps1 builds the game:
#   1. qilin lift: the PPU code and the 42 SPU programs of the player's EBOOT.elf to C++ in work/gen;
#   2. qilin shaders: the game's 242 RSX shader programs, translated to SPIR-V, into work/gen/shaders.cpp.
# Both write the same text every time for the same EBOOT.elf, so a second build recompiles nothing (qilin lift leaves
# unchanged files alone, and removes an earlier lift's files past its own last).
#
# compile_memory_mb: measured, not guessed (2026-12-25, zig 0.17.1's Clang 22, the kit's cxxflags, one compile at a time,
# every process of it together). A PPU file holds 3 MiB of C++ at most (qilin lift's split: 43 files), and the largest
# peaked at 170 MB for x86-64 and 188 MB for ARM64; the largest file of SPU programs (1.5 MB)
# at 160 and 191 MB; the translated shaders, the largest of all, at 403 MB. 700 leaves the rest for the other compilers
# (llvm-mingw's, Apple's), -march=native and a larger file after a lifter change. The files are ranges of addresses, halved
# until they fit, so 39.8% of the direct calls stay inside a file, where Clang can inline them (32.9% with 2 MiB a file in
# order), and a change of the lifter leaves the other files' names and text as they were.
#
# old_files: none. Before these downloads the game was built only in a clone of the source (Play Ridge Racer 7.bat and
# Update Ridge Racer 7.bat, tools/build-ridgeracer7.ps1, which build into build-game there), never into a download
# folder, so nothing of it is here; those .bat files stay for developers.
write_game_txt() {
    {
        printf 'game=%s\ntitle=%s\nexe=%s\nboot=%s\n' "$game" "$TITLE" "$2" "$BOOT"
        printf 'build=%s\nproduct=%s\ndisc_version=%s\nrelease=%s\n' "$BUILD_TITLE" "$PRODUCT" "$DISC_VERSION" "$RELEASE"
        printf 'package=%s\nrepo=%s\nrelease_tag_prefix=v\nrelease_asset_prefix=%s-\n' "$PACKAGE" "$REPO" "$PACKAGE"
        # (Of the folder's 6.7 GB `qilin identify`, `lift` and `shaders` read these alone: title.cpp's find_game. The game reads
        # the others as it plays, so nothing is built again for one of them.)
        printf 'input_program=EBOOT.elf;EBOOT.BIN;EBOOT.BIN.elf;PARAM.SFO\n'
        printf 'input=either\ninput_noun=game folder\ninput_extensions=iso;0;00;000;001;66600\nextract_disc_images=1\n'
        printf 'input_hint=Choose your decrypted disc image (.iso, or the first part of a split one), with your RPCS3 folder beside it, or the folder holding PS3_GAME, copied from your disc, with the EBOOT.elf RPCS3 decrypts (Utilities > Decrypt PS3 Binaries) in PS3_GAME/USRDIR beside EBOOT.BIN (made for you when RPCS3 is found with the PS3 fonts).\n'
        printf 'identify={qilin} identify {input} --json --build {game:build}\n'
        printf 'step.1={qilin} lift {input} --out {gen} --file-kb %s\n' "$FILE_KB"
        printf 'step.2={qilin} shaders {input} --out {gen}\n'
        printf 'compile_memory_mb=%s\nbuild_space_mb=2048\ncache_mb=2048\nrun_args={input}\n' "$COMPILE_MEMORY_MB"
        # "Save crash report" once the game stopped with an error, with its newest F9 capture (its data folder's).
        printf 'crash_report=1\ncrash_captures=captures\n'
        # The store's music packs copied from RPCS3 still encrypted (issue 9): the launcher says so, and its button has the
        # RPCS3 found from the game folder decrypt them into the data folder's dev_hdd0 (recomp/src/content.hpp).
        printf 'content_check={qilin} dlc --check {input} --to {data}/dev_hdd0\n'
        printf 'content_unlock={qilin} dlc --unlock {input} --to {data}/dev_hdd0\n'
        printf 'content_label=Unlock the music DLC with RPCS3\n'
        # "Play on iPad": the PS3's fonts are mostly in RPCS3's folder on the Mac, and the iPad has none.
        printf 'ios_extra={qilin} fonts {input}\nios_extra_folder=dev_flash/data/font\n'
        printf '# Nothing from before the launcher is in a download folder (the .bat files build in a clone of the source).\n'
        printf 'old_files=\nold_input_file=\n'
        printf 'compiler=%s\n' "$3"
        if [ -n "${4:-}" ]; then printf 'compiler_args=%s\n' "$4"; fi
    } | if [ "${GAME_TXT_CRLF:-0}" = 1 ]; then sed 's/$/\r/'; else cat; fi > "$1"
}
