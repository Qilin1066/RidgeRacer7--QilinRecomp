// The films: cellPamf (the PAMF file's header), cellDmux (the program stream cut into access units) and libvdec (MPEG-2
// pictures decoded), with FFmpeg's libavcodec doing the parsing and decoding (cmake/ffmpeg.cmake).
//
// What the game uses of each, and the layouts of what it reads, are read off its own film player (0x2d0000 to 0x2d3900):
//   - a stream's info for MPEG-2: byte 0 the profile and level (1 main at main level, 2 at high 1440, 3 at high: the game
//     compares it with 1), byte 3 the frame-rate code, halfwords at 10 and 12 the picture's width and height;
//   - the demultiplexer's and a stream's messages: a word, the type, first (0: the chunk is done; 0: an access unit found);
//   - cellDmuxGetAu hands back pointers, and the game reads an access unit's address and size from words 0 and 4;
//   - the picture decoder's messages: 0 an access unit done (the game releases it), 1 a picture out;
//   - a picture item: the MPEG-2 info's address at 72, its height a halfword at 2 of that; "empty" is 0x80610104;
//   - a picture asked for as format 0 with colour matrix 1 and an alpha byte: A, R, G, B bytes (BT.709); format 3, YUV
//     4:2:0 planar, into a buffer or with none, to drop pictures.
// The PAMF header's fields are in docs/data-files.md. *Stated:* a stream entry's byte 0x12 holds the frame-rate code in its
// low four bits (every film's stream has code 4 there and in its own sequence header, so this isn't told apart from other
// readings); the ES filter ids are this runtime's own (the game only hands them back to cellDmuxEnableEs).
//
// Sound (cellAdec, ATRAC3plus, "ATRACX"), as the game's player uses it: its parameters (CellAdecParamAtracX) give the output
// channels at +8, the sample format at +20 (0x84: 32-bit floats, big-endian), downmixing at +24 and, at +25, that an access
// unit keeps its 8-byte ATS header; messages 0 an access unit done, 1 PCM out, 2 an error; a PCM item's size at +12; "empty"
// is 0x80610005. A frame of PAMF's private stream: the 8-byte header 0x0FD0, then (rate 3 bits, channel configuration 3,
// size 10: (size + 1) * 8 bytes), checked on every frame of the three films with sound. The game reorders six channels from
// the system's order as (0, 2, 1, 5, 3, 4): so the system gives L, C, R, Ls, Rs, LFE. FFmpeg's planes are in its own
// 5.1 order (5POINT1_BACK: L, R, C, LFE, Ls, Rs; its decoder maps the stream's blocks there), put in the system's.
// (They were taken as L, R, C, Ls, Rs, LFE: the subwoofer had the right surround, the left surround the bass.)
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <optional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#include "guest_thread.hpp"
#include "kernel.hpp"
#include "pcm_pack.hpp"
#include "qilin/rt/report.hpp"
#include "renderer.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

