// Exercise the actual picture-output handler with a protected guest buffer.
// Synthetic pictures stand in for decoded MPEG frames; no game or GPU is needed.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <future>
#include <functional>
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
unsigned announced = 0;  // pictures the renderer was told were written (renderer_film_picture_written)
std::mutex write_mutex;
bool no_access = false;
std::function<void(rr7::Cpu&, uint32_t)> descriptor_hook;
bool run_decoder_worker = false;

void check(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}
rr7::Picture fixture_picture(uint32_t width, uint32_t height, uint8_t y = 0, uint8_t u = 0, uint8_t v = 0) {
    rr7::Picture frame(av_frame_alloc());
    check(frame != nullptr, "allocate a picture descriptor");
    frame->width = static_cast<int>(width);
    frame->height = static_cast<int>(height);
    frame->format = AV_PIX_FMT_YUV420P;
    check(av_frame_get_buffer(frame.get(), 32) == 0, "allocate padded fixture planes");
    const std::array<uint8_t, 3> colours{y, u, v};
    for (unsigned plane = 0; plane < colours.size(); ++plane) {
        const uint32_t rows = plane == 0 ? height : (height + 1) / 2;
        for (uint32_t row = 0; row < rows; ++row) {
            auto* output = frame->data[plane] + std::ptrdiff_t{row} * frame->linesize[plane];
            std::memset(output, 0x99, static_cast<size_t>(frame->linesize[plane]));
            std::memset(output, colours[plane], plane == 0 ? width : (width + 1) / 2);
        }
    }
    return frame;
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
    prepared = 0, announced = 0;
    const uint64_t y_bytes = uint64_t{width} * height, uv_bytes = uint64_t{(width + 1) / 2} * ((height + 1) / 2);
    const uint64_t row_bytes = uint64_t{width} * 4;
    expected_bytes = format == 3 ? y_bytes + 2 * uv_bytes : y_bytes * 4;
    if (room < expected_bytes) expected_bytes = format == 3 ? std::min(room, y_bytes) : room / row_bytes * row_bytes;
    std::memset(memory, 0xcc, memory_size);
    store32(0x1000, format); store32(0x1004, 1); memory[0x1008] = 0xff;
    auto d = std::make_shared<Decoder>();
    auto decoded = fixture_picture(width, height, 16, 128, 128);
    const auto* luma = decoded->data[0];
    auto queued = take_picture_buffer(*d);
    check(queued != nullptr, "allocate a queued picture descriptor");
    const auto* used_descriptor = queued.get();
    av_frame_move_ref(queued.get(), decoded.get());
    check(queued->data[0] == luma && !decoded->data[0], "queued picture retains the same decoder plane without copying");
    d->pictures.push_back(std::move(queued));
    g_decoders[1] = d;
    protect_output(false);
    Cpu c; c.r[3] = 1; c.r[4] = 0x1000; c.r[5] = destination;
    cellVdecGetPicture(c);
    check(c.r[3] == kOk && d->pictures.empty(), "picture consumed successfully");
    check(prepared == (expected_bytes != 0 ? 1u : 0u), "native writer must guard nonempty output only");
    check(write_mutex.try_lock(), "native write guard must be released on return");
    write_mutex.unlock();
    check(announced == prepared, "each picture written is told to the renderer once, after its write");
    check(memory[destination - 1] == 0xcc && memory[destination + expected_bytes] == 0xcc, "output stays within its bounds");
    for (uint64_t i = 0; i < expected_bytes; ++i) {
        const uint8_t expected = format == 3 ? (i < y_bytes ? 16 : 128) : (i % 4 == 0 ? 255 : 0);
        check(memory[destination + i] == expected, "picture bytes unchanged");
    }
    const auto recycled = take_picture_buffer(*d);
    check(recycled.get() == used_descriptor && !recycled->buf[0] && d->spare_pictures.empty(),
          "the picture descriptor is reused after releasing its decoded planes");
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
    check(!program_packets(stream, packets).times && packets.size() == 3 && packets[0].payload.size() == 1 &&
          packets[0].payload.front() == 0x42 && packets[1].payload.size() == 5 &&
          packets[1].payload.back() == 0x24 && packets[2].code == 0xb9, "valid ordered film packets");
    const auto damaged = [&](std::span<const uint8_t> bytes, size_t left) {
        return program_packets(bytes, packets).times == 1 && packets.size() == left;
    };
    check(damaged(std::span(stream).first(4), 0), "pack header checked before reading stuffing length");
    check(damaged(std::span(stream).first(14), 0), "pack stuffing must fit");
    check(damaged(std::span(video).first(5), 0), "packet length must fit");
    check(damaged(std::span(video).first(9), 0), "PES packet must fit");
    auto bad = video;
    bad[8] = 8;
    check(damaged(bad, 0), "PES optional header lies inside its envelope");
    auto bad_audio = audio;
    bad_audio[8] = 2;
    check(damaged(bad_audio, 0), "private audio prefix must lie inside its payload");
    stream.back() = 1;
    check(damaged(stream, 3), "non-padding bytes at the end are left out");
    stream.back() = 0;
    // One byte damaged, each there is, of the first packet: all that follows it is still given.
    for (size_t at = 15; at < 15 + 9; ++at)
        for (const uint8_t value : {uint8_t{0xff}, uint8_t{0x05}, uint8_t{0}}) {
            auto hurt = stream;
            hurt[at] = value;
            (void)program_packets(hurt, packets);
            check(packets.size() >= 2 && packets[packets.size() - 2].code == 0xbd && packets[packets.size() - 2].payload.back() == 0x24 &&
                      packets.back().code == 0xb9, "a damaged packet takes none of those after it along");
        }
    check(!program_packets(video, packets).times && packets.size() == 1 && packets[0].payload.front() == 0x42,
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
    e->demuxer = d.get();
    e->memory = 0x20000;
    e->memory_size = 4096;
    g_demuxers[d->handle] = d;
    g_es[e->handle] = e;
    d->es.push_back(e);
    Cpu submit;
    submit.r[3] = d->handle; submit.r[4] = 0x2000; submit.r[5] = 128; submit.r[7] = 1;
    cellDmuxSetStream(submit);
    check(submit.r[3] == kOk && d->chunks.size() == 1, "an idle demultiplexer accepts a stream buffer");
    submit.r[3] = d->handle; submit.r[4] = 0x2100; submit.r[7] = 2;
    cellDmuxSetStream(submit);
    check(submit.r[3] == 0x80610203u && d->chunks.size() == 1, "a second buffer is refused while the first is pending");
    d->chunks.clear();  // the worker finished reading the first buffer
    submit.r[3] = d->handle;
    cellDmuxSetStream(submit);
    check(submit.r[3] == kOk && d->chunks.size() == 1, "the caller can retry after the first buffer completes");
    d->chunks.clear();
    e->info_slots = 0x1100;
    const auto fill_ready = [&] {
        e->unit_addresses.fill(e->memory);
        e->ready = static_cast<uint32_t>(kInfoSlots);
        e->next_slot += e->ready;
    };

    fill_ready();
    check(ring_room(*e, 1) == 0, "full access-unit metadata ring blocks reuse");

    Cpu c;
    c.r[3] = e->handle;
    c.r[4] = 0;
    cellDmuxGetAu(c);
    check(c.r[3] == kDmuxArgument && e->ready == kInfoSlots, "null output does not consume a unit");
    c.r[3] = e->handle;
    cellDmuxReleaseAu(c);
    check(c.r[3] == kDmuxSequence && e->ready == kInfoSlots, "out-of-sequence release preserves queued units");
    c.r[3] = e->handle;
    c.r[4] = 0x1400;
    cellDmuxGetAu(c);
    check(c.r[3] == kOk && load32(0x1400) == 0x1100 && ring_room(*e, 1) == 0, "taken units still occupy metadata");
    c.r[3] = e->handle;
    cellDmuxReleaseAu(c);
    check(c.r[3] == kOk && ring_room(*e, 1) == e->memory, "release makes the metadata slot available");
    fill_ready();

    for (bool disable : {false, true}) {
        const uint8_t byte = 0;
        auto producer = std::async(std::launch::async, [&] {
            Cpu thread_cpu;
            std::unique_lock lock(g_mutex);
            found(thread_cpu, *d, *e, &byte, 1, lock);
        });
        check(producer.wait_for(25ms) == std::future_status::timeout, "producer waits when the ring is full");
        // (A reset the producer hasn't yet seen, on a loaded machine where it hadn't reached its wait in 25 ms, is
        // one it never wakes for: it is given again until the producer is seen waking, for up to 5 s.)
        bool woke = false;
        for (int attempt = 0; attempt < 50 && !woke; ++attempt) {
            c.r[3] = e->handle;
            if (disable) cellDmuxDisableEs(c);
            else cellDmuxResetEs(c);
            check(c.r[3] == kOk, "reset or disable succeeds");
            woke = producer.wait_for(100ms) == std::future_status::ready;
        }
        check(woke, "reset or disable wakes the producer");
        producer.get();
        if (!disable) {
            check(!e->ready, "reset leaves the previous access unit discarded");
            fill_ready();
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
    e->demuxer = d.get();
    e->memory = 0x20000;
    e->memory_size = 4096;
    e->info_slots = 0x22000;
    e->message = 0x23000;
    e->callback = 1;
    g_demuxers[d->handle] = d;
    g_es[e->handle] = e;
    d->es.push_back(e);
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
    check(!e->ready && e->pending.size() == 11, "retain a partial audio frame");
    cut_sound(cpu, *d, *e, two_frames.data() + 11, two_frames.size() - 11, lock);
    check(e->ready == 2 && e->pending.empty() && std::memcmp(memory + e->memory, two_frames.data(), two_frames.size()) == 0,
          "queue both complete frames with identical bytes");
    cut_sound(cpu, *d, *e, two_frames.data(), 20, lock);
    check(e->ready == 3 && e->pending_from == frame.size() && e->pending.size() - e->pending_from == 4,
          "a partial frame stays buffered behind the consumed prefix");
    e->argument = 1;
    cut_sound(cpu, *d, *e, two_frames.data() + 20, two_frames.size() - 20, lock);
    check(!e->ready && e->pending.empty() && e->pending_from == 0 && e->resets == 1,
          "a reset discards both the buffered source and its consumed prefix");
    e->argument = 0;
    e->next_slot = UINT32_MAX;
    cut_sound(cpu, *d, *e, two_frames.data(), two_frames.size(), lock);
    lock.unlock();
    for (const unsigned slot : {63u, 0u}) {
        cpu.r[3] = e->handle;
        cpu.r[4] = 0x1400;
        cpu.r[5] = 0;
        cellDmuxGetAu(cpu);
        check(cpu.r[3] == kOk && load32(0x1400) == e->info_slots + kAuInfoBytes * slot,
              "get access units in FIFO order across the slot counter wrap");
        cpu.r[3] = e->handle;
        cellDmuxReleaseAu(cpu);
        check(cpu.r[3] == kOk, "release a wrapped access unit");
    }
    lock.lock();
    e->id = 0xbd;
    e->sub = 0x80;
    auto other = std::make_shared<Es>();
    other->handle = 11;
    other->id = 0xbd;
    other->sub = 0x81;
    d->es.push_back(other);
    std::vector<uint8_t> packet{0, 0, 1, 0xbd, 0, 39, 0x80, 0, 0, 0x80, 0, 0, 0};
    packet.insert(packet.end(), two_frames.begin(), two_frames.end());
    std::vector<ProgramPacket> packets;
    std::vector<std::shared_ptr<Es>> streams;
    Unit parser_input(nullptr, 0);
    demux_chunk(cpu, *d, packet, lock, packets, streams, parser_input);
    check(e->ready == 2 && !other->ready && streams.empty(),
          "route private audio to its substream and release the snapshot after the packet");
    const auto last_unit = [&](uint32_t back) { return memory + e->unit_addresses[(e->next_slot - back) % kInfoSlots]; };
    auto bad = packet;
    bad[13] = 0;
    demux_chunk(cpu, *d, bad, lock, packets, streams, parser_input);
    check(e->ready == 4 && e->pending.empty() && std::memcmp(last_unit(2), frame.data(), frame.size()) == 0 &&
              std::memcmp(last_unit(1), frame.data(), frame.size()) == 0,
          "a damaged frame header with the next frame at its place is put right");
    // A byte lost: the next frame isn't at its place, and is looked for.
    bad = packet;
    bad.erase(bad.begin() + 13);
    bad[5] = 38;
    demux_chunk(cpu, *d, bad, lock, packets, streams, parser_input);
    check(e->ready == 5 && e->pending.empty() && std::memcmp(last_unit(1), frame.data(), frame.size()) == 0,
          "only the frame that lost a byte is left out");
    // Damage before any frame was seen whole.
    e->header = -1;
    bad = packet;
    bad[13] = 0;
    demux_chunk(cpu, *d, bad, lock, packets, streams, parser_input);
    demux_chunk(cpu, *d, packet, lock, packets, streams, parser_input);
    check(e->ready == 9 && e->pending.empty(), "the stream's header is known by two whole frames, and the first put right");
    e->memory_size = 24;
    demux_chunk(cpu, *d, packet, lock, packets, streams, parser_input);
    check(e->ready == 9 && e->pending.empty() && streams.empty(),
          "an access unit larger than the stream buffer is left out without waiting for room");
    // The worker, given a chunk with a damaged packet before a good one: the chunk is done (0), or the game waits for good.
    e->memory_size = 4096;
    auto chunk = packet;
    chunk[4] = 0xff;
    chunk.insert(chunk.end(), packet.begin(), packet.end());
    std::memcpy(memory + 0x25000, chunk.data(), chunk.size());
    d->callback = 2;
    d->message = 0x24000;
    d->chunks.push_back({0x25000, static_cast<uint32_t>(chunk.size()), 7});
    const uint32_t before = e->ready;
    unsigned done = 0;
    descriptor_hook = [&](Cpu& c, uint32_t function) {
        if (function != 2) return;
        check(load32(static_cast<uint32_t>(c.r[4])) == 0, "a damaged chunk is answered as done");
        ++done;
        const std::lock_guard closing(g_mutex);
        d->closing = true;
    };
    lock.unlock();
    run_decoder_worker = true;
    demuxer_thread(d);
    run_decoder_worker = false;
    lock.lock();
    check(done == 1 && e->ready == before + 2, "the frames after the damaged packet are given");
    descriptor_hook = nullptr;
    g_es.clear();
    g_demuxers.clear();
}

// One bit of the header of any of a film's first frames damaged: that frame at most is lost.
void damaged_first_sound_frames() {
    using namespace rr7;
    constexpr size_t kFrames = 40, kBytes = 72;
    std::vector<uint8_t> film(kFrames * kBytes);
    uint32_t noise = 1;
    for (uint8_t& byte : film) byte = static_cast<uint8_t>((noise = noise * 1664525 + 1013904223) >> 24);
    for (size_t i = 0; i < kFrames; ++i) film[i * kBytes] = 0x0f, film[i * kBytes + 1] = 0xd0, film[i * kBytes + 2] = 0x48, film[i * kBytes + 3] = 7;
    descriptor_hook = [](Cpu&, uint32_t) {};
    size_t fewest = kFrames;
    for (size_t bit = 0; bit < 5 * 32; ++bit) {
        auto damaged = film;
        damaged[bit / 32 * kBytes + bit % 32 / 8] ^= static_cast<uint8_t>(1u << bit % 8);
        Demuxer d;
        Es e;
        e.demuxer = &d;
        e.memory = 0x20000, e.memory_size = 4096, e.info_slots = 0x22000, e.message = 0x23000;
        Cpu cpu;
        std::unique_lock lock(g_mutex);
        size_t whole = 0;
        for (size_t at = 0; at < damaged.size();) {
            const size_t size = std::min<size_t>(701, damaged.size() - at);
            cut_sound(cpu, d, e, damaged.data() + at, size, lock);
            at += size;
            for (uint32_t back = e.ready; back; --back) {  // (taken at once)
                const uint8_t* const unit = memory + e.unit_addresses[(e.next_slot - back) % kInfoSlots];
                for (size_t i = 0; i < kFrames; ++i) whole += !std::memcmp(unit, film.data() + i * kBytes, kBytes);
            }
            e.ready = 0;
        }
        e.message = 0;  // (not a record of the demultiplexer's)
        fewest = std::min(fewest, whole);
    }
    std::printf("a damaged header in the first frames: %zu of %zu frames whole\n", fewest, kFrames);
    descriptor_hook = nullptr;
    check(fewest >= kFrames - 1, "a damaged header costs its own frame at most");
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
    std::vector<uint8_t> first_packs(2048 * 4096);
    check(bool(file.read(reinterpret_cast<char*>(first_packs.data()), static_cast<std::streamsize>(first_packs.size()))),
          "read representative real PES packs");
    std::vector<ProgramPacket> packets;
    check(!program_packets(first_packs, packets).times && !packets.empty(), "validate representative real PES structures");
    const std::vector<ProgramPacket> first(packets);
    // All of it, in the game's own chunks: nothing in a whole film may be taken for damage.
    {
        std::vector<uint8_t> chunk(65536);
        file.clear();
        file.seekg(2048);
        size_t chunks = 0;
        while (file.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size())) || file.gcount() > 0) {
            check(!program_packets(std::span(chunk).first(static_cast<size_t>(file.gcount())), packets).times, "a whole film has no damaged packet");
            ++chunks;
        }
        std::printf("%zu chunks of %s whole\n", chunks, path.filename().string().c_str());
    }
    g_readers.clear();

    std::vector<uint8_t> stream;
    for (const auto& pack : first)
        if (pack.code == 0xe0) stream.insert(stream.end(), pack.payload.begin(), pack.payload.end());
    const size_t input_bytes = stream.size();
    check(input_bytes > 0, "read video bytes from the real PAMF");
    stream.resize(input_bytes + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    const auto free_codec = [](AVCodecContext* context) { avcodec_free_context(&context); };
    const auto* codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    check(codec != nullptr, "find the real MPEG-2 decoder");
    std::unique_ptr<AVCodecContext, decltype(free_codec)> context(avcodec_alloc_context3(codec), free_codec);
    std::unique_ptr<AVCodecParserContext, decltype(&av_parser_close)> parser(av_parser_init(AV_CODEC_ID_MPEG2VIDEO), av_parser_close);
    Picture decoded(av_frame_alloc()), queued(av_frame_alloc());
    check(context && parser && decoded && queued && avcodec_open2(context.get(), codec, nullptr) == 0,
          "open the real MPEG-2 parser and decoder");
    size_t offset = 0;
    unsigned frames = 0;
    for (unsigned attempts = 0; attempts < 65536 && offset < input_bytes && frames < 200; ++attempts) {
        AVPacket packet{};
        const int used = av_parser_parse2(parser.get(), context.get(), &packet.data, &packet.size,
                                         stream.data() + offset, static_cast<int>(input_bytes - offset),
                                         AV_NOPTS_VALUE, AV_NOPTS_VALUE, static_cast<int64_t>(offset));
        check(used >= 0, "parse a real MPEG-2 access unit");
        offset += static_cast<size_t>(used);
        if (!packet.size) {
            if (!used) break;
            continue;
        }
        check(avcodec_send_packet(context.get(), &packet) == 0, "send a real MPEG-2 access unit");
        const unsigned before = frames;
        while (avcodec_receive_frame(context.get(), decoded.get()) == 0) {
            check(decoded->format == AV_PIX_FMT_YUV420P && decoded->buf[0], "real MPEG-2 planes are reference counted");
            const auto* source = decoded->data[0];
            av_frame_move_ref(queued.get(), decoded.get());
            check(queued->data[0] == source && !decoded->data[0], "move ownership out of the real MPEG-2 decoder");
            const unsigned width = static_cast<unsigned>(queued->width), height = static_cast<unsigned>(queued->height);
            for (unsigned plane = 0; plane < 3; ++plane) {
                const unsigned columns = plane == 0 ? width : (width + 1) / 2;
                const unsigned rows = plane == 0 ? height : (height + 1) / 2;
                std::vector<uint8_t> packed(size_t{columns} * rows);
                copy_picture_plane(*queued, plane, columns, packed.size(), packed.data());
                for (unsigned y = 0; y < rows; ++y)
                    check(std::memcmp(packed.data() + size_t{y} * columns,
                                      queued->data[plane] + std::ptrdiff_t{y} * queued->linesize[plane], columns) == 0,
                          "pack every real MPEG-2 row without its source padding");
            }
            av_frame_unref(queued.get());
            ++frames;
        }
        check(!before || frames == before + 1, "each access unit after the first picture gives one picture");
    }
    check(frames > 0, "decode a sequence of real MPEG-2 pictures");
    std::printf("decoded %u real MPEG-2 pictures from %s\n", frames, path.filename().string().c_str());
}

void decoder_guards() {
    using namespace rr7;
    Cpu c;
    constexpr uint32_t type = 0x1a00, out = 0x1a80, resource = 0x1ac0, cb = 0x1ae0, descriptor = 0x1af0;
    store32(resource, 0x1b00);
    store32(descriptor, 0);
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
        store32(out, 0x12345678);
        for (const auto invalid : {0u, UINT32_MAX - 3, descriptor}) {
            store32(cb, invalid);
            c.r[3] = type; c.r[4] = resource; c.r[5] = cb; c.r[6] = out;
            open(c);
            check(c.r[3] == argument && load32(out) == 0x12345678,
                  "film open rejects an invalid callback function without starting a worker");
        }
    }
    c.r[3] = 1; c.r[4] = 0;
    cellAdecStartSeq(c);
    check(c.r[3] == kAdecArgument, "sound sequence refuses a missing parameter record");
    uint8_t pixels[]{1,2,3,0,4,5,6,0};
    AVFrame frame{};
    frame.data[0] = pixels + 4;
    frame.linesize[0] = -4;
    std::array<uint8_t, 6> plane{};
    check(plane_has_rows(frame, 0, 3), "negative FFmpeg stride can hold a complete row");
    copy_picture_plane(frame, 0, 3, plane.size(), plane.data());
    check(plane == std::array<uint8_t, 6>{4,5,6,1,2,3},
          "negative FFmpeg stride preserves plane row order");
    plane.fill(0);
    copy_picture_plane(frame, 0, 3, 4, plane.data());
    check(plane == std::array<uint8_t, 6>{4,5,6,1,0,0}, "a clipped plane stops within its final signed-stride row");
    frame.linesize[0] = -2;
    check(!plane_has_rows(frame, 0, 3), "decoder rejects a stride shorter than a row");

    auto vdec = std::make_shared<Decoder>();
    vdec->item = 0x1c00;
    vdec->pictures.push_back(fixture_picture(3, 5));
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
    c.r[3] = 1;
    cellVdecEndSeq(c);
    check(c.r[3] == kOk && vdec->ending, "video drain starts once");
    c.r[3] = 1;
    cellVdecEndSeq(c);
    check(c.r[3] == kVdecSequence && vdec->ending, "video decoder rejects a second pending drain");
    c.r[3] = 1;
    cellVdecStartSeq(c);
    check(c.r[3] == kVdecSequence, "video decoder refuses a new sequence before the drain finishes");
    c.r[3] = 1;
    cellVdecDecodeAu(c);
    check(c.r[3] == kVdecSequence && vdec->units.empty(), "draining video decoders refuse new work");
    vdec->ending = false;
    const std::array<uint8_t, 128> previous{};
    vdec->spare_unit.emplace(previous.data(), previous.size());
    const auto* reused = vdec->spare_unit->data();
    std::memset(memory + 0x2000, 0xa6, 16);
    c.r[3] = 1;
    cellVdecDecodeAu(c);
    check(c.r[3] == kOk && !vdec->spare_unit && vdec->units.size() == 1, "enqueue a valid video unit using the spare buffer");
    auto& queued = vdec->units.front();
    check(queued.data() == reused && queued.size() == 16, "reuse the allocation for a shorter video unit");
    std::memset(memory + 0x2000, 0x44, 16);
    check(std::ranges::all_of(std::span(queued.data(), 16), [](uint8_t byte) { return byte == 0xa6; }),
          "the enqueued packet owns its copy of the guest bytes");
    check(std::ranges::all_of(std::span(queued.data() + queued.size(), AV_INPUT_BUFFER_PADDING_SIZE), [](uint8_t byte) { return byte == 0; }),
          "a recycled video input retains FFmpeg padding");
    for (int i = 1; i < 4; ++i) {
        c.r[3] = 1;
        cellVdecDecodeAu(c);
        check(c.r[3] == kOk, "video decoder accepts its advertised command depth");
    }
    c.r[3] = 1;
    cellVdecDecodeAu(c);
    check(c.r[3] == kVdecBusy && vdec->units.size() == 4, "full video decoder requests a retry without copying the unit");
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
    for (size_t i = 1; i < kSoundQueueDepth; ++i) {
        c.r[3] = 1;
        cellAdecDecodeAu(c);
        check(c.r[3] == kOk, "audio decoder accepts another queued unit with room");
    }
    c.r[3] = 1;
    cellAdecDecodeAu(c);
    check(c.r[3] == kAdecBusy && adec->units.size() == kSoundQueueDepth,
          "audio decoder asks for a retry when its input queue is full");
    adec->units.clear();
    adec->closing = true;
    c.r[3] = 1;
    cellAdecDecodeAu(c);
    check(c.r[3] == kAdecSequence && adec->units.empty(), "closing audio decoders refuse new work");
    adec->closing = false;
    c.r[3] = 1;
    cellAdecEndSeq(c);
    check(c.r[3] == kOk && adec->ending, "audio drain starts once");
    c.r[3] = 1;
    cellAdecEndSeq(c);
    check(c.r[3] == kAdecSequence && adec->ending, "audio decoder rejects a second pending drain");
    c.r[3] = 1; c.r[4] = params;
    store32(params + 8, 6);
    cellAdecStartSeq(c);
    check(c.r[3] == kAdecSequence && adec->channels_out != 6, "audio decoder preserves its format while draining");
    store32(0x1a80, 0x2000); store32(0x1a84, 16);
    c.r[4] = 0x1a80;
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
        rr7::audio::pack_pcm(planes.data(), channels, input.size(), output.data() + 1);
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
    check(open_atrac(*decoder, stereo.data(), 6) < 0 && !decoder->context, "unsupported ATRAC downmix fails without a decoder");
    check(open_atrac(*decoder, stereo.data(), 2) == 0 && decoder->context->sample_rate == 48000 && decoder->context->ch_layout.nb_channels == 2,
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
    run_decoder_worker = true;
    sound_thread(decoder);
    run_decoder_worker = false;
    descriptor_hook = nullptr;
    const std::array<uint8_t, 8> surround{0x0f, 0xd0, 0x34, 0xbf, 0, 0, 0, 0};
    check(open_atrac(*decoder, surround.data(), 6) == 0 && decoder->context->sample_rate == 44100 &&
              decoder->context->ch_layout.nb_channels == 6 && decoder->context->block_align == 1536,
          "the new sequence uses its own sample rate, channels and frame size");
    avcodec_free_context(&decoder->context);
    g_sound.clear();
}

void corrupt_film_audio() {
    using namespace rr7;
    auto decoder = std::make_shared<SoundDecoder>();
    decoder->handle = 6;
    decoder->callback = 2;
    decoder->channels_out = 2;
    const std::array<uint8_t, 72> unit{0x0f, 0xd0, 0x48, 7, 0, 0, 0, 0, 0xff};
    decoder->units.emplace_back(unit.data(), unit.size());
    g_sound.emplace(decoder->handle, decoder);
    unsigned done = 0, given = 0;
    descriptor_hook = [&](Cpu& cpu, uint32_t function) {
        check(function == 2 && cpu.r[3] == decoder->handle, "film audio keeps its callback descriptor");
        if (cpu.r[4] == 0) {
            ++done;
            return;
        }
        check(cpu.r[4] == 1 && decoder->pcm.size() == 1, "film audio that can't be decoded still gives samples, and no error");
        const auto& bytes = decoder->pcm.front().bytes;
        check(bytes.size() == size_t{2048} * 2 * 4 && std::ranges::all_of(bytes, [](uint8_t v) { return v == 0; }),
              "a frame's length of silence keeps the sound after it in time");
        ++given;
        const std::lock_guard lock(g_mutex);
        decoder->closing = true;
    };
    run_decoder_worker = true;
    sound_thread(decoder);
    run_decoder_worker = false;
    descriptor_hook = nullptr;
    check(done == 1 && given == 1, "a rejected audio unit is released and replaced once");
    avcodec_free_context(&decoder->context);
    g_sound.erase(decoder->handle);
}

// Three pictures of grey and, between them, one that is damaged: a picture comes for every unit but the one FFmpeg holds
// back to put them in order.
void damaged_film_picture() {
    using namespace rr7;
    std::vector<uint8_t> unit;
    unsigned held = 0, bits = 0;
    const auto put = [&](uint32_t value, unsigned count) {
        while (count--) {
            held = held << 1 | (value >> count & 1);
            if (++bits % 8 == 0) unit.push_back(static_cast<uint8_t>(held));
        }
    };
    const auto align = [&] { while (bits % 8) put(0, 1); };
    const auto start = [&](uint8_t code) { align(), put(1, 24), put(code, 8); };
    start(0xb3);                                                         // sequence: 16 by 16, 4:3, 29.97 a second
    put(16, 12), put(16, 12), put(2, 4), put(4, 4), put(1000, 18), put(1, 1), put(20, 10), put(0, 3);
    start(0xb5), put(1, 4), put(0x48, 8), put(1, 1), put(1, 2), put(0, 2), put(0, 2), put(0, 12), put(1, 1), put(0, 8), put(0, 1), put(0, 7);
    start(0x00), put(0, 10), put(1, 3), put(0xffff, 16), put(0, 1);       // an I picture
    start(0xb5), put(8, 4), put(0xffff, 16), put(0, 2), put(3, 2), put(0, 1), put(1, 1), put(0, 5), put(1, 1), put(1, 1), put(0, 1);
    start(0x01), put(4, 5), put(0, 1), put(1, 1), put(1, 1);              // a slice of one macroblock, intra
    for (int block = 0; block < 4; ++block) put(0b100, 3), put(0b10, 2);  // no change of the DC value, the block's end
    for (int block = 0; block < 2; ++block) put(0b00, 2), put(0b10, 2);
    align();
    auto hurt = unit;  // its picture's type made one there is none of
    const std::array<uint8_t, 4> picture_start{0, 0, 1, 0};
    const auto at = std::search(hurt.begin(), hurt.end(), picture_start.begin(), picture_start.end());
    check(at != hurt.end(), "the fixture has a picture header");
    *(at + 5) = static_cast<uint8_t>(*(at + 5) & ~0x38);

    auto decoder = std::make_shared<Decoder>();
    decoder->handle = 8;
    decoder->callback = 2;
    const auto* codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    decoder->context = avcodec_alloc_context3(codec);
    check(decoder->context && avcodec_open2(decoder->context, codec, nullptr) == 0, "open the film video decoder");
    g_decoders[decoder->handle] = decoder;
    for (const auto* bytes : {&unit, &unit, &hurt, &unit}) {
        decoder->units.emplace_back(bytes->data(), bytes->size());
        ++decoder->pending_units;
    }
    decoder->ending = true;
    unsigned pictures = 0, errors = 0;
    descriptor_hook = [&](Cpu& cpu, uint32_t) {
        const std::lock_guard lock(g_mutex);
        if (cpu.r[4] == 1) {
            check(decoder->pictures.size() == 1 && decoder->pictures.front()->width == 16 && decoder->pictures.front()->buf[0],
                  "a whole picture each time");
            decoder->pictures.clear();
            ++pictures;
        }
        errors += cpu.r[4] == 3;
        if (cpu.r[4] == 2) decoder->closing = true;
    };
    run_decoder_worker = true;
    decoder_thread(decoder);
    run_decoder_worker = false;
    descriptor_hook = nullptr;
    avcodec_free_context(&decoder->context);
    g_decoders.erase(decoder->handle);
    std::printf("four units, one damaged: %u pictures, %u errors\n", pictures, errors);
    check(pictures == 4 && errors == 0, "a damaged picture's place is taken by the one before it");
}

void rejected_film_video() {
    using namespace rr7;
    auto decoder = std::make_shared<Decoder>();
    decoder->handle = 7;
    decoder->callback = 2;
    const auto* codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    decoder->context = avcodec_alloc_context3(codec);
    check(decoder->context && avcodec_open2(decoder->context, codec, nullptr) == 0, "open the film video decoder");
    check(avcodec_send_packet(decoder->context, nullptr) == 0, "force the codec to reject subsequent packets");
    g_decoders[decoder->handle] = decoder;
    constexpr uint32_t info = 0x1a80, data = 0x2000;
    std::memset(memory + data, 0, 8);
    store32(info, data);
    store32(info + 4, 8);
    Cpu c;
    c.r[3] = decoder->handle; c.r[4] = 0; c.r[5] = info;
    cellVdecDecodeAu(c);
    check(c.r[3] == kOk, "submit the video access unit");
    decoder->ending = true;

    std::vector<uint64_t> messages;
    descriptor_hook = [&](Cpu& cpu, uint32_t function) {
        check(function == 2 && cpu.r[3] == decoder->handle, "film video keeps its callback descriptor");
        messages.push_back(cpu.r[4]);
        if (cpu.r[4] == 0) check(decoder->pending_units == 0, "the video slot is free before the access-unit callback");
        if (cpu.r[4] == 3) {
            check(cpu.r[5] == kVdecFatal && decoder->pictures.empty(), "rejected video reports a fatal decode status without a picture");
        }
        if (cpu.r[4] == 2) {
            const std::lock_guard lock(g_mutex);
            decoder->closing = true;
        }
    };
    run_decoder_worker = true;
    decoder_thread(decoder);
    run_decoder_worker = false;
    descriptor_hook = nullptr;
    avcodec_free_context(&decoder->context);
    g_decoders.erase(decoder->handle);
    check(messages == std::vector<uint64_t>{0, 3, 2}, "rejected video releases the unit, reports the error and completes the drain");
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
void renderer_film_picture_written(uint32_t address, uint64_t bytes) {
    check(address == destination && bytes == expected_bytes, "the picture's exact range is told to the renderer");
    check(write_mutex.try_lock(), "the picture is told to the renderer after its native write has ended");
    write_mutex.unlock();
    ++announced;
}
void become_guest_thread(Cpu&, uint32_t, int32_t) { check(run_decoder_worker, "unexpected guest thread"); }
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
    damaged_first_sound_frames();
    film_pcm();
    sound_sequence_format();
    corrupt_film_audio();
    rejected_film_video();
    damaged_film_picture();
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
        const auto samples = fixture_picture(7, 1);
        constexpr std::array<uint8_t, 7> luma{0, 16, 64, 128, 200, 235, 255};
        constexpr std::array<uint8_t, 4> blue{16, 128, 240, 255}, red{240, 64, 128, 0};
        std::copy(luma.begin(), luma.end(), samples->data[0]);
        std::copy(blue.begin(), blue.end(), samples->data[1]);
        std::copy(red.begin(), red.end(), samples->data[2]);
        constexpr std::array<uint8_t, 28> bt601{
            74,160,0,0, 74,179,0,0, 74,0,108,56, 74,28,182,130, 74,214,170,255, 74,255,211,255, 74,74,255,255};
        constexpr std::array<uint8_t, 28> bt709{
            74,182,0,0, 74,201,0,0, 74,0,90,56, 74,16,165,130, 74,214,190,255, 74,255,231,255, 74,49,255,255};
        std::array<uint8_t, 28> argb{};
        rr7::to_argb(*samples, 1, 0, 74, argb.data());
        check(argb == bt601, "BT.601 preserves ARGB bytes across a four-pixel block and its tail");
        rr7::to_argb(*samples, 1, 1, 74, argb.data());
        check(argb == bt709, "BT.709 preserves ARGB bytes across a four-pixel block and its tail");
    }
    {
        const auto samples = fixture_picture(4, 3, 16, 128, 128);
        std::fill_n(samples->data[0] + samples->linesize[0], 4, 235);
        std::fill_n(samples->data[0] + 2 * samples->linesize[0], 4, 235);
        std::fill_n(samples->data[1] + samples->linesize[1], 2, 16);
        std::fill_n(samples->data[2] + samples->linesize[2], 2, 240);
        std::array<uint8_t, 4 * 3 * 4> argb{};
        rr7::to_argb(*samples, 3, 0, 0xff, argb.data());
        constexpr std::array<std::array<uint8_t, 4>, 3> pixels{{
            {255, 0, 0, 0}, {255, 255, 255, 255}, {255, 255, 208, 29}}};
        for (unsigned row = 0; row < pixels.size(); ++row)
            for (unsigned x = 0; x < 4; ++x)
                check(std::memcmp(argb.data() + 4 * (4 * row + x), pixels[row].data(), 4) == 0,
                      "two luma rows share chroma and the final odd row reads its own chroma");
    }
    // Every width up to 40 and random planes, against the conversion's definition.
    for (uint32_t width = 1; width <= 40; ++width) {
        const uint32_t height = 1 + width % 4, matrix = width & 1;
        const auto samples = fixture_picture(width, height);
        uint32_t seed = 0x1234567 + width;
        for (unsigned plane = 0; plane < 3; ++plane)
            for (int i = 0; i < samples->linesize[plane] * static_cast<int>(plane ? (height + 1) / 2 : height); ++i)
                samples->data[plane][i] = static_cast<uint8_t>((seed = seed * 1664525 + 1013904223) >> 24);
        std::vector<uint8_t> argb(size_t{width} * height * 4 + 1, 0x5a);
        rr7::to_argb(*samples, height, matrix, 74, argb.data());
        const auto clamped = [](int64_t v) { return static_cast<uint8_t>(std::clamp<int64_t>(v >> 16, 0, 255)); };
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                const int64_t luma = (int64_t{rr7::picture_row(*samples, 0, y)[x]} - 16) * 76309 + 32768;
                const int64_t u = int64_t{rr7::picture_row(*samples, 1, y / 2)[x / 2]} - 128, v = int64_t{rr7::picture_row(*samples, 2, y / 2)[x / 2]} - 128;
                const std::array<uint8_t, 4> expected{74, clamped(luma + (matrix ? 117489 : 104597) * v),
                                                      clamped(luma - (matrix ? 13975 : 25675) * u - (matrix ? 34925 : 53279) * v),
                                                      clamped(luma + (matrix ? 138438 : 132201) * u)};
                check(std::memcmp(argb.data() + 4 * (size_t{y} * width + x), expected.data(), 4) == 0, "each pixel is the conversion's definition");
            }
        check(argb.back() == 0x5a, "nothing past the picture is written");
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
