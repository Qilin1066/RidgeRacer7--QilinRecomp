// cellAtrac: the system's streaming ATRAC3plus decoder, which the game uses for its music (BGM.nub), with FFmpeg's decoder
// (cmake/ffmpeg.cmake).
//
// What the game uses of it, read off its music thread (0x3988c0 on) and its reader (0x3984c4):
//   - cellAtracSetDataAndGetMemSize(handle, buffer, buffer size, bytes read, &work memory size) (the game's stream keeps the
//     buffer's size at +12 and adds what its reader copies to +60 before the decoder exists), retried after its reader has
//     read more while it fails, then CreateDecoder; the
//     channels, the most samples a decode gives (it makes three output buffers of channels * that * 4 bytes), the second
//     buffer if one is needed, and the loop's information (with a loop, it sets the loop count to -1: for ever);
//   - Decode(handle, out, &samples, &finished, &frames left) in turn into the three buffers: 0x80610332 is "no data in the
//     buffer yet" (it waits for its reader), 0x80610331 "everything decoded";
//   - GetStreamDataInfo(handle, &where to write, &how much may be, &the file position to read from): the reader copies what
//     it has read there if it fits, and calls AddStreamData with the count.
// The data is a RIFF/WAVE file: "fmt " (extensible, ATRAC3plus; channels, rate, the frame's size), "fact" (the samples,
// then two numbers), "smpl" (a loop's first and last samples), then "data", raw frames.
//
// The game's buffer is a ring of the file as it is read, from the file's start (what was read before the decoder was set
// up). After a loop's end the reader is sent back to two frames before the loop's start (decoded and thrown away, so the
// decoder's overlap and its filters' history are right), as many times as the loop count says.
// *Stated readings:* the decoder's delay is fact's last number, and the loop's samples count from after it; the output is
// interleaved big-endian floats in the system's channel order (L, C, R, Ls, Rs, LFE, as cellAdec's: film.cpp); no second
// buffer is ever needed, since the ring takes the loop's start again.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdarg>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "kernel.hpp"
#include "pcm_pack.hpp"
#include "qilin/rt/report.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
}

