// The data folder's lock (host/include/qilin/host/paths.hpp): taken once, refused to a second taker while held (the
// second open of the lock file is what another copy of the game would make), given up and taken again. Billy Hatcher's.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#if defined(_WIN32)
#include <process.h>
#endif

#include "qilin/host/paths.hpp"
#include "qilin/path.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
}  // namespace

int main(int argc, char** argv) {
    // (Another copy of the game, on the folder named in the environment: whether it is kept out.)
    if (argc > 1 && std::string(argv[1]) == "other") return qilin::host::lock_user_folder(0) ? 1 : 0;
    const auto root = std::filesystem::temp_directory_path() / (argc > 1 ? "ridgeracer7_long_lock_test" : "ridgeracer7_folder_lock_test");
    auto dir = root;
#if defined(_WIN32)
    if (argc > 1) {
        // The folder itself is a valid traditional path. Its lock filename takes it over the limit.
        while (dir.native().size() < 200) dir /= L"long save folder";
        if (dir.native().size() < 249) dir /= std::wstring(250 - dir.native().size() - 1, L'x');
    }
    auto native_root = root;
    auto native_dir = dir;
    const auto prefix = [](std::filesystem::path path) {
        const auto name = path.make_preferred().native();
        return std::filesystem::path(name.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + name.substr(2) : L"\\\\?\\" + name);
    };
    if (argc > 1) {
        native_root = prefix(root);
        native_dir = prefix(dir);
    }
    _wputenv_s(L"RIDGERACER7_SAVE_DIR", dir.c_str());
#else
    const auto& native_root = root;
    const auto& native_dir = dir;
    setenv("RIDGERACER7_SAVE_DIR", dir.c_str(), 1);
#endif
    check(qilin::plain_path(qilin::host::user_folder()) == dir, "the folder is RIDGERACER7_SAVE_DIR's");
    check(qilin::host::lock_user_folder(0), "the first taker gets the lock");
    check(std::filesystem::exists(native_dir / "ridgeracer7.lock"), "the lock is ridgeracer7.lock in the folder");
    check(!qilin::host::lock_user_folder(0), "a second taker is refused while it's held");
    check(!qilin::host::lock_user_folder(200), "and still refused after waiting");
#if defined(_WIN32)
    // The same folder as Windows' two forms name it: another copy is kept out by either, whichever the first was started with.
    const auto other_started = [&](const std::filesystem::path& folder) {
        _wputenv_s(L"RIDGERACER7_SAVE_DIR", folder.c_str());
        return _wspawnl(_P_WAIT, std::filesystem::path(argv[0]).c_str(), L"folder_lock_test", L"other", nullptr);
    };
    check(other_started(dir) == 0, "another copy is kept out by the folder's plain name");
    check(other_started(prefix(dir)) == 0, "and by the one without the length limit");
#endif
    qilin::host::unlock_user_folder();
#if defined(_WIN32)
    check(other_started(dir) == 1 && other_started(prefix(dir)) == 1, "and let in by both once it is let go");
    check(!std::filesystem::exists(native_dir / "ridgeracer7.lock"), "let go, ridgeracer7.lock is gone (none left behind after a run)");
#endif
    check(qilin::host::lock_user_folder(0), "once let go, it can be taken again");
    qilin::host::unlock_user_folder();
    std::error_code ec;
    std::filesystem::remove_all(native_root, ec);
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