namespace rr7 {

namespace {

using qilin::rt::fatal;

uint32_t be32(const uint8_t* p) { return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3]; }
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
void store16(uint32_t at, uint16_t v) { guest_memory()[at] = static_cast<uint8_t>(v >> 8), guest_memory()[at + 1] = static_cast<uint8_t>(v); }
void put64(uint32_t at, uint64_t v) { store32(at, static_cast<uint32_t>(v >> 32)), store32(at + 4, static_cast<uint32_t>(v)); }

// An access unit for one of FFmpeg's decoders, which may read up to AV_INPUT_BUFFER_PADDING_SIZE bytes past a packet's
// end: its bytes, then that many zeroes.
constexpr int64_t kNoTime = -1;  // no time stamp: a 33-bit PTS is never negative

class Unit {
public:
    int64_t pts = kNoTime, dts = kNoTime;  // an access unit's time stamps, carried to its picture
    Unit(const uint8_t* bytes, size_t size) { assign(bytes, size); }
    void assign(const uint8_t* bytes, size_t size) {
        bytes_.clear();
        bytes_.reserve(size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (size) bytes_.insert(bytes_.end(), bytes, bytes + size);
        bytes_.resize(size + AV_INPUT_BUFFER_PADDING_SIZE);  // (zeroes)
    }
    uint8_t* data() { return bytes_.data(); }
    size_t size() const { return bytes_.size() - AV_INPUT_BUFFER_PADDING_SIZE; }

private:
    std::vector<uint8_t> bytes_;
};

// What of a film was damaged, said in the log: the first five times with the film's time, then once more that the rest
// isn't (a line for each frame of a badly damaged film drowned all else).
struct DamageLog {
    unsigned count = 0;
    void say(const char* what, int64_t time) {
        if (++count > 5) return;
        char at[48] = "";
        if (time >= 0) std::snprintf(at, sizeof at, " at %.1f s by its own clock", double(time) / 90000.0);
        qilin::rt::log("film: %s%s: left out, the film goes on%s", what, at, count == 5 ? " (what else is damaged isn't logged)" : "");
    }
};

// Calls the game's function(arguments...) through its descriptor, on a guest thread of the runtime's.
template <typename... A>
void callback(Cpu& c, uint32_t function, A... arguments) {
    const uint64_t values[] = {static_cast<uint64_t>(arguments)...};
    for (size_t i = 0; i < sizeof...(A); ++i) c.r[3 + i] = values[i];
    call_descriptor(c, function);
}

// ---------------------------------------------------------------- cellPamf

// The stream types (the game's switch on them: 0 AVC, 1 MPEG-2, 2 ATRAC3plus, 3 LPCM, 4 AC3) and the PAMF codings.
constexpr uint8_t kTypeMpeg2 = 1, kTypeAtrac3plus = 2, kUnknownCoding = 255;
constexpr uint64_t kPamfNotFound = 0x80610501, kPamfInvalid = 0x80610502, kPamfArgument = 0x80610503,
                   kPamfType = 0x80610504, kPamfVersion = 0x80610505, kPamfStream = 0x80610506;
constexpr uint32_t kPamfTable = 0x88, kPamfEntrySize = 0x30;

bool guest_field(uint32_t address, uint64_t bytes) {
    return address && bytes <= (uint64_t{1} << 32) - address;
}

bool film_type(uint32_t address, uint32_t supported) {
    return guest_field(address, 4) && load32(address) == supported;
}

bool film_callback(uint32_t record) {
    if (!guest_field(record, 8)) return false;
    const auto descriptor = load32(record);
    return guest_field(descriptor, 8) && load32(descriptor) != 0;
}

uint8_t type_of_coding(uint8_t coding) {
    switch (coding) {
    case 0x1b: return 0;
    case 0x02: return kTypeMpeg2;
    case 0xdc: return kTypeAtrac3plus;
    case 0x80: return 3;
    case 0x81: return 4;
    case 0xdd: return 5;
    default: return kUnknownCoding;
    }
}

// Whether a stream of a coding is of a type asked for: the types themselves, or 20 any picture stream and 21 any sound
// (*the SDK's group types, as recalled: the game asks for 20 when it looks for its film's picture*).
bool of_type(uint8_t coding, uint8_t type) {
    const uint8_t t = type_of_coding(coding);
    if (type == 20) return t <= kTypeMpeg2;
    if (type == 21) return t >= kTypeAtrac3plus && t <= 4;
    return t == type;
}

struct Reader {
    uint32_t header = 0;  // the PAMF header, in guest memory
    uint32_t count = 0;
    int current = -1;     // the stream chosen
};
std::mutex g_mutex;  // the readers, demultiplexers and decoders' maps
std::map<uint32_t, Reader> g_readers;  // by the game's CellPamfReader

const uint8_t* entry(uint32_t header, uint32_t i) { return guest_memory() + header + kPamfTable + kPamfEntrySize * i; }

uint64_t pamf_sizes(uint32_t header, uint64_t file, uint64_t& offset, uint64_t& size) {
    if (!guest_field(header, 16)) return kPamfArgument;
    if (file && file < 16) return kPamfInvalid;
    const auto* bytes = guest_memory() + header;
    if (std::memcmp(bytes, "PAMF", 4) != 0) return kPamfType;
    if (std::memcmp(bytes + 4, "0040", 4) != 0 && std::memcmp(bytes + 4, "0041", 4) != 0) return kPamfVersion;
    offset = uint64_t{load32(header + 8)} * 2048;
    size = uint64_t{load32(header + 12)} * 2048;
    if (!offset || (file && file != offset + size)) return kPamfInvalid;
    return kOk;
}

// cellPamfGetHeaderSize(header, file size, uint64_t* size)
void cellPamfGetHeaderSize(Cpu& c) {
    const auto out = static_cast<uint32_t>(c.r[5]);
    if (out && !guest_field(out, 8)) { c.r[3] = kPamfArgument; return; }
    uint64_t offset = 0, size = 0;
    c.r[3] = pamf_sizes(static_cast<uint32_t>(c.r[3]), c.r[4], offset, size);
    if (c.r[3] == kOk && out) put64(out, offset);
}
// cellPamfGetStreamOffsetAndSize(header, file size, uint64_t* offset, uint64_t* size)
void cellPamfGetStreamOffsetAndSize(Cpu& c) {
    const auto out = static_cast<uint32_t>(c.r[5]), length = static_cast<uint32_t>(c.r[6]);
    if ((out && !guest_field(out, 8)) || (length && !guest_field(length, 8))) { c.r[3] = kPamfArgument; return; }
    uint64_t offset = 0, size = 0;
    c.r[3] = pamf_sizes(static_cast<uint32_t>(c.r[3]), c.r[4], offset, size);
    if (c.r[3] != kOk) return;
    if (out) put64(out, offset);
    if (length) put64(length, size);
}
// cellPamfReaderInitialize(CellPamfReader* reader, header, file size, attribute)
void cellPamfReaderInitialize(Cpu& c) {
    const uint32_t reader = static_cast<uint32_t>(c.r[3]), header = static_cast<uint32_t>(c.r[4]);
    if (!reader || (c.r[6] & ~uint64_t{3}) || !guest_field(header, kPamfTable)) { c.r[3] = kPamfArgument; return; }
    uint64_t offset = 0, size = 0;
    c.r[3] = pamf_sizes(header, c.r[5], offset, size);
    if (c.r[3] != kOk) return;
    const auto count = uint32_t{be16(guest_memory() + header + 0x86)};
    const uint32_t table_end = kPamfTable + kPamfEntrySize * count;
    if (table_end > offset || !guest_field(header, table_end)) { c.r[3] = kPamfInvalid; return; }
    const std::lock_guard lock(g_mutex);
    g_readers[reader] = Reader{header, count, count ? 0 : -1};
    c.r[3] = kOk;
}
Reader* reader_at(uint32_t address) {
    const auto it = g_readers.find(address);
    return it == g_readers.end() ? nullptr : &it->second;
}
// The film's first and last presentation times: cellPamfReaderGetPresentationStartTime / EndTime(reader, CellCodecTimeStamp*)
void presentation_time(Cpu& c, uint32_t offset) {
    const std::lock_guard lock(g_mutex);
    const Reader* r = reader_at(static_cast<uint32_t>(c.r[3]));
    const uint32_t at = static_cast<uint32_t>(c.r[4]);
    if (!r || !guest_field(at, 8)) { c.r[3] = kPamfArgument; return; }
    const uint8_t* p = guest_memory() + r->header + offset;
    store32(at, be16(p)), store32(at + 4, be32(p + 2));
    c.r[3] = kOk;
}
void cellPamfReaderGetPresentationStartTime(Cpu& c) { presentation_time(c, 0x56); }
void cellPamfReaderGetPresentationEndTime(Cpu& c) { presentation_time(c, 0x5c); }

// cellPamfReaderGetNumberOfSpecificStreams(reader, type)
void cellPamfReaderGetNumberOfSpecificStreams(Cpu& c) {
    const uint8_t type = static_cast<uint8_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    const Reader* r = reader_at(static_cast<uint32_t>(c.r[3]));
    if (!r || (type > 5 && type != 20 && type != 21)) { c.r[3] = kPamfArgument; return; }
    uint32_t n = 0;
    for (uint32_t i = 0; i < r->count; ++i) n += of_type(entry(r->header, i)[0], type);
    c.r[3] = n;
}
// cellPamfReaderSetStreamWithTypeAndIndex(reader, type, index): the stream's number among all.
void cellPamfReaderSetStreamWithTypeAndIndex(Cpu& c) {
    const uint8_t type = static_cast<uint8_t>(c.r[4]);
    const uint32_t index = static_cast<uint32_t>(c.r[5]);
    const std::lock_guard lock(g_mutex);
    Reader* r = reader_at(static_cast<uint32_t>(c.r[3]));
    if (!r || index >= r->count || (type > 5 && type != 20 && type != 21)) { c.r[3] = kPamfArgument; return; }
    for (uint32_t i = 0, k = 0; i < r->count; ++i)
        if (of_type(entry(r->header, i)[0], type) && k++ == index) {
            r->current = static_cast<int>(i);
            c.r[3] = i;
            return;
        }
    c.r[3] = kPamfNotFound;
}
// cellPamfReaderGetStreamTypeAndChannel(reader, uint8_t* type, uint8_t* channel)
void cellPamfReaderGetStreamTypeAndChannel(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const Reader* r = reader_at(static_cast<uint32_t>(c.r[3]));
    if (!r) { c.r[3] = kPamfArgument; return; }
    if (r->current < 0) { c.r[3] = kPamfNotFound; return; }
    const auto* stream = entry(r->header, static_cast<uint32_t>(r->current));
    const uint8_t type = type_of_coding(stream[0]);
    if (type == kUnknownCoding) { c.r[3] = kPamfStream; return; }
    const auto out_type = static_cast<uint32_t>(c.r[4]), out_channel = static_cast<uint32_t>(c.r[5]);
    if (out_type) guest_memory()[out_type] = type;
    if (out_channel) guest_memory()[out_channel] = stream[type <= kTypeMpeg2 ? 4 : 5] & 15;
    c.r[3] = kOk;
}
// cellPamfStreamTypeToEsFilterId(type, channel, CellCodecEsFilterId*): four words, this runtime's own (above): the program
// stream's id and sub-id, as cellDmuxEnableEs takes them back.
void cellPamfStreamTypeToEsFilterId(Cpu& c) {
    const uint8_t type = static_cast<uint8_t>(c.r[3]), channel = static_cast<uint8_t>(c.r[4]);
    const uint32_t at = static_cast<uint32_t>(c.r[5]);
    if (channel >= 16 || !guest_field(at, 16)) { c.r[3] = kPamfArgument; return; }
    uint32_t id = 0, sub = 0, coding = 0;
    if (type <= kTypeMpeg2) id = 0xe0u + channel, coding = type == 0;
    else if (type == kTypeAtrac3plus) id = 0xbd, sub = channel;
    else if (type == 3) id = 0xbd, sub = 0x40u + channel;
    else if (type == 4) id = 0xbd, sub = 0x30u + channel;
    else if (type == 5) id = 0xbd, sub = 0x20u + channel;
    else { c.r[3] = kPamfArgument; return; }
    store32(at, id), store32(at + 4, sub), store32(at + 8, coding), store32(at + 12, 0);
    c.r[3] = kOk;
}
// cellPamfReaderGetStreamInfo(reader, info, size)
void cellPamfReaderGetStreamInfo(Cpu& c) {
    const uint32_t info = static_cast<uint32_t>(c.r[4]), size = static_cast<uint32_t>(c.r[5]);
    const std::lock_guard lock(g_mutex);
    const Reader* r = reader_at(static_cast<uint32_t>(c.r[3]));
    if (!r) { c.r[3] = kPamfArgument; return; }
    if (r->current < 0) { c.r[3] = kPamfNotFound; return; }
    const uint8_t* e = entry(r->header, static_cast<uint32_t>(r->current));
    switch (type_of_coding(e[0])) {
    case kTypeMpeg2: {
        const uint32_t written = std::min(size, 24u);
        if (written < 14 || !guest_field(info, written)) { c.r[3] = kPamfArgument; return; }
        uint8_t level;
        switch (e[0x10]) {  // MPEG-2's profile and level
        case 0x48: level = 1; break;
        case 0x46: level = 2; break;
        case 0x44: level = 3; break;
        default: level = 255; break;
        }
        std::memset(guest_memory() + info, 0, written);
        guest_memory()[info] = level;
        guest_memory()[info + 1] = (e[0x12] >> 7) & 1;
        guest_memory()[info + 2] = (e[0x12] >> 6) & 1;
        guest_memory()[info + 3] = e[0x12] & 0xf;
        store16(info + 10, be16(e + 0x1c)), store16(info + 12, be16(e + 0x1e));
        break;
    }
    case kTypeAtrac3plus: {
        const uint32_t written = std::min(size, 8u);
        if (written < 5 || !guest_field(info, written)) { c.r[3] = kPamfArgument; return; }
        std::memset(guest_memory() + info, 0, written);
        // The rate as the SDK's code (CELL_PAMF_FS_48K, 1: the stream's own, low four bits of its entry's 0x13), not in
        // hertz (48000 there matched no code).
        store32(info, (e[0x13] & 0xf) ? e[0x13] & 0xfu : 1u);
        guest_memory()[info + 4] = e[0x12];  // channels (docs/data-files.md)
        break;
    }
    default: c.r[3] = kPamfStream; return;
    }
    c.r[3] = kOk;
}

// ---------------------------------------------------------------- cellDmux

constexpr uint64_t kVdecEmpty = 0x80610104u;
constexpr uint64_t kVdecArgument = 0x80610101u, kVdecSequence = 0x80610102u, kVdecAu = 0x80610105u;
constexpr uint64_t kVdecBusy = 0x80610103u;
constexpr uint64_t kVdecFatal = 0x80610180u;
// The demultiplexer's argument error (*as recalled*): what a stream call on a handle never given gets. The game's film
// player resets and disables both its stream slots when a film ends, the sound one too when it was never enabled, and
// doesn't look at the answer.
constexpr uint64_t kDmuxArgument = 0x80610201u;
// "Empty": no access unit found yet (*by libdmux's codes' order, argument 1, sequence 2, busy 3, empty 4, as libvdec's
// empty is 0x80610104: to be confirmed against RPCS3*).
constexpr uint64_t kDmuxEmpty = 0x80610204u;
constexpr uint64_t kDmuxSequence = 0x80610202u, kDmuxFatal = 0x80610205u;
constexpr uint64_t kDmuxBusy = 0x80610203u;
constexpr size_t kInfoSlots = 64;

static_assert(std::has_single_bit(kInfoSlots));

// The runtime's memory for a stream's or decoder's records, kept for the next of the same size when it is closed: the
// runtime's memory is only ever bumped (allocate), and every film played took about 4.5 KB more until, after a few
// thousand (a long attract loop), it ran out and the game stopped.
std::mutex g_records_mutex;
std::map<uint32_t, std::vector<uint32_t>> g_free_records;
uint32_t take_record(uint32_t size) {
    {
        const std::lock_guard lock(g_records_mutex);
        if (auto& free = g_free_records[size]; !free.empty()) {
            const uint32_t at = free.back();
            free.pop_back();
            return at;
        }
    }
    return allocate(size, 16);
}
void give_record(uint32_t at, uint32_t size) {
    if (!at) return;
    const std::lock_guard lock(g_records_mutex);
    g_free_records[size].push_back(at);
}
// CellDmuxAuInfo: the unit's address, size and largest size (0, 4, 8), the stream's user data (a doubleword at 16), its
// PTS and DTS as upper and lower words (24 to 36; 0xFFFFFFFF in both when the stream gave none): 40 bytes. (The records
// were 32 bytes apart with the time stamps left 0, and a DTS read ran into the next unit's record.)
constexpr uint32_t kAuInfoBytes = 40;
constexpr uint32_t kEsRecord = 16 + static_cast<uint32_t>(kInfoSlots) * kAuInfoBytes, kPictureRecord = 256, kPcmRecord = 128;

struct Demuxer;
struct Es {
    uint32_t handle = 0;
    Demuxer* demuxer = nullptr;  // valid while the stream is registered under g_mutex
    uint32_t id = 0, sub = 0;          // the filter: program stream id and sub-id
    uint32_t memory = 0, memory_size = 0, used_from = 0, used_to = 0;  // a ring of access units in the game's memory
    uint32_t callback = 0, argument = 0, message = 0;
    std::array<uint32_t, kInfoSlots> unit_addresses{};
    uint32_t ready = 0, taken = 0;     // awaiting delivery and awaiting release
    std::vector<uint8_t> pending;      // buffered audio, with a consumed prefix retained until compaction
    size_t pending_from = 0;
    int64_t pending_pts = kNoTime;     // the PTS of the sound packet whose bytes start at pending_pts_at in `pending`
    size_t pending_pts_at = 0;
    int header = -1;                   // the third and fourth bytes of the sound frames' headers, the same in every frame
    size_t left_out = 0;               // bytes of sound left out as damaged since the last frame
    AVCodecParserContext* parser = nullptr;
    AVCodecContext* parser_context = nullptr;
    uint32_t info_slots = 0, next_slot = 0;
    uint32_t resets = 0;    // cellDmuxResetEs's, counted: a reset while the demultiplexer's thread waits drops what it holds
    uint32_t dropped = 0;   // access units the game got and a reset dropped before it released them (cellDmuxReleaseAu)
    bool disabled = false;  // the game is done with it; the demultiplexer's thread may still hold it while it calls the game
    Es() = default;
    Es(const Es&) = delete;
    Es& operator=(const Es&) = delete;
    ~Es() {
        if (parser) av_parser_close(parser);
        avcodec_free_context(&parser_context);
        give_record(message, kEsRecord);
    }
};
struct Demuxer {
    uint32_t handle = 0, callback = 0, argument = 0, message = 0;
    std::vector<std::shared_ptr<Es>> es;  // in handle order
    struct Chunk { uint32_t address, size; uint64_t user; };
    std::deque<Chunk> chunks;
    uint64_t user = 0;  // supplemental information for the chunk in progress
    DamageLog damage;
    int64_t last_pts = kNoTime;  // the last packet's that had one, for the log
    bool closing = false;
    std::condition_variable changed;
    GuestThread thread;  // (it calls the game's callback: kGuestStackBytes of stack)
    std::thread::id worker;
};
std::map<uint32_t, std::shared_ptr<Demuxer>> g_demuxers;
std::map<uint32_t, std::shared_ptr<Es>> g_es;
uint32_t g_next_handle = 0x0d000001u;

// Room for an access unit of `size` bytes in the stream's ring, or 0.
uint32_t ring_room(Es& e, uint32_t size) {
    const uint32_t occupied = e.ready + e.taken;
    if (occupied >= kInfoSlots) return 0;
    if (!occupied) e.used_from = e.used_to = 0;
    if (e.used_to >= e.used_from) {
        if (e.memory_size - e.used_to >= size) return e.memory + e.used_to;
        if (e.used_from > size) return e.memory;  // wrap
        return 0;
    }
    return e.used_from - e.used_to > size ? e.memory + e.used_to : 0;
}

// One access unit cut from the stream: into the ring (waiting for room), announced to the game. Ignore the source
// if the stream resets while waiting, and copy it under the lock before running the guest callback. One too large for the
// ring could never be given: it is left out.
void found(Cpu& cpu, Demuxer& d, Es& e, const uint8_t* data, uint32_t size, std::unique_lock<std::mutex>& lock,
           int64_t pts = kNoTime, int64_t dts = kNoTime) {
    if (e.memory_size < 16 || size > e.memory_size - 16) {
        d.damage.say("an access unit larger than its stream's buffer", d.last_pts);
        return;
    }
    uint32_t at = 0;
    const uint32_t reset = e.resets;
    d.changed.wait(lock, [&] { return d.closing || e.disabled || reset != e.resets || (at = ring_room(e, size)) != 0; });
    if (d.closing || e.disabled || reset != e.resets) return;
    std::memcpy(guest_memory() + at, data, size);
    e.used_to = at - e.memory + size;
    const auto slot = e.next_slot++ % kInfoSlots;
    const uint32_t info = e.info_slots + kAuInfoBytes * static_cast<uint32_t>(slot);
    std::memset(guest_memory() + info, 0, kAuInfoBytes);
    store32(info, at), store32(info + 4, size), store32(info + 8, size);
    put64(info + 16, d.user);
    const auto stamp = [&](uint32_t to, int64_t t) {
        store32(to, t < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(static_cast<uint64_t>(t) >> 32));
        store32(to + 4, t < 0 ? 0xFFFFFFFFu : static_cast<uint32_t>(t));
    };
    stamp(info + 24, pts);
    stamp(info + 32, dts < 0 ? pts : dts);
    e.unit_addresses[slot] = at;
    ++e.ready;
    store32(e.message, 0);  // an access unit found
    put64(e.message + 8, d.user);
    lock.unlock();
    callback(cpu, e.callback, d.handle, e.handle, e.message, e.argument);
    lock.lock();
}

// The elementary stream's new bytes, cut into access units (MPEG-2 pictures by FFmpeg's parser).
// The packet's PTS and DTS go to the parser with its first bytes, which gives each picture the stamps of the packet it
// started in.
void cut(Cpu& cpu, Demuxer& d, Es& e, const uint8_t* data, size_t size, bool end, std::unique_lock<std::mutex>& lock, Unit& input,
         int64_t pts = kNoTime, int64_t dts = kNoTime) {
    input.assign(data, size);
    data = input.data();
    const uint32_t reset = e.resets;
    bool first = true;
    while (size > 0 || end) {
        uint8_t* out = nullptr;
        int out_size = 0;
        const int64_t in_pts = first && pts >= 0 ? pts : AV_NOPTS_VALUE, in_dts = first && dts >= 0 ? dts : AV_NOPTS_VALUE;
        first = false;
        const int used = av_parser_parse2(e.parser, e.parser_context, &out, &out_size, data, static_cast<int>(size), in_pts, in_dts, 0);
        if (used < 0 || static_cast<size_t>(used) > size || (!end && !used && !out_size)) {
            d.damage.say("video FFmpeg's parser could not take", d.last_pts);
            return;
        }
        data += used, size -= static_cast<size_t>(used);
        if (out_size > 0) {
            const int64_t out_pts = e.parser->pts == AV_NOPTS_VALUE ? kNoTime : e.parser->pts;
            const int64_t out_dts = e.parser->dts == AV_NOPTS_VALUE ? kNoTime : e.parser->dts;
            found(cpu, d, e, out, static_cast<uint32_t>(out_size), lock, out_pts, out_dts);
            if (d.closing || e.disabled || e.resets != reset) return;
        }
        if (end && size == 0 && out_size == 0) break;
    }
}

constexpr uint32_t sound_frame_bytes(int header) { return 8 + ((static_cast<uint32_t>(header) & 0x3ffu) + 1) * 8; }
constexpr size_t kMostSound = 2 * sound_frame_bytes(0x3ff);

// The sound stream's new bytes, cut into frames with their headers.
// A packet's PTS belongs to the first frame that starts in it.
// Every frame of a film has the same header. Where one is damaged and the next frame is at its place, the header is put
// right (the frame's sound is whole); otherwise the next header is looked for, and only what lies before it is left out.
// Which header is the film's is known once two frames in a row have it: one damaged in the first frame was taken for the
// film's, and no frame after it was found again.
void cut_sound(Cpu& cpu, Demuxer& d, Es& e, const uint8_t* data, size_t size, std::unique_lock<std::mutex>& lock, int64_t pts = kNoTime) {
    if (e.pending_from && size > e.pending.capacity() - e.pending.size()) {
        e.pending.erase(e.pending.begin(), e.pending.begin() + static_cast<std::ptrdiff_t>(e.pending_from));
        e.pending_pts_at = e.pending_pts_at > e.pending_from ? e.pending_pts_at - e.pending_from : 0;
        e.pending_from = 0;
    }
    if (pts >= 0) e.pending_pts = pts, e.pending_pts_at = e.pending.size();
    e.pending.insert(e.pending.end(), data, data + size);
    const uint32_t resets = e.resets;
    size_t at = e.pending_from;
    while (e.pending.size() - at >= 8) {
        uint8_t* const f = e.pending.data() + at;
        const size_t left = e.pending.size() - at;
        const auto frame_at = [&](size_t i) {  // (one whose header can't be looked at yet may be)
            return (i >= left || f[i] == 0x0f) && (i + 1 >= left || f[i + 1] == 0xd0);
        };
        const auto header_at = [&](size_t i, int header) {  // (seen whole)
            return left >= i + 4 && f[i] == 0x0f && f[i + 1] == 0xd0 && (f[i + 2] << 8 | f[i + 3]) == header;
        };
        if (e.header < 0) {
            size_t first = 0;
            for (; first + 4 <= left; ++first) {
                const int header = f[first + 2] << 8 | f[first + 3];
                if (f[first] == 0x0f && f[first + 1] == 0xd0 && header_at(first + sound_frame_bytes(header), header)) break;
            }
            if (first + 4 > left) {  // (until there is more; no more kept than two of the largest frames)
                if (left > kMostSound) at += left - kMostSound;
                break;
            }
            e.header = f[first + 2] << 8 | f[first + 3];  // (and with it what lies before them is looked at)
        }
        const int header = f[2] << 8 | f[3];
        const bool sound = f[0] == 0x0f && f[1] == 0xd0;
        if (!sound || header != e.header) {
            const uint32_t next_frame = sound_frame_bytes(e.header);
            if (left < next_frame + 4) break;  // (until the next frame's header can be looked at)
            if (sound && header_at(sound_frame_bytes(header), header)) {
                e.header = header;  // (two in a row: the film's)
            } else {
                d.damage.say("a damaged header of a sound frame", d.last_pts);
                if (frame_at(next_frame)) {
                    f[0] = 0x0f, f[1] = 0xd0, f[2] = static_cast<uint8_t>(e.header >> 8), f[3] = static_cast<uint8_t>(e.header);
                } else {
                    size_t next = 1;
                    while (next + 4 <= left && !header_at(next, e.header)) ++next;
                    at += next;
                    // (Nothing like it in two of the largest frames: the film's is another.)
                    if ((e.left_out += next) > kMostSound) e.header = -1, e.left_out = 0;
                    continue;
                }
            }
        }
        const uint32_t bytes = sound_frame_bytes(f[2] << 8 | f[3]);
        if (left < bytes) break;
        e.left_out = 0;
        int64_t frame_pts = kNoTime;
        if (e.pending_pts >= 0 && at >= e.pending_pts_at) frame_pts = e.pending_pts, e.pending_pts = kNoTime;
        found(cpu, d, e, f, bytes, lock, frame_pts);
        // (Reset meanwhile: what was pending is gone, and `at` is past its end.)
        if (d.closing || e.disabled || e.resets != resets) return;
        at += bytes;
    }
    if (at == e.pending.size()) {
        e.pending.clear();
        at = 0;
    }
    e.pending_from = at;
}

struct ProgramPacket {
    uint8_t code;
    std::span<const uint8_t> payload;
    int64_t pts = kNoTime, dts = kNoTime;  // from the PES header, when it has them
};
// A PES header's 33-bit time stamp: five bytes, marker bits between its parts.
int64_t pes_time(const uint8_t* p) {
    return (int64_t{(p[0] >> 1) & 7} << 30) | (int64_t{p[1]} << 22) | (int64_t{p[2] >> 1} << 15) | (int64_t{p[3]} << 7) | (p[4] >> 1);
}

// Where the next packet begins after something damaged: a start code of the program stream's own (0xb9 on, which no MPEG-2
// video has inside it).
size_t next_start_code(std::span<const uint8_t> input, size_t from) {
    for (size_t i = from; i + 4 <= input.size(); ++i)
        if (!input[i] && !input[i + 1] && input[i + 2] == 1 && input[i + 3] >= 0xb9) return i;
    return input.size();
}

// The chunk's packets. What is damaged is left out, up to the next start code, and the rest kept: `bad` is then why and
// how often. (One damaged packet ended the whole chunk with an error the game only prints: it waited for the chunk for
// good, the film standing still.)
struct Damaged {
    unsigned times = 0;
    const char* why = nullptr;  // the first
};
Damaged program_packets(std::span<const uint8_t> input, std::vector<ProgramPacket>& packets) {
    packets.clear();
    Damaged bad;
    const auto skip = [&](const char* why) {
        if (!bad.times++) bad.why = why;
        input = input.subspan(next_start_code(input, 1));
    };
    // (What follows a packet: another, or the chunk's end and its padding. Anything else: the packet's length is damaged.)
    const auto ends_well = [&](size_t at) {
        const auto rest = input.subspan(at);
        if (rest.size() < 4 || be32(rest.data()) >> 8 == 1) return true;
        return std::ranges::all_of(rest, [](uint8_t byte) { return byte == 0; });
    };
    while (input.size() >= 4) {
        if (be32(input.data()) >> 8 != 1) {
            if (ends_well(0)) break;  // (the padding)
            skip("no start code where a packet should begin");
            continue;
        }
        const uint8_t code = input[3];
        if (code == 0xba) {  // pack header (MPEG-2): 14 bytes and its stuffing
            const size_t bytes = input.size() < 14 ? 14 : 14u + (input[13] & 7);
            if (bytes > input.size()) skip("an incomplete pack header");
            else if (!ends_well(bytes)) skip("a damaged pack header");
            else input = input.subspan(bytes);
            continue;
        }
        if (code == 0xb9) {  // the program's end: what the parsers hold is the last access unit
            packets.push_back({code, {}});
            input = input.subspan(4);
            continue;
        }
        const size_t length = input.size() < 6 ? 0 : be16(input.data() + 4);
        if (input.size() < 6 || length > input.size() - 6) {
            skip("a packet longer than its chunk");
            continue;
        }
        if (!ends_well(6 + length)) {
            skip("a packet of a damaged length");
            continue;
        }
        if (code == 0xe0 + (code & 0xf) || code == 0xbd) {
            const auto packet = input.subspan(6, length);
            const size_t start = length < 3 ? length + 1 : 3u + packet[2];
            if (start + (code == 0xbd ? 4 : 0) > length) {
                skip("a damaged packet header");
                continue;
            }
            ProgramPacket p{code, packet.subspan(start)};
            const unsigned flags = packet[1] >> 6;  // PTS_DTS_flags: 2 a PTS, 3 both
            if (flags >= 2 && packet[2] >= 5) p.pts = pes_time(packet.data() + 3);
            if (flags == 3 && packet[2] >= 10) p.dts = pes_time(packet.data() + 8);
            packets.push_back(p);
        }
        input = input.subspan(6 + length);
    }
    if (std::ranges::any_of(input, [](uint8_t byte) { return byte != 0; })) skip("an incomplete start code");
    return bad;
}

void demux_chunk(Cpu& cpu, Demuxer& d, std::span<const uint8_t> input, std::unique_lock<std::mutex>& lock,
                 std::vector<ProgramPacket>& packets, std::vector<std::shared_ptr<Es>>& streams, Unit& parser_input) {
    if (const Damaged bad = program_packets(input, packets); bad.times) d.damage.say(bad.why, d.last_pts);
    for (const auto& [code, payload, pts, dts] : packets) {
        if (d.closing) break;
        if (pts >= 0) d.last_pts = pts;
        // Hold the matching streams while guest callbacks can disable them or change the stream list.
        for (const auto& e : d.es) {
            const bool matches = code == 0xb9 ? e->parser != nullptr : e->id == code && (code != 0xbd || e->sub == payload[0]);
            if (matches) streams.push_back(e);
        }
        for (const auto& e : streams) {
            if (d.closing) break;
            if (e->disabled) continue;
            if (code == 0xbd) cut_sound(cpu, d, *e, payload.data() + 4, payload.size() - 4, lock, pts);
            else cut(cpu, d, *e, payload.data(), payload.size(), code == 0xb9, lock, parser_input, pts, dts);
        }
        streams.clear();
    }
}

// Gives a film thread's guest stack back as it returns (leave_guest_thread), after its lock on g_mutex is let go.
struct LeaveOnReturn {
    LeaveOnReturn() = default;
    LeaveOnReturn(const LeaveOnReturn&) = delete;
    LeaveOnReturn& operator=(const LeaveOnReturn&) = delete;
    ~LeaveOnReturn() { leave_guest_thread(); }
};

void demuxer_thread(std::shared_ptr<Demuxer> d) {
    Cpu cpu;
    become_guest_thread(cpu, 0x10000, 0);
    const LeaveOnReturn leave;  // (its stack given back for the next film's, however this ends)
    std::unique_lock lock(g_mutex);
    d->worker = std::this_thread::get_id();
    std::vector<ProgramPacket> packets;
    std::vector<std::shared_ptr<Es>> streams;
    Unit parser_input(nullptr, 0);
    for (;;) {
        d->changed.wait(lock, [&] { return d->closing || !d->chunks.empty(); });
        if (d->closing) return;
        const auto [address, size, user] = d->chunks.front();
        d->user = user;
        demux_chunk(cpu, *d, {guest_memory() + address, size}, lock, packets, streams, parser_input);
        if (d->closing) return;
        d->chunks.pop_front();
        store32(d->message, 0);  // done
        put64(d->message + 8, user);
        lock.unlock();
        callback(cpu, d->callback, d->handle, d->message, d->argument);
        lock.lock();
    }
}

// cellDmuxQueryAttr(CellDmuxType*, CellDmuxAttr* {memory size, version upper, lower}): this demultiplexer keeps nothing
// in the game's memory but a few messages.
void cellDmuxQueryAttr(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[3]), attr = static_cast<uint32_t>(c.r[4]);
    if (!film_type(type, 1) || !guest_field(attr, 12)) { c.r[3] = kDmuxArgument; return; }
    store32(attr, 0x10000), store32(attr + 4, 0), store32(attr + 8, 0);
    c.r[3] = kOk;
}
// cellDmuxOpen(CellDmuxType*, CellDmuxResource* {memory, size, ...}, CellDmuxCb* {function, argument}, uint32_t* handle)
void cellDmuxOpen(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[3]), resource = static_cast<uint32_t>(c.r[4]), cb = static_cast<uint32_t>(c.r[5]);
    const uint32_t result = static_cast<uint32_t>(c.r[6]);
    if (!film_type(type, 1) || !guest_field(resource, 4) || !film_callback(cb) || !guest_field(result, 4)) {
        c.r[3] = kDmuxArgument;
        return;
    }
    const uint32_t message = load32(resource);
    if (!guest_field(message, 16)) { c.r[3] = kDmuxArgument; return; }
    auto d = std::make_shared<Demuxer>();
    d->callback = load32(cb), d->argument = load32(cb + 4);
    d->message = message;
    const std::lock_guard lock(g_mutex);
    d->handle = g_next_handle++;
    g_demuxers[d->handle] = d;
    d->thread = GuestThread([d] { demuxer_thread(d); });
    store32(result, d->handle);
    c.r[3] = kOk;
}
// cellDmuxClose(handle)
void cellDmuxClose(Cpu& c) {
    std::shared_ptr<Demuxer> d;
    {
        const std::lock_guard lock(g_mutex);
        const auto it = g_demuxers.find(static_cast<uint32_t>(c.r[3]));
        if (it == g_demuxers.end()) { c.r[3] = kDmuxArgument; return; }
        d = it->second;
        if (d->closing || d->worker == std::this_thread::get_id()) { c.r[3] = kDmuxSequence; return; }
        d->closing = true;
        d->changed.notify_all();
    }
    {
        const ScopedBlocking blocking;  // (its thread may want a core token for a last callback)
        d->thread.join();
    }
    const std::lock_guard lock(g_mutex);
    for (const auto& e : d->es) {
        e->disabled = true;
        g_es.erase(e->handle);
    }
    g_demuxers.erase(d->handle);
    c.r[3] = kOk;
}
// cellDmuxSetStream(handle, address, size, discontinuity, user data): demultiplexed on the demultiplexer's thread.
void cellDmuxSetStream(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_demuxers.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_demuxers.end()) { c.r[3] = kDmuxArgument; return; }
    const auto& d = it->second;
    if (d->closing) { c.r[3] = kDmuxSequence; return; }
    const auto address = static_cast<uint32_t>(c.r[4]), size = static_cast<uint32_t>(c.r[5]);
    if (!address || !size || uint64_t{address} + size > (uint64_t{1} << 32)) { c.r[3] = kDmuxArgument; return; }
    if (!d->chunks.empty()) { c.r[3] = kDmuxBusy; return; }
    d->chunks.push_back({address, size, c.r[7]});
    d->changed.notify_all();
    c.r[3] = kOk;
}
// cellDmuxQueryEsAttr(type, filter, specific info, CellDmuxEsAttr* {memory size}): room for a few pictures.
void cellDmuxQueryEsAttr(Cpu& c) {
    const uint32_t attr = static_cast<uint32_t>(c.r[6]);
    if (!guest_field(attr, 4)) { c.r[3] = kDmuxArgument; return; }
    store32(attr, 4u << 20);
    c.r[3] = kOk;
}
// cellDmuxEnableEs(handle, filter, CellDmuxEsResource* {memory, size}, CellDmuxEsCb* {function, argument}, specific info, uint32_t* es handle)
void cellDmuxEnableEs(Cpu& c) {
    const uint32_t filter = static_cast<uint32_t>(c.r[4]), resource = static_cast<uint32_t>(c.r[5]), cb = static_cast<uint32_t>(c.r[6]);
    const uint32_t result = static_cast<uint32_t>(c.r[8]);
    if (!guest_field(filter, 16) || !guest_field(resource, 8) || !film_callback(cb) || !guest_field(result, 4)) {
        c.r[3] = kDmuxArgument;
        return;
    }
    auto e = std::make_shared<Es>();
    e->id = load32(filter), e->sub = load32(filter + 4);
    const bool mpeg2 = e->id >= 0xe0 && e->id <= 0xef && load32(filter + 8) == 0;
    const bool atrac = e->id == 0xbd && e->sub < 16;
    if (!mpeg2 && !atrac) { c.r[3] = kDmuxArgument; return; }
    e->memory = load32(resource), e->memory_size = load32(resource + 4);
    if (!e->memory || e->memory_size <= 16 || uint64_t{e->memory} + e->memory_size > (uint64_t{1} << 32)) {
        c.r[3] = kDmuxArgument;
        return;
    }
    e->callback = load32(cb), e->argument = load32(cb + 4);
    const std::lock_guard lock(g_mutex);
    const auto it = g_demuxers.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_demuxers.end()) { c.r[3] = kDmuxArgument; return; }
    const auto& d = it->second;
    if (d->closing) { c.r[3] = kDmuxSequence; return; }
    // The stream's own records: its message and 64 access units' infos, from the runtime's memory.
    e->message = take_record(kEsRecord);
    e->info_slots = e->message + 16;
    if (e->id != 0xbd) {
        e->parser = av_parser_init(AV_CODEC_ID_MPEG2VIDEO);
        e->parser_context = avcodec_alloc_context3(nullptr);
        if (!e->parser || !e->parser_context) fatal("FFmpeg's MPEG video parser can't be made");
    }
    e->handle = g_next_handle++;
    e->demuxer = d.get();
    const auto position = std::ranges::lower_bound(d->es, e->handle, {}, &Es::handle);
    if (position != d->es.end() && (*position)->handle == e->handle) *position = e;
    else d->es.insert(position, e);
    g_es[e->handle] = e;
    store32(result, e->handle);
    c.r[3] = kOk;
}
// cellDmuxDisableEs(es), cellDmuxResetEs(es): its access units dropped (and with Disable, the stream).
void cellDmuxResetEs(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_es.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_es.end()) {
        c.r[3] = kDmuxArgument;
        return;
    }
    const auto& e = it->second;
    if (e->parser) {
        auto* parser = av_parser_init(AV_CODEC_ID_MPEG2VIDEO);
        if (!parser) { c.r[3] = kDmuxFatal; return; }
        av_parser_close(e->parser);
        e->parser = parser;
    }
    e->dropped += e->taken;
    e->ready = e->taken = 0;
    e->pending.clear();
    e->pending_from = 0;
    e->pending_pts = kNoTime;
    ++e->resets;
    e->demuxer->changed.notify_all();
    c.r[3] = kOk;
}
void cellDmuxDisableEs(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_es.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_es.end()) {
        c.r[3] = kDmuxArgument;
        return;
    }
    const auto& e = it->second;
    Demuxer& d = *e->demuxer;
    e->disabled = true;
    std::erase(d.es, e);
    g_es.erase(it);
    d.changed.notify_all();
    c.r[3] = kOk;
}
// cellDmuxGetAu(es, CellDmuxAuInfo** info, void** specific info): the next access unit found, now the game's.
void cellDmuxGetAu(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_es.find(static_cast<uint32_t>(c.r[3]));
    const auto info = static_cast<uint32_t>(c.r[4]), specific = static_cast<uint32_t>(c.r[5]);
    if (it == g_es.end() || !info || info > UINT32_MAX - 3 || specific > UINT32_MAX - 3) { c.r[3] = kDmuxArgument; return; }
    const auto& e = it->second;
    // None found (yet, or no longer: the game resets the stream when a film is skipped, and may ask once more): empty, as
    // the library answers. (This stopped the game here once, in one run of four, as a film was skipped.)
    if (!e->ready) {
        c.r[3] = kDmuxEmpty;
        return;
    }
    const uint32_t slot = (e->next_slot - e->ready) % kInfoSlots;
    --e->ready;
    ++e->taken;
    store32(info, e->info_slots + kAuInfoBytes * slot);
    if (specific) store32(specific, 0);
    c.r[3] = kOk;
}
// cellDmuxReleaseAu(es): the oldest access unit got is done with; its room in the ring is free.
void cellDmuxReleaseAu(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto it = g_es.find(static_cast<uint32_t>(c.r[3]));
    if (it == g_es.end()) { c.r[3] = kDmuxArgument; return; }
    const auto& e = it->second;
    if (!e->taken) {
        // One the game got before it reset the stream, which dropped it: its room is free already. (The game's player can
        // reset as it skips a film while its decoding thread still holds a unit: seen once in a scripted run through the
        // menus, which stopped here.) Only when none got since is outstanding: taking the count first would, if the game
        // ever let a dropped unit go unreleased, swallow a later unit's release and leave the ring full for good, where
        // this way at worst one unit got after the reset is freed a release early.
        if (!e->dropped) { c.r[3] = kDmuxSequence; return; }
        --e->dropped;
        c.r[3] = kOk;
        return;
    }
    --e->taken;
    const uint32_t occupied = e->taken + e->ready;
    e->used_from = occupied ? e->unit_addresses[(e->next_slot - occupied) % kInfoSlots] - e->memory : e->used_to;
    e->demuxer->changed.notify_all();
    c.r[3] = kOk;
}

