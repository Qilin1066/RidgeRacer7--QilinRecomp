#include "qilin/host/image.hpp"
// Exercise the real worker with deterministic blocking image I/O.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#include "texture_packs.hpp"

namespace {
std::mutex mutex;
std::condition_variable changed;
bool first_entered = false, release_first = false, barrier_entered = false;
unsigned reads = 0;
std::string first_name, barrier_name;
}

namespace qilin::host {
bool load_png(const std::filesystem::path& file, uint32_t& width, uint32_t& height, std::vector<uint32_t>& pixels, std::string&) {
    std::unique_lock lock(mutex);
    ++reads;
    if (file.filename().string() == first_name) {
        first_entered = true; changed.notify_all();
        changed.wait(lock, [] { return release_first; });
    }
    if (file.filename().string() == barrier_name) { barrier_entered = true; changed.notify_all(); }
    width = height = 1; pixels = {0xffffffff};
    return true;
}
bool save_png(const std::filesystem::path&, uint32_t, uint32_t, const uint32_t*, std::string&) { return true; }
NewPng save_new_png(const std::filesystem::path& file, uint32_t width, uint32_t height, const uint32_t* pixels, std::string& error) {
    return save_png(file, width, height, pixels, error) ? NewPng::written : NewPng::failed;
}

}

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    if (argc != 2) return 2;
    const auto root = fs::absolute(argv[1]).lexically_normal();
    if (root.parent_path() != fs::current_path() || !root.filename().string().starts_with("packs-queue-")) return 2;
    std::error_code ec;
    fs::remove_all(root, ec);
    struct Cleanup { fs::path root; ~Cleanup() { std::error_code e; fs::remove_all(root,e); } } cleanup{root};
    fs::create_directories(root / "load");
    for (unsigned i = 1; i <= 4; ++i) std::ofstream(root / "load" / rr7::pack_name(1,1,i)) << "mock image";
    first_name = rr7::pack_name(1,1,1); barrier_name = rr7::pack_name(1,1,4);
    int failures = 0;
    rr7::TexturePacks packs;
    // This guard unblocks I/O even if an assertion fails, before joining the worker.
    struct Release { ~Release() { std::lock_guard lock(mutex); release_first = true; changed.notify_all(); } } release;
    packs.configure(root / "load", root / "dump-a"); (void)packs.update();
    (void)packs.replacement(first_name, false);
    {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock,5s,[] { return first_entered; })) return 2;
    }
    (void)packs.replacement(rr7::pack_name(1,1,2), false);
    (void)packs.replacement(rr7::pack_name(1,1,3), false);
    packs.reload(); (void)packs.update();
    (void)packs.replacement(barrier_name, false);
    {
        std::unique_lock lock(mutex);
        release_first = true; changed.notify_all();
        if (!changed.wait_for(lock,5s,[] { return barrier_entered; })) return 2;
        if (reads != 2) { ++failures; std::fprintf(stderr,"reload decoded %u images, including obsolete queued jobs\n", reads); }
    }
    packs.dump(first_name,1,1,{0xffffffff});
    packs.configure(root / "load", root / "dump-b"); (void)packs.update();
    if (!packs.want_dump(first_name)) { ++failures; std::fprintf(stderr,"changing dump folder suppressed its first texture\n"); }
    return failures ? 1 : 0;
}
