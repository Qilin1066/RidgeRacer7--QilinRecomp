#include "texture_packs.hpp"
#include "qilin/host/image.hpp"
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
namespace {
std::mutex mutex;
std::condition_variable changed;
bool entered = false, released = false;
unsigned saves = 0;
}
namespace qilin::host {
bool load_png(const std::filesystem::path&, uint32_t&, uint32_t&, std::vector<uint32_t>&, std::string&) { return false; }
NewPng save_new_png(const std::filesystem::path&, uint32_t, uint32_t, const uint32_t*, std::string&) {
    std::unique_lock lock(mutex);
    ++saves; entered = true; changed.notify_all();
    changed.wait(lock, [] { return released; });
    return NewPng::written;
}
}
int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    if (argc != 2) return 2;
    const auto root = fs::absolute(argv[1]).lexically_normal();
    if (root.parent_path() != fs::current_path() || !root.filename().string().starts_with("packs-shutdown-")) return 2;
    fs::create_directories(root);
    struct Cleanup { fs::path root; ~Cleanup() { std::error_code ec; fs::remove_all(root,ec); } } cleanup{root};
    auto packs = std::make_unique<rr7::TexturePacks>();
    struct Release { ~Release() { std::lock_guard lock(mutex); released = true; changed.notify_all(); } } unblock;
    packs->configure({},root); (void)packs->update();
    packs->dump(rr7::pack_name(1, 1, 1),1,1,{0xffffffff});
    { std::unique_lock lock(mutex); if (!changed.wait_for(lock,5s,[] { return entered; })) return 2; }
    packs->dump(rr7::pack_name(1, 1, 2),1,1,{0xffffffff});
    packs->dump(rr7::pack_name(1, 1, 3),1,1,{0xffffffff});
    // Give shutdown time to join its blocked worker, then let the image write finish.
    std::thread release([] { std::this_thread::sleep_for(250ms); std::lock_guard lock(mutex); released = true; changed.notify_all(); });
    packs.reset(); release.join();
    if (saves != 3) { std::fprintf(stderr,"shutdown lost %u queued texture dumps\n",3-saves); return 1; }
    return 0;
}
