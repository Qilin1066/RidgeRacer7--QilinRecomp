#include "machine.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

namespace {
constexpr uint32_t handle = 8, work = 1024, buffer = 4096;
constexpr uint64_t read_over_buffer = 0x80610311, unknown_format = 0x80610312,
                   short_read = 0x80610313, invalid_rate = 0x80610314, invalid_data = 0x80610315;
constexpr uint64_t api_failed = 0x80610301, no_decoder = 0x80610321, unset_data = 0x80610322,
                   decoder_exists = 0x80610323, all_decoded = 0x80610331, no_data = 0x80610332,
                   unaligned_output = 0x80610333, all_in_memory = 0x80610341, too_much = 0x80610342,
                   no_second_buffer = 0x80610351, unset_loop = 0x80610361;
constexpr uint32_t out = 16384, samples = 1040, finished = 1044, left = 1048;
std::vector<uint8_t> memory(4u * 1024u * 1024u);

void put(std::span<uint8_t> bytes, size_t at, uint32_t value, unsigned count = 4) {
    for (unsigned i = 0; i < count; ++i) bytes[at + i] = static_cast<uint8_t>(value >> (i * 8));
}

uint32_t le32(const uint8_t* p) {
    return p[0] | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24);
}

uint32_t guest_word(uint32_t address) {
    const auto* p = memory.data() + address;
    return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
}

uint64_t call(std::string_view name, std::initializer_list<uint64_t> args) {
    for (const auto& item : rr7::atrac_imports()) {
        if (name != item.name) continue;
        rr7::Cpu cpu{};
        std::copy(args.begin(), args.end(), std::begin(cpu.r) + 3);
        item.handler(cpu);
        return cpu.r[3];
    }
    std::cerr << "Missing ATRAC import " << name << '\n';
    std::exit(1);
}

void expect(bool true_value, const char* scenario) {
    if (true_value) return;
    std::cerr << scenario << '\n';
    std::exit(1);
}

struct Wave {
    std::vector<uint8_t> bytes{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E'};
    size_t format = 0, fact = 0, sampler = 0, data = 0;

    size_t chunk(std::string_view name, size_t length) {
        bytes.insert(bytes.end(), name.begin(), name.end());
        const auto size_at = bytes.size();
        bytes.resize(size_at + 4 + length + (length & 1u));
        put(bytes, size_at, static_cast<uint32_t>(length));
        return size_at + 4;
    }

    explicit Wave(size_t fact_size = 12, size_t sampler_size = 60, uint32_t frames = 2) {
        chunk("JUNK", 1);
        format = chunk("fmt ", 40);
        put(bytes, format, 0xfffe, 2);
        put(bytes, format + 2, 2, 2);
        put(bytes, format + 4, 48000);
        put(bytes, format + 12, 64, 2);
        put(bytes, format + 16, 22, 2);
        constexpr uint8_t guid[]{0xbf, 0xaa, 0x23, 0xe9, 0x58, 0xcb, 0x71, 0x44,
                                 0xa1, 0x19, 0xff, 0xfa, 0x01, 0xe4, 0xce, 0x62};
        std::copy(std::begin(guid), std::end(guid), bytes.begin() + static_cast<std::ptrdiff_t>(format + 24));
        fact = chunk("fact", fact_size);
        if (fact_size >= 4) put(bytes, fact, frames * 2048);
        sampler = chunk("smpl", sampler_size);
        if (sampler_size >= 32) put(bytes, sampler + 28, 1);
        if (sampler_size >= 60) {
            put(bytes, sampler + 44, 2048);
            put(bytes, sampler + 48, 4200);
        }
        data = chunk("data", frames * 64);
        put(bytes, 4, static_cast<uint32_t>(bytes.size()) - 8);
    }
};

uint64_t setup(std::span<const uint8_t> bytes, size_t bytes_read, uint32_t bytes_available = 4096) {
    constexpr auto set_data = "cellAtracSetDataAndGetMemSize";
    std::fill_n(memory.begin() + buffer, 4096, uint8_t{});
    std::copy(bytes.begin(), bytes.end(), memory.begin() + buffer);
    return call(set_data, {handle, buffer, bytes_available, bytes_read, work});
}

void installed_tracks(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    expect(static_cast<bool>(input), "Cannot open installed BGM container");
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    const std::array<uint8_t, 4> riff{'R', 'I', 'F', 'F'};
    size_t valid = 0;
    uint64_t hash = 14695981039346656037u;  // of all that was decoded: to hold one build's sound against another's
    for (auto cursor = bytes.begin();;) {
        cursor = std::search(cursor, bytes.end(), riff.begin(), riff.end());
        if (bytes.end() - cursor < 12) break;
        const auto* p = &*cursor++;
        const auto file_size = uint64_t{le32(p + 4)} + 8;
        if (std::memcmp(p + 8, "WAVE", 4) || file_size > static_cast<uint64_t>(&bytes.back() - p + 1))
            continue;
        const auto read = static_cast<size_t>(std::min<uint64_t>(4096, file_size));
        expect(setup({p, read}, read) == 0, "Production parser rejected an installed ATRAC track");
        expect(call("cellAtracCreateDecoder", {handle}) == 0, "FFmpeg could not open an installed ATRAC track");
        size_t frames = 0;
        size_t decoded_samples = 0;
        while (frames < 32) {
            expect(call("cellAtracGetStreamDataInfo", {handle, work, work + 4, work + 8}) == 0,
                   "Query the window for installed-track streaming");
            const auto dest = guest_word(work), available = guest_word(work + 4), position = guest_word(work + 8);
            if (available) {
                expect(dest >= buffer && uint64_t{dest} + available <= buffer + read &&
                       uint64_t{position} + available <= file_size, "Installed-track streaming window stayed in bounds");
                std::copy_n(p + position, available, memory.begin() + dest);
                expect(call("cellAtracAddStreamData", {handle, available}) == 0, "Append installed-track audio to its ring");
            }
            const auto decoded = call("cellAtracDecode", {handle, out, samples, finished, left});
            if (decoded == all_decoded) break;
            if (decoded == no_data && available != 0) continue;  // the other half of a wrapped packet follows
            expect(decoded == 0, "FFmpeg could not decode installed-track audio");
            decoded_samples += guest_word(samples);
            for (size_t i = 0; i < size_t{guest_word(samples)} * 24; ++i) hash = (hash ^ memory[out + i]) * 1099511628211u;
            ++frames;
        }
        expect(frames && decoded_samples, "Installed ATRAC track produced PCM");
        expect(call("cellAtracDeleteDecoder", {handle}) == 0, "Delete installed-track decoder");
        ++valid;
        cursor = bytes.begin() + (p - bytes.data()) + static_cast<std::ptrdiff_t>(file_size);
    }
    expect(valid == 43, "Unexpected installed ATRAC track count");
    std::cout << "Validated streaming playback for " << valid << " installed ATRAC tracks, sound " << std::hex << hash << std::dec << "\n";
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
void store32(uint32_t address, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) memory.at(address + i) = static_cast<uint8_t>(value >> ((3 - i) * 8));
}
}  // namespace rr7

