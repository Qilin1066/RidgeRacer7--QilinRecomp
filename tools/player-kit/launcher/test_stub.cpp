// Child-process stand-ins for the launcher's build test (launcher_build_test):
// the recompiler (`identify`, `lift`, and `sub`, a second step's tool), the
// compiler (`--version`, `-c`, linking) and the game (a path that exists, or
// `--data <folder> --fullscreen`). No game data or code. Windows, Linux and
// macOS; as the compiler, a leading "c++" (zig's) is skipped. Self-contained:
// it needs nothing from the project the launcher folder is copied into.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

// A UTF-8 argument as the system's path.
fs::path native(const std::string& utf8) {
#if defined(_WIN32)
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), n);
    return fs::path(wide);
#else
    return fs::path(utf8);
#endif
}

// The arguments as UTF-8 (Windows: from the UTF-16 command line).
std::vector<std::string> arguments(int argc, char** argv) {
    std::vector<std::string> out;
#if defined(_WIN32)
    (void)argc;
    (void)argv;
    int n = 0;
    wchar_t** wide = CommandLineToArgvW(GetCommandLineW(), &n);
    for (int i = 0; wide && i < n; ++i) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(static_cast<std::size_t>(bytes > 0 ? bytes - 1 : 0), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, s.data(), bytes, nullptr, nullptr);
        out.push_back(std::move(s));
    }
    if (wide) LocalFree(wide);
#else
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
#endif
    return out;
}

