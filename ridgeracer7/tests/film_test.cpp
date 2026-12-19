// Exercise the actual picture-output handler with a protected guest buffer.
// Synthetic pictures stand in for decoded MPEG frames; no game or GPU is needed.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <future>
#include <tuple>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "../src/film.cpp"

namespace {
uint8_t* memory = nullptr;
size_t page = 0, memory_size = 0;
uint32_t destination = 0;
uint64_t capacity = UINT64_MAX, expected_bytes = 0;
unsigned prepared = 0;
std::mutex write_mutex;
bool no_access = false;
void (*descriptor_hook)(rr7::Cpu&, uint32_t) = nullptr;
bool run_audio_worker = false;

void check(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}
void protect_output(bool writable) {
    if (expected_bytes == 0) return;
    const size_t from = destination / page * page;
    const size_t end = (destination + expected_bytes + page - 1) / page * page;
#if defined(_WIN32)
    DWORD old = 0;
    check(VirtualProtect(memory + from, end - from, writable ? PAGE_READWRITE : no_access ? PAGE_NOACCESS : PAGE_READONLY, &old) != 0, "protect guest output");
#else
    check(mprotect(memory + from, end - from, writable ? PROT_READ | PROT_WRITE : no_access ? PROT_NONE : PROT_READ) == 0, "protect guest output");
#endif
}

void picture(uint32_t format, uint64_t room = UINT64_MAX, uint32_t width = 64, uint32_t height = 64) {
    using namespace rr7;
    capacity = room;
    prepared = 0;
    const uint64_t y_bytes = uint64_t{width} * height, uv_bytes = uint64_t{(width + 1) / 2} * ((height + 1) / 2);
    const uint64_t row_bytes = uint64_t{width} * 4;
    expected_bytes = format == 3 ? y_bytes + 2 * uv_bytes : y_bytes * 4;
    if (room < expected_bytes) expected_bytes = format == 3 ? std::min(room, y_bytes) : room / row_bytes * row_bytes;
    std::memset(memory, 0xcc, memory_size);
    store32(0x1000, format); store32(0x1004, 1); memory[0x1008] = 0xff;
    auto d = std::make_shared<Decoder>();
    d->pictures.push_back(Picture{width, height, std::vector<uint8_t>(static_cast<size_t>(y_bytes), 16), std::vector<uint8_t>(static_cast<size_t>(uv_bytes), 128), std::vector<uint8_t>(static_cast<size_t>(uv_bytes), 128)});
    const auto* plane_storage = d->pictures.front().y.data();
    g_decoders[1] = d;
    protect_output(false);
    Cpu c; c.r[3] = 1; c.r[4] = 0x1000; c.r[5] = destination;
    cellVdecGetPicture(c);
    check(c.r[3] == kOk && d->pictures.empty(), "picture consumed successfully");
    check(prepared == (expected_bytes != 0 ? 1u : 0u), "native writer must guard nonempty output only");
    check(write_mutex.try_lock(), "native write guard must be released on return");
    write_mutex.unlock();
    check(memory[destination - 1] == 0xcc && memory[destination + expected_bytes] == 0xcc, "output stays within its bounds");
    for (uint64_t i = 0; i < expected_bytes; ++i) {
        const uint8_t expected = format == 3 ? (i < y_bytes ? 16 : 128) : (i % 4 == 0 ? 255 : 0);
        check(memory[destination + i] == expected, "picture bytes unchanged");
    }
    const auto recycled = take_picture_buffer(*d, width + 1, height + 1);
    check(recycled.width == width + 1 && recycled.height == height + 1 && recycled.y.data() == plane_storage && d->spare_pictures.empty(),
          "the next decoded picture reuses retired plane storage and gets current dimensions");
    g_decoders.clear();
}

void program_stream() {
    using namespace rr7;
    const std::array<uint8_t, 10> video{0,0,1,0xe0, 0,4, 0x80,0,0, 0x42};
    const std::array<uint8_t, 14> audio{0,0,1,0xbd, 0,8, 0x80,0,0, 0x80,0,0,0, 0x24};
    std::vector<uint8_t> stream{0,0,1,0xba, 0,0,0,0, 0,0,0,0,0,1, 0xff};
    stream.insert(stream.end(), video.begin(), video.end());
    stream.insert(stream.end(), audio.begin(), audio.end());
    stream.insert(stream.end(), {0,0,1,0xb9,0});
    std::vector<ProgramPacket> packets;
    check(program_packets(stream, packets) && packets.size() == 3 && packets[0].payload.size() == 1 &&
          packets[0].payload.front() == 0x42 && packets[1].payload.size() == 5 &&
          packets[1].payload.back() == 0x24 && packets[2].code == 0xb9, "valid ordered film packets");
    check(!program_packets(std::span(stream).first(4), packets), "pack header checked before reading stuffing length");
    check(!program_packets(std::span(stream).first(14), packets), "pack stuffing must fit");
    check(!program_packets(std::span(video).first(5), packets), "packet length must fit");
    check(!program_packets(std::span(video).first(9), packets), "PES packet must fit");
    auto bad = video;
    bad[8] = 8;
    check(!program_packets(bad, packets), "PES optional header lies inside its envelope");
    auto bad_audio = audio;
    bad_audio[8] = 2;
    check(!program_packets(bad_audio, packets), "private audio prefix must lie inside its payload");
    stream.back() = 1;
    check(!program_packets(stream, packets), "non-padding bytes cannot end the chunk");
    check(program_packets(video, packets) && packets.size() == 1 && packets[0].payload.front() == 0x42,
          "a new chunk replaces the previous packet list after an error");

    const std::array<uint8_t, 1> input{0x42};
    Unit padded(input.data(), input.size());
    const auto suffix = std::span(padded.data() + padded.size(), AV_INPUT_BUFFER_PADDING_SIZE);
    check(std::ranges::all_of(suffix, [](uint8_t byte) { return byte == 0; }), "zeroed FFmpeg parser padding");
    const std::array<uint8_t, 3> larger{0xff, 0xff, 0xff};
    padded.assign(larger.data(), larger.size());
    padded.assign(input.data(), input.size());
    check(padded.size() == 1 && padded.data()[0] == 0x42 &&
          std::ranges::all_of(std::span(padded.data() + 1, AV_INPUT_BUFFER_PADDING_SIZE), [](uint8_t v) { return v == 0; }),
          "reused parser input resets its padding after a shorter packet");
    Unit flush(nullptr, 0);
    check(flush.size() == 0 && flush.data()[0] == 0, "zero-sized parser flush has valid padding");
}

void demux_state() {
    using namespace rr7;
    using namespace std::chrono_literals;
    Cpu query;
    store32(0, 0x11111111);
    cellDmuxQueryEsAttr(query);
    check(query.r[3] == kDmuxArgument && load32(0) == 0x11111111, "null stream attributes are rejected before writing");
    query.r[6] = UINT32_MAX - 2;
    cellDmuxQueryEsAttr(query);
    check(query.r[3] == kDmuxArgument, "stream attributes may not cross guest memory bounds");
    query.r[6] = 0x1200;
    cellDmuxQueryEsAttr(query);
    check(query.r[3] == kOk && load32(0x1200) == 4u * 1024 * 1024, "valid stream attributes still report the required buffer");
    auto d = std::make_shared<Demuxer>();
    auto e = std::make_shared<Es>();
    d->handle = 5;
    e->handle = 10;
    e->demuxer = d->handle;
    e->memory = 0x20000;
    e->memory_size = 4096;
    g_demuxers[d->handle] = d;
    g_es[e->handle] = e;
    d->es[e->handle] = e;
    e->ready.resize(kInfoSlots, Au{e->memory, 64, 0x1100});
    check(ring_room(*e, 1) == 0, "full access-unit metadata ring blocks reuse");

    Cpu c;
    c.r[3] = e->handle;
    c.r[4] = 0;
    cellDmuxGetAu(c);
    check(c.r[3] == kDmuxArgument && e->ready.size() == kInfoSlots, "null output does not consume a unit");
    c.r[3] = e->handle;
    cellDmuxReleaseAu(c);
    check(c.r[3] == kDmuxSequence && e->ready.size() == kInfoSlots, "out-of-sequence release preserves queued units");
    c.r[3] = e->handle;
    c.r[4] = 0x1400;
    cellDmuxGetAu(c);
    check(c.r[3] == kOk && load32(0x1400) == 0x1100 && ring_room(*e, 1) == 0, "taken units still occupy metadata");
    c.r[3] = e->handle;
    cellDmuxReleaseAu(c);
    check(c.r[3] == kOk && ring_room(*e, 1) == e->memory, "release makes the metadata slot available");
    e->ready.resize(kInfoSlots, Au{e->memory, 64, 0x1100});

    for (bool disable : {false, true}) {
        const uint8_t byte = 0;
        auto producer = std::async(std::launch::async, [&] {
            Cpu thread_cpu;
            std::unique_lock lock(g_mutex);
            found(thread_cpu, *d, *e, &byte, 1, lock);
        });
        check(producer.wait_for(25ms) == std::future_status::timeout, "producer waits when the ring is full");
        c.r[3] = e->handle;
        if (disable) cellDmuxDisableEs(c);
        else cellDmuxResetEs(c);
        check(c.r[3] == kOk && producer.wait_for(1s) == std::future_status::ready, "reset or disable wakes the producer");
        producer.get();
        if (!disable) {
            check(e->ready.empty(), "reset leaves the previous access unit discarded");
            e->ready.resize(kInfoSlots, Au{e->memory, 64, 0x1100});
        }
    }
    c.r[3] = d->handle;
    c.r[4] = UINT32_MAX - 3;
    c.r[5] = 8;
    cellDmuxSetStream(c);
    check(c.r[3] == kDmuxArgument && d->chunks.empty(), "wrapping guest stream is rejected");
    c.r[3] = d->handle;
    c.r[4] = 0x4000;
    c.r[5] = 16;
    c.r[7] = UINT64_C(0xfedcba9876543210);
    cellDmuxSetStream(c);
    check(c.r[3] == kOk && d->chunks.front().user == UINT64_C(0xfedcba9876543210), "preserve a chunk's guest metadata");
    d->worker = std::this_thread::get_id();
    c.r[3] = d->handle;
    cellDmuxClose(c);
    check(c.r[3] == kDmuxSequence && !d->closing, "a demux callback cannot join its own worker");
    g_demuxers.clear();
}

void demux_audio_frames() {
    using namespace rr7;
    auto d = std::make_shared<Demuxer>();
    auto e = std::make_shared<Es>();
    d->handle = 5;
    e->handle = 10;
    e->demuxer = d->handle;
    e->memory = 0x20000;
    e->memory_size = 4096;
    e->info_slots = 0x22000;
    e->message = 0x23000;
    e->callback = 1;
    g_demuxers[d->handle] = d;
    g_es[e->handle] = e;
    d->es[e->handle] = e;
    descriptor_hook = [](Cpu& cpu, uint32_t function) {
        check(function == 1, "demux announces an audio frame");
        if (cpu.r[6]) {
            cpu.r[3] = cpu.r[4];
            cellDmuxResetEs(cpu);
            check(cpu.r[3] == kOk, "guest callback can reset the source stream");
        }
    };
    const std::array<uint8_t, 16> frame{0x0f, 0xd0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    std::array<uint8_t, 32> two_frames{};
    std::ranges::copy(frame, two_frames.begin());
    std::ranges::copy(frame, two_frames.begin() + frame.size());
    Cpu cpu;
    std::unique_lock lock(g_mutex);
    cut_sound(cpu, *d, *e, two_frames.data(), 11, lock);
    check(e->ready.empty() && e->pending.size() == 11, "retain a partial audio frame");
    cut_sound(cpu, *d, *e, two_frames.data() + 11, two_frames.size() - 11, lock);
    check(e->ready.size() == 2 && e->pending.empty() && std::memcmp(memory + e->memory, two_frames.data(), two_frames.size()) == 0,
          "queue both complete frames with identical bytes");
    cut_sound(cpu, *d, *e, two_frames.data(), 20, lock);
    check(e->ready.size() == 3 && e->pending_from == frame.size() && e->pending.size() - e->pending_from == 4,
          "a partial frame stays buffered behind the consumed prefix");
    e->argument = 1;
    cut_sound(cpu, *d, *e, two_frames.data() + 20, two_frames.size() - 20, lock);
    check(e->ready.empty() && e->pending.empty() && e->pending_from == 0 && e->resets == 1,
          "a reset discards both the buffered source and its consumed prefix");
    e->argument = 0;
    e->id = 0xbd;
    e->sub = 0x80;
    auto other = std::make_shared<Es>();
    other->id = 0xbd;
    other->sub = 0x81;
    d->es[11] = other;
    std::vector<uint8_t> packet{0, 0, 1, 0xbd, 0, 39, 0x80, 0, 0, 0x80, 0, 0, 0};
    packet.insert(packet.end(), two_frames.begin(), two_frames.end());
    std::vector<ProgramPacket> packets;
    std::vector<std::shared_ptr<Es>> streams;
    Unit parser_input(nullptr, 0);
    check(demux_chunk(cpu, *d, packet, lock, packets, streams, parser_input) && e->ready.size() == 2 && other->ready.empty() && streams.empty(),
          "route private audio to its substream and release the snapshot after the packet");
    descriptor_hook = nullptr;
    g_es.clear();
    g_demuxers.clear();
}

void pamf_reader() {
    using namespace rr7;
    constexpr uint32_t header = 0x15000, reader = 0x16000, out = 0x17000;
    std::memset(memory + header, 0, 2048);
    std::memcpy(memory + header, "PAMF0041", 8);
    store32(header + 8, 1);
    store32(header + 12, 2);
    store16(header + 0x86, 2);
    auto* first = memory + header + kPamfTable;
    first[0] = 0x02; first[4] = 0xe4; first[0x10] = 0xff; first[0x12] = 0xc4;
    auto* second = first + kPamfEntrySize;
    second[0] = 0xdc; second[4] = 0xbd; second[5] = 3; second[0x12] = 6;
    Cpu c;
    const auto measure = [&](uint64_t file, uint32_t result) {
        c.r[3] = header; c.r[4] = file; c.r[5] = result;
        cellPamfGetHeaderSize(c);
        return c.r[3];
    };
    check(measure(6144, out) == kOk && load32(out + 4) == 2048, "read the correct sector-scaled header size");
    check(measure(0, 0) == kOk, "PAMF size probe accepts optional file size and output");
    check(measure(6143, out) == kPamfInvalid && load32(out + 4) == 2048, "explicit file size must match the PAMF layout");
    check(measure(0, UINT32_MAX - 3) == kPamfArgument, "size output cannot wrap guest memory");
    memory[header + 7] = '2';
    check(measure(0, out) == kPamfVersion, "unsupported PAMF version reports an error");
    memory[header + 7] = '1';
    const auto init = [&] {
        c.r[3] = reader; c.r[4] = header; c.r[5] = 6144; c.r[6] = 1;
        cellPamfReaderInitialize(c);
        return c.r[3];
    };
    store16(header + 0x86, 100);
    check(init() == kPamfInvalid && g_readers.empty(), "stream entries cannot extend beyond the header");
    store16(header + 0x86, 2);
    check(init() == kOk, "initialize the first stream with supported validation flags");
    c.r[3] = reader; c.r[4] = out; c.r[5] = out + 1;
    cellPamfReaderGetStreamTypeAndChannel(c);
    check(c.r[3] == kOk && memory[out] == 1 && memory[out + 1] == 4, "stream channel comes from its encoded ID");
    std::memset(memory + out, 0xee, 128);
    c.r[3] = reader; c.r[4] = out; c.r[5] = 13;
    cellPamfReaderGetStreamInfo(c);
    check(c.r[3] == kPamfArgument && memory[out] == 0xee && memory[out + 12] == 0xee, "short metadata output stays intact");
    c.r[3] = reader; c.r[4] = out; c.r[5] = 128;
    cellPamfReaderGetStreamInfo(c);
    check(c.r[3] == kOk && memory[out] == 255 && memory[out + 1] == 1 && memory[out + 2] == 1 && memory[out + 24] == 0xee,
          "unknown video profile and flags use their ABI fields without clearing unrelated bytes");
    c.r[3] = reader; c.r[4] = 5; c.r[5] = 0;
    cellPamfReaderSetStreamWithTypeAndIndex(c);
    check(c.r[3] == kPamfNotFound, "requesting an absent stream is recoverable");
    c.r[3] = 3; c.r[4] = 7; c.r[5] = out;
    cellPamfStreamTypeToEsFilterId(c);
    check(c.r[3] == kOk && load32(out) == 0xbd && load32(out + 4) == 0x47, "LPCM metadata encodes its private stream ID");
    c.r[3] = 1; c.r[4] = 16; c.r[5] = out;
    cellPamfStreamTypeToEsFilterId(c);
    check(c.r[3] == kPamfArgument && load32(out + 4) == 0x47, "an invalid channel leaves the filter intact");
    g_readers.clear();
}

void real_pamf(const std::filesystem::path& path) {
    using namespace rr7;
    constexpr uint32_t header = 0x15000, reader = 0x16000, out = 0x17000;
    std::ifstream file(path, std::ios::binary);
    check(bool(file.read(reinterpret_cast<char*>(memory + header), 2048)), "read real PAMF header");
    Cpu c;
    c.r[3] = reader; c.r[4] = header; c.r[5] = std::filesystem::file_size(path);
    cellPamfReaderInitialize(c);
    check(c.r[3] == kOk, "initialise real PAMF metadata");
    c.r[3] = reader; c.r[4] = out; c.r[5] = 24;
    cellPamfReaderGetStreamInfo(c);
    check(c.r[3] == kOk && memory[out] != 0 && rr7::be16(memory + out + 10) > 0, "read real MPEG-2 picture metadata");
    std::vector<uint8_t> first_packs(2048 * 64);
    check(bool(file.read(reinterpret_cast<char*>(first_packs.data()), static_cast<std::streamsize>(first_packs.size()))),
          "read representative real PES packs");
    std::vector<ProgramPacket> packets;
    check(program_packets(first_packs, packets) && !packets.empty(), "validate representative real PES structures");
    g_readers.clear();
}

void decoder_guards() {
    using namespace rr7;
    Cpu c;
    constexpr uint32_t type = 0x1a00, out = 0x1a80;
    for (auto [query, open, argument, supported] : {
             std::tuple{&cellDmuxQueryAttr, &cellDmuxOpen, kDmuxArgument, 1u},
             std::tuple{&cellVdecQueryAttr, &cellVdecOpen, kVdecArgument, 0u},
             std::tuple{&cellAdecQueryAttr, &cellAdecOpen, kAdecArgument, kAtracX}}) {
        store32(type, 0xffffffff);
        store32(out, 0x12345678);
        c.r[3] = type; c.r[4] = out;
        query(c);
        check(c.r[3] == argument && load32(out) == 0x12345678, "unsupported film format is refused without writing attributes");
        store32(type, supported);
        c.r[3] = type; c.r[4] = 0xfffffffc;
        query(c);
        check(c.r[3] == argument, "film attributes must fit in guest address space");
        c.r[3] = type; c.r[4] = out;
        query(c);
        check(c.r[3] == kOk && load32(out) == 0x10000, "supported film format still reports its attribute size");
        c.r[3] = type; c.r[4] = out; c.r[5] = 0; c.r[6] = out;
        open(c);
        check(c.r[3] == argument, "film open refuses a missing callback record");
    }
    c.r[3] = 1; c.r[4] = 0;
    cellAdecStartSeq(c);
    check(c.r[3] == kAdecArgument, "sound sequence refuses a missing parameter record");
    uint8_t pixels[]{1,2,3,0,4,5,6,0};
    AVFrame frame{};
    frame.data[0] = pixels + 4;
    frame.linesize[0] = -4;
    std::vector<uint8_t> plane;
    check(copy_plane(frame, 0, 3, 2, plane) && plane == std::vector<uint8_t>{4,5,6,1,2,3},
          "negative FFmpeg stride preserves plane row order");
    frame.linesize[0] = -2;
    check(!copy_plane(frame, 0, 3, 2, plane), "decoder rejects a stride shorter than a row");

    auto vdec = std::make_shared<Decoder>();
    vdec->item = 0x1c00;
    vdec->pictures.push_back(Picture{3, 5, std::vector<uint8_t>(15), std::vector<uint8_t>(6), std::vector<uint8_t>(6)});
    g_decoders[1] = vdec;
    c.r[3] = 1; c.r[4] = 0x1a00;
    cellVdecGetPicItem(c);
    check(c.r[3] == kOk && load32(0x1a00) == vdec->item && load32(vdec->item + 8) == 27,
          "odd dimensions report both complete padded chroma planes");
    store32(0x1a00, 9);
    c.r[3] = 1; c.r[4] = 0x1a00; c.r[5] = destination;
    cellVdecGetPicture(c);
    check(c.r[3] == kVdecArgument && vdec->pictures.size() == 1, "invalid pixel format leaves queued output intact");
    store32(0x1a80, 0x2000); store32(0x1a84, 0x80000000);
    c.r[3] = 1; c.r[4] = 0; c.r[5] = 0x1a80;
    cellVdecDecodeAu(c);
    check(c.r[3] == kVdecAu && vdec->units.empty(), "access unit size must fit FFmpeg's signed packet size");
    store32(0x1a84, 16);
    vdec->closing = true;
    c.r[3] = 1;
    cellVdecDecodeAu(c);
    check(c.r[3] == kVdecSequence && vdec->units.empty(), "closing video decoders refuse new work");
    c.r[3] = 1;
    cellVdecStartSeq(c);
    check(c.r[3] == kVdecSequence, "closing video decoders refuse to start a sequence");
    c.r[3] = 1;
    cellVdecEndSeq(c);
    check(c.r[3] == kVdecSequence && !vdec->ending, "closing video decoders refuse to queue a drain");
    vdec->closing = false;
    vdec->ending = true;
    c.r[3] = 1;
    cellVdecDecodeAu(c);
    check(c.r[3] == kVdecSequence && vdec->units.empty(), "draining video decoders refuse new work");
    g_decoders.clear();

    auto adec = std::make_shared<SoundDecoder>();
    adec->item = 0x1c00;
    adec->pcm.push_back(Pcm{{0xaa,0xbb,0xcc,0xdd}});
    const auto* pcm_storage = adec->pcm.front().bytes.data();
    g_sound[1] = adec;
    constexpr uint32_t params = 0x1a80;
    store32(params + 8, 2);
    store32(params + 20, 0x84);
    memory[params + 24] = 0;
    memory[params + 25] = 1;
    adec->closing = true;
    c.r[3] = 1; c.r[4] = params;
    cellAdecStartSeq(c);
    check(c.r[3] == kAdecSequence && adec->channels_out != 2, "closing sound decoders refuse to start a sequence");
    c.r[3] = 1;
    cellAdecEndSeq(c);
    check(c.r[3] == kAdecSequence && !adec->ending, "closing sound decoders refuse to queue a drain");
    adec->closing = false;
    c.r[3] = 1; c.r[4] = 0;
    cellAdecGetPcmItem(c);
    check(c.r[3] == kAdecArgument && adec->pcm.size() == 1, "PCM item checks output argument");
    c.r[3] = 1; c.r[4] = destination; capacity = 3;
    cellAdecGetPcm(c);
    check(c.r[3] == kAdecArgument && adec->pcm.size() == 1, "short PCM destination does not consume output");
    c.r[3] = 1; c.r[4] = destination; capacity = UINT64_MAX;
    expected_bytes = 4; prepared = 0;
    protect_output(false);
    cellAdecGetPcm(c);
    check(c.r[3] == kOk && adec->pcm.empty() && prepared == 1 && load32(destination) == 0xaabbccdd,
          "PCM goes through the watched memory write guard");
    auto pcm = take_pcm_buffer(*adec);
    check(pcm.bytes.data() == pcm_storage && adec->spare_pcm.empty(), "the next PCM block reuses the retired storage");
    adec->pcm.push_back(std::move(pcm));
    c.r[3] = 1; c.r[4] = 0;
    cellAdecGetPcm(c);
    check(c.r[3] == kOk && adec->pcm.empty() && adec->spare_pcm.size() == 1 && prepared == 1,
          "dropping PCM recycles its storage without writing guest memory");
    store32(0x1a80, 0x2000); store32(0x1a84, 16);
    std::memset(memory + 0x2000, 0, 16);
    c.r[3] = 1; c.r[4] = 0x1a80;
    cellAdecDecodeAu(c);
    check(c.r[3] == kAdecArgument && adec->units.empty(), "invalid ATS header is rejected before queueing");
    memory[0x2000] = 0x0f; memory[0x2001] = 0xd0;
    c.r[3] = 1;
    cellAdecDecodeAu(c);
    check(c.r[3] == kOk && adec->units.size() == 1 && adec->units[0].size() == 16, "complete ATS unit is copied");
    adec->units.clear();
    adec->closing = true;
    c.r[3] = 1;
    cellAdecDecodeAu(c);
    check(c.r[3] == kAdecSequence && adec->units.empty(), "closing audio decoders refuse new work");
    adec->closing = false;
    adec->ending = true;
    c.r[3] = 1;
    cellAdecDecodeAu(c);
    check(c.r[3] == kAdecSequence && adec->units.empty(), "draining audio decoders refuse new work");
    g_sound.clear();
}

void film_pcm() {
    constexpr std::array<uint32_t, 7> input{0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0x7fc00005, 0x00112233};
    std::array<std::array<float, input.size()>, 6> data{};
    std::array<const float*, data.size()> planes{};
    for (size_t channel = 0; channel < data.size(); ++channel) {
        for (size_t i = 0; i < input.size(); ++i) data[channel][i] = std::bit_cast<float>(input[(i + channel) % input.size()]);
        planes[channel] = data[channel].data();
    }
    for (const int channels : {1, 2, 6}) {
        const size_t frame = static_cast<size_t>(channels) * 4;
        std::vector<uint8_t> output(2 + input.size() * frame, 0xab);
        rr7::pack_film_pcm(planes.data(), channels, input.size(), output.data() + 1);
        check(output.front() == 0xab && output.back() == 0xab, "PCM packing preserves bytes outside the buffer");
        for (size_t i = 0; i < input.size(); ++i)
            for (int k = 0; k < channels; ++k)
                check(rr7::be32(output.data() + 1 + i * frame + static_cast<size_t>(k) * 4) == input[(i + static_cast<size_t>(k)) % input.size()],
                      "film PCM words match in channel order, including the scalar tail");
    }
}

void sound_sequence_format() {
    using namespace rr7;
    auto decoder = std::make_shared<SoundDecoder>();
    decoder->handle = 1;
    decoder->callback = 2;
    const std::array<uint8_t, 8> stereo{0x0f, 0xd0, 0x48, 0x7f, 0, 0, 0, 0};
    open_atrac(*decoder, stereo.data(), 2);
    check(decoder->context->sample_rate == 48000 && decoder->context->ch_layout.nb_channels == 2,
          "the first film audio sequence has its own input format");
    g_sound[decoder->handle] = decoder;
    decoder->ending = true;
    descriptor_hook = [](Cpu& cpu, uint32_t function) {
        check(function == 2 && cpu.r[4] == 3, "the audio worker announces the end of the sequence");
        const std::lock_guard lock(g_mutex);
        const auto& d = g_sound.at(static_cast<uint32_t>(cpu.r[3]));
        check(!d->context && !d->ending, "the next audio sequence is ready to open a new format");
        d->closing = true;
    };
    run_audio_worker = true;
    sound_thread(decoder);
    run_audio_worker = false;
    descriptor_hook = nullptr;
    const std::array<uint8_t, 8> surround{0x0f, 0xd0, 0x34, 0xbf, 0, 0, 0, 0};
    open_atrac(*decoder, surround.data(), 6);
    check(decoder->context->sample_rate == 44100 && decoder->context->ch_layout.nb_channels == 6 && decoder->context->block_align == 1536,
          "the new sequence uses its own sample rate, channels and frame size");
    avcodec_free_context(&decoder->context);
    g_sound.clear();
}
template <typename DecoderMap>
void decoder_callback_close(DecoderMap& decoders, void (*close)(rr7::Cpu&), uint64_t sequence_error) {
    using namespace rr7;
    using DecoderType = typename DecoderMap::mapped_type::element_type;
    auto decoder = std::make_shared<DecoderType>();
    decoder->handle = 1;
    decoders[decoder->handle] = decoder;
    std::promise<uint64_t> callback_result;
    auto result = callback_result.get_future();
    {
        const std::lock_guard lock(g_mutex);
        decoder->thread = GuestThread([&] {
            // Enter through the decoder's close export from its own worker, as a guest callback can.
            {
                const std::lock_guard started(g_mutex);
                decoder->worker = std::this_thread::get_id();
            }
            Cpu cpu;
            cpu.r[3] = decoder->handle;
            close(cpu);
            callback_result.set_value(cpu.r[3]);
        });
    }
    check(result.get() == sequence_error, "a decoder callback cannot join its own worker");
    Cpu cpu;
    cpu.r[3] = decoder->handle;
    close(cpu);
    check(cpu.r[3] == kOk && decoders.empty(), "the owner can still close the decoder after its callback");
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory; }
uint32_t load32(uint32_t at) { return static_cast<uint32_t>(qilin::rt::read32(memory, at)); }
void store32(uint32_t at, uint32_t value) { qilin::rt::write32(memory, at, value); }
uint32_t allocate(uint32_t, uint32_t) { std::abort(); }
uint64_t heap_room(uint32_t address) { check(address == destination, "output address"); return capacity; }
RendererGuestWrite::RendererGuestWrite(uint32_t address, uint64_t bytes) : lock_(write_mutex) {
    check(address == destination && bytes == expected_bytes, "prepare the exact output range");
    // Check from a different thread: trying to lock a mutex already owned by
    // this thread would itself be undefined for std::mutex.
    auto decoder_unlocked = std::async(std::launch::async, [] {
        if (!g_mutex.try_lock()) return false;
        g_mutex.unlock();
        return true;
    });
    check(decoder_unlocked.get(), "renderer preparation must run outside the decoder lock");
    ++prepared;
    protect_output(true);
}
RendererGuestWrite::~RendererGuestWrite() = default;
void become_guest_thread(Cpu&, uint32_t, int32_t) { check(run_audio_worker, "unexpected guest thread"); }
void leave_guest_thread() {}
void call_descriptor(Cpu& cpu, uint32_t function) {
    check(descriptor_hook != nullptr, "unexpected guest callback");
    descriptor_hook(cpu, function);
}
bool holds_core() { return false; }
void give_up_core() {}
void take_core() {}
}  // namespace rr7

namespace qilin::rt {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char* format, ...) { std::fprintf(stderr, "unexpected fatal: %s\n", format); std::abort(); }
}  // namespace qilin::rt