namespace qilin::rt {
void log(const char*, ...) {}
}  // namespace qilin::rt

int main(int argc, char** argv) {
    constexpr auto set_data = "cellAtracSetDataAndGetMemSize";
    constexpr auto create = "cellAtracCreateDecoder", destroy = "cellAtracDeleteDecoder", decode = "cellAtracDecode";
    constexpr auto stream = "cellAtracGetStreamDataInfo", append = "cellAtracAddStreamData", loop = "cellAtracSetLoopNum";
    expect(call(create, {handle}) == unset_data && call(destroy, {handle}) == no_decoder &&
           call(decode, {handle, out, samples, finished, left}) == no_decoder, "Uninitialized handle errors");
    expect(call(set_data, {handle, buffer, 10, 12, work}) == read_over_buffer, "Read exceeds capacity");
    expect(call(set_data, {handle, UINT32_MAX - 5, 32, 12, work}) == invalid_data &&
           call(set_data, {handle, buffer, 32, 12, UINT32_MAX}) == invalid_data, "Guest span wraps");
    const Wave valid;
    for (size_t read = 0; read < valid.data; ++read)
        expect(setup(valid.bytes, read) == short_read, "Every truncated header requests additional data");
    expect(setup(valid.bytes, valid.data) == 0, "A complete header suffices for streaming");
    expect(setup(valid.bytes, valid.bytes.size()) == 0 && memory[work + 1] == 1,
           "Complete ATRAC with padded metadata and loop is accepted");
    Wave bad = valid;
    bad.bytes[0] = 'X';
    expect(setup(bad.bytes, bad.bytes.size()) == unknown_format, "Reject a foreign container");
    bad = valid;
    bad.bytes[bad.format + 24] ^= 1;
    expect(setup(bad.bytes, bad.bytes.size()) == unknown_format, "Reject another extensible codec");
    bad = valid;
    put(bad.bytes, bad.format + 4, 0);
    expect(setup(bad.bytes, bad.bytes.size()) == invalid_rate, "Reject invalid sample rate");
    bad = valid;
    put(bad.bytes, bad.format - 4, UINT32_MAX);
    expect(setup(bad.bytes, bad.bytes.size()) == invalid_data, "Chunk size cannot wrap");
    bad = valid;
    put(bad.bytes, bad.data - 4, 127);
    expect(setup(bad.bytes, bad.bytes.size()) == invalid_data, "Reject partial compressed frames");
    bad = valid;
    put(bad.bytes, bad.fact, 5000);
    expect(setup(bad.bytes, bad.bytes.size()) == invalid_data, "Reject impossible decoded sample count");
    bad = valid;
    put(bad.bytes, bad.sampler + 44, 5000);
    expect(setup(bad.bytes, bad.bytes.size()) == invalid_data, "Reject an out-of-range loop start");
    expect(setup(Wave{3}.bytes, Wave{3}.bytes.size()) == invalid_data &&
           setup(Wave{12, 36}.bytes, Wave{12, 36}.bytes.size()) == invalid_data,
           "Reject truncated fact and sampler records");
    const Wave short_fact{4};
    expect(setup(short_fact.bytes, short_fact.bytes.size()) == 0, "Count-only fact has no priming delay");
    expect(call("cellAtracGetChannel", {handle, work}) == 0 && memory[work + 3] == 2,
           "Guest channel query still works");
    expect(call(create, {handle}) == 0 && call(create, {handle}) == decoder_exists &&
           call(set_data, {handle, buffer, short_fact.bytes.size(), short_fact.bytes.size(), work}) == decoder_exists,
           "Real decoder initialization preserves a live handle");
    expect(call("cellAtracGetChannel", {handle, UINT32_MAX}) == invalid_data &&
           call(decode, {handle, out + 1, samples, finished, left}) == unaligned_output &&
           call(decode, {handle, UINT32_MAX - 15, samples, finished, left}) == invalid_data,
           "Reject invalid result and PCM outputs before writing");
    expect(call("cellAtracGetSecondBufferInfo", {handle}) == no_second_buffer &&
           call("cellAtracSetSecondBuffer", {handle}) == no_second_buffer, "Single-ring decoder reports no second buffer");
    expect(call(append, {handle, 1}) == all_in_memory, "Reject streaming input when the complete file is present");
    expect(call(loop, {handle, 0xfffffffeu}) == unset_loop, "Reject loop counts below minus one");
    memory[buffer + short_fact.data] = 0xff;
    memory[buffer + short_fact.data + 64] = 0xff;
    std::fill_n(memory.begin() + out, 2048 * 8, uint8_t{0x5a});
    expect(call(decode, {handle, out, samples, finished, left}) == 0 && guest_word(samples) == 2048 && guest_word(finished) == 0 &&
           call("cellAtracGetInternalErrorInfo", {handle, work}) == 0 && guest_word(work) != 0 &&
           std::all_of(memory.begin() + out, memory.begin() + out + 2048 * 8, [](uint8_t v) { return v == 0; }),
           "A damaged frame is silence of its length, and its error can be asked for");
    expect(call(decode, {handle, out, samples, finished, left}) == 0 &&
           call(decode, {handle, out, samples, finished, left}) == all_decoded &&
           guest_word(finished) == 1 && guest_word(samples) == 0,
           "Corrupt frames advance to a deterministic end");
    expect(call(destroy, {handle}) == 0 && call(destroy, {handle}) == no_decoder, "Repeated decoder teardown is recoverable");

    expect(setup(valid.bytes, valid.data, static_cast<uint32_t>(valid.data + 4)) == 0,
           "Stage a ring ending shortly after the header");
    expect(call(create, {handle}) == 0 && call(decode, {handle, out, samples, finished, left}) == no_data &&
           guest_word(finished) == 0 && guest_word(samples) == 0 && guest_word(left) == 0,
           "A starved ring initializes all decode outputs");
    expect(call(stream, {handle, work, work + 4, work + 8}) == 0 && guest_word(work + 4) == 4,
           "Only contiguous bytes are exposed");
    expect(call(append, {handle, 5}) == too_much && call(append, {handle, 4}) == 0 &&
           call(stream, {handle, work, work + 4, work + 8}) == 0 &&
           guest_word(work) == buffer && guest_word(work + 8) == valid.data + 4,
           "Reject writes past the advertised ring window and wrap successful appends");
    expect(call(destroy, {handle}) == 0, "Release streaming decoder");
    Wave looped{12, 60, 4};
    put(looped.bytes, looped.sampler + 48, 2500);
    expect(setup(looped.bytes, looped.data + 160, static_cast<uint32_t>(looped.data + 240)) == 0 &&
           call(loop, {handle, 1}) == 0 && call(stream, {handle, work, work + 4, work + 8}) == 0 &&
           guest_word(work + 8) == looped.data && guest_word(work) == buffer + looped.data + 128,
           "Initial read-ahead past the loop end is rewound to the decoder's restart frame");
    expect(call(append, {handle, 32}) == 0 && call(loop, {handle, 0}) == 0 &&
           call(stream, {handle, work, work + 4, work + 8}) == 0 &&
           guest_word(work + 8) == looped.data + 128 && guest_word(work) == buffer + looped.data + 128,
           "Disabling a loop discards read-ahead from its restart and resumes at the original tail");
    for (size_t frame = 0; frame < 4; ++frame) looped.bytes[looped.data + frame * 64] = 0xff;
    expect(setup(looped.bytes, looped.bytes.size()) == 0 && call(create, {handle}) == 0,
           "Open the same track fully in memory");
    for (int frame = 0; frame < 2; ++frame)
        expect(call(decode, {handle, out, samples, finished, left}) == 0, "Advance through the fixture's undecodable frames");
    expect(call(loop, {handle, 1}) == unset_loop &&
           call(decode, {handle, out, samples, finished, left}) == 0,
           "Enabling a loop after its end reports an error and leaves the original tail playable");
    expect(call(destroy, {handle}) == 0, "Release the on-memory decoder");
    // A loop that starts in the fifth frame: two frames before it are decoded and thrown away within one call, never given
    // to the game as an answer without samples; and the loop goes round exactly.
    Wave late{12, 60, 6};
    put(late.bytes, late.sampler + 44, 4 * 2048 + 100);
    put(late.bytes, late.sampler + 48, 5 * 2048 + 99);
    for (size_t frame = 0; frame < 6; ++frame) late.bytes[late.data + frame * 64] = 0xff;
    expect(setup(late.bytes, late.bytes.size()) == 0 && call(loop, {handle, 1}) == 0 && call(create, {handle}) == 0, "Open the looped track");
    uint32_t total = 0;
    uint64_t answer = 0;
    while ((answer = call(decode, {handle, out, samples, finished, left})) == 0) {
        expect(guest_word(samples) != 0, "No answer without samples while there is data");
        total += guest_word(samples);
    }
    expect(answer == all_decoded && total == 6 * 2048 + 2048, "The track and its loop once more, to the sample");
    expect(call(destroy, {handle}) == 0, "Release the looped decoder");
    // The loop's start sounds as it did the first time. (Noise that FFmpeg can decode, the last frame another than those
    // before it: the filter bank keeps some of each frame for the next but one, and a single frame decoded ahead isn't enough.)
    Wave noisy{12, 60, 6};
    put(noisy.bytes, noisy.sampler + 44, 5 * 2048);
    put(noisy.bytes, noisy.sampler + 48, 6 * 2048 - 1);
    for (size_t frame = 0; frame < 6; ++frame) {
        uint32_t noise = frame == 5 ? 549 : 240;
        uint8_t* const bytes = noisy.bytes.data() + noisy.data + frame * 64;
        for (size_t i = 0; i < 64; ++i) bytes[i] = static_cast<uint8_t>((noise = noise * 1664525 + 1013904223) >> 24);
        bytes[0] = static_cast<uint8_t>((bytes[0] & 0x1f) | 0x20);
    }
    expect(setup(noisy.bytes, noisy.bytes.size()) == 0 && call(loop, {handle, 1}) == 0 && call(create, {handle}) == 0, "Open the noisy track");
    std::vector<float> heard;
    while ((answer = call(decode, {handle, out, samples, finished, left})) == 0)
        for (uint32_t i = 0; i < guest_word(samples) * 2; ++i) heard.push_back(std::bit_cast<float>(guest_word(out + 4 * i)));
    constexpr size_t kFrameValues = 2048 * 2;
    expect(answer == all_decoded && heard.size() == 7 * kFrameValues, "The noisy track and its loop, whole");
    float peak = 0, off = 0;
    for (size_t i = 5 * kFrameValues; i < 6 * kFrameValues; ++i) {
        peak = std::max(peak, std::fabs(heard[i]));
        off = std::max(off, std::fabs(heard[i + kFrameValues] - heard[i]));
    }
    std::cout << "the loop's start: " << off / peak << " of the peak off\n";
    expect(peak > 0.1f && off < peak / 1000, "A loop's start sounds as it did the first time");
    expect(call(destroy, {handle}) == 0, "Release the noisy track's decoder");
    // A file with nothing in it that can be decoded is given up on.
    Wave ruined{12, 60, 60};
    for (size_t frame = 0; frame < 60; ++frame) ruined.bytes[ruined.data + frame * 64] = 0xff;
    std::copy(ruined.bytes.begin(), ruined.bytes.end(), memory.begin() + 65536);
    expect(call(set_data, {handle, 65536, ruined.bytes.size(), ruined.bytes.size(), work}) == 0 && call(create, {handle}) == 0, "Open the ruined track");
    unsigned silent = 0;
    while ((answer = call(decode, {handle, out, samples, finished, left})) == 0) ++silent;
    expect(answer == api_failed && silent == 47 && guest_word(samples) == 0, "Two seconds of nothing but damage end the track");
    expect(call(destroy, {handle}) == 0, "Release the ruined decoder");
    for (int index = 1; index < argc; ++index) installed_tracks(argv[index]);
}
