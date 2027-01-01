#include "texture_packs.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <new>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <sys/sysctl.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "lower_thread.hpp"
#include "texture_simd.hpp"
#include "qilin/host/image.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread.hpp"

namespace rr7 {

std::string PackName::text() const {
    char name[64];
    std::snprintf(name, sizeof name, "%ux%u_%016llx.png", width, height, static_cast<unsigned long long>(hash));
    return name;
}

bool pack_hash(const std::string& name, uint32_t& width, uint32_t& height, uint64_t& hash) {
    const std::string_view input = name;
    const auto x = input.find('x'), underscore = input.find('_');
    if (x == input.npos || underscore == input.npos || x >= underscore) return false;
    const auto hash_and_extension = input.substr(underscore + 1);
    if (hash_and_extension.size() != 20) return false;
    const auto ext = hash_and_extension.substr(16);
    if (!std::ranges::equal(ext, std::string_view(".png"), [](unsigned char a, char b) { return std::tolower(a) == b; })) return false;
    const auto read = [](std::string_view field, auto& value, int base) {
        const auto end = field.data() + field.size();
        const auto result = std::from_chars(field.data(), end, value, base);
        return result.ec == std::errc{} && result.ptr == end;
    };
    const auto w = input.substr(0, x), h = input.substr(x + 1, underscore - x - 1);
    uint32_t parsed_width = 0, parsed_height = 0;
    uint64_t parsed_hash = 0;
    if (w.size() > 5 || h.size() > 5 || !read(w, parsed_width, 10) || !read(h, parsed_height, 10) ||
        !parsed_width || !parsed_height || !read(hash_and_extension.substr(0, 16), parsed_hash, 16)) return false;
    width = parsed_width, height = parsed_height, hash = parsed_hash;
    return true;
}

uint64_t pack_key(uint64_t bytes_hash, uint32_t format, uint32_t remap) {
    uint64_t h = bytes_hash ^ (uint64_t{format} * 0x9e3779b97f4a7c15ull);
    h = (h ^ (h >> 31)) * 0xff51afd7ed558ccdull;
    h ^= uint64_t{remap} * 0xc4ceb9fe1a85ec53ull;
    return h ^ (h >> 29);
}

// On odd axes, an output pixel overlaps up to three inputs. In scaled
// integer coordinates each source pixel has the destination axis length.
static void downsample_odd(const uint32_t* source, uint32_t* output, uint32_t w, uint32_t h, uint32_t nw, uint32_t nh) {
    const auto overlap = [](uint64_t start, uint64_t end, uint64_t pixel, uint32_t scale) {
        return std::min(end, (pixel + 1) * scale) - std::max(start, pixel * scale);
    };
    const double area = double(w) * h;
    for (uint32_t y = 0; y < nh; ++y) {
        const uint64_t top = uint64_t{y} * h, bottom = top + h;
        for (uint32_t x = 0; x < nw; ++x) {
            const uint64_t left = uint64_t{x} * w, right = left + w;
            std::array<double, 4> sum{};
            for (uint64_t sy = top / nh; sy <= (bottom - 1) / nh; ++sy) {
                const double rows = static_cast<double>(overlap(top, bottom, sy, nh));
                for (uint64_t sx = left / nw; sx <= (right - 1) / nw; ++sx) {
                    const double weight = rows * static_cast<double>(overlap(left, right, sx, nw));
                    const uint32_t pixel = source[sy * w + sx];
                    for (unsigned component = 0; component < sum.size(); ++component)
                        sum[component] += weight * ((pixel >> (8 * component)) & 0xffu);
                }
            }
            uint32_t pixel = 0;
            for (unsigned component = 0; component < sum.size(); ++component)
                pixel |= static_cast<uint32_t>(sum[component] / area + 0.5) << (8 * component);
            output[uint64_t{y} * nw + x] = pixel;
        }
    }
}

bool mip_chain(std::vector<uint32_t>& px, uint32_t width, uint32_t height, uint32_t levels) {
    if (!width || !height || !levels || levels > static_cast<uint32_t>(std::bit_width(std::max(width, height))) ||
        uint64_t{width} * height != px.size()) return false;
    size_t total = px.size();
    for (uint32_t l = 1; l < levels; ++l) {
        const uint64_t next = uint64_t{std::max(width >> l, 1u)} * std::max(height >> l, 1u);
        if (next > px.max_size() - total) return false;
        total += static_cast<size_t>(next);
    }
    if (levels > 1) {
        // (Into a vector of just that size: grown in place, it took half as much again or twice it, held as long as it is.)
        try {
            std::vector<uint32_t> all;
            all.reserve(total);
            all.assign(px.begin(), px.end());
            all.resize(total);
            px = std::move(all);
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    size_t from = 0;
    for (uint32_t l = 1; l < levels; ++l) {
        const uint32_t w = std::max(width >> (l - 1), 1u), h = std::max(height >> (l - 1), 1u);
        const uint32_t nw = std::max(w / 2, 1u), nh = std::max(h / 2, 1u);
        const size_t to = from + size_t{w} * h;
        if ((w > 1 && (w & 1)) || (h > 1 && (h & 1))) {
            downsample_odd(px.data() + from, px.data() + to, w, h, nw, nh);
            from = to;
            continue;
        }
        for (uint32_t y = 0; y < nh; ++y) {
            const uint32_t* const top = px.data() + from + size_t{2 * y} * w;
            const uint32_t* const bottom = px.data() + from + size_t{std::min(2 * y + 1, h - 1)} * w;
            uint32_t* const out = px.data() + to + size_t{y} * nw;
            uint32_t x = 0;
            if (w > 1) {
                // Four pixels at a time: each pair of pixels with its channels side by side, summed, the two rows' sums added.
                static constexpr simd::Table by_channel{0, 4, 1, 5, 2, 6, 3, 7, 8, 12, 9, 13, 10, 14, 11, 15};
                const simd::Bytes order = simd::load(by_channel), rounding = simd::all16(2);
                const auto average = [&](size_t at) {
                    const auto pairs = [&](const uint32_t* row) { return simd::add_pairs8(simd::shuffle(simd::load(row + at), order)); };
                    return simd::shift_right16<2>(simd::add16(simd::add16(pairs(top), pairs(bottom)), rounding));
                };
                for (; nw - x >= 4; x += 4) simd::store(out + x, simd::pack16(average(size_t{2} * x), average(size_t{2} * x + 4)));
            }
            for (; x < nw; ++x) {
                const uint32_t left = 2 * x, right = std::min(left + 1, w - 1);
                uint32_t sum[4] = {};
                for (const uint32_t v : {top[left], top[right], bottom[left], bottom[right]})
                    for (unsigned c = 0; c < 4; ++c) sum[c] += v >> (8 * c) & 0xffu;
                uint32_t v = 0;
                for (unsigned c = 0; c < 4; ++c) v |= ((sum[c] + 2) / 4) << (8 * c);
                out[x] = v;
            }
        }
        from = to;
    }
    return true;
}

// A quarter of the processor's threads, four at most: a replacement is read and decoded by one core, and a
// course asks for hundreds at once.
unsigned TexturePacks::pack_workers() { return std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u); }

// The replacements kept in memory once read: a sixteenth of the computer's, 1 GB at most (a Raspberry Pi with 4 GB: 256 MB).
size_t TexturePacks::pack_budget() {
    uint64_t memory = 0;
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    if (GlobalMemoryStatusEx(&status)) memory = status.ullTotalPhys;
#elif defined(__APPLE__)
    size_t size = sizeof memory;
    if (sysctlbyname("hw.memsize", &memory, &size, nullptr, 0) != 0) memory = 0;
#else
    if (const long pages = sysconf(_SC_PHYS_PAGES), bytes = sysconf(_SC_PAGESIZE); pages > 0 && bytes > 0)
        memory = static_cast<uint64_t>(pages) * static_cast<uint64_t>(bytes);
#endif
    constexpr uint64_t least = uint64_t{64} << 20, most = uint64_t{1} << 30;
    return static_cast<size_t>(memory ? std::clamp(memory / 16, least, most) : most);
}

TexturePacks::TexturePacks(unsigned most_workers) : most_workers_(std::max(most_workers, 1u)) {}

// The RSX's thread, after adding work under m_ (`waiting` pieces of it then, `idle` workers): a worker woken, or started if
// all are busy and there may be another.
void TexturePacks::work_added(size_t waiting, unsigned idle) {
    if (waiting > idle && threads_.size() < most_workers_) {
        const auto start = [this] {
            threads_.reserve(most_workers_);  // (before the thread: a thread not kept would end the game)
            threads_.push_back(std::thread([this] {
                lower_thread();
                run();
            }));
        };
        if (threads_.empty()) {
            qilin::rt::needed_thread("texture packs", [&] {
                start();
                return true;
            });
            return;
        }
        if (qilin::rt::wanted_thread("reading texture packs faster", start)) return;
        most_workers_ = static_cast<unsigned>(threads_.size());
    }
    work_.notify_one();
}

TexturePacks::~TexturePacks() {
    {
        const std::lock_guard lock(m_);
        // Finish requested dumps before joining; obsolete loads need no shutdown I/O.
        std::erase_if(queue_, [](const Job& job) { return !job.save; });
        scan_request_.reset();
        load_generation_.fetch_add(1, std::memory_order_relaxed);
        stop_ = true;
    }
    work_.notify_all();
    for (std::thread& t : threads_) t.join();
}

void TexturePacks::configure(const std::filesystem::path& load, const std::filesystem::path& dump) {
    const std::lock_guard lock(asked_m_);
    if (load == asked_load_ && dump == asked_dump_) return;  // (the same as asked before: nothing to do)
    if (dump != asked_dump_) {
        const std::lock_guard jobs(m_);
        ++dump_generation_;
        failed_dumps_.clear();
        std::erase_if(queue_, [this](const Job& job) {
            if (!job.save) return false;
            dump_bytes_ -= job.pixels.capacity() * sizeof(uint32_t);
            return true;
        });
        dump_config_changed_ = true;
    }
    asked_load_ = load, asked_dump_ = dump;
    asked_.store(true, std::memory_order_release);
}

void TexturePacks::reload() {
    const std::lock_guard lock(asked_m_);
    retry_failed_dumps_ = true;
    asked_.store(true, std::memory_order_release);
}

TexturePacks::TextureIndex TexturePacks::scan_index(const ScanRequest& scan) const {
    TextureIndex index;
    std::error_code ec;
    if (load_generation_.load(std::memory_order_relaxed) != scan.generation ||
        !std::filesystem::is_directory(scan.folder, ec)) return index;
    // PNG files whose names aren't a replacement's: counted, and the first named, so a pack's author can see
    // why a texture isn't replaced (a renamed file, a hash of another tool's).
    size_t misnamed = 0;
    std::string first_misnamed;
    const auto options = std::filesystem::directory_options::skip_permission_denied;
    for (auto it = std::filesystem::recursive_directory_iterator(scan.folder, options, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (load_generation_.load(std::memory_order_relaxed) != scan.generation) return {};
        std::string file;
        try {
            file = qilin::utf8_path(it->path().filename());
        } catch (const std::system_error&) {
            it.disable_recursion_pending();  // Paths under an unrepresentable directory cannot be logged as UTF-8 either.
            continue;
        }
        // (Its own error: one entry that can't be looked at must not end the scan, as the loop's ec would.)
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error)) continue;
        uint32_t w = 0, h = 0;
        uint64_t hash = 0;
        if (!pack_hash(file, w, h, hash)) {
            std::string ext = qilin::utf8_path(it->path().extension());
            for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (ext == ".png") {
                if (!misnamed++) first_misnamed = qilin::utf8_path(it->path().lexically_relative(scan.folder));
            }
            continue;
        }
        const PackName name{w, h, hash};
        if (const auto [at, fresh] = index.emplace(name, it->path()); !fresh) {
            auto ignored = it->path();
            const auto current = at->second.lexically_relative(scan.folder);
            const auto candidate = ignored.lexically_relative(scan.folder);
            const auto current_depth = std::distance(current.begin(), current.end());
            const auto candidate_depth = std::distance(candidate.begin(), candidate.end());
            if (candidate_depth < current_depth || (candidate_depth == current_depth && candidate < current))
                std::swap(at->second, ignored);
            qilin::rt::log("texture packs: using %s; ignoring duplicate %s",
                           qilin::utf8_path(at->second).c_str(), qilin::utf8_path(ignored).c_str());
        }
    }
    if (ec)
        qilin::rt::log("texture packs: the search of %s stopped early (%s): replacements past there aren't used",
                       qilin::utf8_path(scan.folder).c_str(), ec.message().c_str());
    qilin::rt::log("texture packs: %zu replacements in %s", index.size(), qilin::utf8_path(scan.folder).c_str());
    if (misnamed)
        qilin::rt::log("texture packs: %zu PNG file%s not named <width>x<height>_<16 hex digits>.png, as the dump names "
                       "them, so not used (%s%s)", misnamed, misnamed == 1 ? " is" : "s are", first_misnamed.c_str(),
                       misnamed > 1 ? ", ..." : "");
    return index;
}

bool TexturePacks::update() {
    if (asked_.load(std::memory_order_acquire)) {
        std::unique_lock lock(asked_m_);
        asked_.store(false, std::memory_order_relaxed);
        if (dump_config_changed_) {
            dumped_.clear();
            dropped_.clear(), dropped_count_.store(0, std::memory_order_relaxed);
            dump_config_changed_ = false;
        }
        const bool reindex = load_ != asked_load_ || retry_failed_dumps_;
        load_ = asked_load_, dump_ = asked_dump_;
        ++generation_;
        // A reload makes pending replacements obsolete. Keep queued saves for the current dump folder.
        // Stop spending I/O and decode time on the old load generation.
        size_t waiting = 0;
        unsigned idle = 0;
        {
            const std::lock_guard jobs(m_);
            if (retry_failed_dumps_) {
                for (const auto& name : failed_dumps_) dumped_.erase(name);
                failed_dumps_.clear();
                retry_failed_dumps_ = false;
            }
            if (reindex) {
                const uint64_t generation = load_generation_.fetch_add(1, std::memory_order_relaxed) + 1;
                std::erase_if(queue_, [](const Job& job) { return !job.save; });
                if (load_.empty()) scan_request_.reset();
                else scan_request_ = ScanRequest{generation, load_};
            }
            waiting = queue_.size() + (scan_request_ ? 1 : 0), idle = idle_;
        }
        // The active paths and index belong to the RSX thread. Settings changes during the scan stay pending.
        lock.unlock();

        if (reindex) {
            std::vector<std::unique_ptr<PackImage>> gone;
            for (Ready& ready : ready_order_) gone.push_back(std::move(ready.image));
            free_later(std::move(gone));
            index_.clear(), ready_.clear(), ready_order_.clear(), requested_.clear(), missed_.clear(), held_bytes_ = 0;
            if (!load_.empty()) work_added(waiting, idle);
        }
        if (!dump_.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dump_, ec);
            if (ec) {
                qilin::rt::log("texture packs: cannot use dump folder %s (%s): no textures are dumped", qilin::utf8_path(dump_).c_str(),
                               ec.message().c_str());
                dump_.clear();
            } else {
                qilin::rt::log("texture packs: dumping the textures drawn to %s", qilin::utf8_path(dump_).c_str());
            }
        }
        return true;
    }
    // Only publish the worker's index and replacements for the current load generation.
    bool indexed = false;
    if (has_results_.load(std::memory_order_acquire)) {
        std::optional<ScanResult> scan;
        std::vector<Loaded> done;
        {
            const std::lock_guard lock(m_);
            scan = std::exchange(scan_result_, std::nullopt);
            done.swap(done_);
            has_results_.store(false, std::memory_order_relaxed);
        }
        const uint64_t generation = load_generation_.load(std::memory_order_relaxed);
        if (scan && scan->generation == generation) {
            index_ = std::move(scan->index);
            if (!index_.empty()) ++generation_, indexed = true;
        }
        for (Loaded& loaded : done)
            if (loaded.generation == generation) {
                if (!loaded.image) {
                    // (Its file can't be used, as the log says: its texture is the game's own until the folder is read again,
                    // and isn't looked for at every draw.)
                    index_.erase(loaded.name);
                    continue;
                }
                const size_t bytes = loaded.image->pixels.size() * sizeof(uint32_t);
                if (const auto found = ready_.find(loaded.name); found != ready_.end()) {
                    auto item = found->second;
                    held_bytes_ -= item->image->pixels.size() * sizeof(uint32_t);
                    item->image = std::move(loaded.image);
                    ready_order_.splice(ready_order_.end(), ready_order_, item);
                } else {
                    ready_order_.push_back({loaded.name, std::move(loaded.image)});
                    const auto item = std::prev(ready_order_.end());
                    try {
                        ready_.emplace(item->name, item);
                    } catch (...) {
                        ready_order_.pop_back();
                        throw;
                    }
                }
                held_bytes_ += bytes;
            }
    }
    keep_within_budget();
    return indexed;
}

