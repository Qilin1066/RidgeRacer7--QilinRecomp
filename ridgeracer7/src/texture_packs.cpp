#include "texture_packs.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <iterator>
#include <new>
#include <string_view>
#include <system_error>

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
        for (uint32_t y = 0; y < nh; ++y)
            for (uint32_t x = 0; x < nw; ++x) {
                uint32_t sum[4] = {};
                for (uint32_t dy = 0; dy < 2; ++dy)
                    for (uint32_t dx = 0; dx < 2; ++dx) {
                        const uint32_t v = px[from + size_t{std::min(2 * y + dy, h - 1)} * w + std::min(2 * x + dx, w - 1)];
                        for (unsigned c = 0; c < 4; ++c) sum[c] += v >> (8 * c) & 0xffu;
                    }
                uint32_t v = 0;
                for (unsigned c = 0; c < 4; ++c) v |= ((sum[c] + 2) / 4) << (8 * c);
                px[to + size_t{y} * nw + x] = v;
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
    asked_load_ = load, asked_dump_ = dump, asked_ = true;
}

void TexturePacks::reload() {
    const std::lock_guard lock(asked_m_);
    asked_ = true;
}

bool TexturePacks::update() {
    std::filesystem::path next_load, next_dump;
    bool changing = false;
    {
        const std::lock_guard lock(asked_m_);
        if (asked_) {
            next_load = asked_load_, next_dump = asked_dump_;
            asked_ = false;
            changing = true;
        }
    }
    if (changing) {
        if (dump_ != next_dump) dumped_.clear();
        load_ = std::move(next_load), dump_ = std::move(next_dump);
        ++generation_;
        // A reload makes pending replacements obsolete. Keep requested saves,
        // but stop spending I/O and decode time on the old load generation.
        {
            const std::lock_guard jobs(m_);
            std::erase_if(queue_, [generation = generation_](const Job& job) { return !job.save && job.generation != generation; });
        }

        index_.clear(), ready_.clear(), requested_.clear();
        // Prefer the shallower path, then lexical order, when packs overlap.
        std::error_code ec;
        if (!load_.empty() && std::filesystem::is_directory(load_, ec)) {
            for (auto it = std::filesystem::recursive_directory_iterator(load_, std::filesystem::directory_options::skip_permission_denied, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator();
                 it.increment(ec)) {
                std::error_code entry_error;
                if (!it->is_regular_file(entry_error)) continue;
                uint32_t w = 0, h = 0;
                uint64_t hash = 0;
                const std::string file = qilin::utf8_path(it->path().filename());
                if (!pack_hash(file, w, h, hash)) continue;
                const std::string name = pack_name(w, h, hash);
                if (const auto [at, fresh] = index_.emplace(name, it->path()); !fresh) {
                    const auto previous = at->second.lexically_relative(load_);
                    const auto candidate = it->path().lexically_relative(load_);
                    const auto old_depth = std::distance(previous.begin(), previous.end());
                    const auto new_depth = std::distance(candidate.begin(), candidate.end());
                    if (new_depth < old_depth || (new_depth == old_depth && candidate < previous)) at->second = it->path();
                }
            }
            qilin::rt::log("texture packs: %zu replacements in %s", index_.size(), qilin::utf8_path(load_).c_str());
        }
        if (!dump_.empty()) {
            ec.clear();
            std::filesystem::create_directories(dump_, ec);
            if (ec) {
                qilin::rt::log("texture packs: cannot use dump folder %s", qilin::utf8_path(dump_).c_str());
                dump_.clear();
            } else {
                qilin::rt::log("texture packs: dumping the textures drawn to %s", qilin::utf8_path(dump_).c_str());
            }
        }
        return true;
    }
    // Replacements read since: kept for their names (those read for an earlier generation dropped).
    std::vector<Completed> done;
    {
        const std::lock_guard lock(m_);
        done.swap(done_);
    }
    for (auto& item : done)
        if (item.generation == generation_) ready_[item.name] = std::move(item.image);
    return false;
}

const PackImage* TexturePacks::replacement(const std::string& name, bool mipmapped) {
    if (const auto it = ready_.find(name); it != ready_.end()) return ++replaced_, it->second.get();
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
    if (dump_.empty() || !width || !height || uint64_t{width} * height != rgba.size() ||
        name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos ||
        name.find('\0') != std::string::npos) return;
    if (!dumped_.insert(name).second) return;
    {
        const std::lock_guard lock(m_);
        queue_.push_back(Job{generation_, name, dump_ / name, false, true, width, height, std::move(rgba)});
    }
    work_.notify_one();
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
            std::error_code ec;
            if (!std::filesystem::exists(job.file, ec) && !qilin::host::save_png(job.file, job.width, job.height, job.pixels.data(), error))
                qilin::rt::log("texture packs: %s can't be written: %s", qilin::utf8_path(job.file).c_str(), error.c_str());
            continue;
        }
        try {
            auto image = std::make_unique<PackImage>();
            if (!qilin::host::load_png(job.file, image->width, image->height, image->pixels, error)) {
                qilin::rt::log("texture packs: %s cannot be read: %s", qilin::utf8_path(job.file).c_str(), error.c_str());
                continue;
            }
            const bool halves = std::has_single_bit(image->width) && std::has_single_bit(image->height);
            image->levels = job.mipmapped && halves ? static_cast<uint32_t>(std::bit_width(std::max(image->width, image->height))) : 1u;
            if (!mip_chain(image->pixels, image->width, image->height, image->levels)) {
                qilin::rt::log("texture packs: cannot prepare mip levels for %s", qilin::utf8_path(job.file).c_str());
                continue;
            }
            const std::lock_guard lock(m_);
            done_.push_back({job.generation, std::move(job.name), std::move(image)});
        } catch (const std::filesystem::filesystem_error&) {
            qilin::rt::log("texture packs: a replacement was skipped after a filesystem error");
        } catch (const std::bad_alloc&) {
            qilin::rt::log("texture packs: a replacement was skipped after a memory allocation failed");
        }
    }
}

}  // namespace rr7