// One line appended to work/tool-calls.txt (the current folder). Compiles run
// side by side: an append by the system is atomic (the C runtime's seeks to
// the end, then writes, and can lose lines).
bool record(const char* what) {
    const std::string line = std::string(what) + "\n";
#if defined(_WIN32)
    const HANDLE log = CreateFileW(L"tool-calls.txt", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(log, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(log);
    return ok != 0;
#else
    const int log = open("tool-calls.txt", O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (log < 0) return false;
    const bool ok = write(log, line.data(), line.size()) == static_cast<ssize_t>(line.size());
    close(log);
    return ok;
#endif
}

std::string read_all(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// The kit's folder from work/ (a download of one game) or work/<game>/ (of several).
fs::path kit_folder() {
    std::error_code ec;
    return fs::is_directory("../kit", ec) ? fs::path("../kit") : fs::path("../../kit");
}

void delay_build_stage(std::string_view stage) {
    const char* delayed = std::getenv("QILIN_STUB_DELAY_STAGE");
    if (!delayed || stage != delayed) return;
    std::ofstream("stage-ready") << stage;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!fs::exists("stage-release") && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// qilin identify's contract (ADOPTING.md), answered from the input's text (a
// folder's identity.txt): "right", "wrong", "liar" (says ok, exits 3),
// "for:<build>" (right for `--build <build>`, else that build, which isn't
// the one wanted), or anything else (unreadable).
int identify(const fs::path& input, const std::string& build) {
    std::error_code ec;
    const auto identity = fs::is_directory(input, ec) ? input / "identity.txt" : input;
    std::string text = read_all(identity);
    // A sheet, `FILE "<track>" BINARY`: answered from its track's text, as a disc is read from its tracks.
    if (text.starts_with("FILE \"")) {
        const std::size_t end = text.find('"', 6);
        if (end != std::string::npos) text = read_all(identity.parent_path() / text.substr(6, end - 6));
    }
    if (text.starts_with("for:")) {
        std::string is = text.substr(4);
        while (!is.empty() && (is.back() == '\n' || is.back() == '\r')) is.pop_back();
        if (is == build) {
            std::printf("{\"ok\": true, \"title\": \"%s\", \"id\": \"X-1\", \"version\": \"1\", \"message\": \"This is %s: the right one.\"}\n",
                        is.c_str(), is.c_str());
            return 0;
        }
        std::printf("{\"ok\": false, \"title\": \"%s\", \"id\": \"X-2\", \"version\": \"2\", \"message\": \"This is %s, not %s.\"}\n",
                    is.c_str(), is.c_str(), build.c_str());
        return 3;
    }
    if (text == "identify trailing") {
        std::printf("{\"ok\":true,\"title\":\"Wrong\"}\nfinished\n");
        return 0;
    }
    if (text == "identify invalid field") {
        std::printf("{\"ok\":true,\"title\":12}\n");
        return 0;
    }
    if (text == "identify invalid exit") {
        std::printf("{\"ok\":true,\"title\":\"Unverified\"}\n");
        return 3;
    }
    if (text == "identify oversized") {
        std::string padding((1 << 20) + 1, ' ');
        std::printf("%s{\"ok\":true}\n", padding.c_str());
        return 0;
    }
    if (text == "identify external requirement")
        text = fs::is_regular_file(input.parent_path() / "optional-fonts.ready", ec) ? "right" : "wrong";
    if (text.starts_with("right")) {
        std::printf("{\"ok\": true, \"title\": \"Fixture (World)\", \"id\": \"T-0\", \"version\": \"1.000\", "
                    "\"message\": \"This is Fixture (World), T-0 version 1.000: the right one.\"}\n");
        if (text == "right delayed") {
            std::fflush(stdout);
            const auto folder = input.parent_path();
            std::ofstream(folder / "identify-ready") << "ready";
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!fs::exists(folder / "identify-resume")) {
                if (std::chrono::steady_clock::now() >= deadline) return 2;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        return 0;
    }
    if (text.starts_with("wrong")) {
        std::printf("{\"ok\": false, \"title\": \"Other Game (Europe)\", \"id\": \"T-1\", \"version\": \"1.050\", "
                    "\"message\": \"This is Other Game (Europe). This download is for Fixture (World), T-0 version 1.000.\"}\n");
        return 3;
    }
    if (text.starts_with("liar")) {
        std::printf("{\"ok\": true, \"title\": \"\", \"id\": \"\", \"version\": \"\", \"message\": \"\"}\n");
        return 3;
    }
    std::fprintf(stderr, "stub: nothing to read\n");
    std::printf("{\"ok\": false, \"title\": \"\", \"id\": \"\", \"version\": \"\", \"message\": \"Can't read it at all.\"}\n");
    return 2;
}

void write_synthetic_disc(const fs::path& data, bool whole);

// Stands in for Dolphin's DolphinTool: `extract -i <image> -o <out> -p DATA
// -q` makes <out>/DATA, a synthetic disc of two files (no game data), from
// what the image file says: "wiiimage" whole, "short" one file missing
// though it exits 0 (as DolphinTool does when a write fails), anything else
// an error.
int extract(const fs::path& image, const fs::path& out) {
    const std::string text = read_all(image);
    if (!text.starts_with("wiiimage") && !text.starts_with("short")) {
        std::fprintf(stderr, "Error: Unable to open disc image\n");
        return 1;
    }
    if (text == "wiiimage slow") std::this_thread::sleep_for(std::chrono::seconds(60));  // (the launcher's Stop ends it)
    write_synthetic_disc(out / "DATA", text.starts_with("wiiimage"));
    if (text == "wiiimage mutate") {
        const auto time = fs::last_write_time(image);
        std::ofstream(image, std::ios::binary | std::ios::trunc) << "wiiimage change";
        fs::last_write_time(image, time);
    }
    return 0;
}

// The synthetic disc both extractors make: sys (boot.bin naming FXTE01,
// main.dol, fst.bin), files/a.bin and (`whole`) files/d/b.bin.
void write_synthetic_disc(const fs::path& data, bool whole) {
    fs::create_directories(data / "sys");
    fs::create_directories(data / "files" / "d");
    std::ofstream(data / "sys" / "boot.bin", std::ios::binary) << "FXTE01 synthetic";
    std::ofstream(data / "sys" / "main.dol", std::ios::binary) << "synthetic dol";
    // fst.bin: the root (4 entries), a.bin (3 bytes), folder d, d/b.bin (5 bytes); big-endian words.
    const unsigned char fst[] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4,  0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 3,
                                 1, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 4,  0, 0, 0, 9, 0, 0, 0, 0, 0, 0, 0, 5,
                                 0, 'a', '.', 'b', 'i', 'n', 0, 'd', 0, 'b', '.', 'b', 'i', 'n', 0};
    std::ofstream(data / "sys" / "fst.bin", std::ios::binary).write(reinterpret_cast<const char*>(fst), sizeof fst);
    std::ofstream(data / "files" / "a.bin", std::ios::binary) << "abc";
    if (whole) std::ofstream(data / "files" / "d" / "b.bin", std::ios::binary) << "bbbbb";
}

// Stands in for the kit's own extractor (extract_disc_images): `extract
// <image> --out <folder>` makes a synthetic disc folder (identity.txt
// "right", default.xbe) from an image saying "xboximage"; anything else is
// an error.
int kit_extract(const fs::path& image, const fs::path& out) {
    const std::string text = read_all(image);
    // native_images: "nativeimage" read as the synthetic disc, "wiiimage"
    // (encrypted) declined with exit 4, for DolphinTool.
    if (text.starts_with("nativeimage")) {
        write_synthetic_disc(out, true);
        return 0;
    }
    if (text.starts_with("wiiimage")) {
        std::fprintf(stderr, "stub: an encrypted Wii disc image: Dolphin's disc tool reads it\n");
        return 4;
    }
    if (!text.starts_with("xboximage")) {
        std::fprintf(stderr, "stub: not a disc image\n");
        return 1;
    }
    fs::create_directories(out);
    std::ofstream(out / "identity.txt", std::ios::binary) << "right";
    std::ofstream(out / "default.xbe", std::ios::binary) << "synthetic xbe";
    return 0;
}

// A JSON string's contents: quotes, backslashes and control characters
// escaped (paths on Linux and macOS may hold any of them).
std::string json_escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\', out += c;
        else if (static_cast<unsigned char>(c) < 0x20) {
            char hex[8];
            std::snprintf(hex, sizeof hex, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
            out += hex;
        } else {
            out += c;
        }
    }
    return out;
}

// Stands in for `qilin library <folder> --json` (library_scan): every
// <name>.disc file in the folder is a disc of the game its text names.
int library(const fs::path& folder) {
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) {
        std::printf("{\"message\": \"That folder can't be read.\", \"discs\": []}\n");
        return 2;
    }
    if (fs::exists(folder / "delay-scan")) {
        std::ofstream(folder / "scan-ready") << "ready";
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!fs::exists(folder / "scan-release") && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (!fs::exists(folder / "scan-release")) return 2;
    }
    std::vector<std::pair<std::string, std::string>> found;
    for (const auto& entry : fs::directory_iterator(folder))
        if (entry.path().extension() == ".disc") {
            std::string game = read_all(entry.path());
            while (!game.empty() && (game.back() == '\n' || game.back() == '\r')) game.pop_back();
            const std::u8string path = fs::absolute(entry.path()).generic_u8string();
            found.emplace_back(game, std::string(path.begin(), path.end()));
        }
    std::sort(found.begin(), found.end());
    std::string out = "{\"message\": \"Found " + std::to_string(found.size()) + ".\", \"discs\": [";
    for (std::size_t i = 0; i < found.size(); ++i)
        out += (i ? ", " : "") + std::string("{\"game\": \"") + json_escaped(found[i].first) + "\", \"path\": \"" + json_escaped(found[i].second) + "\"}";
    std::printf("%s]}\n", out.c_str());
    return 0;
}

// A lifted file, written only when missing (qilin lift leaves unchanged output's timestamps).
void lifted(const fs::path& path, const char* text) {
    if (!fs::exists(path)) std::ofstream(path) << text;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args = arguments(argc, argv);
    const std::string self = args.empty() ? std::string() : args[0];
    if (args.size() >= 2 && args[1] == "c++") args.erase(args.begin() + 1);  // zig c++
    const std::size_t n = args.size();
    if (n >= 4 && args[1] == "--prepare-shaders") {
        std::error_code ec;
        const auto disk = native(args[2]);
        if (!fs::is_directory(disk, ec) || !fs::is_empty(disk, ec) || ec || !fs::exists(native(args[3]), ec)) return 7;
        std::printf("stub: empty shader disk and disc received\n");
        return 2;  // emulate a runner that cannot prepare shaders
    }
    if (n == 2 && args[1] == "--version") {
        delay_build_stage("version");
        // The test changes the "compiler" by changing what it says it is.
        const char* version = std::getenv("QILIN_STUB_COMPILER");
        std::printf("stub clang version %s\n", version ? version : "1");
        return 0;
    }
    if (n == 2 && args[1] == "--test-output") {
        std::fputs("stdout\n", stdout);
        std::fflush(stdout);
        std::fputs("stderr\n", stderr);
        return 0;
    }
    if (n == 9 && args[1] == "extract" && args[2] == "-i" && args[4] == "-o" && args[6] == "-p" && args[7] == "DATA" && args[8] == "-q")
        return extract(native(args[3]), native(args[5]));
    if (n == 5 && args[1] == "extract" && args[3] == "--out") return kit_extract(native(args[2]), native(args[4]));
    if (n == 4 && args[1] == "library" && args[3] == "--json") return library(native(args[2]));
    if (n >= 4 && args[1] == "identify" && args[3] == "--json") {
        delay_build_stage("identify");
        return identify(native(args[2]), n >= 6 && args[4] == "--build" ? args[5] : "");
    }
    if (n == 7 && args[1] == "lift" && args[3] == "--out" && args[5] == "--files") {
        if (!fs::exists(native(args[2]))) return 7;
        delay_build_stage("lift");
        if (std::getenv("QILIN_STUB_MUTATE_LIFT_INPUT")) {
            std::ofstream changed(native(args[2]), std::ios::binary | std::ios::app);
            if (!(changed << " changed during lift")) return 7;
        }
        const fs::path dir = native(args[4]);
        fs::create_directories(dir);
        lifted(dir / "fixture.cpp", "// fixture\n");
        lifted(dir / "table.cpp", "// fixture table\n");
        lifted(dir / "functions.hpp", "// fixture\n");
        // runner_lib's contract: the lift names the game it lifted.
        if (const char* game = std::getenv("QILIN_STUB_LIFT_GAME")) std::ofstream(dir / "lift-game.txt", std::ios::binary) << game << "\n";
        return record("lift") ? 0 : 6;
    }
    // A second step: its output in a subfolder of gen, its last argument one
    // with a space (the launcher's quoting kept it whole).
    if (n == 6 && args[1] == "sub" && args[3] == "--out") {
        if (!fs::exists(native(args[2]))) return 7;
        if (args[5] != "--note=two words") return 8;
        const fs::path dir = native(args[4]);
        fs::create_directories(dir);
        lifted(dir / "extra.cpp", "// fixture, in a subfolder\n");
        lifted(dir / "extra.hpp", "// fixture\n");
        return record("sub") ? 0 : 6;
    }
    // Stand in for the compiler.
    bool compile = false;
    std::string output;
    std::vector<std::string> objects;
    for (std::size_t i = 1; i < n; ++i) {
        const std::string& arg = args[i];
        if (arg == "-c") compile = true;
        if (arg == "-o" && i + 1 < n) output = args[++i];
        else if (arg.ends_with(".o")) objects.push_back(arg);
    }
    if (!output.empty()) {
        delay_build_stage(compile ? "compile" : "link");
        if (!record(compile ? "compile" : "link")) return 6;
        const fs::path target = native(output);
        if (compile) {
            fs::create_directories(target.parent_path());
            std::ofstream object(target, std::ios::binary);
            if (std::getenv("QILIN_STUB_EMPTY_COMPILE")) return 0;
            if (std::getenv("QILIN_STUB_DISK_FULL")) {  // as clang says it when the drive fills up mid-build
                std::fprintf(stderr, "error: unable to open output file '%s': 'No space left on device'\n", output.c_str());
                return 1;
            }
            std::ifstream header(kit_folder() / "include" / "stub.hpp", std::ios::binary);
            object << header.rdbuf();
            return object ? 0 : 3;
        }
        if (std::getenv("QILIN_STUB_EMPTY_LINK")) {
            std::ofstream empty(target, std::ios::binary);
            return 0;
        }
        fs::copy_file(native(self), target, fs::copy_options::overwrite_existing);
        std::error_code runnable;
        fs::permissions(target, fs::perms::owner_exec, fs::perm_options::add, runnable);
        // PE, ELF and Mach-O all run with data after them. It makes stale/fresh
        // links observable while retaining a runnable native child for the
        // argument-quoting check.
        std::ofstream executable(target, std::ios::binary | std::ios::app);
        for (const auto& name : objects) {
            std::ifstream object(native(name), std::ios::binary);
            if (!object) return 4;
            executable << object.rdbuf();
        }
        const auto archive_path = fs::directory_iterator(kit_folder() / "lib")->path();
        std::ifstream archive(archive_path, std::ios::binary);
        executable << archive.rdbuf();
        return executable ? 0 : 4;
    }
    // The game: what it was given, beside itself.
    std::string launched;
    if (n == 2 && fs::exists(native(args[1]))) launched = args[1];
    else if (n == 4 && args[1] == "--data" && fs::is_directory(native(args[2])) && args[3] == "--fullscreen") launched = args[2];
    if (!launched.empty()) {
#if defined(_WIN32)
        if (const wchar_t* save = _wgetenv(L"QILIN_SAVE_DIR"); save && *save) {
            const std::u8string path = fs::path(save).u8string();
            std::ofstream(native(self).parent_path() / "save-dir.txt", std::ios::binary)
                << std::string(path.begin(), path.end());
        }
#endif
        std::ofstream log(native(self).parent_path() / "launched.txt", std::ios::binary);
        log << launched;
        return log ? 0 : 5;
    }
    return 2;
}