// ---------------------------------------------------------------- libvdec

struct FreeFrame {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};
using Picture = std::unique_ptr<AVFrame, FreeFrame>;

bool plane_has_rows(const AVFrame& frame, unsigned index, uint32_t width) {
    const auto stride = static_cast<std::ptrdiff_t>(frame.linesize[index]);
    return frame.data[index] && (stride < 0 ? -stride : stride) >= std::ptrdiff_t{width};
}
const uint8_t* picture_row(const AVFrame& frame, unsigned plane, uint32_t row) {
    return frame.data[plane] + std::ptrdiff_t{row} * frame.linesize[plane];
}
uint64_t picture_yuv_bytes(uint32_t width, uint32_t height) {
    return uint64_t{width} * height + 2 * uint64_t{(width + 1) / 2} * ((height + 1) / 2);
}
void copy_picture_plane(const AVFrame& frame, unsigned plane, uint32_t width, size_t bytes, uint8_t* out) {
    if (frame.linesize[plane] == static_cast<int>(width)) {
        std::memcpy(out, frame.data[plane], bytes);
        return;
    }
    for (uint32_t row = 0; bytes; ++row) {
        const size_t copy = std::min<size_t>(width, bytes);
        std::memcpy(out, picture_row(frame, plane, row), copy);
        out += copy, bytes -= copy;
    }
}
struct Decoder {
    uint32_t handle = 0, callback = 0, argument = 0;
    uint32_t item = 0;  // the CellVdecPicItem and its CellVdecMpeg2Info, in the runtime's memory
    AVCodecContext* context = nullptr;
    std::deque<Unit> units;  // access units to decode
    uint32_t pending_units = 0;  // includes the unit currently being decoded
    std::optional<Unit> spare_unit;
    std::deque<Picture> pictures;
    std::vector<Picture> spare_pictures;
    bool closing = false;
    bool ending = false;  // cellVdecEndSeq: once the units queued are decoded, the rest drained and "sequence done" sent
    std::condition_variable changed;
    std::thread::id worker;
    GuestThread thread;  // (it calls the game's callback: kGuestStackBytes of stack)
    Decoder() = default;
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;
    ~Decoder() { give_record(item, kPictureRecord); }
};
std::map<uint32_t, std::shared_ptr<Decoder>> g_decoders;
// The pictures a decoder holds before it waits for the game to take one: as a console's decoder's memory is finite, this
// holds the film back (its access units wait, and with them the demultiplexer), instead of decoding a whole film ahead.
constexpr size_t kMostPictures = 4;
constexpr uint32_t kVideoCommandDepth = 4;
constexpr size_t kLargestRecycledVideoUnit = 2u << 20;

