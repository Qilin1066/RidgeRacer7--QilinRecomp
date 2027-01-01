// PNG files, written fast (png_write.hpp).
//
// A row at a time: the filter that leaves the smallest differences (none, left, above, Paeth) chosen, the
// filtered bytes matched against those before them (one look per place in a table by the next four bytes),
// and every 48K matches and literals a deflate block with Huffman codes of its own (RFC 1951).
#include "png_write.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace qilin::host {

namespace {

// CRC-32 eight bytes at a time (a byte at a time took longer than all of the rest).
constexpr auto kCrc = [] {
    std::array<std::array<uint32_t, 256>, 8> t{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        t[0][i] = c;
    }
    for (size_t s = 1; s < 8; ++s)
        for (size_t i = 0; i < 256; ++i) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
    return t;
}();
uint32_t load32(const uint8_t* p) { return uint32_t{p[0]} | uint32_t{p[1]} << 8 | uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24; }
uint32_t crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (; n >= 8; p += 8, n -= 8) {
        const uint32_t a = c ^ load32(p), b = load32(p + 4);
        c = kCrc[7][a & 0xFF] ^ kCrc[6][a >> 8 & 0xFF] ^ kCrc[5][a >> 16 & 0xFF] ^ kCrc[4][a >> 24] ^ kCrc[3][b & 0xFF] ^
            kCrc[2][b >> 8 & 0xFF] ^ kCrc[1][b >> 16 & 0xFF] ^ kCrc[0][b >> 24];
    }
    for (; n; ++p, --n) c = kCrc[0][(c ^ *p) & 0xFF] ^ (c >> 8);
    return ~c;
}

struct Adler {
    uint32_t a = 1, b = 0;
    void add(const uint8_t* p, size_t n) {
        while (n) {
            const size_t batch = std::min<size_t>(n, 5552);  // (the most before `b` could pass 32 bits)
            size_t i = 0;
            // Sixteen at a time as two sums, which a compiler makes vectors of; one by one each waits for the last.
            for (; i + 16 <= batch; i += 16) {
                uint32_t sum = 0, weighted = 0;
                for (uint32_t k = 0; k < 16; ++k) sum += p[i + k], weighted += (16 - k) * p[i + k];
                b += 16 * a + weighted;
                a += sum;
            }
            for (; i < batch; ++i) a += p[i], b += a;
            a %= 65521, b %= 65521;
            p += batch, n -= batch;
        }
    }
};

// ---- Deflate
constexpr size_t kWindow = 32768, kLongest = 258, kBlockTokens = 48 * 1024;
constexpr unsigned kHashBits = 15;

