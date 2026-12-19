// Texture packs, as the other Qilin recomps have them (Toy Commander's design): each of the game's textures is known by its
// size and a hash of what the game gave the RSX for it (its bytes, its format and its channels' remap: not its address),
// named "<width>x<height>_<hash>.png". With dumping on, each texture decoded is saved once a run to the dump folder under
// that name (a file already there is kept); PNG files so named in the load folder, or in folders in it, are drawn in their
// textures' place, at any size (mipmapped where the original is and the replacement's sides are powers of two). Files are
// read, decoded and given their levels, and dumps written, on a thread of their own: a frame never waits for the disk or
// a PNG coder; a texture is drawn as the game has it until its replacement is ready.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rr7 {

// "<width>x<height>_<16 hex digits>.png", and back (false for a name that isn't one).
std::string pack_name(uint32_t width, uint32_t height, uint64_t hash);
bool pack_hash(const std::string& name, uint32_t& width, uint32_t& height, uint64_t& hash);
// The hash a texture is named by: its guest bytes' hash, with its format and remap.
uint64_t pack_key(uint64_t bytes_hash, uint32_t format, uint32_t remap);

// A replacement ready to upload: RGBA8 (bytes R, G, B, A), every level one after the other, from the largest.
struct PackImage {
    uint32_t width = 0, height = 0, levels = 1;
    std::vector<uint32_t> pixels;
};
// The levels below the largest, each the average of 2x2 of the one above (a side of 1 stays 1), after it in `px`.
bool mip_chain(std::vector<uint32_t>& px, uint32_t width, uint32_t height, uint32_t levels);

class TexturePacks {
public:
    TexturePacks();
    ~TexturePacks();
    TexturePacks(const TexturePacks&) = delete;
    TexturePacks& operator=(const TexturePacks&) = delete;

    // Any thread: the folders (empty: none), or the load folder read again (`reload`). The RSX's thread takes it up at
    // its next update().
    void configure(const std::filesystem::path& load, const std::filesystem::path& dump);
    void reload();

    // ---- The RSX's thread ----
    // Applies settings and takes any finished index or images from the worker. True when settings or the index change
    // (every texture is then looked at again: generation()).
    bool update();
    uint64_t generation() const { return generation_; }
    bool active() const { return !index_.empty() || !dump_.empty(); }
    bool dumping() const { return !dump_.empty(); }
    // Whether the load folder has a replacement for this name; the replacement, once it has been read (else null, and
    // it is asked for, once).
    bool has(const std::string& name) const { return index_.contains(name); }
    bool ready(const std::string& name) const { return ready_.contains(name); }
    const PackImage* replacement(const std::string& name, bool mipmapped);
    // A texture as decoded (RGBA8 rows), saved to the dump folder under `name`, once a run.
    bool want_dump(const std::string& name) const { return !dump_.empty() && !dumped_.contains(name); }
    void dump(const std::string& name, uint32_t width, uint32_t height, std::vector<uint32_t> rgba);
    // A dump dropped because 64 MB of them already waited to be written (a scene's loading): its texture stayed cached,
    // so it was never decoded again and never dumped. True, once, for such a name when the writer has caught up (under
    // half that waiting): the caller decodes the texture again, which dumps it.
    bool retry_dump(const std::string& name);
    bool dumps_dropped() const { return dropped_count_.load(std::memory_order_relaxed) != 0; }
    uint32_t replaced() const { return replaced_; }
    // Any thread: the largest side the GPU's images take (maxImageDimension2D): a replacement larger is refused when read,
    // said in the log (its image couldn't be made). 0: no limit.
    void set_most_side(uint32_t side) { most_side_.store(side, std::memory_order_relaxed); }
    // The RSX's thread: the bytes of replacements kept read in memory. Past it, those drawn longest ago are let go (read
    // again if drawn again: their textures' images on the GPU keep them meanwhile). A large pack was all held all session.
    void set_budget(size_t bytes) { budget_ = bytes; }
    size_t held_bytes() const { return held_bytes_; }

private:
    using TextureIndex = std::unordered_map<std::string, std::filesystem::path>;
    struct ScanRequest {
        uint64_t generation;
        std::filesystem::path folder;
    };
    struct ScanResult {
        uint64_t generation;
        TextureIndex index;
    };
    void run();
    TextureIndex scan_index(const ScanRequest& scan) const;

    // Asked from any thread (configure, reload).
    std::mutex asked_m_;
    std::filesystem::path asked_load_, asked_dump_;
    std::atomic<bool> asked_{false};  // settings are still read under asked_m_
    bool dump_config_changed_ = false, retry_failed_dumps_ = false;
    // The RSX's thread's.
    std::filesystem::path load_, dump_;
    TextureIndex index_;
    struct Ready {
        std::string name;
        std::unique_ptr<PackImage> image;
    };
    std::list<Ready> ready_order_;  // least recently used first; the lookup's keys view these names
    std::unordered_map<std::string_view, std::list<Ready>::iterator> ready_;
    size_t held_bytes_ = 0, budget_ = size_t{1} << 30;
    void keep_within_budget();
    std::atomic<uint32_t> most_side_{0};
    std::unordered_set<std::string> requested_, dumped_, dropped_;  // (dropped_: under asked_m_, as dump() is)
    std::atomic<size_t> dropped_count_{0};
    static constexpr size_t kDumpBacklog = size_t{64} << 20;
    uint64_t generation_ = 0;
    // A dump path change leaves the active load generation valid. The worker checks this to abandon obsolete scans.
    std::atomic<uint64_t> load_generation_{0};
    uint32_t replaced_ = 0;
    // The worker: jobs in, replacements out.
    struct Job {
        uint64_t generation;
        std::string name;
        std::filesystem::path file;
        bool mipmapped = false, save = false;
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> pixels;
    };
    std::mutex m_;
    std::condition_variable work_;
    std::deque<Job> queue_;
    uint64_t dump_generation_ = 0;  // shared with the worker under m_
    std::vector<std::string> failed_dumps_;
    size_t dump_bytes_ = 0; // Queued PNG snapshots and the active write.
    struct Loaded {
        uint64_t generation;
        std::string name;
        std::unique_ptr<PackImage> image;
    };
    std::vector<Loaded> done_;
    std::optional<ScanRequest> scan_request_;
    std::optional<ScanResult> scan_result_;
    std::atomic<bool> has_results_{false};  // results themselves are still moved under m_
    bool stop_ = false;
    std::thread thread_;  // last: it starts once the rest is made
};

}  // namespace rr7