Picture take_picture_buffer(Decoder& d) {
    {
        const std::lock_guard lock(g_mutex);
        if (!d.spare_pictures.empty()) {
            Picture p = std::move(d.spare_pictures.back());
            d.spare_pictures.pop_back();
            return p;
        }
    }
    return Picture(av_frame_alloc());
}

void decoder_thread(std::shared_ptr<Decoder> d) {
    Cpu cpu;
    become_guest_thread(cpu, 0x10000, 0);
    const LeaveOnReturn leave;  // (its stack given back for the next film's, however this ends)
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!packet || !frame) fatal("FFmpeg could not allocate the film picture decoder's buffers");
    std::unique_lock lock(g_mutex);
    d->worker = std::this_thread::get_id();
    std::vector<Picture> out;
    DamageLog damage;
    Picture last(av_frame_alloc());  // the last picture given: again in the place of one that can't be decoded
    if (!last) fatal("FFmpeg could not allocate the film picture decoder's buffers");
    for (;;) {
        d->changed.wait(lock, [&] {
            return d->closing || (!d->units.empty() && d->pictures.size() < kMostPictures) || (d->ending && d->units.empty());
        });
        if (d->closing) break;
        // The sequence's end: what FFmpeg still holds (a picture it keeps to reorder), then "sequence done".
        const bool draining = d->units.empty();
        std::optional<Unit> unit;
        if (!draining) {
            unit.emplace(std::move(d->units.front()));
            d->units.pop_front();
        }
        lock.unlock();
        const int64_t unit_pts = unit ? unit->pts : kNoTime;
        if (!draining) {
            packet->data = unit->data(), packet->size = static_cast<int>(unit->size());
            packet->pts = unit->pts < 0 ? AV_NOPTS_VALUE : unit->pts;
            packet->dts = unit->dts < 0 ? AV_NOPTS_VALUE : unit->dts;
        }
        const int sent = avcodec_send_packet(d->context, draining ? nullptr : packet);
        int received = 0;
        while (sent >= 0 && (received = avcodec_receive_frame(d->context, frame)) == 0) {
            if (frame->format != AV_PIX_FMT_YUV420P || frame->width <= 0 || frame->height <= 0) {
                received = AVERROR_INVALIDDATA;
                break;
            }
            const uint32_t width = static_cast<uint32_t>(frame->width), chroma_width = (width + 1) / 2;
            if (!plane_has_rows(*frame, 0, width) || !plane_has_rows(*frame, 1, chroma_width) ||
                !plane_has_rows(*frame, 2, chroma_width)) {
                received = AVERROR_INVALIDDATA;
                break;
            }
            Picture p = take_picture_buffer(*d);
            if (!p) {
                received = AVERROR(ENOMEM);
                break;
            }
            // Preserve the decoder's reference-counted planes until the guest consumes this picture.
            av_frame_move_ref(p.get(), frame);
            out.push_back(std::move(p));
        }
        if (!draining) {
            {
                const std::lock_guard storage_lock(g_mutex);
                if (!d->spare_unit && unit->size() <= kLargestRecycledVideoUnit) d->spare_unit.emplace(std::move(*unit));
                --d->pending_units;
            }
            callback(cpu, d->callback, d->handle, 0, 0, d->argument);  // the access unit is done
        }
        // One picture comes of each access unit once the first has come (the one before it, as they are put in order), and the
        // game counts them to keep the film's time: a unit that gives none gives the last picture again, or all after it
        // would be shown too early for the sound. (The decoder keeps the pictures it refers to: those after a damaged one
        // are made from them as well as can be.)
        const bool failed = (sent < 0 && !(draining && sent == AVERROR_EOF)) ||
                            (sent >= 0 && received != AVERROR(EAGAIN) && received != AVERROR_EOF);
        if (failed) av_frame_unref(frame);
        if (!draining && out.empty() && last->buf[0]) {
            damage.say("a picture that can't be decoded", unit_pts);
            Picture again = take_picture_buffer(*d);
            if (again && av_frame_ref(again.get(), last.get()) == 0) out.push_back(std::move(again));
        } else if (failed && out.empty()) {
            damage.say("a picture that can't be decoded", unit_pts);
            callback(cpu, d->callback, d->handle, 3, kVdecFatal, d->argument);
        }
        if (!out.empty()) {
            av_frame_unref(last.get());
            (void)av_frame_ref(last.get(), out.back().get());  // (none to be had: no picture to repeat)
        }
        for (Picture& p : out) {
            {
                const std::lock_guard picture_lock(g_mutex);
                d->pictures.push_back(std::move(p));
            }
            callback(cpu, d->callback, d->handle, 1, 0, d->argument);  // a picture out
        }
        out.clear();
        if (draining) {
            avcodec_flush_buffers(d->context);  // (ready for another sequence)
            av_frame_unref(last.get());
            {
                const std::lock_guard end_lock(g_mutex);
                d->ending = false;
            }
            callback(cpu, d->callback, d->handle, 2, 0, d->argument);  // the sequence is done
        }
        lock.lock();
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
}