constexpr std::array<uint16_t, 29> kLengthBase{3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                               31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<uint8_t, 29> kLengthExtra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr auto kLengthCode = [] {  // of a length less 3
    std::array<uint8_t, 256> t{};
    for (size_t code = 0; code < 29; ++code)
        for (size_t l = kLengthBase[code]; l < (code == 28 ? 259u : kLengthBase[code + 1]) && l <= 258; ++l) t[l - 3] = uint8_t(code);
    return t;
}();
unsigned distance_code(uint32_t distance) {  // 1 to 32768
    if (distance <= 4) return distance - 1;
    const unsigned top = unsigned(std::bit_width(distance - 1)) - 1;
    return 2 * top + ((distance - 1) >> (top - 1) & 1);
}
unsigned distance_extra(unsigned code) { return code < 4 ? 0 : code / 2 - 1; }
uint32_t distance_base(unsigned code) { return code < 4 ? code + 1 : ((2u + (code & 1)) << (code / 2 - 1)) + 1; }

// Codes of at most `most` bits for symbols seen `count` times (none for one never seen).
template <size_t N>
struct Codes {
    std::array<uint32_t, N> count{};
    std::array<uint8_t, N> bits{};
    std::array<uint16_t, N> code{};  // reversed: deflate sends a code's first bit first

    void make(unsigned most) {
        struct Node {
            uint64_t weight;
            int32_t left, right;
        };
        std::array<uint16_t, N> used{};
        size_t n = 0;
        for (size_t s = 0; s < N; ++s)
            if (count[s]) used[n++] = uint16_t(s);
        bits.fill(0);
        if (n == 0) used[n++] = 0;
        if (n == 1) used[n++] = used[0] == 0 ? 1 : 0;  // (a decoder may refuse a table of a single code)
        std::sort(used.begin(), used.begin() + std::ptrdiff_t(n), [&](uint16_t a, uint16_t b) { return count[a] != count[b] ? count[a] < count[b] : a < b; });
        // Huffman's tree from two queues: the symbols by count, and the pairs made, which come in order.
        std::array<Node, 2 * N> nodes{};
        for (size_t i = 0; i < n; ++i) nodes[i] = {count[used[i]], -1, -1};
        size_t leaf = 0, pair = n, end = n;
        const auto take = [&] {
            const bool from_leaf = leaf < n && (pair >= end || nodes[leaf].weight <= nodes[pair].weight);
            return int32_t(from_leaf ? leaf++ : pair++);
        };
        while (end < 2 * n - 1) {
            const int32_t left = take(), right = take();
            nodes[end] = {nodes[size_t(left)].weight + nodes[size_t(right)].weight, left, right};
            ++end;
        }
        std::array<uint8_t, 2 * N> depth{};
        std::array<uint32_t, 64> of_length{};
        for (size_t i = end; i-- > n;) {
            const uint8_t d = uint8_t(std::min(depth[i] + 1, 63));
            depth[size_t(nodes[i].left)] = d, depth[size_t(nodes[i].right)] = d;
        }
        for (size_t i = 0; i < n; ++i) ++of_length[std::min<unsigned>(depth[i], most)];
        // Cut to `most` bits, the codes no longer fit: one of the longest beside a shorter one's place, until they do.
        uint64_t total = 0;
        for (unsigned l = 1; l <= most; ++l) total += uint64_t{of_length[l]} << (most - l);
        while (total > uint64_t{1} << most) {
            --of_length[most];
            for (unsigned l = most - 1; l > 0; --l)
                if (of_length[l]) {
                    --of_length[l];
                    of_length[l + 1] += 2;
                    break;
                }
            --total;
        }
        // The rarest symbols get the longest codes.
        size_t i = 0;
        for (unsigned l = most; l > 0; --l)
            for (uint32_t k = 0; k < of_length[l]; ++k) bits[used[i++]] = uint8_t(l);
        std::array<uint32_t, 16> next{};
        for (unsigned l = 1, c = 0; l <= most; ++l) {
            c = (c + (l > 1 ? of_length[l - 1] : 0)) << 1;
            next[l] = c;
        }
        for (size_t s = 0; s < N; ++s) {
            if (!bits[s]) continue;
            uint32_t c = next[bits[s]]++, r = 0;
            for (unsigned b = 0; b < bits[s]; ++b) r = r << 1 | (c & 1), c >>= 1;
            code[s] = uint16_t(r);
        }
    }
};

class Deflate {
public:
    explicit Deflate(std::vector<uint8_t>& out) : out_(out), head_(size_t{1} << kHashBits, kNever), tokens_(kBlockTokens) {}

    // The bytes `from` to `to` of `data`, which holds all that came before (matches reach back 32K).
    void add(const uint8_t* data, size_t from, size_t to) {
        size_t at = from;
        while (at < to) {
            const size_t left = to - at;
            if (left >= 4) {
                const uint32_t next = load32(data + at);
                uint32_t& seen = head_[next * 0x9E3779B1u >> (32 - kHashBits)];
                const size_t before = seen;
                seen = uint32_t(at);
                if (before != kNever && at - before <= kWindow && load32(data + before) == next) {
                    const size_t most = std::min(left, kLongest);
                    size_t length = 4;
                    while (length < most && data[before + length] == data[at + length]) ++length;
                    match(uint32_t(length), uint32_t(at - before));
                    // (Within a match only its end is remembered: most of the time goes to these looks.)
                    if (at + length + 3 < to) head_[load32(data + at + length - 1) * 0x9E3779B1u >> (32 - kHashBits)] = uint32_t(at + length - 1);
                    at += length;
                    misses_ = 0;
                    continue;
                }
                // Nothing here has come before for a while (noise): look at fewer places.
                const size_t run = std::min<size_t>(1 + (misses_++ >> 6), std::min<size_t>(left, 16));
                for (size_t k = 0; k < run; ++k) literal(data[at + k]);
                at += run;
                continue;
            }
            literal(data[at++]);
        }
    }
    // The data moved down by `bytes`: the places remembered with it, those before its new start forgotten.
    void forget(size_t bytes) {
        for (uint32_t& seen : head_) seen = seen != kNever && seen >= bytes ? uint32_t(seen - bytes) : kNever;
    }
    void finish() {
        block(true);
        if (pending_) out_.push_back(uint8_t(hold_));
        hold_ = 0, pending_ = 0;
    }

private:
    static constexpr uint32_t kNever = UINT32_MAX;

    void literal(uint8_t byte) {
        if (used_ == kBlockTokens) block(false);
        tokens_[used_++] = byte;
        ++symbols_.count[byte];
    }
    void match(uint32_t length, uint32_t distance) {
        if (used_ == kBlockTokens) block(false);
        tokens_[used_++] = distance << 9 | length;  // (a distance is 1 or more: no literal looks like it)
        ++symbols_.count[257u + kLengthCode[length - 3]];
        ++distances_.count[distance_code(distance)];
    }
    void put(uint64_t bits, unsigned count) {  // at most 32 at a time
        hold_ |= bits << pending_;
        pending_ += count;
        while (pending_ >= 8) {
            out_.push_back(uint8_t(hold_));
            hold_ >>= 8, pending_ -= 8;
        }
    }
    void block(bool last) {
        ++symbols_.count[256];
        symbols_.make(15), distances_.make(15);
        size_t literals = 286, distances = 30;
        while (literals > 257 && !symbols_.bits[literals - 1]) --literals;
        while (distances > 1 && !distances_.bits[distances - 1]) --distances;
        // The two tables' lengths as runs, with codes of their own.
        std::array<uint8_t, 316> lengths{};
        std::copy_n(symbols_.bits.begin(), literals, lengths.begin());
        std::copy_n(distances_.bits.begin(), distances, lengths.begin() + std::ptrdiff_t(literals));
        struct Run {
            uint8_t symbol, extra;
        };
        std::array<Run, 316> runs{};
        size_t run_count = 0;
        Codes<19> meta;
        const size_t total = literals + distances;
        for (size_t i = 0; i < total;) {
            const uint8_t l = lengths[i];
            size_t same = 1;
            while (i + same < total && lengths[i + same] == l) ++same;
            Run run{l, 0};
            size_t taken = 1;
            if (l == 0 && same >= 3) {
                taken = std::min<size_t>(same, 138);
                run = taken <= 10 ? Run{17, uint8_t(taken - 3)} : Run{18, uint8_t(taken - 11)};
            } else if (l != 0 && i > 0 && lengths[i - 1] == l && same >= 3) {
                taken = std::min<size_t>(same, 6);
                run = {16, uint8_t(taken - 3)};
            }
            runs[run_count++] = run;
            ++meta.count[run.symbol];
            i += taken;
        }
        meta.make(7);
        constexpr std::array<uint8_t, 19> order{16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        size_t metas = 19;
        while (metas > 4 && !meta.bits[order[metas - 1]]) --metas;
        put(last ? 1 : 0, 1), put(2, 2);
        put(literals - 257, 5), put(distances - 1, 5), put(metas - 4, 4);
        for (size_t i = 0; i < metas; ++i) put(meta.bits[order[i]], 3);
        for (size_t i = 0; i < run_count; ++i) {
            put(meta.code[runs[i].symbol], meta.bits[runs[i].symbol]);
            if (runs[i].symbol >= 16) put(runs[i].extra, runs[i].symbol == 16 ? 2u : runs[i].symbol == 17 ? 3u : 7u);
        }
        // The most this block's tokens can take, so that each is written without looking for room.
        const size_t at = out_.size();
        out_.resize(at + used_ * 6 + 16);
        uint8_t* to = out_.data() + at;
        uint64_t hold = hold_;
        unsigned pending = pending_;
        const auto drain = [&] {
            for (int k = 0; k < 4; ++k) to[k] = uint8_t(hold >> (8 * k));
            const unsigned bytes = std::min(pending / 8, 4u);
            to += bytes, hold >>= 8 * bytes, pending -= 8 * bytes;
        };
        for (size_t i = 0; i < used_; ++i) {
            const uint32_t token = tokens_[i];
            if (token < 256) {
                hold |= uint64_t{symbols_.code[token]} << pending, pending += symbols_.bits[token];
            } else {
                const uint32_t length = token & 511, distance = token >> 9;
                const unsigned lc = kLengthCode[length - 3], dc = distance_code(distance);
                hold |= uint64_t{symbols_.code[257 + lc]} << pending, pending += symbols_.bits[257 + lc];
                hold |= uint64_t{length - kLengthBase[lc]} << pending, pending += kLengthExtra[lc];
                if (pending >= 32) drain();
                hold |= uint64_t{distances_.code[dc]} << pending, pending += distances_.bits[dc];
                hold |= uint64_t{distance - distance_base(dc)} << pending, pending += distance_extra(dc);
            }
            if (pending >= 32) drain();
        }
        hold_ = hold, pending_ = pending;
        out_.resize(size_t(to - out_.data()));
        put(symbols_.code[256], symbols_.bits[256]);
        symbols_.count.fill(0), distances_.count.fill(0);
        used_ = 0;
    }

    std::vector<uint8_t>& out_;
    std::vector<uint32_t> head_;    // the last place with this hash
    std::vector<uint32_t> tokens_;  // a literal's byte, or a match: its distance above its length's nine bits
    size_t used_ = 0;
    uint32_t misses_ = 0;
    Codes<286> symbols_;
    Codes<30> distances_;
    uint64_t hold_ = 0;
    unsigned pending_ = 0;
};

// ---- PNG's filters: `out` gets the type and the differences; the sum of their sizes is the answer.
uint32_t size_of(const uint8_t* p, size_t n) {
    uint32_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += uint32_t(std::abs(int(int8_t(p[i]))));
    return sum;
}
void filter_row(unsigned type, const uint8_t* row, const uint8_t* above, size_t n, size_t pixel, uint8_t* out) {
    out[0] = uint8_t(type), ++out;
    switch (type) {
    case 0: std::memcpy(out, row, n); break;
    case 1:
        for (size_t i = 0; i < pixel; ++i) out[i] = row[i];
        for (size_t i = pixel; i < n; ++i) out[i] = uint8_t(row[i] - row[i - pixel]);
        break;
    case 2:
        for (size_t i = 0; i < n; ++i) out[i] = uint8_t(row[i] - above[i]);
        break;
    default:
        for (size_t i = 0; i < pixel; ++i) out[i] = uint8_t(row[i] - above[i]);
        for (size_t i = pixel; i < n; ++i) {
            const int a = row[i - pixel], b = above[i], c = above[i - pixel];
            const int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c);
            const int nearest = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            out[i] = uint8_t(row[i] - nearest);
        }
        break;
    }
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}

}  // namespace

