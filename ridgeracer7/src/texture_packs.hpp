// Texture packs, as the other Qilin recomps have them (Toy Commander's design): each of the game's textures is known by its
// size and a hash of what the game gave the RSX for it (its bytes, its format and its channels' remap: not its address),
// named "<width>x<height>_<hash>.png". With dumping on, each texture decoded is saved once a run to the dump folder under
// that name (a file already there is kept); PNG files so named in the load folder, or in folders in it, are drawn in their
// textures' place, at any size (mipmapped where the original is). Files are
// read, decoded and given their levels, and dumps written, on threads of their own: a frame never waits for the disk or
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
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rr7 {

// A replacement's name, kept as its numbers (looked up at each draw while a pack is read); its text, the file's name
// "<width>x<height>_<16 hex digits>.png", is made only when asked for.
struct PackName {
    uint32_t width = 0, height = 0;
    uint64_t hash = 0;
    std::string text() const;
    operator std::string() const { return text(); }
    bool operator==(const PackName&) const = default;
};
struct PackNameHash {
    size_t operator()(const PackName& n) const noexcept {
        // (The hash is one already, but a pack's author can name a file anything: every bit into the low ones.)
        const uint64_t h = (n.hash ^ (uint64_t{n.width} << 32 | n.height)) * 0x9e3779b97f4a7c15ull;
        return static_cast<size_t>(h ^ (h >> 32));
    }
};
inline PackName pack_name(uint32_t width, uint32_t height, uint64_t hash) { return {width, height, hash}; }
// The numbers in a file's name (false for a name that isn't a replacement's, and nothing written).
bool pack_hash(const std::string& name, uint32_t& width, uint32_t& height, uint64_t& hash);
// The hash a texture is named by: its guest bytes' hash, with its format and remap.
uint64_t pack_key(uint64_t bytes_hash, uint32_t format, uint32_t remap);

// A replacement ready to upload: RGBA8 (bytes R, G, B, A), every level one after the other, from the largest.
struct PackImage {
    uint32_t width = 0, height = 0, levels = 1;
    std::vector<uint32_t> pixels;
};
// Append the levels below the largest in px, averaging the corresponding area of the previous level. (px is then no larger
// in memory than its levels: a replacement is kept while the budget has room.)
bool mip_chain(std::vector<uint32_t>& px, uint32_t width, uint32_t height, uint32_t levels);

class TexturePacks {
public:
    // At most `most_workers` threads read replacements and write dumps, each started when there is work the others are
    // too busy for: none without a pack or a dump folder.
    explicit TexturePacks(unsigned most_workers = pack_workers());
    ~TexturePacks();
    TexturePacks(const TexturePacks&) = delete;
    TexturePacks& operator=(const TexturePacks&) = delete;

    // Any thread: the folders (empty: none), or the load folder read again (`reload`). The RSX's thread takes it up at
    // its next update().
    void configure(const std::filesystem::path& load, const std::filesystem::path& dump);
    void reload();

    // ---- The RSX's thread ----
    // Applies settings and takes any finished index or images from the workers. True when settings or the index change
    // (every texture is then looked at again: generation()).
    bool update();
    uint64_t generation() const { return generation_; }
    bool active() const { return !index_.empty() || !dump_.empty(); }
    bool dumping() const { return !dump_.empty(); }
    // Whether the load folder has a replacement for this name; the replacement, once it has been read (else null, and
    // it is asked for, once).
    bool has(const PackName& name) const { return index_.contains(name); }
    // (Also of one let go for room before it was ever drawn, until it is asked for again: a texture waiting for it is then
    // looked at again, which asks. It waited for good.)
    bool ready(const PackName& name) const { return ready_.contains(name) || (!missed_.empty() && missed_.contains(name)); }
    const PackImage* replacement(const PackName& name, bool mipmapped);
    // One that can't be drawn here after all: as if the folder didn't have it, until it is read again.
    void refuse(const PackName& name) { index_.erase(name); }
    // The bytes of a replacement that has been read (0: not yet).
    size_t ready_bytes(const PackName& name) const {
        const auto it = ready_.find(name);
        return it == ready_.end() ? 0 : it->second->image->pixels.size() * sizeof(uint32_t);
    }
    // A texture as decoded (RGBA8 rows), saved to the dump folder under `name`, once a run.
    bool want_dump(const PackName& name) const { return !dump_.empty() && !dumped_.contains(name); }
    void dump(const PackName& name, uint32_t width, uint32_t height, std::vector<uint32_t> rgba);
    // A dump dropped because 64 MB of them already waited to be written (a scene's loading): its texture stayed cached,
    // so it was never decoded again and never dumped. True, once, for such a name when the writer has caught up (under
    // half that waiting): the caller decodes the texture again, which dumps it.
    bool retry_dump(const PackName& name);
    // The same by a file's name (a text that isn't a replacement's name: nothing is known by it).
    bool has(const std::string& name) const;
    bool ready(const std::string& name) const;
    const PackImage* replacement(const std::string& name, bool mipmapped);
    bool want_dump(const std::string& name) const;
    void dump(const std::string& name, uint32_t width, uint32_t height, std::vector<uint32_t> rgba);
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
    // The system runs out of memory: half of those held let go of, and no more than that held from now on.
    void give_back();
    static constexpr size_t kLeastHeld = size_t{32} << 20;  // the least that is held after it
    unsigned workers() const { return static_cast<unsigned>(threads_.size()); }

private:
    using TextureIndex = std::unordered_map<PackName, std::filesystem::path, PackNameHash>;
    using Names = std::unordered_set<PackName, PackNameHash>;
    struct ScanRequest {
        uint64_t generation;
        std::filesystem::path folder;
    };
    struct ScanResult {
        uint64_t generation;
        TextureIndex index;
    };
    static unsigned pack_workers();
    static size_t pack_budget();
    void run();
    void work_added(size_t waiting, unsigned idle);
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
        PackName name;
        std::unique_ptr<PackImage> image;
        bool drawn = false;  // replacement() has given it
    };
    std::list<Ready> ready_order_;  // least recently used first
    std::unordered_map<PackName, std::list<Ready>::iterator, PackNameHash> ready_;
    size_t held_bytes_ = 0, budget_ = pack_budget();
    void keep_within_budget();
    // Images let go, for a worker to free: 22 MB given back to the system took the frame 0.9 ms.
    void free_later(std::vector<std::unique_ptr<PackImage>> images);
    Names missed_;  // replacements read and let go for room before they were drawn (ready)
    std::atomic<uint32_t> most_side_{0};
    Names requested_, dumped_, dropped_;  // (dropped_: under asked_m_, as dump() is)
    std::atomic<size_t> dropped_count_{0};
    static constexpr size_t kDumpBacklog = size_t{64} << 20;
    uint64_t generation_ = 0;
    // A dump path change leaves the active load generation valid. The worker checks this to abandon obsolete scans.
    std::atomic<uint64_t> load_generation_{0};
    uint32_t replaced_ = 0;
    // The workers: jobs in, replacements out.
    struct Job {
        uint64_t generation;
        PackName name;
        std::filesystem::path file;
        bool mipmapped = false, save = false;
        uint32_t width = 0, height = 0;
        std::vector<uint32_t> pixels;
    };
    std::unique_ptr<PackImage> read_replacement(const Job& job) const;
    std::mutex m_;
    std::condition_variable work_;
    std::deque<Job> queue_;
    Job next_job();                 // under m_, the queue not empty
    unsigned idle_ = 0;             // workers waiting for work, under m_
    uint64_t dump_generation_ = 0;  // shared with the workers under m_
    std::vector<PackName> failed_dumps_;
    size_t dump_bytes_ = 0; // Queued PNG snapshots and the active write.
    struct Loaded {
        uint64_t generation;
        PackName name;
        std::unique_ptr<PackImage> image;  // (null: the file couldn't be used)
    };
    std::vector<Loaded> done_;
    std::vector<std::unique_ptr<PackImage>> spent_;  // (free_later's)
    std::optional<ScanRequest> scan_request_;
    std::optional<ScanResult> scan_result_;
    std::atomic<bool> has_results_{false};  // results themselves are still moved under m_
    bool stop_ = false;
    unsigned most_workers_;
    std::vector<std::thread> threads_;  // started and joined by the RSX's thread
};

}  // namespace rr7
