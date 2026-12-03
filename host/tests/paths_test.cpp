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

int main() {
    namespace fs = std::filesystem;
    fs::path want = fs::temp_directory_path() / u8"qilin-paths-データ-Ærøskøbing-";
    want += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
#if defined(_WIN32)
    if (_wputenv_s(L"RIDGERACER7_SAVE_DIR", want.c_str()) != 0) return 2;
#else
    if (setenv("RIDGERACER7_SAVE_DIR", want.c_str(), 1) != 0) return 2;
#endif
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok" : "FAIL", what);
        if (!ok) ++failures;
    };
    const fs::path got = qilin::host::user_folder();
    check(got == want, "the data folder is the one RIDGERACER7_SAVE_DIR names");
    std::error_code ec;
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
    std::printf("data folder: %s\n", qilin::utf8_path(got).c_str());
    fs::remove_all(want, ec);
    return failures ? 1 : 0;
}