std::vector<uint8_t> png_file(const uint8_t* rgba, uint32_t width, uint32_t height, bool alpha, bool srgb) {
    const size_t pixel = alpha ? 4 : 3, bytes = size_t{width} * pixel, stride = bytes + 1;
    std::vector<uint8_t> png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png.reserve(stride * height / 3 + 4096);
    put32(png, 13);
    const size_t header = png.size();
    png.insert(png.end(), {'I', 'H', 'D', 'R'});
    put32(png, width), put32(png, height);
    png.insert(png.end(), {8, uint8_t(alpha ? 6 : 2), 0, 0, 0});  // 8 bits a channel, deflate, the one filter set, not interlaced
    put32(png, crc32(png.data() + header, png.size() - header));
    if (srgb) {
        put32(png, 1);
        const size_t from = png.size();
        png.insert(png.end(), {'s', 'R', 'G', 'B', 0});
        put32(png, crc32(png.data() + from, 5));
    }
    put32(png, 0);  // (the length, below)
    const size_t idat = png.size();
    png.insert(png.end(), {'I', 'D', 'A', 'T', 0x78, 0x01});

    // The filtered rows of the last 32K and more, so that matches have them to look at; moved down when full.
    const size_t room = std::max(stride * 4, size_t{256} << 10) + kWindow;
    std::vector<uint8_t> filtered(room);
    std::vector<uint8_t> rows(2 * bytes), tries(4 * stride);  // (the row above the first is all zeros)
    uint8_t *row = rows.data(), *above = rows.data() + bytes;
    Deflate deflate(png);
    Adler adler;
    size_t at = 0;
    for (uint32_t y = 0; y < height; ++y, std::swap(row, above)) {
        const uint8_t* const line = rgba + size_t{y} * width * 4;
        if (alpha) std::memcpy(row, line, bytes);
        else
            for (size_t x = 0; x < width; ++x) row[3 * x] = line[4 * x], row[3 * x + 1] = line[4 * x + 1], row[3 * x + 2] = line[4 * x + 2];
        unsigned best = 0;
        uint32_t smallest = UINT32_MAX;
        for (const unsigned type : {2u, 1u, 4u, 0u}) {
            uint8_t* const tried = tries.data() + (type == 4 ? 3 : type) * stride;
            filter_row(type, row, above, bytes, pixel, tried);
            const uint32_t size = size_of(tried + 1, bytes);
            if (size < smallest) smallest = size, best = type;
            if (smallest == 0) break;  // (the same as the row above: nothing is smaller)
        }
        if (at + stride > room) {
            deflate.forget(at - kWindow);
            std::memmove(filtered.data(), filtered.data() + at - kWindow, kWindow);
            at = kWindow;
        }
        std::memcpy(filtered.data() + at, tries.data() + (best == 4 ? 3 : best) * stride, stride);
        adler.add(filtered.data() + at, stride);
        deflate.add(filtered.data(), at, at + stride);
        at += stride;
    }
    deflate.finish();
    put32(png, adler.b << 16 | adler.a);
    const uint32_t size = uint32_t(png.size() - idat - 4);
    for (int k = 0; k < 4; ++k) png[idat - 4 + size_t(k)] = uint8_t(size >> (24 - 8 * k));
    put32(png, crc32(png.data() + idat, png.size() - idat));
    put32(png, 0);
    png.insert(png.end(), {'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82});
    return png;
}

}  // namespace qilin::host
