#include "texture_packs.hpp"

#include <algorithm>
#include <iterator>
#include <new>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "qilin/host/image.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

std::string pack_name(uint32_t width, uint32_t height, uint64_t hash) {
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
    if (ext != ".png" && ext != ".PNG") return false;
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

bool mip_chain(std::vector<uint32_t>& px, uint32_t width, uint32_t height, uint32_t levels) {
    if (!width || !height || !levels || levels > static_cast<uint32_t>(std::bit_width(std::max(width, height))) ||
        uint64_t{width} * height != px.size()) return false;
    size_t total = px.size();
    for (uint32_t l = 1; l < levels; ++l) {
        const uint64_t next = uint64_t{std::max(width >> l, 1u)} * std::max(height >> l, 1u);
        if (next > px.max_size() - total) return false;
        total += static_cast<size_t>(next);
    }
    try {
        px.resize(total);
    } catch (const std::bad_alloc&) {
        return false;
    }
    size_t from = 0;
    for (uint32_t l = 1; l < levels; ++l) {
        const uint32_t w = std::max(width >> (l - 1), 1u), h = std::max(height >> (l - 1), 1u);
        const uint32_t nw = std::max(w / 2, 1u), nh = std::max(h / 2, 1u);
        const size_t to = from + size_t{w} * h;
        for (uint32_t y = 0; y < nh; ++y) {
            const uint32_t* const top = px.data() + from + size_t{2 * y} * w;
            const uint32_t* const bottom = px.data() + from + size_t{std::min(2 * y + 1, h - 1)} * w;
            uint32_t* const out = px.data() + to + size_t{y} * nw;
            uint32_t x = 0;
#if defined(__SSE2__) || defined(_M_X64)
            const __m128i zero = _mm_setzero_si128(), rounding = _mm_set1_epi16(2);
            for (; nw - x >= 2; x += 2) {
                const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(top + 2 * x));
                const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(bottom + 2 * x));
                const __m128i low = _mm_add_epi16(_mm_unpacklo_epi8(a, zero), _mm_unpacklo_epi8(b, zero));
                const __m128i high = _mm_add_epi16(_mm_unpackhi_epi8(a, zero), _mm_unpackhi_epi8(b, zero));
                const __m128i sums = _mm_unpacklo_epi64(_mm_add_epi16(low, _mm_srli_si128(low, 8)),
                                                       _mm_add_epi16(high, _mm_srli_si128(high, 8)));
                const __m128i average = _mm_srli_epi16(_mm_add_epi16(sums, rounding), 2);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(out + x), _mm_packus_epi16(average, zero));
            }
#endif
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

TexturePacks::TexturePacks() : thread_([this] { run(); }) {}

TexturePacks::~TexturePacks() {
    {
        const std::lock_guard lock(m_);
        // Finish requested dumps before joining; obsolete loads need no shutdown I/O.
        std::erase_if(queue_, [](const Job& job) { return !job.save; });
        stop_ = true;
    }
    work_.notify_all();
    thread_.join();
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
    asked_load_ = load, asked_dump_ = dump, asked_ = true;
}

void TexturePacks::reload() {
    const std::lock_guard lock(asked_m_);
    asked_ = true;
    retry_failed_dumps_ = true;
}

bool TexturePacks::update() {
    {
        std::unique_lock lock(asked_m_);
        if (asked_) {
            asked_ = false;
            if (dump_config_changed_) {
                dumped_.clear();
                dropped_.clear(), dropped_count_.store(0, std::memory_order_relaxed);
                dump_config_changed_ = false;
            }
            load_ = asked_load_, dump_ = asked_dump_;
            ++generation_;
            // A reload makes pending replacements obsolete. Keep queued saves for the current dump folder.
            // Stop spending I/O and decode time on the old load generation.
            {
                const std::lock_guard jobs(m_);
                if (retry_failed_dumps_) {
                    for (const auto& name : failed_dumps_) dumped_.erase(name);
                    failed_dumps_.clear();
                    retry_failed_dumps_ = false;
                }
                std::erase_if(queue_, [generation = generation_](const Job& job) { return !job.save && job.generation != generation; });
            }
            // The active paths and index belong to the RSX thread. Settings changes during the scan stay pending.
            lock.unlock();

            index_.clear(), ready_.clear(), requested_.clear(), held_bytes_ = 0;
            // Index replacements in the load folder and its subdirectories.
            std::error_code ec;
            if (!load_.empty() && std::filesystem::is_directory(load_, ec)) {
                // PNG files whose names aren't a replacement's: counted, and the first named, so a pack's author can see
                // why a texture isn't replaced (a renamed file, a hash of another tool's).
                size_t misnamed = 0;
                std::string first_misnamed;
                const auto options = std::filesystem::directory_options::skip_permission_denied;
                for (auto it = std::filesystem::recursive_directory_iterator(load_, options, ec);
                     !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                    // (Its own error: one entry that can't be looked at must not end the scan, as the loop's ec would.)
                    std::error_code entry_error;
                    if (!it->is_regular_file(entry_error)) continue;
                    uint32_t w = 0, h = 0;
                    uint64_t hash = 0;
                    const std::string file = qilin::utf8_path(it->path().filename());
                    if (!pack_hash(file, w, h, hash)) {
                        std::string ext = qilin::utf8_path(it->path().extension());
                        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        if (ext == ".png") {
                            if (!misnamed++) first_misnamed = qilin::utf8_path(it->path().lexically_relative(load_));
                        }
                        continue;
                    }
                    const std::string name = pack_name(w, h, hash);
                    if (const auto [at, fresh] = index_.emplace(name, it->path()); !fresh) {
                        auto ignored = it->path();
                        const auto current = at->second.lexically_relative(load_);
                        const auto candidate = ignored.lexically_relative(load_);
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
                                   qilin::utf8_path(load_).c_str(), ec.message().c_str());
                qilin::rt::log("texture packs: %zu replacements in %s", index_.size(), qilin::utf8_path(load_).c_str());
                if (misnamed)
                    qilin::rt::log("texture packs: %zu PNG file%s not named <width>x<height>_<16 hex digits>.png, as the dump names "
                                   "them, so not used (%s%s)", misnamed, misnamed == 1 ? " is" : "s are", first_misnamed.c_str(),
                                   misnamed > 1 ? ", ..." : "");
            }
            if (!dump_.empty()) {
                ec.clear();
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
    }
    // Replacements read since: kept for their names (those read for an earlier generation dropped).
    std::vector<std::pair<std::string, std::unique_ptr<PackImage>>> done;
    std::vector<uint64_t> generations;
    {
        const std::lock_guard lock(m_);
        done.swap(done_), generations.swap(done_generation_);
    }
    for (size_t i = 0; i < done.size(); ++i)
        if (generations[i] == generation_ && done[i].second) {
            Ready& r = ready_[done[i].first];
            if (r.image) held_bytes_ -= r.image->pixels.size() * sizeof(uint32_t);
            held_bytes_ += done[i].second->pixels.size() * sizeof(uint32_t);
            r.image = std::move(done[i].second), r.used = ++use_;
        }
    keep_within_budget();
    return false;
}

void TexturePacks::keep_within_budget() {
    // (Rarely past it, and then a few at a time: a look through them all for the one drawn longest ago is cheap enough.)
    while (held_bytes_ > budget_ && ready_.size() > 1) {
        auto oldest = ready_.begin();
        for (auto it = ready_.begin(); it != ready_.end(); ++it)
            if (it->second.used < oldest->second.used) oldest = it;
        held_bytes_ -= oldest->second.image->pixels.size() * sizeof(uint32_t);
        requested_.erase(oldest->first);  // (asked for again when next drawn)
        ready_.erase(oldest);
    }
}

const PackImage* TexturePacks::replacement(const std::string& name, bool mipmapped) {
    if (const auto it = ready_.find(name); it != ready_.end()) return ++replaced_, it->second.used = ++use_, it->second.image.get();
    const auto file = index_.find(name);
    if (file == index_.end() || !requested_.insert(name).second) return nullptr;
    {
        const std::lock_guard lock(m_);
        queue_.push_back(Job{generation_, name, file->second, mipmapped, false, 0, 0, {}});
    }
    work_.notify_one();
    return nullptr;
}

void TexturePacks::dump(const std::string& name, uint32_t width, uint32_t height, std::vector<uint32_t> rgba) {
    const std::lock_guard asked(asked_m_);
    if (dump_config_changed_) return;
    if (!want_dump(name) || !width || !height || rgba.size() != uint64_t(width) * height ||
        name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos ||
        name.find('\0') != std::string::npos) return;

    const size_t bytes = rgba.capacity() * sizeof(uint32_t);
    {
        const std::lock_guard lock(m_);
        // A single large snapshot can still be written when the queue is empty. Dropped, it is tried again once the
        // writer has caught up (retry_dump).
        if (dump_bytes_ && (dump_bytes_ >= kDumpBacklog || bytes > kDumpBacklog - dump_bytes_)) {
            if (dropped_.insert(name).second) dropped_count_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        dumped_.insert(name);
        queue_.push_back(Job{dump_generation_, name, dump_ / name, false, true, width, height, std::move(rgba)});
        dump_bytes_ += bytes;
    }
    work_.notify_one();
}

bool TexturePacks::retry_dump(const std::string& name) {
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

void TexturePacks::run() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(m_);
            work_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (stop_ && queue_.empty()) return;
            job = std::move(queue_.front());
            queue_.pop_front();
        }
        std::string error;
        if (job.save) {
            // (A file already there is kept: a pack's author may have edited it in place.)
            const bool failed = qilin::host::save_new_png(job.file, job.width, job.height, job.pixels.data(), error) == qilin::host::NewPng::failed;
            if (failed)
                qilin::rt::log("texture packs: %s can't be written: %s", qilin::utf8_path(job.file).c_str(), error.c_str());
            const size_t bytes = job.pixels.capacity() * sizeof(uint32_t);
            std::vector<uint32_t>().swap(job.pixels);
            const std::lock_guard lock(m_);
            dump_bytes_ -= bytes;
            // An in-flight failure from an old folder must not reopen a dump in the new one.
            if (failed && job.generation == dump_generation_) failed_dumps_.push_back(std::move(job.name));
            continue;
        }
        try {
            auto image = std::make_unique<PackImage>();
            if (!qilin::host::load_png(job.file, image->width, image->height, image->pixels, error)) {
                qilin::rt::log("texture packs: %s cannot be read: %s", qilin::utf8_path(job.file).c_str(), error.c_str());
                continue;
            }
            if (const uint32_t most = most_side_.load(std::memory_order_relaxed); most && (image->width > most || image->height > most)) {
                // (Its image couldn't be made: vkCreateImage refused it, and the game ended.)
                qilin::rt::log("texture packs: %s is %ux%u, larger than this GPU's images (%u a side): not used",
                               qilin::utf8_path(job.file).c_str(), image->width, image->height, most);
                continue;
            }
            const bool halves = std::has_single_bit(image->width) && std::has_single_bit(image->height);
            image->levels = job.mipmapped && halves ? static_cast<uint32_t>(std::bit_width(std::max(image->width, image->height))) : 1u;
            if (!mip_chain(image->pixels, image->width, image->height, image->levels)) {
                qilin::rt::log("texture packs: cannot prepare mip levels for %s", qilin::utf8_path(job.file).c_str());
                continue;
            }
            const std::lock_guard lock(m_);
            done_.emplace_back(std::move(job.name), std::move(image));
            done_generation_.push_back(job.generation);
        } catch (const std::filesystem::filesystem_error&) {
            qilin::rt::log("texture packs: a replacement was skipped after a filesystem error");
        } catch (const std::bad_alloc&) {
            qilin::rt::log("texture packs: a replacement was skipped after a memory allocation failed");
        }
    }
}

}  // namespace rr7
