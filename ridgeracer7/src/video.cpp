// cellSysutil's video output (cellVideoOut...): the television, as a game
// asks about it and sets it.
//
// The television here is the runtime's to define: one display on the
// primary output, digital, 16:9, 59.94 Hz, taking 1080p, 720p and 480p. Which
// of those it reports as current is `kCurrent`: 1080p, the game's best
// (public descriptions), until the settings menu holds it. What the game
// then configures is kept for the RSX's flips (video_mode()).
#include "video.hpp"

#include <cstring>
#include <iterator>
#include <mutex>

#include "kernel.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

using qilin::rt::fatal;

// The resolutions' numbers (the SDK's CELL_VIDEO_OUT_RESOLUTION_...). The last four are 1080-line
// pictures of fewer columns, which the console stretches to the screen's width.
struct Resolution {
    uint32_t id, width, height;
    bool available;
};
constexpr Resolution kResolutions[] = {
    {1, 1920, 1080, true}, {2, 1280, 720, true},   {4, 720, 480, true},    {5, 720, 576, false},
    {10, 1600, 1080, true}, {11, 1440, 1080, true}, {12, 1280, 1080, true}, {13, 960, 1080, true},
};
constexpr uint32_t kCurrent = 1;
constexpr uint32_t kPrimary = 0, kSecondary = 1;
constexpr uint32_t kAspectAuto = 0, kAspect16x9 = 2;
constexpr uint32_t kBadConfiguration = 0x8002B221, kBadParameter = 0x8002B222, kBadValue = 0x8002B223;
constexpr uint32_t kMissingDevice = 0x8002B224, kUnsupportedOutput = 0x8002B225;
constexpr uint8_t kTo1080 = 5;
constexpr uint32_t kAudioOutBadParameter = 0x8002B242;  // (cellAudioOut's own, as its others follow cellVideoOut's at 0x8002B240)
// A structure of `bytes` at `address` the game gives, inside guest memory (not null, not running off the 4 GiB's end,
// where it was written or read past it).
bool guest_span(uint32_t address, uint32_t bytes) { return address && uint64_t{address} + bytes <= (uint64_t{1} << 32); }

std::mutex g_mutex;
VideoMode g_mode;

const Resolution* find(uint32_t id) {
    for (const Resolution& r : kResolutions)
        if (r.id == id) return &r;
    return nullptr;
}

// cellVideoOutGetNumberOfDevice(output): how many displays are on it.
void cellVideoOutGetNumberOfDevice(Cpu& c) {
    const uint32_t output = static_cast<uint32_t>(c.r[3]);
    if (output == kPrimary) c.r[3] = 1;
    else if (output == kSecondary) c.r[3] = 0;
    else c.r[3] = kUnsupportedOutput;
}

// cellVideoOutGetState(output, device, CellVideoOutState* state)
// The state: enabled (0), colour space RGB (1), six bytes kept back, then the display mode: resolution,
// scan mode (1: progressive), conversion (0: none), aspect, two bytes kept back, refresh rates (1: 59.94 Hz).
void cellVideoOutGetState(Cpu& c) {
    const uint32_t output = static_cast<uint32_t>(c.r[3]), device = static_cast<uint32_t>(c.r[4]), state = static_cast<uint32_t>(c.r[5]);
    if (!guest_span(state, 16)) { c.r[3] = kBadParameter; return; }
    if (output != kPrimary || device != 0) { c.r[3] = kMissingDevice; return; }
    uint8_t* const p = guest_memory() + state;
    std::memset(p, 0, 16);
    p[0] = 0;
    p[1] = 1;
    p[9] = 1;
    {
        const std::lock_guard lock(g_mutex);
        p[8] = static_cast<uint8_t>(g_mode.configured ? g_mode.resolution : kCurrent);
        p[10] = g_mode.configured && g_mode.height == 1080 && g_mode.width < 1920 ? kTo1080 : 0;
        p[11] = static_cast<uint8_t>(g_mode.configured && g_mode.aspect != kAspectAuto ? g_mode.aspect : kAspect16x9);
    }
    p[14] = 0;
    p[15] = 1;
    c.r[3] = kOk;
}