std::shared_ptr<Decoder> decoder_of(uint32_t handle) {
    // (None: the library's argument error, as the demultiplexer's calls answer. A handle closed already, or never opened,
    // stopped the game, and two closes at once joined its thread twice.)
    const auto it = g_decoders.find(handle);
    if (it == g_decoders.end()) {
        qilin::rt::log("(film) a picture decoder %08x that isn't open: the game is told so", handle);
        return nullptr;
    }
    return it->second;
}

// cellVdecQueryAttr(CellVdecType* {codec, profile and level}, CellVdecAttr* {memory size, command depth, version upper, lower})
void cellVdecQueryAttr(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[3]), attr = static_cast<uint32_t>(c.r[4]);
    if (!film_type(type, 0) || !guest_field(attr, 16)) { c.r[3] = kVdecArgument; return; }
    store32(attr, 0x10000), store32(attr + 4, kVideoCommandDepth), store32(attr + 8, 0), store32(attr + 12, 0);
    c.r[3] = kOk;
}
// cellVdecOpen(type, CellVdecResource*, CellVdecCb* {function, argument}, uint32_t* handle)
void cellVdecOpen(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[3]), cb = static_cast<uint32_t>(c.r[5]), result = static_cast<uint32_t>(c.r[6]);
    if (!film_type(type, 0) || !film_callback(cb) || !guest_field(result, 4)) { c.r[3] = kVdecArgument; return; }
    auto d = std::make_shared<Decoder>();
    d->callback = load32(cb), d->argument = load32(cb + 4);
    d->item = take_record(kPictureRecord);
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    d->context = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!d->context || avcodec_open2(d->context, codec, nullptr) < 0) fatal("FFmpeg's MPEG-2 decoder can't be opened");
    const std::lock_guard lock(g_mutex);
    d->handle = g_next_handle++;
    g_decoders[d->handle] = d;
    d->thread = GuestThread([d] { decoder_thread(d); });
    store32(result, d->handle);
    c.r[3] = kOk;
}
// cellVdecStartSeq(handle)
void cellVdecStartSeq(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto d = decoder_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kVdecArgument; return; }
    c.r[3] = (d->closing || d->ending) ? kVdecSequence : kOk;
}
// cellVdecEndSeq(handle): the sequence ends once what was given is decoded; the callback then gets "sequence done" (2).
// (The European disc's film player calls it; the others close the decoder straight away.)
void cellVdecEndSeq(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto d = decoder_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kVdecArgument; return; }
    if (d->closing || d->ending) { c.r[3] = kVdecSequence; return; }
    d->ending = true;
    d->changed.notify_all();
    c.r[3] = kOk;
}
// cellVdecClose(handle)
void cellVdecClose(Cpu& c) {
    std::shared_ptr<Decoder> d;
    {
        const std::lock_guard lock(g_mutex);
        d = decoder_of(static_cast<uint32_t>(c.r[3]));
        if (!d || d->closing) { c.r[3] = kVdecArgument; return; }
        // A callback runs on this worker. Joining it here would wait for the callback itself.
        if (d->worker == std::this_thread::get_id()) { c.r[3] = kVdecSequence; return; }
        d->closing = true;
        d->changed.notify_all();
    }
    {
        const ScopedBlocking blocking;  // (its thread may want a core token for a last callback)
        d->thread.join();
    }
    avcodec_free_context(&d->context);
    const std::lock_guard lock(g_mutex);
    g_decoders.erase(d->handle);
    c.r[3] = kOk;
}
// cellVdecDecodeAu(handle, mode, CellVdecAuInfo* {address, size, PTS at 8, DTS at 16 (upper and lower words), ...}): copied
// now (the game releases it once done); its time stamps go to the picture it gives.
void cellVdecDecodeAu(Cpu& c) {
    const uint32_t info = static_cast<uint32_t>(c.r[5]);
    if (c.r[4] != 0 || !guest_field(info, 24)) { c.r[3] = kVdecArgument; return; }
    const uint32_t address = load32(info), size = load32(info + 4);
    const auto stamp = [](uint32_t at) {
        const uint32_t upper = load32(at), lower = load32(at + 4);
        return upper == 0xFFFFFFFFu && lower == 0xFFFFFFFFu ? kNoTime : static_cast<int64_t>((uint64_t{upper & 1u} << 32) | lower);
    };
    const int64_t pts = stamp(info + 8), dts = stamp(info + 16);
    if (!size || size > INT32_MAX || !guest_field(address, size)) { c.r[3] = kVdecAu; return; }
    const std::lock_guard lock(g_mutex);
    const auto d = decoder_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kVdecArgument; return; }
    if (d->closing || d->ending) { c.r[3] = kVdecSequence; return; }
    if (d->pending_units >= kVideoCommandDepth) { c.r[3] = kVdecBusy; return; }
    if (d->spare_unit && size <= kLargestRecycledVideoUnit) {
        d->spare_unit->assign(guest_memory() + address, size);
        d->units.push_back(std::move(*d->spare_unit));
        d->spare_unit.reset();
    } else {
        d->units.emplace_back(guest_memory() + address, size);
    }
    d->units.back().pts = pts, d->units.back().dts = dts;
    ++d->pending_units;
    d->changed.notify_all();
    c.r[3] = kOk;
}
// cellVdecGetPicItem(handle, const CellVdecPicItem** item): the next picture's item.
void cellVdecGetPicItem(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto out = static_cast<uint32_t>(c.r[4]);
    if (!guest_field(out, 4)) { c.r[3] = kVdecArgument; return; }
    const auto d = decoder_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kVdecArgument; return; }
    if (d->pictures.empty()) {
        c.r[3] = kVdecEmpty;
        return;
    }
    const AVFrame& p = *d->pictures.front();
    const uint32_t item = d->item, info = d->item + 128;
    std::memset(guest_memory() + item, 0, 256);
    store32(item + 8, static_cast<uint32_t>(picture_yuv_bytes(static_cast<uint32_t>(p.width), static_cast<uint32_t>(p.height))));
    store32(item + 12, 1);                          // from one access unit
    // auPts[0] and auDts[0] (16, 32): the access unit's, as FFmpeg carried them to its picture in display order;
    // the second unit's (24, 40) never, as each picture here comes from one.
    const auto stamp = [](uint32_t at, int64_t t) {
        store32(at, t == AV_NOPTS_VALUE ? 0xFFFFFFFFu : static_cast<uint32_t>(static_cast<uint64_t>(t) >> 32) & 1u);
        store32(at + 4, t == AV_NOPTS_VALUE ? 0xFFFFFFFFu : static_cast<uint32_t>(t));
    };
    stamp(item + 16, p.pts), stamp(item + 24, AV_NOPTS_VALUE), stamp(item + 32, p.pkt_dts), stamp(item + 40, AV_NOPTS_VALUE);
    store32(item + 72, info);
    store16(info, static_cast<uint16_t>(p.width)), store16(info + 2, static_cast<uint16_t>(p.height));
    store32(out, item);
    c.r[3] = kOk;
}
// A picture as A, R, G, B bytes, rows packed: YUV taken as limited range, in fixed point with 16 bits of fraction, BT.601
// (matrix 0) or BT.709 (1); chroma from the nearest sample. Two rows share that sample, including when the source uses padded pitches.
void to_argb(const AVFrame& p, uint32_t rows, uint32_t matrix, uint8_t alpha, uint8_t* to) {
    constexpr int32_t ry = 76309;
    struct Factors { int32_t blue_u, green_u, red_v, green_v; };
    static constexpr Factors kFactors[2] = {{132201, -25675, 104597, -53279}, {138438, -13975, 117489, -34925}};
    [[maybe_unused]] const Factors& factors = kFactors[matrix != 0];
    struct ChromaTerms { int32_t color, green; };
    struct ChromaMatrix { std::array<ChromaTerms, 256> u, v; };
    static constexpr auto matrices = [] {
        std::array<ChromaMatrix, 2> tables{};
        for (int32_t byte = 0; byte < 256; ++byte) {
            const int32_t offset = byte - 128;
            const auto i = static_cast<size_t>(byte);
            for (size_t m = 0; m < 2; ++m) {
                tables[m].u[i] = {kFactors[m].blue_u * offset, kFactors[m].green_u * offset};
                tables[m].v[i] = {kFactors[m].red_v * offset, kFactors[m].green_v * offset};
            }
        }
        return tables;
    }();
    const ChromaMatrix& terms = matrices[matrix != 0];
    const auto clamp = [](int32_t v) { return static_cast<uint32_t>(std::clamp(v, 0, 255)); };
    const uint32_t width = static_cast<uint32_t>(p.width);
    constexpr bool kLittle = std::endian::native == std::endian::little;
    const auto word = [](uint32_t a, uint32_t r, uint32_t g, uint32_t b) {
        return kLittle ? a | r << 8 | g << 16 | b << 24 : a << 24 | r << 16 | g << 8 | b;
    };
    // In 4:2:0 both luma rows use the same chroma coefficients.
    const auto convert = [&]<unsigned Rows>(uint32_t y) {
        std::array<const uint8_t*, Rows> luma;
        std::array<uint8_t*, Rows> output;
        for (unsigned i = 0; i < Rows; ++i) {
            luma[i] = picture_row(p, 0, y + i);
            output[i] = to + size_t{y + i} * width * 4;
        }
        const uint8_t* const u = picture_row(p, 1, y / 2);
        const uint8_t* const v = picture_row(p, 2, y / 2);
        uint32_t x = 0;
#if defined(__SSE2__) || defined(_M_X64)
        // Eight pixels at once, from four chroma samples. The factors are over 16 bits: each is taken as a multiple of
        // 65536 (a shift) and what is left of it, which fits a signed 16-bit multiply (madd).
        const __m128i zero = _mm_setzero_si128();
        const __m128i y_factor = _mm_set1_epi32(ry - (1 << 16));
        const __m128i rounding = _mm_set1_epi32(32768 - 16 * ry);
        const __m128i alphas = _mm_set1_epi8(static_cast<char>(alpha));
        const __m128i middle = _mm_set1_epi16(128);
        const __m128i red_factor = _mm_set1_epi32(factors.red_v - (2 << 16)), blue_factor = _mm_set1_epi32(factors.blue_u - (2 << 16));
        const __m128i green_factors = _mm_set1_epi32(static_cast<int32_t>((static_cast<uint32_t>(factors.green_v + (1 << 16)) << 16) |
                                                                          (static_cast<uint32_t>(factors.green_u) & 0xffffu)));
        for (; x + 7 < width; x += 8) {
            int32_t four_u, four_v;
            std::memcpy(&four_u, u + x / 2, 4), std::memcpy(&four_v, v + x / 2, 4);
            const __m128i us = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(four_u), zero), middle);
            const __m128i vs = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(four_v), zero), middle);
            const __m128i high_u = _mm_unpacklo_epi16(zero, us), high_v = _mm_unpacklo_epi16(zero, vs);  // (times 65536)
            const __m128i red_uv = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(vs, zero), red_factor), _mm_slli_epi32(high_v, 1));
            const __m128i blue_uv = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(us, zero), blue_factor), _mm_slli_epi32(high_u, 1));
            const __m128i green_uv = _mm_sub_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(us, vs), green_factors), high_v);
            for (unsigned i = 0; i < Rows; ++i) {
                const __m128i y16 = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(luma[i] + x)), zero);
                const auto scaled = [&](const __m128i y32) {
                    return _mm_add_epi32(_mm_add_epi32(_mm_slli_epi32(y32, 16), _mm_madd_epi16(y32, y_factor)), rounding);
                };
                const __m128i y_low = scaled(_mm_unpacklo_epi16(y16, zero)), y_high = scaled(_mm_unpackhi_epi16(y16, zero));
                const auto channel = [&](const __m128i chroma) {  // (each chroma sample for two pixels)
                    const __m128i low = _mm_srai_epi32(_mm_add_epi32(y_low, _mm_unpacklo_epi32(chroma, chroma)), 16);
                    const __m128i high = _mm_srai_epi32(_mm_add_epi32(y_high, _mm_unpackhi_epi32(chroma, chroma)), 16);
                    return _mm_packs_epi32(low, high);
                };
                const __m128i red = _mm_packus_epi16(channel(red_uv), zero), green = _mm_packus_epi16(channel(green_uv), zero);
                const __m128i blue = _mm_packus_epi16(channel(blue_uv), zero);
                const __m128i alpha_red = _mm_unpacklo_epi8(alphas, red), green_blue = _mm_unpacklo_epi8(green, blue);
                uint8_t* const pixels = output[i] + size_t{x} * 4;
                _mm_storeu_si128(reinterpret_cast<__m128i*>(pixels), _mm_unpacklo_epi16(alpha_red, green_blue));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(pixels + 16), _mm_unpackhi_epi16(alpha_red, green_blue));
            }
        }