int main(int argc, char** argv) {
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SYSTEM_INFO system{}; GetSystemInfo(&system); page = system.dwPageSize;
    memory_size = 16u << 20;
    memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, memory_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    page = static_cast<size_t>(sysconf(_SC_PAGESIZE)); memory_size = 16u << 20;
    void* mapped = mmap(nullptr, memory_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memory = mapped == MAP_FAILED ? nullptr : static_cast<uint8_t*>(mapped);
#endif
    check(memory != nullptr, "allocate guest memory");
    program_stream();
    demux_state();
    demux_audio_frames();
    film_pcm();
    sound_sequence_format();
    pamf_reader();
    for (int i = 1; i < argc; ++i) real_pamf(std::filesystem::path(argv[i]));
    destination = static_cast<uint32_t>(page * 8 + 0x480);  // unaligned, like issue #5's 225ff480
    decoder_guards();
    decoder_callback_close(rr7::g_decoders, rr7::cellVdecClose, rr7::kVdecSequence);
    decoder_callback_close(rr7::g_sound, rr7::cellAdecClose, rr7::kAdecSequence);
    picture(3);  // all three YUV planes, across page boundaries
    picture(0);  // ARGB conversion
    picture(3, 1000);  // the existing short-buffer path
    picture(0, 600);   // whole ARGB rows only
    picture(3, 0); picture(0, 0);  // zero capacity touches no page
    picture(0, 1); picture(0, 256);  // less than a row, exactly a row
    picture(3, 4608);  // clipped YUV preserves the existing luma-only behavior
    picture(3, UINT64_MAX, 3, 5); picture(0, UINT64_MAX, 3, 5);
    {
        const rr7::Picture samples{7, 1, {0, 16, 64, 128, 200, 235, 255}, {16, 128, 240, 255}, {240, 64, 128, 0}};
        constexpr std::array<uint8_t, 28> bt601{
            74,160,0,0, 74,179,0,0, 74,0,108,56, 74,28,182,130, 74,214,170,255, 74,255,211,255, 74,74,255,255};
        constexpr std::array<uint8_t, 28> bt709{
            74,182,0,0, 74,201,0,0, 74,0,90,56, 74,16,165,130, 74,214,190,255, 74,255,231,255, 74,49,255,255};
        std::array<uint8_t, 28> argb{};
        rr7::to_argb(samples, 0, 74, argb.data());
        check(argb == bt601, "BT.601 preserves ARGB bytes across a four-pixel block and its tail");
        rr7::to_argb(samples, 1, 74, argb.data());
        check(argb == bt709, "BT.709 preserves ARGB bytes across a four-pixel block and its tail");
    }
    no_access = true;  // surfaces awaiting write-back are unreadable, not just read-only
    picture(3); picture(0);
    picture(3, UINT64_MAX, 1280, 720);  // the size seen at issue #5's exact frame address
    picture(0, UINT64_MAX, 1920, 1080);
    // A dropped picture or an empty queue must not prepare or write a buffer.
    auto d = std::make_shared<rr7::Decoder>(); rr7::g_decoders[1] = d;
    d->pictures.emplace_back(); prepared = 0;
    rr7::Cpu c; c.r[3] = 1; c.r[4] = 0x1000; c.r[5] = 0;
    rr7::cellVdecGetPicture(c);
    check(c.r[3] == rr7::kOk && prepared == 0 && d->pictures.empty(), "drop without accessing output");
    c.r[3] = 1; c.r[5] = destination; rr7::cellVdecGetPicture(c);
    check(c.r[3] == rr7::kVdecEmpty && prepared == 0, "empty queue leaves output untouched");
    rr7::g_decoders.clear();
#if defined(_WIN32)
    VirtualFree(memory, 0, MEM_RELEASE);
#else
    munmap(memory, memory_size);
#endif
    std::puts("film output regression passed");
}