// cellVideoOutGetResolution(resolution, CellVideoOutResolution* {width, height})
void cellVideoOutGetResolution(Cpu& c) {
    const Resolution* r = find(static_cast<uint32_t>(c.r[3]));
    const uint32_t out = static_cast<uint32_t>(c.r[4]);
    if (!r || !guest_span(out, 4)) { c.r[3] = kBadParameter; return; }
    guest_memory()[out] = static_cast<uint8_t>(r->width >> 8);
    guest_memory()[out + 1] = static_cast<uint8_t>(r->width);
    guest_memory()[out + 2] = static_cast<uint8_t>(r->height >> 8);
    guest_memory()[out + 3] = static_cast<uint8_t>(r->height);
    c.r[3] = kOk;
}

// cellVideoOutGetResolutionAvailability(output, resolution, aspect, option): 1 if the display takes it.
void cellVideoOutGetResolutionAvailability(Cpu& c) {
    const uint32_t output = static_cast<uint32_t>(c.r[3]);
    const Resolution* r = find(static_cast<uint32_t>(c.r[4]));
    const uint32_t aspect = static_cast<uint32_t>(c.r[5]);
    if (output != kPrimary && output != kSecondary) { c.r[3] = kUnsupportedOutput; return; }
    c.r[3] = output == kPrimary && r && r->available && (aspect == kAspectAuto || aspect == kAspect16x9) ? 1 : 0;
}

// cellVideoOutConfigure(output, CellVideoOutConfiguration* {resolution, format, aspect, nine bytes kept back, pitch}, option*, wait)
void cellVideoOutConfigure(Cpu& c) {
    const uint32_t output = static_cast<uint32_t>(c.r[3]), config = static_cast<uint32_t>(c.r[4]);
    if (!guest_span(config, 16)) { c.r[3] = kBadParameter; return; }
    if (output != kPrimary) { c.r[3] = kUnsupportedOutput; return; }
    const uint8_t* const p = guest_memory() + config;
    const Resolution* r = find(p[0]);
    if (!r || !r->available || p[1] > 2 || p[2] > kAspect16x9) { c.r[3] = kBadConfiguration; return; }
    const uint32_t pitch = load32(config + 12);
    if (!pitch) { c.r[3] = kBadValue; return; }
    const std::lock_guard lock(g_mutex);
    g_mode = {true, r->id, r->width, r->height, p[1], p[2], pitch};
    qilin::rt::log("the game sets the video output: %ux%u, format %u, aspect %u, pitch %u", r->width, r->height, p[1], p[2], g_mode.pitch);
    c.r[3] = kOk;
}

// cellVideoOutGetDeviceInfo(output, device, CellVideoOutDeviceInfo* info)
// The display itself: its port (1: HDMI), colour space (1: RGB), latency, how many modes it takes, its
// state (0: enabled), its RGB range (1: full), five bytes kept back, its colours' coordinates (20 bytes),
// then up to 32 modes of 8 bytes, each as in cellVideoOutGetState. (The modes begin at byte 32: read off
// the game's own loop over them, which also reads the count at byte 4.)
// *The colours' coordinates are left zero: their encoding isn't known here, and the game reads none of them.*
void cellVideoOutGetDeviceInfo(Cpu& c) {
    const uint32_t output = static_cast<uint32_t>(c.r[3]), device = static_cast<uint32_t>(c.r[4]), info = static_cast<uint32_t>(c.r[5]);
    if (!guest_span(info, 32 + 32 * 8)) { c.r[3] = kBadParameter; return; }
    if (output != kPrimary || device != 0) { c.r[3] = kMissingDevice; return; }
    struct Mode {
        uint8_t resolution, scan, conversion = 0;
    };
    static constexpr Mode kModes[] = {{1, 1}, {1, 0}, {2, 1}, {4, 1}, {4, 0},
                                     {10, 1, kTo1080}, {11, 1, kTo1080}, {12, 1, kTo1080}, {13, 1, kTo1080}};
    uint8_t* const p = guest_memory() + info;
    std::memset(p, 0, 32 + 32 * 8);
    p[0] = 1;
    p[1] = 1;
    p[4] = static_cast<uint8_t>(std::size(kModes));
    p[5] = 0;
    p[6] = 1;
    uint8_t* mode = p + 32;
    for (const Mode& m : kModes) {
        mode[0] = m.resolution;
        mode[1] = m.scan;
        mode[2] = m.conversion;
        mode[3] = kAspect16x9;
        mode[7] = 1;  // 59.94 Hz
        mode += 8;
    }
    c.r[3] = kOk;
}