#elif defined(__aarch64__) || defined(_M_ARM64)
        // Eight pixels at once, from four chroma samples, in 32-bit whole numbers as below.
        const int32x4_t rounding = vdupq_n_s32(32768 - 16 * ry);
        for (; x + 7 < width; x += 8) {
            uint32_t four_u, four_v;
            std::memcpy(&four_u, u + x / 2, 4), std::memcpy(&four_v, v + x / 2, 4);
            const auto centred = [](uint32_t four) {
                const uint16x8_t wide = vmovl_u8(vcreate_u8(four));
                return vsubq_s32(vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(wide))), vdupq_n_s32(128));
            };
            const int32x4_t us = centred(four_u), vs = centred(four_v);
            const int32x4_t red_uv = vmulq_n_s32(vs, factors.red_v), blue_uv = vmulq_n_s32(us, factors.blue_u);
            const int32x4_t green_uv = vmlaq_n_s32(vmulq_n_s32(us, factors.green_u), vs, factors.green_v);
            for (unsigned i = 0; i < Rows; ++i) {
                const uint16x8_t y16 = vmovl_u8(vld1_u8(luma[i] + x));
                const int32x4_t y_low = vmlaq_n_s32(rounding, vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(y16))), ry);
                const int32x4_t y_high = vmlaq_n_s32(rounding, vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(y16))), ry);
                const auto channel = [&](const int32x4_t chroma) {  // (each chroma sample for two pixels)
                    const int16x4_t low = vshrn_n_s32(vaddq_s32(y_low, vzip1q_s32(chroma, chroma)), 16);
                    const int16x4_t high = vshrn_n_s32(vaddq_s32(y_high, vzip2q_s32(chroma, chroma)), 16);
                    return vqmovun_s16(vcombine_s16(low, high));
                };
                uint8x8x4_t argb;
                argb.val[0] = vdup_n_u8(alpha), argb.val[1] = channel(red_uv), argb.val[2] = channel(green_uv), argb.val[3] = channel(blue_uv);
                vst4_u8(output[i] + size_t{x} * 4, argb);
            }
        }
