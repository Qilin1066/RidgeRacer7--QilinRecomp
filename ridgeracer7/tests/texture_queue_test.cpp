// Exercise the real worker with deterministic blocking image I/O.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "texture_packs.hpp"
#include "qilin/host/image.hpp"

namespace {
std::mutex mutex;
std::condition_variable changed;
bool first_entered = false, release_first = false, barrier_entered = false, slow_entered = false, release_slow = false;
bool dump_threw = false;
unsigned reads = 0;
std::vector<std::string> read_order;
// (Dumps, by names of the packs' form: no other is written.)
const std::string good_name = rr7::pack_name(1, 1, 0x60d), dropped_name = rr7::pack_name(1, 1, 0xd20), failed_name = rr7::pack_name(1, 1, 0xfa1),
                  after_failure_name = rr7::pack_name(1, 1, 0xaf7);
std::string first_name, barrier_name;
std::string corrupt_name;
const std::string slow_name = rr7::pack_name(1, 1, 0x510);  // (its write waits for release_slow)
std::vector<std::filesystem::path> writes;
}

namespace qilin::host {
bool load_png(const std::filesystem::path& file, uint32_t& width, uint32_t& height, std::vector<uint32_t>& pixels, std::string& error) {
    std::unique_lock lock(mutex);
    ++reads;
    read_order.push_back(file.filename().string());
    if (file.filename().string() == first_name) {
        first_entered = true; changed.notify_all();
        changed.wait(lock, [] { return release_first; });
    }
    if (file.filename().string() == barrier_name) { barrier_entered = true; changed.notify_all(); }
    if (file.filename().string() == corrupt_name) {
        error = "fixture is corrupt";
        return false;
    }
    if (file.filename().string().starts_with("16x16_")) {  // (a replacement larger than the GPU's images, below)
        width = height = 16;
        pixels.assign(256, 0xffffffffu);
        return true;
    }
    if (file.filename().string().starts_with("6x2_")) {
        width = 6;
        height = 2;
        pixels.assign(12, 0xffffffffu);
        return true;
    }
    width = height = 1;
    pixels = {file.parent_path().filename() == "load" ? 0xffffffffu : 0xff000000u};
    return true;
}
NewPng save_new_png(const std::filesystem::path& path, uint32_t, uint32_t, const uint32_t*, std::string&) {
    std::unique_lock lock(mutex);
    if (path.filename() == failed_name && !dump_threw) {
        dump_threw = true;
        throw std::filesystem::filesystem_error("the fixture's first write failed", std::make_error_code(std::errc::io_error));
    }
    if (path.filename() == slow_name) {
        slow_entered = true, changed.notify_all();
        changed.wait(lock, [] { return release_slow; });
    }
    writes.push_back(path.filename());
    changed.notify_all();
    return NewPng::written;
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
    for (unsigned i = 1; i <= 4; ++i) std::ofstream(root / "load" / rr7::pack_name(1,1,i).text()) << "mock image";
#ifdef _WIN32
    const auto unreadable_name = root / "load" / (std::wstring(1, static_cast<wchar_t>(0xd800)) + L".png");
    if (std::ofstream invalid{unreadable_name}; invalid) invalid.put('x');
    const auto unreadable_folder = root / "load" / std::wstring(1, static_cast<wchar_t>(0xd801));
    if (fs::create_directory(unreadable_folder, ec)) std::ofstream(unreadable_folder / "misnamed.png").put('x');
#endif
    first_name = rr7::pack_name(1,1,1); barrier_name = rr7::pack_name(1,1,4);
    int failures = 0;
    rr7::TexturePacks packs(1);  // (one worker, so that what waits behind a slow file is known)
    if (packs.workers() != 0) { ++failures; std::fprintf(stderr, "a worker was started with no pack to read\n"); }
    // This guard unblocks I/O even if an assertion fails, before joining the worker.
    struct Release { ~Release() { std::lock_guard lock(mutex); release_first = release_slow = true; changed.notify_all(); } } release;
    const auto wait_for_index = [&](const std::string& name) {
        for (const auto until = std::chrono::steady_clock::now() + 5s; std::chrono::steady_clock::now() < until;) {
            (void)packs.update();
            if (packs.has(name)) return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    };
    packs.configure(root / "load", root / "dump-a"); (void)packs.update();
    if (!wait_for_index(first_name)) return 2;
    (void)packs.replacement(first_name, false);
    {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock,5s,[] { return first_entered; })) return 2;
    }
    (void)packs.replacement(rr7::pack_name(1,1,2), false);
    (void)packs.replacement(rr7::pack_name(1,1,3), false);
    const std::string obsolete_name = rr7::pack_name(1, 1, 99);
    fs::create_directories(root / "obsolete");
    std::ofstream(root / "obsolete" / obsolete_name) << "mock obsolete image";
    packs.configure(root / "obsolete", root / "dump-a"); (void)packs.update();
    packs.configure(root / "load", root / "dump-a"); (void)packs.update();
    packs.reload(); (void)packs.update();
    {
        std::lock_guard lock(mutex);
        release_first = true; changed.notify_all();
    }
    if (!wait_for_index(barrier_name)) return 2;
    if (packs.has(obsolete_name)) { ++failures; std::fprintf(stderr, "a superseded texture pack index was published\n"); }
    (void)packs.replacement(barrier_name, false);
    {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock,5s,[] { return barrier_entered; })) return 2;
        if (reads != 2) { ++failures; std::fprintf(stderr,"reload decoded %u images, including obsolete queued jobs\n", reads); }
    }
    packs.dump(first_name,1,1,{0xffffffff});
    packs.configure(root / "load", root / "dump-b"); (void)packs.update();
    if (!packs.want_dump(first_name)) { ++failures; std::fprintf(stderr,"changing dump folder suppressed its first texture\n"); }

    const auto check = [&](bool ok, const char* text) {
        if (!ok) { ++failures; std::fprintf(stderr, "%s\n", text); }
    };
    uint32_t w = 3, h = 7;
    uint64_t hash = 83;
    for (const char* invalid : {"-1x1_0000000000000001.png", "0x1_0000000000000001.png",
                                "1x1_0000000000000001 .png", "1x1_0000000000000001.png "}) {
        check(!rr7::pack_hash(invalid, w, h, hash) && w == 3 && h == 7 && hash == 83, "invalid pack name changed its output");
    }
    check(rr7::pack_hash("00001x02_000000000000000A.PNG", w, h, hash) && w == 1 && h == 2 && hash == 10,
          "valid alternate pack name could not be read");
    check(rr7::pack_hash("1x2_000000000000000a.Png", w, h, hash), "PNG extensions are accepted regardless of capitalization");
    std::vector<uint32_t> mip_pixels{0xff000000, 0xffffffff, 0xff000000, 0xffffffff};
    const auto before = mip_pixels;
    check(!rr7::mip_chain(mip_pixels, 4, 1, 4) && !rr7::mip_chain(mip_pixels, 3, 1, 1) && mip_pixels == before,
          "invalid replacement mip geometry modified pixels");
    check(rr7::mip_chain(mip_pixels, 4, 1, 3) && mip_pixels.size() == 7 &&
          mip_pixels[4] == 0xff808080 && mip_pixels[5] == mip_pixels[4] && mip_pixels[6] == mip_pixels[4],
          "the rectangular replacement mip chain was incorrect");
    std::vector<uint32_t> color_rows{0x00112233, 0x10213243, 0xff0000ff, 0x0000ff00, 0xf1020304, 0xf1020304,
                                    0x20314253, 0x30415263, 0x8000ff11, 0x00ff0022, 0xf1020304, 0xf1020304};
    check(rr7::mip_chain(color_rows, 6, 2, 2) && color_rows.size() == 15 &&
          color_rows[12] == 0x18293a4b && color_rows[13] == 0x6040804d && color_rows[14] == 0xf1020304,
          "vector mip pixels and scalar tail must round every channel independently");
    std::vector<uint32_t> odd_columns{0, 0, 0xffffffffu};
    check(rr7::mip_chain(odd_columns, 3, 1, 2) && odd_columns.back() == 0x55555555u,
          "a 3x1 mip must include the last column in its pixel average");
    std::vector<uint32_t> odd_rows{0, 0, 0xffffffffu, 0, 0};
    check(rr7::mip_chain(odd_rows, 1, 5, 3) && odd_rows[5] == 0x33333333u &&
          odd_rows[6] == 0x33333333u && odd_rows[7] == 0x33333333u,
          "a 1x5 mip must split the middle row evenly between the two output pixels");

    const std::string duplicate = rr7::pack_name(1, 1, 6);
    {
        std::lock_guard lock(mutex);
        corrupt_name = rr7::pack_name(1, 1, 5);
    }
    fs::create_directories(root / "load" / "nested");
    std::ofstream(root / "load" / corrupt_name) << "mock corrupt image";
    std::ofstream(root / "load" / "nested" / duplicate) << "mock conflicting image";
    std::ofstream(root / "load" / duplicate) << "mock winning image";
    packs.reload(); (void)packs.update();
    if (!wait_for_index(duplicate)) return 2;
    (void)packs.replacement(corrupt_name, false);
    (void)packs.replacement(duplicate, false);
    for (const auto until = std::chrono::steady_clock::now() + 5s;
         !packs.ready(duplicate) && std::chrono::steady_clock::now() < until;) {
        std::this_thread::sleep_for(1ms);
        (void)packs.update();
    }
    const auto* winner = packs.replacement(duplicate, false);
    check(winner && winner->pixels.front() == 0xffffffffu,
          "duplicate selection ignored the root file, or the corrupt file stopped the worker");
    check(!packs.ready(corrupt_name), "corrupt replacement was used for drawing");
    check(!packs.has(corrupt_name) && packs.has(duplicate), "a replacement that can't be read is still looked for at every draw");
    const auto generation_before_dump_change = packs.generation();
    packs.configure(root / "load", root / "dump-c");
    check(packs.update() && packs.generation() != generation_before_dump_change,
          "changing the dump path did not notify the renderer");
    check(packs.ready(duplicate) && packs.replacement(duplicate, false) == winner,
          "changing only the dump path discarded a ready replacement");
    packs.dump("../outside.png", 1, 1, {0xffffffffu});
    packs.dump(rr7::pack_name(2, 2, 0x5), 2, 2, {0xffffffffu});
    packs.dump(good_name, 1, 1, {0xffffffffu});
    {
        std::unique_lock lock(mutex);
        const auto wrote = [](const std::string& name) {
            for (const auto& path : writes) if (path == name) return true;
            return false;
        };
        if (!changed.wait_for(lock, 5s, [&] { return wrote(good_name); })) return 2;
        check(!wrote("outside.png") && !wrote(rr7::pack_name(2, 2, 0x5)), "invalid texture dump reached the image encoder");
    }
    // A dump dropped while 64 MB waited to be written is tried again once the writer has caught up, once: its texture
    // stays cached, so it was never decoded again and never dumped.
    constexpr uint32_t dump_width = 4096;
    constexpr uint32_t half_backlog_height = 2048;  // 32 MiB of RGBA pixels
    constexpr uint32_t slow_height = 2112;  // 33 MiB keeps retries above the low-water mark
    packs.dump(slow_name, dump_width, slow_height, std::vector<uint32_t>(size_t{dump_width} * slow_height));
    {
        std::unique_lock lock(mutex);
        if (!changed.wait_for(lock, 5s, [] { return slow_entered; })) return 2;
    }
    packs.dump(dropped_name, dump_width, half_backlog_height,
               std::vector<uint32_t>(size_t{dump_width} * half_backlog_height));  // 65 MiB in total exceeds the backlog
    check(packs.dumps_dropped() && !packs.retry_dump(dropped_name) && packs.want_dump(dropped_name),
          "a dump dropped while the writer was behind was taken as written, or tried again before it caught up");
    {
        std::unique_lock lock(mutex);
        release_slow = true, changed.notify_all();
        if (!changed.wait_for(lock, 5s, [&] { return std::find(writes.begin(), writes.end(), slow_name) != writes.end(); })) return 2;
    }
    bool retried = false;  // (the worker takes the written job's bytes off just after the write returns)
    for (const auto until = std::chrono::steady_clock::now() + 5s; !retried && std::chrono::steady_clock::now() < until;) {
        retried = packs.retry_dump(dropped_name);
        if (!retried) std::this_thread::sleep_for(1ms);
    }
    check(retried && !packs.retry_dump(dropped_name) && !packs.dumps_dropped(),
          "a dump dropped while the writer was behind wasn't tried again once it caught up, or was more than once");

    packs.dump(failed_name, 1, 1, {0xffffffffu});
    packs.dump(after_failure_name, 1, 1, {0xffffffffu});
    {
        std::unique_lock lock(mutex);
        check(changed.wait_for(lock, 5s, [] { return std::find(writes.begin(), writes.end(), after_failure_name) != writes.end(); }),
              "a texture dump exception stopped subsequent writes");
    }
    packs.reload(); (void)packs.update();
    check(packs.want_dump(failed_name), "reload did not clear the failed dump marker");
    packs.dump(failed_name, 1, 1, {0xffffffffu});
    {
        std::unique_lock lock(mutex);
        check(changed.wait_for(lock, 5s, [] { return std::find(writes.begin(), writes.end(), failed_name) != writes.end(); }),
              "the failed dump did not succeed on retry");
    }

    // A replacement larger than the GPU's images is refused when read (its image couldn't be made).
    const std::string huge = rr7::pack_name(16, 16, 7), small = rr7::pack_name(1, 1, 8);
    std::ofstream(root / "load" / huge) << "mock huge image";
    std::ofstream(root / "load" / small) << "mock small image";
    packs.set_most_side(8);
    packs.reload(); (void)packs.update();
    if (!wait_for_index(small)) return 2;
    (void)packs.replacement(huge, false);
    (void)packs.replacement(small, false);
    for (const auto until = std::chrono::steady_clock::now() + 5s; !packs.ready(small) && std::chrono::steady_clock::now() < until;) {
        std::this_thread::sleep_for(1ms);
        (void)packs.update();
    }
    check(packs.ready(small) && !packs.ready(huge), "a replacement larger than the GPU's images was kept to draw");
    packs.set_most_side(0);

    const std::string rectangular = rr7::pack_name(6, 2, 9);
    std::ofstream(root / "load" / rectangular) << "mock rectangular image";
    packs.reload(); (void)packs.update();
    if (!wait_for_index(rectangular)) return 2;
    (void)packs.replacement(rectangular, true);
    for (const auto until = std::chrono::steady_clock::now() + 5s; !packs.ready(rectangular) && std::chrono::steady_clock::now() < until;) {
        std::this_thread::sleep_for(1ms);
        (void)packs.update();
    }
    const auto* mipped = packs.replacement(rectangular, true);
    check(mipped && mipped->levels == 3 && mipped->pixels.size() == 16,
          "a non-power-of-two replacement lost its 3x1 and 1x1 mip levels");

    // Past the budget, the replacements drawn longest ago are let go, and read again when next drawn.
    std::vector<std::string> kept;
    for (unsigned i = 0; i < 3; ++i) {
        kept.push_back(rr7::pack_name(1, 1, 20 + i));
        std::ofstream(root / "load" / kept.back()) << "mock image";
    }
    packs.set_budget(8);  // (two 1x1 replacements)
    packs.reload(); (void)packs.update();
    if (!wait_for_index(kept.front())) return 2;
    for (const std::string& name : kept) {
        (void)packs.replacement(name, false);
        for (const auto until = std::chrono::steady_clock::now() + 5s; !packs.ready(name) && std::chrono::steady_clock::now() < until;) {
            std::this_thread::sleep_for(1ms);
            (void)packs.update();
        }
        (void)packs.replacement(name, false);  // (drawn)
    }
    check(packs.held_bytes() <= 8 && !packs.ready(kept[0]) && packs.ready(kept[1]) && packs.ready(kept[2]),
          "the replacements kept went past their budget, or not the one drawn longest ago was let go");
    unsigned reads_before = 0;
    {
        std::lock_guard lock(mutex);
        reads_before = reads;
    }
    check(packs.replacement(kept[1], false) != nullptr, "the replacement to refresh was not ready");
    check(!packs.replacement(kept[0], false), "a replacement let go was still drawn");
    for (const auto until = std::chrono::steady_clock::now() + 5s; !packs.ready(kept[0]) && std::chrono::steady_clock::now() < until;) {
        std::this_thread::sleep_for(1ms);
        (void)packs.update();
    }
    {
        std::lock_guard lock(mutex);
        check(packs.ready(kept[0]) && reads == reads_before + 1, "a replacement let go wasn't read again when drawn again");
    }
    check(packs.ready(kept[1]) && !packs.ready(kept[2]), "using a replacement did not move it ahead of the oldest entry");

    // One let go for room before it was ever drawn: the texture waiting for it is told to look again, asks again, and gets it.
    packs.reload(); (void)packs.update();
    if (!wait_for_index(kept.front())) return 2;
    const auto read_in = [&](const std::string& name) {
        for (const auto until = std::chrono::steady_clock::now() + 5s; !packs.ready(name) && std::chrono::steady_clock::now() < until;) {
            std::this_thread::sleep_for(1ms);
            (void)packs.update();
        }
    };
    for (const std::string& name : kept) (void)packs.replacement(name, false), read_in(name);  // (none drawn)
    check(packs.held_bytes() <= 8 && packs.ready(kept[0]), "a replacement let go before it was drawn leaves its texture waiting for good");
    check(!packs.replacement(kept[0], false) && !packs.ready(kept[0]), "a replacement let go before it was drawn wasn't asked for again");
    read_in(kept[0]);
    check(packs.replacement(kept[0], false) != nullptr, "a replacement let go before it was drawn wasn't read again");

    std::ofstream(root / "blocked-dump") << "regular file";
    packs.configure(root / "load", root / "blocked-dump"); (void)packs.update();
    check(!packs.dumping() && !packs.want_dump(good_name), "an unusable dump directory stayed active");

    // With another worker allowed, a slow file doesn't hold up the next one: the second is started when it is needed.
    {
        std::lock_guard lock(mutex);
        first_entered = release_first = false;
    }
    {
        rr7::TexturePacks two(2);
        struct Unblock { ~Unblock() { std::lock_guard lock(mutex); release_first = true; changed.notify_all(); } } unblock;
        two.configure(root / "load", {}); (void)two.update();
        for (const auto until = std::chrono::steady_clock::now() + 5s; !two.has(first_name) && std::chrono::steady_clock::now() < until;) {
            std::this_thread::sleep_for(1ms);
            (void)two.update();
        }
        check(two.workers() == 1, "one search of the folder took more than one worker");
        (void)two.replacement(first_name, false);
        {
            std::unique_lock lock(mutex);
            if (!changed.wait_for(lock, 5s, [] { return first_entered; })) return 2;
        }
        const auto next = rr7::pack_name(1, 1, 2);
        (void)two.replacement(next, false);
        for (const auto until = std::chrono::steady_clock::now() + 5s; !two.ready(next) && std::chrono::steady_clock::now() < until;) {
            std::this_thread::sleep_for(1ms);
            (void)two.update();
        }
        check(two.ready(next) && !two.ready(first_name) && two.workers() == 2, "a replacement waited behind a slow one with a worker to spare");
    }
    // Of several asked for while one is read, the last first: what is drawn now, not what a menu left waiting.
    {
        rr7::TexturePacks order(1);
        {
            std::lock_guard lock(mutex);
            first_entered = release_first = false, read_order.clear();
        }
        order.configure(root / "load", {});
        for (const auto until = std::chrono::steady_clock::now() + 5s; !order.has(first_name) && std::chrono::steady_clock::now() < until; std::this_thread::sleep_for(1ms)) (void)order.update();
        (void)order.replacement(first_name, false);
        {
            std::unique_lock lock(mutex);
            if (!changed.wait_for(lock, 5s, [] { return first_entered; })) return 2;
        }
        for (const uint64_t n : {2u, 3u, 4u}) (void)order.replacement(rr7::pack_name(1, 1, n), false);
        std::unique_lock lock(mutex);
        release_first = true, changed.notify_all();
        for (const auto until = std::chrono::steady_clock::now() + 5s; read_order.size() < 4 && std::chrono::steady_clock::now() < until;) lock.unlock(), std::this_thread::sleep_for(1ms), lock.lock();
        const std::vector<std::string> newest_first{first_name, rr7::pack_name(1, 1, 4), rr7::pack_name(1, 1, 3), rr7::pack_name(1, 1, 2)};
        check(read_order == newest_first, "the replacement asked for last isn't read first");
    }
    return failures ? 1 : 0;
}