// ---- the sound output (cellAudioOut...) ----
// Like the television, the amplifier is the runtime's to define: **two channels of linear PCM at 48 kHz**
// on the primary output, and nothing else (no Dolby Digital, no DTS, no 5.1), until the host's sound
// output offers more and the settings menu holds the choice.

// cellAudioOutGetSoundAvailability(output, coding type, sampling rate, option): how many channels the output takes of that kind; 0 if none.
void cellAudioOutGetSoundAvailability(Cpu& c) {
    const uint32_t output = static_cast<uint32_t>(c.r[3]), type = static_cast<uint32_t>(c.r[4]), rate = static_cast<uint32_t>(c.r[5]);
    constexpr uint32_t kLinearPcm = 0, k48kHz = 4;
    if (output != kPrimary) fatal("cellAudioOutGetSoundAvailability: sound output %u, where there is nothing", output);
    c.r[3] = type == kLinearPcm && rate == k48kHz ? 2 : 0;
}

// cellAudioOutConfigure(output, CellAudioOutConfiguration* {channels, encoder, ten bytes kept back, down-mixer}, option*, wait)
void cellAudioOutConfigure(Cpu& c) {
    const uint32_t output = static_cast<uint32_t>(c.r[3]), config = static_cast<uint32_t>(c.r[4]);
    if (output != kPrimary) fatal("cellAudioOutConfigure: sound output %u, where there is nothing", output);
    // (A null configuration was read at address 0, and the game stopped saying it asked for 0 channels.)
    if (!guest_span(config, 16)) { c.r[3] = kAudioOutBadParameter; return; }
    const uint8_t* const p = guest_memory() + config;
    const uint32_t channels = p[0], encoder = p[1], down_mixer = load32(config + 12);
    qilin::rt::log("the game sets the sound output: %u channels, encoder %u, down-mixer %u", channels, encoder, down_mixer);
    if (channels != 2 || encoder != 0) fatal("cellAudioOutConfigure: %u channels with encoder %u, which the output doesn't take", channels, encoder);
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"cellSysutil", "cellAudioOutGetSoundAvailability", cellAudioOutGetSoundAvailability},
    {"cellSysutil", "cellAudioOutConfigure", cellAudioOutConfigure},
    {"cellSysutil", "cellVideoOutGetDeviceInfo", cellVideoOutGetDeviceInfo},
    {"cellSysutil", "cellVideoOutGetNumberOfDevice", cellVideoOutGetNumberOfDevice},
    {"cellSysutil", "cellVideoOutGetState", cellVideoOutGetState},
    {"cellSysutil", "cellVideoOutGetResolution", cellVideoOutGetResolution},
    {"cellSysutil", "cellVideoOutGetResolutionAvailability", cellVideoOutGetResolutionAvailability},
    {"cellSysutil", "cellVideoOutConfigure", cellVideoOutConfigure},
};

}  // namespace

VideoMode video_mode() {
    const std::lock_guard lock(g_mutex);
    return g_mode;
}

std::span<const NativeImport> video_imports() { return kImports; }

}  // namespace rr7