#endif
        for (; x < width; ++x) {
            const auto U = terms.u[u[x / 2]], V = terms.v[v[x / 2]];
            const int32_t red = V.color + 32768, green = U.green + V.green + 32768, blue = U.color + 32768;
            for (unsigned i = 0; i < Rows; ++i) {
                const int32_t Y = (luma[i][x] - 16) * ry;
                const uint32_t q = word(alpha, clamp((Y + red) >> 16), clamp((Y + green) >> 16), clamp((Y + blue) >> 16));
                std::memcpy(output[i] + size_t{x} * 4, &q, 4);
            }
        }
    };
    uint32_t row = 0;
    for (; row + 1 < rows; row += 2) convert.template operator()<2>(row);
    if (row < rows) convert.template operator()<1>(row);
}

void write_picture(const AVFrame& p, uint32_t type, uint32_t matrix, uint8_t alpha, uint32_t out) {
    // The picture is written by the host, not the game: one larger than the game's block (in the heap) would run past it,
    // into memory not the game's, and stop it there (once, in one run of four, as a film started; why is not yet known).
    // Written only as far as the block goes, and told.
    const uint32_t width = static_cast<uint32_t>(p.width), height = static_cast<uint32_t>(p.height);
    const uint64_t luma_bytes = uint64_t{width} * height;
    uint32_t rows = height;
    uint64_t bytes = type == 3 ? picture_yuv_bytes(width, height) : luma_bytes * 4;
    if (const uint64_t room = std::min(heap_room(out), (uint64_t{1} << 32) - out); room < bytes) {
        static std::atomic<int> told{0};
        if (told.fetch_add(1) < 8)
            qilin::rt::log("(film) cellVdecGetPicture: a %ux%u picture (%llu bytes, format %u) into %08x, %llu bytes before its block ends: cut short",
                           p.width, p.height, static_cast<unsigned long long>(bytes), type, out, static_cast<unsigned long long>(room));
        if (type == 3) {
            bytes = std::min(room, luma_bytes);
            if (bytes == 0) return;
            {
                const RendererGuestWrite write(out, bytes);
                copy_picture_plane(p, 0, width, static_cast<size_t>(bytes), guest_memory() + out);
            }
            renderer_film_picture_written(out, bytes);
            return;
        }
        rows = static_cast<uint32_t>(room / (uint64_t{width} * 4));
        bytes = uint64_t{width} * rows * 4;
    }
    // Video frames are also textures. Prepare the entire destination before a
    // native copy/conversion, and keep it writable until finished: it may be
    // watched read-only or overlap a surface still on the GPU. Do this outside
    // the decoder's lock.
    if (bytes == 0) return;
    {
        const RendererGuestWrite write(out, bytes);
        if (type == 3) {
            // YUV 4:2:0 planar: Y, then U, then V, rows packed (*U before V as I420 has them: stated, to be held to the picture*).
            uint8_t* to = guest_memory() + out;
            const uint32_t chroma_width = (width + 1) / 2;
            const size_t chroma_bytes = size_t{chroma_width} * ((height + 1) / 2);
            const auto y_bytes = static_cast<size_t>(luma_bytes);
            copy_picture_plane(p, 0, width, y_bytes, to);
            copy_picture_plane(p, 1, chroma_width, chroma_bytes, to + y_bytes);
            copy_picture_plane(p, 2, chroma_width, chroma_bytes, to + y_bytes + chroma_bytes);
        } else {
            to_argb(p, rows, matrix, alpha, guest_memory() + out);
        }
    }
    // (Once written: the planes drawn from it are known to have changed without hashing them.)
    renderer_film_picture_written(out, bytes);
}

// cellVdecGetPicture(handle, const CellVdecPicFormat* {format, colour matrix, alpha}, buffer): the next picture, converted.
// YUV is taken as limited range; chroma is taken from the nearest sample (*a stated choice, for speed*).
void cellVdecGetPicture(Cpu& c) {
    const uint32_t format = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[5]);
    std::shared_ptr<Decoder> d;
    Picture p;
    uint32_t type = 0, matrix = 0;
    uint8_t alpha = 0;
    {
        const std::lock_guard lock(g_mutex);
        d = decoder_of(static_cast<uint32_t>(c.r[3]));
        if (!d) { c.r[3] = kVdecArgument; return; }
        if (d->pictures.empty()) {
            c.r[3] = kVdecEmpty;
            return;
        }
        if (out) {
            if (!guest_field(format, 9)) { c.r[3] = kVdecArgument; return; }
            type = load32(format);
            matrix = load32(format + 4);
            alpha = guest_memory()[format + 8];
            // Planar YUV has no colour matrix. The game leaves that field unset.
            if ((type != 0 && type != 3) || (type == 0 && matrix > 1)) { c.r[3] = kVdecArgument; return; }
        }
        p = std::move(d->pictures.front());
        d->pictures.pop_front();
        d->changed.notify_all();  // (room for the next)
    }
    c.r[3] = kOk;
    if (out) write_picture(*p, type, matrix, alpha, out);
    if (!p) return;
    // Free the plane references outside the decoder lock and keep the frame descriptor for the next picture.
    av_frame_unref(p.get());
    const std::lock_guard lock(g_mutex);
    if (!d->closing && d->spare_pictures.size() < kMostPictures) d->spare_pictures.push_back(std::move(p));
}

// ---------------------------------------------------------------- cellAdec

constexpr uint64_t kAdecEmpty = 0x80610005u;
constexpr uint64_t kAdecFatal = 0x80610001u;
constexpr uint64_t kAdecArgument = 0x80610003u;
constexpr uint64_t kAdecSequence = 0x80610002u;
constexpr uint64_t kAdecBusy = 0x80610004u;
constexpr uint32_t kAtracX = 3;  // the codec type the game opens for its films' sound, with ATRACX's parameters
constexpr size_t kSoundQueueDepth = 8;
constexpr size_t kSoundFrameSamples = 2048;  // an ATRAC3plus frame's

struct Pcm {
    std::vector<uint8_t> bytes;  // interleaved big-endian floats
};
struct SoundDecoder {
    uint32_t handle = 0, callback = 0, argument = 0;
    uint32_t item = 0;  // the CellAdecPcmItem, in the runtime's memory
    uint32_t channels_out = 0;
    AVCodecContext* context = nullptr;
    std::deque<Unit> units;
    std::deque<Pcm> pcm;
    std::vector<Pcm> spare_pcm;
    bool closing = false;
    bool ending = false;  // cellAdecEndSeq, as the picture decoder's
    std::condition_variable changed;
    std::thread::id worker;
    GuestThread thread;  // (it calls the game's callback: kGuestStackBytes of stack)
    SoundDecoder() = default;
    SoundDecoder(const SoundDecoder&) = delete;
    SoundDecoder& operator=(const SoundDecoder&) = delete;
    ~SoundDecoder() { give_record(item, kPcmRecord); }
};
std::map<uint32_t, std::shared_ptr<SoundDecoder>> g_sound;

Pcm take_pcm_buffer(SoundDecoder& d) {
    const std::lock_guard lock(g_mutex);
    if (d.spare_pcm.empty()) return {};
    Pcm pcm = std::move(d.spare_pcm.back());
    d.spare_pcm.pop_back();
    return pcm;
}

// The decoder, made at the first frame (its size and channels come from the frame's header).
int open_atrac(SoundDecoder& d, const uint8_t* header, uint32_t channels_out) {
    static constexpr int kRates[8] = {32000, 44100, 48000, 0, 0, 0, 0, 0};
    static constexpr int kChannels[8] = {0, 1, 2, 3, 4, 6, 7, 8};
    const int rate = kRates[header[2] >> 5], channels = kChannels[(header[2] >> 2) & 7];
    if (!rate || (channels != 1 && channels != 2 && channels != 6) || static_cast<uint32_t>(channels) != channels_out)
        return AVERROR_INVALIDDATA;
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_ATRAC3P);
    d.context = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!d.context) return AVERROR(ENOMEM);
    d.context->sample_rate = rate;
    av_channel_layout_default(&d.context->ch_layout, channels);
    d.context->block_align = static_cast<int>(((((header[2] & 3u) << 8) | header[3]) + 1) * 8);
    const int result = avcodec_open2(d.context, codec, nullptr);
    if (result < 0) avcodec_free_context(&d.context);
    return result;
}

void sound_thread(std::shared_ptr<SoundDecoder> d) {
    Cpu cpu;
    become_guest_thread(cpu, 0x10000, 0);
    const LeaveOnReturn leave;  // (its stack given back for the next film's, however this ends)
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!packet || !frame) fatal("FFmpeg could not allocate the film sound decoder's buffers");
    std::unique_lock lock(g_mutex);
    d->worker = std::this_thread::get_id();
    std::vector<Pcm> out;
    DamageLog damage;
    for (;;) {
        d->changed.wait(lock, [&] {
            return d->closing || (!d->units.empty() && d->pcm.size() < kSoundQueueDepth) || (d->ending && d->units.empty());
        });
        if (d->closing) break;
        if (d->units.empty()) {
            // The sequence's end (cellAdecEndSeq): ATRAC3plus keeps nothing back, so only "sequence done", which is 3 here
            // (the sound decoder's messages: unit done 0, PCM out 1, error 2, sequence done 3; the picture decoder's has
            // sequence done 2 and error 3. Sent as 2, the European disc's film player took it for an error and stopped.)
            lock.unlock();
            // The next sequence may have a different ATS rate, channel layout or frame size.
            avcodec_free_context(&d->context);
            {
                const std::lock_guard end_lock(g_mutex);
                d->ending = false;
            }
            callback(cpu, d->callback, d->handle, 3, 0, d->argument);
            lock.lock();
            continue;
        }
        Unit unit = std::move(d->units.front());
        d->units.pop_front();
        const uint32_t channels_out = d->channels_out;
        lock.unlock();
        int sent = AVERROR_INVALIDDATA;
        if (unit.size() >= 8 && unit.data()[0] == 0x0f && unit.data()[1] == 0xd0) {
            sent = d->context ? 0 : open_atrac(*d, unit.data(), channels_out);
            if (sent >= 0) {
                packet->data = unit.data() + 8, packet->size = static_cast<int>(unit.size() - 8);
                sent = avcodec_send_packet(d->context, packet);
            }
        }
        int received = 0;
        while (sent >= 0 && (received = avcodec_receive_frame(d->context, frame)) == 0) {
            const int channels = frame->ch_layout.nb_channels;
            // FFmpeg's planes to the system's order (above): for six, L R C LFE Ls Rs to L C R Ls Rs LFE.
            if (frame->format != AV_SAMPLE_FMT_FLTP || frame->nb_samples <= 0 ||
                (channels != 1 && channels != 2 && channels != 6)) {
                received = AVERROR_INVALIDDATA;
                break;
            }
            int from[6] = {0, 1, 2, 3, 4, 5};
            if (channels == 6) from[1] = 2, from[2] = 1, from[3] = 4, from[4] = 5, from[5] = 3;
            const float* planes[6];
            for (int k = 0; k < channels; ++k) planes[k] = reinterpret_cast<const float*>(frame->extended_data[from[k]]);
            Pcm p = take_pcm_buffer(*d);
            p.bytes.resize(size_t{4} * static_cast<size_t>(channels) * static_cast<size_t>(frame->nb_samples));
            audio::pack_pcm(planes, channels, static_cast<size_t>(frame->nb_samples), p.bytes.data());
            out.push_back(std::move(p));
        }
        callback(cpu, d->callback, d->handle, 0, 0, d->argument);  // the access unit is done
        if (sent < 0 || (received != AVERROR(EAGAIN) && received != AVERROR_EOF)) {
            damage.say("sound that can't be decoded", unit.pts);
            out.clear();
            av_frame_unref(frame);
            if (d->context) avcodec_flush_buffers(d->context);
            // Its time in silence: without it all the sound after it came that much too early, and a film whose first frames
            // are damaged never began (the game waits for the first samples).
            if (channels_out != 1 && channels_out != 2 && channels_out != 6) {
                callback(cpu, d->callback, d->handle, 2, kAdecFatal, d->argument);
                lock.lock();
                continue;
            }
            Pcm silence = take_pcm_buffer(*d);
            silence.bytes.assign(size_t{4} * channels_out * kSoundFrameSamples, 0);
            out.push_back(std::move(silence));
        }
        for (Pcm& p : out) {
            {
                std::unique_lock pcm_lock(g_mutex);
                d->changed.wait(pcm_lock, [&] { return d->closing || d->pcm.size() < kSoundQueueDepth; });
                if (d->closing) break;
                d->pcm.push_back(std::move(p));
            }
            callback(cpu, d->callback, d->handle, 1, 0, d->argument);  // PCM out
        }
        out.clear();
        lock.lock();
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
}