namespace rr7 {

namespace {

constexpr uint64_t kAllDecoded = 0x80610331u, kNoData = 0x80610332u;
constexpr uint64_t kApiFailed = 0x80610301u, kNoDecoder = 0x80610321u,
                   kUnsetData = 0x80610322u, kDecoderExists = 0x80610323u,
                   kUnalignedOutput = 0x80610333u, kAllInMemory = 0x80610341u,
                   kAddTooMuch = 0x80610342u, kNoSecondBuffer = 0x80610351u,
                   kUnsetLoop = 0x80610361u;
constexpr uint64_t kReadOverBuffer = 0x80610311u, kUnknownFormat = 0x80610312u,
                   kReadTooSmall = 0x80610313u, kInvalidRate = 0x80610314u, kInvalidData = 0x80610315u;
constexpr uint32_t kSamplesPerFrame = 2048;
// Frames decoded and thrown away before a loop's start: one for the transform's overlap, one more for the filter bank's
// history, which comes from the frame before.
constexpr uint64_t kPrimingFrames = 2;
// So many damaged frames in a row (two seconds) are a file that can't be played, not a damaged place in one.
constexpr unsigned kMostDamagedInARow = 48;

uint32_t le32(const uint8_t* p) { return p[0] | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24); }
uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

// FFmpeg's objects, freed with their owner.
struct FreeContext {
    void operator()(AVCodecContext* context) const { avcodec_free_context(&context); }
};
struct FreePacket {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
struct FreeFrame {
    void operator()(AVFrame* frame) const { av_frame_free(&frame); }
};

struct Atrac {
    uint32_t buffer = 0, buffer_size = 0;
    bool on_memory = false;  // the whole file is in the buffer, not streamed
    uint32_t data_offset = 0, data_size = 0, frame_bytes = 0, channels = 0, rate = 0;
    uint64_t file_size = 0;
    uint32_t total = 0, delay = 0;                    // samples
    bool has_loop = false;
    uint32_t loop_first = 0, loop_last = 0;           // samples, from after the delay
    int32_t loop_num = 0;                             // -1 for ever
    // The stream: positions in it (the bytes read, in the order read) and in the file.
    uint64_t delivered = 0, consumed = 0;             // stream positions: what the reader has added, what is decoded
    uint64_t read_at = 0, decode_at = 0;              // file positions: the reader's next, the decoder's next frame
    int32_t read_loops = 0, decode_loops = 0;         // loops still to make, by each side
    bool decode_first_pass = true;
    int last_error = 0;
    unsigned failures = 0;  // frames that failed to decode (the first few are logged)
    unsigned failures_in_a_row = 0;
    // The decoder, and what each frame goes through on its way in and out: the frame's bytes are followed by the zeroes
    // FFmpeg may read past a packet's end (AV_INPUT_BUFFER_PADDING_SIZE).
    std::unique_ptr<AVCodecContext, FreeContext> context;
    std::unique_ptr<AVPacket, FreePacket> packet;
    std::unique_ptr<AVFrame, FreeFrame> decoded;
    std::vector<uint8_t> frame;
};
std::mutex g_mutex;
std::map<uint32_t, Atrac> g_atracs;  // by the game's CellAtracHandle

Atrac* atrac_of(Cpu& c, uint64_t missing = kUnsetData) {
    const auto it = g_atracs.find(static_cast<uint32_t>(c.r[3]));
    if (it != g_atracs.end()) return &it->second;
    c.r[3] = missing;
    return nullptr;
}

bool atrac_span(uint32_t address, uint64_t size) {
    return address != 0 && size <= (uint64_t{1} << 32) - address;
}

bool atrac_outputs(Cpu& c, std::initializer_list<uint32_t> outputs) {
    for (uint32_t address : outputs) {
        if (atrac_span(address, sizeof(uint32_t))) continue;
        c.r[3] = kInvalidData;
        return false;
    }
    return true;
}

// The first frame of the loop's start, and the end of the frame holding its last sample, in the file.
uint64_t loop_restart(const Atrac& a) {
    const uint64_t frame = (uint64_t{a.delay} + a.loop_first) / kSamplesPerFrame;
    return a.data_offset + (frame > kPrimingFrames ? frame - kPrimingFrames : 0) * a.frame_bytes;  // (to prime the decoder)
}
uint64_t pass_end(const Atrac& a, int32_t loops_left) {
    if (a.has_loop && loops_left != 0)
        return a.data_offset + ((uint64_t{a.delay} + a.loop_last) / kSamplesPerFrame + 1) * a.frame_bytes;
    return a.file_size;
}

uint32_t writable_stream_bytes(const Atrac& a) {
    const auto end = pass_end(a, a.read_loops);
    if (a.on_memory || a.read_at >= end || a.delivered - a.consumed >= a.buffer_size) return 0;
    const uint64_t contiguous = a.buffer_size - a.delivered % a.buffer_size;
    const uint64_t room = a.buffer_size - (a.delivered - a.consumed);
    return static_cast<uint32_t>(std::min({contiguous, room, end - a.read_at}));
}

void advance_read_loop(Atrac& a) {
    if (!a.has_loop || a.read_loops == 0 || a.read_at != pass_end(a, a.read_loops)) return;
    a.read_at = loop_restart(a);
    if (a.read_loops > 0) --a.read_loops;
}

void advance_decoded_frame(Atrac& a, uint64_t end) {
    if (!a.on_memory) a.consumed += a.frame_bytes;
    a.decode_at += a.frame_bytes;
    if (a.decode_at != end || !a.has_loop || a.decode_loops == 0) return;
    a.decode_at = loop_restart(a);
    a.decode_first_pass = false;
    if (a.decode_loops > 0) --a.decode_loops;
}

// A frame the decoder couldn't take, logged with where it was in the file and the stream (the first five of a track):
// it is played as silence, or after many the game is told, and it was said nowhere, so music that stopped or clicked left no
// trace.
void log_failure(Atrac& a, uint32_t handle, const char* why, int error) {
    if (++a.failures > 5) return;
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(error, text, sizeof text);
    qilin::rt::log("music: track %08x's frame at %llu of %llu in its file (%s: %s); the stream read %llu, decoded %llu, in a ring of %u bytes; "
                   "the reader at %llu; loops left %d%s",
                   handle, static_cast<unsigned long long>(a.decode_at), static_cast<unsigned long long>(a.file_size), why, text,
                   static_cast<unsigned long long>(a.delivered), static_cast<unsigned long long>(a.consumed), a.buffer_size,
                   static_cast<unsigned long long>(a.read_at), a.decode_loops, a.failures == 5 ? " (its next failures not logged)" : "");
}

// cellAtracSetDataAndGetMemSize(handle, buffer, buffer size, bytes read, uint32_t* work memory)
void cellAtracSetDataAndGetMemSize(Cpu& c) {
    const uint32_t handle = static_cast<uint32_t>(c.r[3]), buffer = static_cast<uint32_t>(c.r[4]), size = static_cast<uint32_t>(c.r[5]),
                   read = static_cast<uint32_t>(c.r[6]), work = static_cast<uint32_t>(c.r[7]);
    if (read > size) {
        c.r[3] = kReadOverBuffer;
        return;
    }
    if (!handle || !atrac_span(buffer, size) || !atrac_span(work, sizeof(uint32_t))) {
        c.r[3] = kInvalidData;
        return;
    }
    if (read < 12) {
        c.r[3] = kReadTooSmall;
        return;
    }
    const uint8_t* p = guest_memory() + buffer;
    if (std::memcmp(p, "RIFF", 4) != 0 || std::memcmp(p + 8, "WAVE", 4) != 0) {
        c.r[3] = kUnknownFormat;
        return;
    }
    const uint64_t riff_end = uint64_t{le32(p + 4)} + 8;
    if (riff_end < 12 || riff_end > UINT32_MAX) {
        c.r[3] = kInvalidData;
        return;
    }

    Atrac a;
    a.buffer = buffer, a.buffer_size = size;
    bool format = false, fact = false, sampler = false;
    for (uint64_t at = 12; at + 8 <= std::min<uint64_t>(read, riff_end);) {
        const auto* chunk = p + at;
        const auto* payload = chunk + 8;
        const uint32_t length = le32(chunk + 4);
        const uint64_t end = at + 8 + length;
        if (end > riff_end) {
            c.r[3] = kInvalidData;
            return;
        }
        if (std::memcmp(chunk, "data", 4) == 0) {
            a.data_offset = static_cast<uint32_t>(at + 8);
            a.data_size = length;
            break;
        }
        const uint64_t next = end + (length & 1u);
        if (next > riff_end) {
            c.r[3] = kInvalidData;
            return;
        }
        if (next > read) break;
        if (std::memcmp(chunk, "fmt ", 4) == 0) {
            if (format || length < 16) {
                c.r[3] = kInvalidData;
                return;
            }
            constexpr uint8_t atrac3_guid[] = {
                0xbf, 0xaa, 0x23, 0xe9, 0x58, 0xcb, 0x71, 0x44, 0xa1, 0x19, 0xff, 0xfa, 0x01, 0xe4, 0xce, 0x62,
            };
            if (le16(payload) != 0xfffe || length < 40 || le16(payload + 16) < 22 ||
                le16(payload + 16) > length - 18 || std::memcmp(payload + 24, atrac3_guid, sizeof atrac3_guid) != 0) {
                c.r[3] = kUnknownFormat;
                return;
            }
            a.channels = le16(payload + 2);
            a.rate = le32(payload + 4);
            a.frame_bytes = le16(payload + 12);
            format = true;
        } else if (std::memcmp(chunk, "fact", 4) == 0) {
            if (fact || length < 4 || (length % 4) != 0) {
                c.r[3] = kInvalidData;
                return;
            }
            a.total = le32(payload);
            a.delay = length >= 8 ? le32(payload + length - 4) : 0;
            fact = true;
        } else if (std::memcmp(chunk, "smpl", 4) == 0) {
            if (sampler || length < 36) {
                c.r[3] = kInvalidData;
                return;
            }
            const uint32_t loops = le32(payload + 28);
            if (loops > 1 || (loops && length < 60)) {
                c.r[3] = kInvalidData;
                return;
            }
            if (loops != 0) {
                a.has_loop = true;
                a.loop_first = le32(payload + 44);
                a.loop_last = le32(payload + 48);
            }
            sampler = true;
        }
        at = next;
    }
    if (!a.data_offset) {
        c.r[3] = read < riff_end ? kReadTooSmall : kInvalidData;
        return;
    }
    if (!a.rate || a.rate > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        c.r[3] = format ? kInvalidRate : kInvalidData;
        return;
    }
    if (!fact || !a.total || (a.channels != 1 && a.channels != 2 && a.channels != 6) ||
        !a.frame_bytes || !a.data_size || a.data_size % a.frame_bytes ||
        uint64_t{a.total} + a.delay > uint64_t{a.data_size / a.frame_bytes} * kSamplesPerFrame) {
        c.r[3] = kInvalidData;
        return;
    }
    if (a.has_loop) {
        // Two tracks in each release include end padding in this marker.
        a.loop_last = std::min(a.loop_last, a.total - 1);
        if (a.loop_first > a.loop_last) {
            c.r[3] = kInvalidData;
            return;
        }
    }
    a.file_size = uint64_t{a.data_offset} + a.data_size;
    a.on_memory = read >= a.file_size;
    if (!a.on_memory && size < a.frame_bytes) {
        c.r[3] = kInvalidData;
        return;
    }
    a.delivered = a.read_at = std::min<uint64_t>(read, a.file_size);
    a.consumed = a.decode_at = a.data_offset;
    const std::lock_guard lock(g_mutex);
    const auto existing = g_atracs.find(handle);
    if (existing != g_atracs.end() && existing->second.context) {
        c.r[3] = kDecoderExists;
        return;
    }
    try {
        g_atracs.insert_or_assign(handle, std::move(a));
    } catch (const std::bad_alloc&) {
        c.r[3] = kApiFailed;
        return;
    }
    store32(work, 0x10000);
    c.r[3] = kOk;
}

// cellAtracCreateDecoder(handle, work memory, PPU priority, SPU priority)
void cellAtracCreateDecoder(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    auto* const registered = atrac_of(c);
    if (!registered) return;
    auto& a = *registered;
    if (a.context) {
        c.r[3] = kDecoderExists;
        return;
    }
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_ATRAC3P);
    std::unique_ptr<AVCodecContext, FreeContext> context(codec ? avcodec_alloc_context3(codec) : nullptr);
    std::unique_ptr<AVPacket, FreePacket> packet(av_packet_alloc());
    std::unique_ptr<AVFrame, FreeFrame> decoded(av_frame_alloc());
    if (!context || !packet || !decoded) {
        c.r[3] = kApiFailed;
        return;
    }
    context->sample_rate = static_cast<int>(a.rate);
    av_channel_layout_default(&context->ch_layout, static_cast<int>(a.channels));
    context->block_align = static_cast<int>(a.frame_bytes);
    a.last_error = avcodec_open2(context.get(), codec, nullptr);
    if (a.last_error < 0) {
        c.r[3] = kApiFailed;
        return;
    }
    try {
        a.frame.assign(size_t{a.frame_bytes} + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    } catch (const std::bad_alloc&) {
        c.r[3] = kApiFailed;
        return;
    }
    a.context = std::move(context);
    a.packet = std::move(packet);
    a.decoded = std::move(decoded);
    c.r[3] = kOk;
}
// cellAtracDeleteDecoder(handle)
void cellAtracDeleteDecoder(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto* a = atrac_of(c, kNoDecoder);
    if (!a) return;
    if (!a->context) {
        c.r[3] = kNoDecoder;
        return;
    }
    g_atracs.erase(static_cast<uint32_t>(c.r[3]));  // (its decoder with it)
    c.r[3] = kOk;
}

void cellAtracGetChannel(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto* a = atrac_of(c);
    const auto out = static_cast<uint32_t>(c.r[4]);
    if (!a || !atrac_outputs(c, {out})) return;
    store32(out, a->channels);
    c.r[3] = kOk;
}
void cellAtracGetMaxSample(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto out = static_cast<uint32_t>(c.r[4]);
    if (!atrac_of(c) || !atrac_outputs(c, {out})) return;
    store32(out, kSamplesPerFrame);
    c.r[3] = kOk;
}
// cellAtracIsSecondBufferNeeded(handle): never (above).
void cellAtracIsSecondBufferNeeded(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (atrac_of(c)) c.r[3] = 0;
}
void cellAtracNoSecondBuffer(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (atrac_of(c)) c.r[3] = kNoSecondBuffer;
}
// cellAtracGetLoopInfo(handle, int* loop count, uint32_t* status): the count set, and 1 if the file has a loop (the game
// then sets the count).
void cellAtracGetLoopInfo(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto* a = atrac_of(c);
    const auto loop = static_cast<uint32_t>(c.r[4]), active = static_cast<uint32_t>(c.r[5]);
    if (!a || !atrac_outputs(c, {loop, active})) return;
    store32(loop, static_cast<uint32_t>(a->loop_num));
    store32(active, a->has_loop ? 1 : 0);
    c.r[3] = kOk;
}
// cellAtracSetLoopNum(handle, count): -1 for ever.
void cellAtracSetLoopNum(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    auto* const registered = atrac_of(c);
    if (!registered) return;
    auto& a = *registered;
    const auto count = static_cast<int32_t>(c.r[4]);
    if (count < -1 || (count != 0 && !a.has_loop)) {
        c.r[3] = kUnsetLoop;
        return;
    }
    const auto next_end = pass_end(a, count);
    if (count != 0 && a.decode_at >= next_end) {
        c.r[3] = kUnsetLoop;
        return;
    }
    if (!a.on_memory) {
        // The buffered bytes after the old loop boundary may be from the restart position.
        // Keep only the common, contiguous part of the old and new playback passes.
        const auto shared_end = std::min(pass_end(a, a.decode_loops), next_end);
        const auto retained = std::min(a.delivered - a.consumed, shared_end - a.decode_at);
        a.delivered = a.consumed + retained;
        a.read_at = a.decode_at + retained;
    }
    a.loop_num = count;
    a.read_loops = a.decode_loops = a.loop_num;
    if (!a.on_memory) advance_read_loop(a);
    c.r[3] = kOk;
}
void cellAtracGetInternalErrorInfo(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto* a = atrac_of(c);
    const auto out = static_cast<uint32_t>(c.r[4]);
    if (!a || !atrac_outputs(c, {out})) return;
    store32(out, static_cast<uint32_t>(a->last_error));
    c.r[3] = kOk;
}

// cellAtracGetStreamDataInfo(handle, uint8_t** where, uint32_t* how much, uint32_t* the file position to read)
void cellAtracGetStreamDataInfo(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const auto* a = atrac_of(c);
    const auto address = static_cast<uint32_t>(c.r[4]), capacity = static_cast<uint32_t>(c.r[5]),
               position = static_cast<uint32_t>(c.r[6]);
    if (!a || !atrac_outputs(c, {address, capacity, position})) return;
    store32(address, a->buffer + static_cast<uint32_t>(a->on_memory ? 0 : a->delivered % a->buffer_size));
    store32(capacity, writable_stream_bytes(*a));
    store32(position, static_cast<uint32_t>(a->read_at));
    c.r[3] = kOk;
}
// cellAtracAddStreamData(handle, bytes): the reader has written them where it was told.
void cellAtracAddStreamData(Cpu& c) {
    const uint32_t bytes = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    auto* const registered = atrac_of(c);
    if (!registered) return;
    auto& a = *registered;
    if (a.on_memory) {
        c.r[3] = kAllInMemory;
        return;
    }
    if (bytes > writable_stream_bytes(a)) {
        c.r[3] = kAddTooMuch;
        return;
    }
    a.delivered += bytes, a.read_at += bytes;
    if (bytes != 0) advance_read_loop(a);
    c.r[3] = kOk;
}

// One frame, at the decoder's place: its samples that are kept, to `out`. False (and last_error) if it is damaged: they are
// then silence. There is a frame's data.
bool decode_frame(Atrac& a, uint32_t handle, uint32_t out, uint64_t end, uint32_t& written) {
    // The frame, from the buffer: at its file position when all is in memory, else at its place in the ring.
    uint8_t* const frame = a.frame.data();
    if (a.on_memory) {
        std::memcpy(frame, guest_memory() + a.buffer + a.decode_at, a.frame_bytes);
    } else {
        // Stream positions are file positions, and the frames start after the header, which isn't a whole number of frames:
        // so a frame can run over the ring's end and go on at its start.
        const uint32_t at = static_cast<uint32_t>(a.consumed % a.buffer_size);
        const uint32_t first_part = std::min(a.frame_bytes, a.buffer_size - at);
        std::memcpy(frame, guest_memory() + a.buffer + at, first_part);
        std::memcpy(frame + first_part, guest_memory() + a.buffer, a.frame_bytes - first_part);
    }
    // The samples this frame holds, in the decoded stream (with the delay), and those this pass keeps.
    const uint64_t first = (a.decode_at - a.data_offset) / a.frame_bytes * kSamplesPerFrame;
    const uint64_t keep_from = uint64_t{a.delay} + (a.decode_first_pass ? 0 : a.loop_first);
    const uint64_t keep_to = a.delay + ((a.has_loop && a.decode_loops != 0) ? uint64_t{a.loop_last} + 1 : a.total);
    const auto kept = [&](uint64_t samples) {  // (a run within the frame)
        const uint64_t begin = std::min(samples, keep_from > first ? keep_from - first : 0);
        return std::pair(begin, std::max(begin, std::min(samples, keep_to > first ? keep_to - first : 0)));
    };
    AVPacket* const packet = a.packet.get();
    AVFrame* const decoded = a.decoded.get();
    packet->data = frame, packet->size = static_cast<int>(a.frame_bytes);
    written = 0;
    const char* why = nullptr;
    a.last_error = avcodec_send_packet(a.context.get(), packet);
    if (a.last_error < 0) {
        why = "not taken";
    } else {
        int received = 0;
        while ((received = avcodec_receive_frame(a.context.get(), decoded)) == 0) {
            const int channels = decoded->ch_layout.nb_channels;
            if (decoded->format != AV_SAMPLE_FMT_FLTP || channels != static_cast<int>(a.channels) ||
                decoded->nb_samples < 0 || static_cast<uint32_t>(decoded->nb_samples) > kSamplesPerFrame - written) {
                why = "decoded in another layout";
                break;
            }
            int from[8];
            for (int k = 0; k < channels; ++k) from[k] = k;
            // (FFmpeg's 5.1 planes are L, R, C, LFE, Ls, Rs: film.cpp)
            if (channels == 6) from[1] = 2, from[2] = 1, from[3] = 4, from[4] = 5, from[5] = 3;
            const auto [begin, stop] = kept(static_cast<uint64_t>(decoded->nb_samples));
            const float* planes[8];
            for (int k = 0; k < channels; ++k) planes[k] = reinterpret_cast<const float*>(decoded->extended_data[from[k]]) + begin;
            audio::pack_pcm(planes, channels, static_cast<size_t>(stop - begin), guest_memory() + out + size_t{written} * static_cast<size_t>(channels) * 4);
            written += static_cast<uint32_t>(stop - begin);
        }
        if (!why && received != AVERROR(EAGAIN) && received != AVERROR_EOF) why = "not decoded";
        if (why) a.last_error = received < 0 ? received : AVERROR_INVALIDDATA;
    }
    if (why) {
        log_failure(a, handle, why, a.last_error);
        const auto [begin, stop] = kept(kSamplesPerFrame);
        written = static_cast<uint32_t>(stop - begin);
        std::memset(guest_memory() + out, 0, size_t{written} * a.channels * sizeof(float));
    }
    advance_decoded_frame(a, end);
    return why == nullptr;
}

// cellAtracDecode(handle, float* out, uint32_t* samples, uint32_t* finished, int32_t* frames left): one frame, and before
// it those with no samples to keep (the decoder's delay, and the frames before a loop's start, which the game gave one of
// its three buffers each).
//
// A frame that can't be decoded is silence of its length. (The game takes every answer but "no data yet" and "done" for the
// track's end: one damaged frame on the disc, and the rest of the race had no music.)
void cellAtracDecode(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[4]), samples_at = static_cast<uint32_t>(c.r[5]), finished_at = static_cast<uint32_t>(c.r[6]),
                   left_at = static_cast<uint32_t>(c.r[7]), handle = static_cast<uint32_t>(c.r[3]);
    const std::lock_guard lock(g_mutex);
    auto* const registered = atrac_of(c, kNoDecoder);
    if (!registered) return;
    auto& a = *registered;
    if (!a.context) {
        c.r[3] = kNoDecoder;
        return;
    }
    if (out % 16u != 0) {
        c.r[3] = kUnalignedOutput;
        return;
    }
    if (!atrac_span(out, uint64_t{kSamplesPerFrame} * a.channels * sizeof(uint32_t))) {
        c.r[3] = kInvalidData;
        return;
    }
    if (!atrac_outputs(c, {samples_at, finished_at, left_at})) return;
    store32(samples_at, 0);
    store32(finished_at, 0);
    uint32_t written = 0;
    c.r[3] = kOk;
    while (written == 0) {
        const uint64_t end = pass_end(a, a.decode_loops);
        if (a.decode_at >= end) {
            store32(finished_at, 1);
            c.r[3] = kAllDecoded;
            break;
        }
        if (!a.on_memory && a.delivered - a.consumed < a.frame_bytes) {
            c.r[3] = kNoData;
            break;
        }
        if (decode_frame(a, handle, out, end, written)) {
            a.failures_in_a_row = 0;
        } else if (++a.failures_in_a_row >= kMostDamagedInARow) {
            written = 0;
            c.r[3] = kApiFailed;
            break;
        }
    }
    store32(left_at, a.on_memory ? 0xffffffffu : static_cast<uint32_t>((a.delivered - a.consumed) / a.frame_bytes));
    store32(samples_at, written);
}

constexpr NativeImport kImports[] = {
    {"cellAtrac", "cellAtracSetDataAndGetMemSize", cellAtracSetDataAndGetMemSize},
    {"cellAtrac", "cellAtracCreateDecoder", cellAtracCreateDecoder},
    {"cellAtrac", "cellAtracDeleteDecoder", cellAtracDeleteDecoder},
    {"cellAtrac", "cellAtracGetChannel", cellAtracGetChannel},
    {"cellAtrac", "cellAtracGetMaxSample", cellAtracGetMaxSample},
    {"cellAtrac", "cellAtracIsSecondBufferNeeded", cellAtracIsSecondBufferNeeded},
    {"cellAtrac", "cellAtracGetSecondBufferInfo", cellAtracNoSecondBuffer},
    {"cellAtrac", "cellAtracSetSecondBuffer", cellAtracNoSecondBuffer},
    {"cellAtrac", "cellAtracGetLoopInfo", cellAtracGetLoopInfo},
    {"cellAtrac", "cellAtracSetLoopNum", cellAtracSetLoopNum},
    {"cellAtrac", "cellAtracGetInternalErrorInfo", cellAtracGetInternalErrorInfo},
    {"cellAtrac", "cellAtracGetStreamDataInfo", cellAtracGetStreamDataInfo},
    {"cellAtrac", "cellAtracAddStreamData", cellAtracAddStreamData},
    {"cellAtrac", "cellAtracDecode", cellAtracDecode},
};

}  // namespace

std::span<const NativeImport> atrac_imports() { return kImports; }

namespace {
// FFmpeg's messages, warnings and errors only, as lines of the game's log; the first 200 (a damaged film could give one a
// frame).
void ffmpeg_message(void* object, int level, const char* format, va_list arguments) {
    if (level > AV_LOG_WARNING) return;
    static std::atomic<unsigned> logged{0};
    const unsigned n = logged.fetch_add(1, std::memory_order_relaxed);
    if (n > 200) return;
    if (n == 200) {
        qilin::rt::log("(ffmpeg) 200 messages: the rest are not logged");
        return;
    }
    char line[512];
    int prefix = 1;
    av_log_format_line2(object, level, format, arguments, line, sizeof line, &prefix);
    size_t length = std::strlen(line);
    while (length && (line[length - 1] == '\n' || line[length - 1] == '\r')) line[--length] = 0;
    if (length) qilin::rt::log("(ffmpeg) %s", line);
}
}  // namespace

void log_ffmpeg_messages() { av_log_set_callback(ffmpeg_message); }

}  // namespace rr7