void TexturePacks::keep_within_budget() {
    if (held_bytes_ <= budget_) return;
    std::vector<std::unique_ptr<PackImage>> gone;
    while (held_bytes_ > budget_ && ready_.size() > 1) {
        Ready& oldest = ready_order_.front();
        held_bytes_ -= oldest.image->pixels.size() * sizeof(uint32_t);
        gone.push_back(std::move(oldest.image));
        if (!oldest.drawn) missed_.insert(oldest.name);
        requested_.erase(oldest.name);  // (asked for again when next drawn)
        ready_.erase(oldest.name);
        ready_order_.pop_front();
    }
    free_later(std::move(gone));
}

void TexturePacks::give_back() {
    // (Freed by the next update, as a batch begins: this comes at a flush, which may be in the middle of a draw that is to copy one.)
    budget_ = std::max(std::min(budget_, held_bytes_) / 2, std::min(budget_, kLeastHeld));
}

void TexturePacks::free_later(std::vector<std::unique_ptr<PackImage>> images) {
    if (images.empty()) return;
    {
        const std::lock_guard lock(m_);
        for (std::unique_ptr<PackImage>& image : images) spent_.push_back(std::move(image));
    }
    work_.notify_one();  // (there is a worker: one read them)
}

const PackImage* TexturePacks::replacement(const PackName& name, bool mipmapped) {
    if (const auto it = ready_.find(name); it != ready_.end()) {
        ready_order_.splice(ready_order_.end(), ready_order_, it->second);
        ++replaced_;
        it->second->drawn = true;
        return it->second->image.get();
    }
    if (!missed_.empty()) missed_.erase(name);
    const auto file = index_.find(name);
    if (file == index_.end() || !requested_.insert(name).second) return nullptr;
    size_t waiting;
    unsigned idle;
    {
        const std::lock_guard lock(m_);
        queue_.push_back(Job{load_generation_.load(std::memory_order_relaxed), name, file->second, mipmapped, false, 0, 0, {}});
        waiting = queue_.size() + (scan_request_ ? 1 : 0), idle = idle_;
    }
    work_added(waiting, idle);
    return nullptr;
}

