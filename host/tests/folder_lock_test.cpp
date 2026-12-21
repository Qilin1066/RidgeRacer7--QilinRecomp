// The data folder's lock (host/include/qilin/host/paths.hpp): taken once, refused to a second taker while held (the
// second open of the lock file is what another copy of the game would make), given up and taken again. Billy Hatcher's.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "qilin/host/paths.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
}  // namespace

int main(int argc, char**) {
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
    check(qilin::host::user_folder() == dir, "the folder is RIDGERACER7_SAVE_DIR's");
    check(qilin::host::lock_user_folder(0), "the first taker gets the lock");
    check(std::filesystem::exists(native_dir / "ridgeracer7.lock"), "the lock is ridgeracer7.lock in the folder");
    check(!qilin::host::lock_user_folder(0), "a second taker is refused while it's held");
    check(!qilin::host::lock_user_folder(200), "and still refused after waiting");
    qilin::host::unlock_user_folder();
#if defined(_WIN32)
    check(!std::filesystem::exists(native_dir / "ridgeracer7.lock"), "let go, ridgeracer7.lock is gone (none left behind after a run)");
#endif
    check(qilin::host::lock_user_folder(0), "once let go, it can be taken again");
    qilin::host::unlock_user_folder();
    std::error_code ec;
    std::filesystem::remove_all(native_root, ec);
    std::puts(g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
