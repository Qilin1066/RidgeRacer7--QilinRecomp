// The data folder when its name has characters outside the system's code
// page, as %LOCALAPPDATA% has for a Japanese or accented Windows user name:
// RIDGERACER7_SAVE_DIR set to such a folder is the one used, created, and a file in
// it is written and read back. The game has no UTF-8 manifest: a narrow getenv
// would give the name in the ANSI code page, with '?' for what it lacks.
#include "qilin/host/paths.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "qilin/path.hpp"
#include "title.hpp"

// With "launcher": the folder named by QILIN_SAVE_DIR alone, as the player kit's launcher passes it; without,
// RIDGERACER7_SAVE_DIR's, which wins over QILIN_SAVE_DIR when both are set.
int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    const std::string mode = argc > 1 ? argv[1] : "";
    const bool launcher = mode == "launcher";
    fs::path want = fs::temp_directory_path() / u8"qilin-paths-データ-Ærøskøbing-";
    want += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    fs::path other = want;
    other += "-not-this-one";
    const auto scratch = want;
    const auto previous = fs::current_path();
#if defined(_WIN32)
    if (_wputenv_s(L"RIDGERACER7_SAVE_DIR", launcher ? L"" : want.c_str()) != 0) return 2;
    if (_wputenv_s(L"QILIN_SAVE_DIR", launcher ? want.c_str() : other.c_str()) != 0) return 2;
#else
    if (mode == "xdg-relative") {
        fs::create_directory(scratch);
        fs::current_path(scratch);
        if (unsetenv("RIDGERACER7_SAVE_DIR") || unsetenv("QILIN_SAVE_DIR") ||
            setenv("HOME", scratch.c_str(), 1) || setenv("XDG_DATA_HOME", "relative-data", 1) ||
            setenv("XDG_CONFIG_HOME", "relative-config", 1)) return 2;
        other = scratch / "relative-data";
        want = scratch / ".local/share/qilin/ridgeracer7";
    } else {
        if ((launcher ? unsetenv("RIDGERACER7_SAVE_DIR") : setenv("RIDGERACER7_SAVE_DIR", want.c_str(), 1)) != 0) return 2;
        if (setenv("QILIN_SAVE_DIR", launcher ? want.c_str() : other.c_str(), 1) != 0) return 2;
    }
#endif
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    const fs::path got = qilin::host::user_folder();
    if (mode == "xdg-relative") {
        check(got == want, "relative XDG_DATA_HOME falls back to the user's data folder");
        check(qilin::user_data_folder() == want, "the build and runtime choose the same folder");
        for (const auto& candidate : qilin::flash_candidates({}))
            check(candidate.is_absolute(), "a relative XDG_CONFIG_HOME is ignored when finding firmware");
    } else {
        check(got == want, launcher ? "the data folder is the one QILIN_SAVE_DIR names, RIDGERACER7_SAVE_DIR unset"
                                    : "the data folder is the one RIDGERACER7_SAVE_DIR names, over QILIN_SAVE_DIR");
    }
    std::error_code ec;
    check(!fs::exists(other, ec), "the other folder isn't made");
    check(fs::is_directory(want, ec), "and it is created");
    const fs::path file = got / u8"セーブ.bin";
    if (FILE* f = qilin::open_file(file, "wb")) {
        std::fputs("saved", f);
        check(std::fclose(f) == 0, "a file in it is written");
    } else {
        check(false, "a file in it is written");
    }
    std::ifstream in(want / u8"セーブ.bin", std::ios::binary);
    check(std::string(std::istreambuf_iterator<char>(in), {}) == "saved", "and read back");
    in.close();
#if defined(_WIN32)
    check(qilin::utf8_path(fs::path(L"odd\xD83D.sav")) == "odd\xEF\xBF\xBD.sav", "half a UTF-16 pair in a name (Windows allows it) is shown, not an exception");
    check(qilin::utf8_path(fs::path(L"\xD83D\xDE00 \x4FDD")) == "\xF0\x9F\x98\x80 \xE4\xBF\x9D", "and every other name as it is");
#endif
    std::printf("data folder: %s\n", qilin::utf8_path(got).c_str());
    fs::current_path(previous);
    fs::remove_all(scratch, ec);
    return failures ? 1 : 0;
}