void TexturePacks::dump(const PackName& name, uint32_t width, uint32_t height, std::vector<uint32_t> rgba) {
    const std::lock_guard asked(asked_m_);
    if (dump_config_changed_) return;
    if (!want_dump(name) || !width || !height || rgba.size() != uint64_t(width) * height) return;

    const size_t bytes = rgba.capacity() * sizeof(uint32_t);
    size_t waiting;
    unsigned idle;
    {
        const std::lock_guard lock(m_);
        // A single large snapshot can still be written when the queue is empty. Dropped, it is tried again once the
        // writer has caught up (retry_dump).
        if (dump_bytes_ && (dump_bytes_ >= kDumpBacklog || bytes > kDumpBacklog - dump_bytes_)) {
            if (dropped_.insert(name).second) dropped_count_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        dumped_.insert(name);
        queue_.push_back(Job{dump_generation_, name, dump_ / name.text(), false, true, width, height, std::move(rgba)});
        dump_bytes_ += bytes;
        waiting = queue_.size() + (scan_request_ ? 1 : 0), idle = idle_;
    }
    work_added(waiting, idle);
}

bool TexturePacks::retry_dump(const PackName& name) {
    if (dropped_count_.load(std::memory_order_relaxed) == 0) return false;  // (the common case: one relaxed load a draw)
    const std::lock_guard asked(asked_m_);
    if (!dropped_.contains(name)) return false;
    {
        const std::lock_guard lock(m_);
        if (dump_bytes_ >= kDumpBacklog / 2) return false;
    }
    dropped_.erase(name), dropped_count_.fetch_sub(1, std::memory_order_relaxed);
    return want_dump(name);
}

static std::optional<PackName> named(const std::string& text) {
    PackName name;
    return pack_hash(text, name.width, name.height, name.hash) ? std::optional(name) : std::nullopt;
}
bool TexturePacks::has(const std::string& name) const {
    const auto n = named(name);
    return n && has(*n);
}
bool TexturePacks::ready(const std::string& name) const {
    const auto n = named(name);
    return n && ready(*n);
}
const PackImage* TexturePacks::replacement(const std::string& name, bool mipmapped) {
    const auto n = named(name);
    return n ? replacement(*n, mipmapped) : nullptr;
}
bool TexturePacks::want_dump(const std::string& name) const {
    const auto n = named(name);
    return n && want_dump(*n);
}
void TexturePacks::dump(const std::string& name, uint32_t width, uint32_t height, std::vector<uint32_t> rgba) {
    if (const auto n = named(name)) dump(*n, width, height, std::move(rgba));
}
bool TexturePacks::retry_dump(const std::string& name) {
    const auto n = named(name);
    return n && retry_dump(*n);
}

// The replacement asked for last first: what is drawn now. (In the order asked for, a course's came after all those of the menus
// and the course before it that were still waiting, and its road was the game's own for as long.) Dumps, one after another, when
// no replacement waits.
TexturePacks::Job TexturePacks::next_job() {
    const auto last = std::find_if(queue_.rbegin(), queue_.rend(), [](const Job& job) { return !job.save; });
    const auto at = last == queue_.rend() ? queue_.begin() : std::prev(last.base());
    Job job = std::move(*at);
    queue_.erase(at);
    return job;
}

void TexturePacks::run() {
    for (;;) {
        std::optional<ScanRequest> scan;
        std::vector<std::unique_ptr<PackImage>> spent;  // (freed as this goes, out of the lock)
        Job job;
        {
            std::unique_lock lock(m_);
            ++idle_;
            work_.wait(lock, [&] { return stop_ || scan_request_ || !queue_.empty() || !spent_.empty(); });
            --idle_;
            if (stop_ && queue_.empty()) return;
            spent.swap(spent_);
            if (!spent.empty()) continue;
            scan = std::exchange(scan_request_, std::nullopt);
            if (!scan) {
                job = next_job();
            }
        }
        if (scan) {
            try {
                TextureIndex index = scan_index(*scan);
                const std::lock_guard lock(m_);
                if (scan->generation == load_generation_.load(std::memory_order_relaxed)) {
                    scan_result_ = ScanResult{scan->generation, std::move(index)};
                    has_results_.store(true, std::memory_order_release);
                }
            } catch (const std::filesystem::filesystem_error&) {
                qilin::rt::log("texture packs: could not index the replacement folder after a filesystem error");
            } catch (const std::bad_alloc&) {
                qilin::rt::log("texture packs: could not index the replacement folder after a memory allocation failed");
            }
            continue;
        }
        std::string error;
        if (job.save) {
            // (A file already there is kept: a pack's author may have edited it in place.)
            bool failed = true;
            try {
                failed = qilin::host::save_new_png(job.file, job.width, job.height, job.pixels.data(), error) == qilin::host::NewPng::failed;
                if (failed)
                    qilin::rt::log("texture packs: %s can't be written: %s", qilin::utf8_path(job.file).c_str(), error.c_str());
            } catch (const std::filesystem::filesystem_error& failure) {
                qilin::rt::log("texture packs: could not write %s: %s", job.name.text().c_str(), failure.what());
            } catch (const std::bad_alloc&) {
                qilin::rt::log("texture packs: could not allocate pixels to write %s", job.name.text().c_str());
            }
            const size_t bytes = job.pixels.capacity() * sizeof(uint32_t);
            std::vector<uint32_t>().swap(job.pixels);
            const std::lock_guard lock(m_);
            dump_bytes_ -= bytes;
            // An in-flight failure from an old folder must not reopen a dump in the new one.
            if (failed && job.generation == dump_generation_) {
                try {
                    failed_dumps_.push_back(job.name);
                } catch (const std::bad_alloc&) {
                    qilin::rt::log("texture packs: could not record the failed dump for retry");
                }
            }
            continue;
        }
        // (Nothing is published for a file that can't be used but its name, so that it isn't looked for again.)
        std::unique_ptr<PackImage> image;
        try {
            image = read_replacement(job);
        } catch (const std::filesystem::filesystem_error&) {
            qilin::rt::log("texture packs: a replacement was skipped after a filesystem error");
        } catch (const std::bad_alloc&) {
            qilin::rt::log("texture packs: a replacement was skipped after a memory allocation failed");
        }
        try {
            const std::lock_guard lock(m_);
            done_.push_back({job.generation, job.name, std::move(image)});
            has_results_.store(true, std::memory_order_release);
        } catch (const std::bad_alloc&) {
            qilin::rt::log("texture packs: a replacement was skipped after a memory allocation failed");
        }
    }
}

// A replacement's file read, decoded and given its levels; null, the reason in the log, if it can't be used.
std::unique_ptr<PackImage> TexturePacks::read_replacement(const Job& job) const {
    auto image = std::make_unique<PackImage>();
    std::string error;
    if (!qilin::host::load_png(job.file, image->width, image->height, image->pixels, error)) {
        qilin::rt::log("texture packs: %s cannot be read: %s", qilin::utf8_path(job.file).c_str(), error.c_str());
        return nullptr;
    }
    if (const uint32_t most = most_side_.load(std::memory_order_relaxed); most && (image->width > most || image->height > most)) {
        // (Its image couldn't be made: vkCreateImage refused it, and the game ended.)
        qilin::rt::log("texture packs: %s is %ux%u, larger than this GPU's images (%u a side): not used",
                       qilin::utf8_path(job.file).c_str(), image->width, image->height, most);
        return nullptr;
    }
    image->levels = job.mipmapped ? static_cast<uint32_t>(std::bit_width(std::max(image->width, image->height))) : 1u;
    if (!mip_chain(image->pixels, image->width, image->height, image->levels)) {
        qilin::rt::log("texture packs: cannot prepare mip levels for %s", qilin::utf8_path(job.file).c_str());
        return nullptr;
    }
    return image;
}

}  // namespace rr7
