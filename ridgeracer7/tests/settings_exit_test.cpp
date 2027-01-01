// The settings written by the file worker while the program is already on its way out of main: its statics are destroyed on the
// main thread then, and the worker, which never is, goes on. What a save uses must still be there (the settings menu's layout
// test crashed so, now and then: what the settings file was last seen to hold, and the folders looked through for abandoned
// temporaries, had been let go of under the save).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "qilin/host/file_worker.hpp"
#include "qilin/rt/report.hpp"
#include "settings.hpp"

namespace {
std::atomic<bool> g_statics_gone{false};

// This file is linked first: its static is made before every other, and destroyed after them.
struct Last {
    std::filesystem::path folder;
    ~Last() {
        if (folder.empty()) return;
        // (What was let go of is another's now, as in a program that goes on working.)
        std::vector<void*> blocks;
        for (size_t size = 32; size <= 512; size += 16)
            for (int i = 0; i < 64; ++i)
                if (void* const p = std::malloc(size)) std::memset(p, 0xdd, size), blocks.push_back(p);
        g_statics_gone = true;
        const bool done = qilin::host::wait_for_files(std::chrono::seconds(20));
        const bool saved = std::filesystem::exists(folder / "ridgeracer7.ini.edited");
        for (void* const p : blocks) std::free(p);
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
        if (done && saved) {
            std::puts("ok: the settings are saved after main has returned");
            return;
        }
        std::puts(done ? "FAIL what the settings file was last seen to hold is forgotten by a save at the exit" : "FAIL the save didn't end");
        std::fflush(stdout);
        std::_Exit(1);
    }
} g_last;
}  // namespace

int main() {
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / ("rr7_settings_exit_test_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(folder);
    g_last.folder = folder;
    rr7::Settings settings = rr7::default_settings();
    // (The log's thread and its exit handler are there first, as in the game: made during the exit they would wait for its end.)
    qilin::rt::log("the settings are saved as the program ends");
    if (!rr7::save_settings(folder, settings)) return std::puts("FAIL the settings can't be saved"), 1;
    // Edited by hand since: the next save keeps that version aside, which it knows from what it saw.
    std::ofstream(rr7::settings_file(folder), std::ios::app) << "# the player's own line\n";
    settings.fullscreen = !settings.fullscreen;
    qilin::host::file_worker().post([folder, settings] {
        while (!g_statics_gone) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        (void)rr7::save_settings(folder, settings);
    });
    return 0;
}