std::shared_ptr<SoundDecoder> sound_of(uint32_t handle) {
    // (As decoder_of: none is the library's argument error.)
    const auto it = g_sound.find(handle);
    if (it == g_sound.end()) {
        qilin::rt::log("(film) a sound decoder %08x that isn't open: the game is told so", handle);
        return nullptr;
    }
    return it->second;
}
// cellAdecQueryAttr(CellAdecType* {codec}, CellAdecAttr* {memory size, version upper, lower})
void cellAdecQueryAttr(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[3]), attr = static_cast<uint32_t>(c.r[4]);
    if (!film_type(type, kAtracX) || !guest_field(attr, 12)) { c.r[3] = kAdecArgument; return; }
    store32(attr, 0x10000), store32(attr + 4, 0), store32(attr + 8, 0);
    c.r[3] = kOk;
}
// cellAdecOpen(type, CellAdecResource*, CellAdecCb* {function, argument}, uint32_t* handle)
void cellAdecOpen(Cpu& c) {
    const uint32_t type = static_cast<uint32_t>(c.r[3]), cb = static_cast<uint32_t>(c.r[5]), result = static_cast<uint32_t>(c.r[6]);
    if (!film_type(type, kAtracX) || !film_callback(cb) || !guest_field(result, 4)) { c.r[3] = kAdecArgument; return; }
    auto d = std::make_shared<SoundDecoder>();
    d->callback = load32(cb), d->argument = load32(cb + 4);
    d->item = take_record(kPcmRecord);
    const std::lock_guard lock(g_mutex);
    d->handle = g_next_handle++;
    g_sound[d->handle] = d;
    d->thread = GuestThread([d] { sound_thread(d); });
    store32(result, d->handle);
    c.r[3] = kOk;
}
// cellAdecStartSeq(handle, CellAdecParamAtracX*)
void cellAdecStartSeq(Cpu& c) {
    const uint32_t param = static_cast<uint32_t>(c.r[4]);
    if (!guest_field(param, 26)) { c.r[3] = kAdecArgument; return; }
    const uint32_t channels = load32(param + 8), word = load32(param + 20);
    const uint8_t downmix = guest_memory()[param + 24], ats = guest_memory()[param + 25];
    if (word != 0x84 || downmix != 0 || ats != 1) { c.r[3] = kAdecArgument; return; }
    const std::lock_guard lock(g_mutex);
    const auto d = sound_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kAdecArgument; return; }
    if (d->closing || d->ending) { c.r[3] = kAdecSequence; return; }
    d->channels_out = channels;
    c.r[3] = kOk;
}
// cellAdecEndSeq(handle): as cellVdecEndSeq.
void cellAdecEndSeq(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto d = sound_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kAdecArgument; return; }
    if (d->closing || d->ending) { c.r[3] = kAdecSequence; return; }
    d->ending = true;
    d->changed.notify_all();
    c.r[3] = kOk;
}
// cellAdecClose(handle)
void cellAdecClose(Cpu& c) {
    std::shared_ptr<SoundDecoder> d;
    {
        const std::lock_guard lock(g_mutex);
        d = sound_of(static_cast<uint32_t>(c.r[3]));
        if (!d || d->closing) { c.r[3] = kAdecArgument; return; }
        if (d->worker == std::this_thread::get_id()) { c.r[3] = kAdecSequence; return; }
        d->closing = true;
        d->changed.notify_all();
    }
    {
        const ScopedBlocking blocking;  // (its thread may want a core token for a last callback)
        d->thread.join();
    }
    if (d->context) avcodec_free_context(&d->context);
    const std::lock_guard lock(g_mutex);
    g_sound.erase(d->handle);
    c.r[3] = kOk;
}
// cellAdecDecodeAu(handle, CellAdecAuInfo* {address, size, ...}): copied now.
void cellAdecDecodeAu(Cpu& c) {
    const uint32_t info = static_cast<uint32_t>(c.r[4]);
    if (!guest_field(info, 8)) { c.r[3] = kAdecArgument; return; }
    const uint32_t address = load32(info), size = load32(info + 4);
    if (size < 16 || size > 8200 || !guest_field(address, size)) { c.r[3] = kAdecArgument; return; }
    const auto* frame = guest_memory() + address;
    const uint32_t framed = 8u + ((((frame[2] & 3u) << 8) | frame[3]) + 1u) * 8u;
    if (frame[0] != 0x0f || frame[1] != 0xd0 || size != framed) { c.r[3] = kAdecArgument; return; }
    const std::lock_guard lock(g_mutex);
    const auto d = sound_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kAdecArgument; return; }
    if (d->closing || d->ending) { c.r[3] = kAdecSequence; return; }
    if (d->units.size() >= kSoundQueueDepth) { c.r[3] = kAdecBusy; return; }
    d->units.emplace_back(frame, size);
    d->changed.notify_all();
    c.r[3] = kOk;
}
// cellAdecGetPcmItem(handle, const CellAdecPcmItem** item): the next PCM's item; its size at +12.
void cellAdecGetPcmItem(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto out = static_cast<uint32_t>(c.r[4]);
    if (!guest_field(out, 4)) { c.r[3] = kAdecArgument; return; }
    const auto d = sound_of(static_cast<uint32_t>(c.r[3]));
    if (!d) { c.r[3] = kAdecArgument; return; }
    if (d->pcm.empty()) {
        c.r[3] = kAdecEmpty;
        return;
    }
    std::memset(guest_memory() + d->item, 0, 128);
    store32(d->item + 12, static_cast<uint32_t>(d->pcm.front().bytes.size()));
    store32(out, d->item);
    c.r[3] = kOk;
}
// cellAdecGetPcm(handle, buffer): the next PCM, into the buffer (or dropped, with none).
void cellAdecGetPcm(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[4]);
    std::shared_ptr<SoundDecoder> d;
    Pcm p;
    {
        const std::lock_guard lock(g_mutex);
        d = sound_of(static_cast<uint32_t>(c.r[3]));
        if (!d) { c.r[3] = kAdecArgument; return; }
        if (d->pcm.empty()) {
            c.r[3] = kAdecEmpty;
            return;
        }
        const size_t bytes = d->pcm.front().bytes.size();
        if (out && (!guest_field(out, bytes) || heap_room(out) < bytes)) { c.r[3] = kAdecArgument; return; }
        p = std::move(d->pcm.front());
        d->pcm.pop_front();
        d->changed.notify_all();
    }
    if (out && !p.bytes.empty()) {
        const RendererGuestWrite write(out, p.bytes.size());
        std::memcpy(guest_memory() + out, p.bytes.data(), p.bytes.size());
    }
    {
        const std::lock_guard lock(g_mutex);
        if (!d->closing && !p.bytes.empty() && d->spare_pcm.size() < kSoundQueueDepth) d->spare_pcm.push_back(std::move(p));
    }
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"cellAdec", "cellAdecQueryAttr", cellAdecQueryAttr},
    {"cellAdec", "cellAdecOpen", cellAdecOpen},
    {"cellAdec", "cellAdecStartSeq", cellAdecStartSeq},
    {"cellAdec", "cellAdecClose", cellAdecClose},
    {"cellAdec", "cellAdecEndSeq", cellAdecEndSeq},
    {"cellAdec", "cellAdecDecodeAu", cellAdecDecodeAu},
    {"cellAdec", "cellAdecGetPcmItem", cellAdecGetPcmItem},
    {"cellAdec", "cellAdecGetPcm", cellAdecGetPcm},
    {"cellPamf", "cellPamfGetHeaderSize", cellPamfGetHeaderSize},
    {"cellPamf", "cellPamfGetStreamOffsetAndSize", cellPamfGetStreamOffsetAndSize},
    {"cellPamf", "cellPamfReaderInitialize", cellPamfReaderInitialize},
    {"cellPamf", "cellPamfReaderGetPresentationStartTime", cellPamfReaderGetPresentationStartTime},
    {"cellPamf", "cellPamfReaderGetPresentationEndTime", cellPamfReaderGetPresentationEndTime},
    {"cellPamf", "cellPamfReaderGetNumberOfSpecificStreams", cellPamfReaderGetNumberOfSpecificStreams},
    {"cellPamf", "cellPamfReaderSetStreamWithTypeAndIndex", cellPamfReaderSetStreamWithTypeAndIndex},
    {"cellPamf", "cellPamfReaderGetStreamTypeAndChannel", cellPamfReaderGetStreamTypeAndChannel},
    {"cellPamf", "cellPamfStreamTypeToEsFilterId", cellPamfStreamTypeToEsFilterId},
    {"cellPamf", "cellPamfReaderGetStreamInfo", cellPamfReaderGetStreamInfo},
    {"cellDmux", "cellDmuxQueryAttr", cellDmuxQueryAttr},
    {"cellDmux", "cellDmuxOpen", cellDmuxOpen},
    {"cellDmux", "cellDmuxClose", cellDmuxClose},
    {"cellDmux", "cellDmuxSetStream", cellDmuxSetStream},
    {"cellDmux", "cellDmuxQueryEsAttr", cellDmuxQueryEsAttr},
    {"cellDmux", "cellDmuxEnableEs", cellDmuxEnableEs},
    {"cellDmux", "cellDmuxDisableEs", cellDmuxDisableEs},
    {"cellDmux", "cellDmuxResetEs", cellDmuxResetEs},
    {"cellDmux", "cellDmuxGetAu", cellDmuxGetAu},
    {"cellDmux", "cellDmuxReleaseAu", cellDmuxReleaseAu},
    {"libvdec", "cellVdecQueryAttr", cellVdecQueryAttr},
    {"libvdec", "cellVdecOpen", cellVdecOpen},
    {"libvdec", "cellVdecStartSeq", cellVdecStartSeq},
    {"libvdec", "cellVdecClose", cellVdecClose},
    {"libvdec", "cellVdecEndSeq", cellVdecEndSeq},
    {"libvdec", "cellVdecDecodeAu", cellVdecDecodeAu},
    {"libvdec", "cellVdecGetPicItem", cellVdecGetPicItem},
    {"libvdec", "cellVdecGetPicture", cellVdecGetPicture},
};

}  // namespace

std::span<const NativeImport> film_imports() { return kImports; }

}  // namespace rr7
