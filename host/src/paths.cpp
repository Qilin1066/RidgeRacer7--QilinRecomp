// Where this port keeps what it writes (paths.hpp).
#include "qilin/host/paths.hpp"

#include <cstdio>
#include <cstdlib>
#include <system_error>

#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"

namespace qilin::host {

namespace {
// (The environment read as UTF-16 on Windows, qilin::env_path: a user name in any letters.)
std::filesystem::path user_data_base() {
#if defined(_WIN32)
    return env_path("LOCALAPPDATA");
#elif defined(__APPLE__)
    if (const auto home = env_path("HOME"); !home.empty()) return home / "Library" / "Application Support";
#else
    if (auto data = env_path("XDG_DATA_HOME"); !data.empty()) return data;
    if (const auto home = env_path("HOME"); !home.empty()) return home / ".local" / "share";
#endif
#if !defined(_WIN32)
    return {};
#endif
}

}  // namespace

std::filesystem::path user_folder() {
    static const std::filesystem::path folder = [] {
        std::filesystem::path p;
        std::error_code ec;
        if (const auto env = env_path("RIDGERACER7_SAVE_DIR"); !env.empty()) {
            p = env;
        } else {
            const std::filesystem::path base = user_data_base();
            if (base.empty()) die("can't find a folder for saves: no LOCALAPPDATA, HOME or XDG_DATA_HOME");
            p = base / "qilin" / "ridgeracer7";
        }
        std::filesystem::create_directories(p, ec);
        if (ec) die("can't create %s: %s", utf8_path(p).c_str(), ec.message().c_str());
        return p;
    }();
    return folder;
}

}  // namespace qilin::host
