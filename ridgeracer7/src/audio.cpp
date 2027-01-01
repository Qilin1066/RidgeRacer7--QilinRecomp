// cellAudio: the system's sound output, as a game uses it.
//
// A game opens a port: a ring of blocks in memory, each 256 samples of 2
// or 8 channels, as 32-bit floats. 187.5 times a second (every 256 samples
// at 48 kHz) the system takes the next block of every running port, mixes
// them to the output, clears the block, moves the port's read index on,
// and sends an event to the queues the game has named, by which the
// game's sound thread knows to write the next one.
//
// How this game writes them (read off its sound thread, 0x391ae8): woken by
// the event, it tells its sound core (the SPU program bnusCoreSpu.elf) to
// mix, waits for the core's answer, then copies the 8 KiB it mixed over the
// block **at the read index as it is then**. So it has one period to answer
// in: if the read index has moved on before its copy, the copy lands one
// block late, the block it should have filled plays empty, and the next
// event's copy overwrites the late one (a gap, then a lost block).
//
// Here one thread (the mixer) does the system's part, paced by the sound
// card (qilin/host/audio_pacer.hpp): on an absolute schedule trimmed to keep
// the card's queue near a target, at the host's highest priority, with
// precise sleeps. A taken block is filled with a pattern, not zeroes
// (audio_blocks.hpp), so the mixer sees whether the game has written the
// next; when the game is late, it waits for it (the card's queue is the
// cushion), up to 50 ms, before taking it unwritten. The mixed sound goes
// to host/'s AudioOut (set_audio_output: main.cpp gives it). The output is
// stereo (video.cpp); a port of 8 channels is mixed down to it by
// audio_blocks.hpp's coefficients.
//
// What it saw is logged once a second when anything went wrong (late
// wake-ups, waits for the game, blocks taken unwritten, the card running
// dry, samples clipped), each second with RR7_AUDIO_VERBOSE=1, and summed up
// at the process's end.
//
// Runtime code: no std::format.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <system_error>
#include <vector>

#include "audio_blocks.hpp"
#include "disturb.hpp"
#include "events.hpp"
#include "kernel.hpp"
#include "pause.hpp"
#include "qilin/host/audio.hpp"
#include "qilin/host/audio_cushion.hpp"
#include "qilin/host/audio_pacer.hpp"
#include "qilin/rt/report.hpp"
#include "qilin/rt/thread_name.hpp"
#include "sound_calls.hpp"
#include "test_sound.hpp"

namespace rr7 {

namespace {

using audio::kBlockSamples;

// The library's errors (the SDK's CELL_AUDIO_ERROR_...).
constexpr uint64_t kAlreadyInit = 0x80310701u, kAudioSystem = 0x80310702u, kNotInit = 0x80310703u, kParam = 0x80310704u,
                   kPortFull = 0x80310705u, kPortAlreadyRun = 0x80310706u, kPortNotOpen = 0x80310707u,
                   kPortNotRun = 0x80310708u, kTransferEvent = 0x80310709u, kSharedMemory = 0x8031070bu;
constexpr uint32_t kPorts = 8, kRate = 48000;
constexpr uint32_t kReady = 1, kRunning = 2, kClosed = 0x1010;
constexpr uint64_t kInitialLevel = 0x1000, kNoRoute = 0x100000;
// The card's queue aimed for: half its request (the queue is a saw-tooth, falling by a request at a time) and this
// many blocks besides, which is what a late game may use up before the card runs dry (26.7 ms).
constexpr double kCushionBlocks = 5;

struct Port {
    uint32_t status = kClosed;
    uint32_t channels = 0, blocks = 0;
    float level = 1.0f;
    uint32_t buffer = 0, capacity = 0, read_index = 0;
    bool routed = false;
    bool answering = false;  // the game wrote the last block taken: the next is waited for

    size_t block_size() const { return audio::block_bytes(std::max(1u, channels)); }
    uint32_t size() const { return static_cast<uint32_t>(blocks * block_size()); }
    // Open ports have a power-of-two block count.
    uint32_t wrap_block_index(uint64_t index) const { return static_cast<uint32_t>(index) & (blocks - 1); }
};

std::mutex g_mutex;
bool g_initialised = false;
std::array<Port, kPorts> g_ports;
uint32_t g_running_ports = 0;  // one bit per running port, maintained under g_mutex
struct Notification { uint64_t key; uint32_t queue; };
std::vector<Notification> g_notify;
std::function<std::unique_ptr<qilin::host::AudioOut>()> g_output;
// Sound kept queued beyond the usual, in milliseconds (set_audio_extra_latency).
std::atomic<uint32_t> g_extra_ms{0};
// The volume asked for (set_audio_volume): its percent and the muted bit in one word, for the mixer to compare.
std::atomic<uint32_t> g_volume{100};
// Mono, night mode and the balance (set_audio_shape) in one word: bit 9 mono, bit 8 night, the balance + 100 below.
std::atomic<uint32_t> g_shape{100};
qilin::host::AudioShape shape_of(uint32_t word) { return {(word & 0x200) != 0, (word & 0x100) != 0, static_cast<int>(word & 0xff) - 100}; }
// Another device asked for (set_audio_device), and how many times one was; and the test sound (play_test_sound).
std::mutex g_device_mutex;
std::optional<std::string> g_device;
std::atomic<uint32_t> g_devices_asked{0}, g_tests_asked{0};
// The device is closed after so long a pause: open, though silent, it keeps the computer from sleeping and a wireless
// headset's or a phone's sound awake.
std::atomic<uint32_t> g_rest_after_ms{30'000};
bool g_output_set = false;
std::once_flag g_started;
const bool g_verbose = std::getenv("RR7_AUDIO_VERBOSE") != nullptr;

bool guest_span(uint32_t address, uint32_t size) {
    return address && uint64_t{address} + size <= (uint64_t{1} << 32);
}

uint8_t* block_of(const Port& port, uint64_t index) {
    return guest_memory() + port.buffer + static_cast<uint32_t>(index * port.block_size());
}

// Whether every running port the game answers has its next block written (under g_mutex).
bool blocks_ready() {
    for (auto ports = g_running_ports; ports; ports &= ports - 1) {
        const Port& port = g_ports[std::countr_zero(ports)];
        if (port.answering && !audio::written(block_of(port, port.wrap_block_index(load64(port.read_index))), port.block_size())) return false;
    }
    return true;
}

// The run's counters: each second's, and the sums (read at the process's end, from another thread).
struct Counts {
    uint64_t blocks = 0, late_wakes = 0, waits = 0, forced = 0, missed = 0, resyncs = 0, underruns = 0, short_frames = 0, clipped = 0;
    int64_t max_late_ns = 0, max_wait_ns = 0;
};
std::mutex g_totals_mutex;
Counts g_totals;

void add(Counts& to, const Counts& c) {
    to.blocks += c.blocks, to.late_wakes += c.late_wakes, to.waits += c.waits, to.forced += c.forced, to.missed += c.missed, to.resyncs += c.resyncs;
    to.underruns += c.underruns, to.short_frames += c.short_frames, to.clipped += c.clipped;
    to.max_late_ns = std::max(to.max_late_ns, c.max_late_ns), to.max_wait_ns = std::max(to.max_wait_ns, c.max_wait_ns);
}

bool troubled(const Counts& c) { return c.late_wakes || c.waits || c.forced || c.missed || c.resyncs || c.underruns || c.clipped; }

void log_counts(const char* when, const Counts& c) {
    using ull = unsigned long long;
    qilin::rt::log("sound%s: %llu blocks; %llu late wake-ups (worst %.2f ms); waited %llu times for the game's block (worst %.2f ms), %llu taken unwritten "
                   "after waiting, %llu missed in all; the card ran dry %llu times (%llu frames short); the schedule restarted %llu times; %llu samples clipped",
                   when, ull{c.blocks}, ull{c.late_wakes}, double(c.max_late_ns) / 1e6, ull{c.waits}, double(c.max_wait_ns) / 1e6, ull{c.forced}, ull{c.missed},
                   ull{c.underruns}, ull{c.short_frames}, ull{c.resyncs}, ull{c.clipped});
}

struct TakenBlock {
    uint32_t missed = 0;
    bool mixed = false;
};

// One period: take the running ports' next blocks and notify the game. Under g_mutex.
TakenBlock take_blocks(std::array<double, kBlockSamples * 2>& mix) {
    TakenBlock taken;
    if (!g_initialised) return taken;
    for (auto ports = g_running_ports; ports; ports &= ports - 1) {
        Port& port = g_ports[std::countr_zero(ports)];
        const size_t bytes = port.block_size();
        const uint32_t index = port.wrap_block_index(load64(port.read_index));
        uint8_t* const block = block_of(port, index);
        const bool written = port.channels && audio::written(block, bytes);
        if (written && port.routed && port.level != 0.0f) {
            if (taken.mixed) audio::mix_block(block, port.channels, port.level, mix.data());
            else {
                audio::mix_block<false>(block, port.channels, port.level, mix.data());
                taken.mixed = true;
            }
        }
        if (!written && port.answering) ++taken.missed;
        port.answering = written;
        audio::mark_unwritten(block, bytes);
        store64(port.read_index, port.wrap_block_index(index + 1));
    }
    // Keep event delivery ordered with quit and unsubscribe. send_event only enqueues or wakes a receiver;
    // it does not wait on the guest.
    for (const Notification& entry : g_notify) send_event(entry.queue, {0, 0, 0, 0});
    return taken;
}

void mixer() {
    qilin::rt::name_this_thread("sound mixer");
    using Clock = std::chrono::steady_clock;
    const auto now_ns = [] { return int64_t{std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()}; };
    if (!qilin::host::set_audio_thread_priority(qilin::host::AudioThread::mixer))
        qilin::rt::log("sound: the system refused the mixer's thread a higher priority; it runs at the usual one");
    const auto open = [] {
        const std::lock_guard lock(g_mutex);
        return g_output;
    }();
    std::unique_ptr<qilin::host::AudioOut> out;
    if (open) {
        try {
            out = open();
        } catch (const std::exception& error) {
            qilin::rt::log("sound: could not open host audio: %s", error.what());
        }
    }
    // (More of it while the card keeps running dry: qilin/host/audio_cushion.hpp.)
    qilin::host::AudioCushion cushion;
    int cushion_ms = 0;
    uint32_t extra_ms = g_extra_ms.load(std::memory_order_relaxed);  // (the player's own, on top: the settings' extra_latency)
    const auto target_for = [&cushion_ms, &extra_ms](size_t frames) {
        return double(frames) / 2 + kCushionBlocks * kBlockSamples + double(cushion_ms + static_cast<int>(extra_ms)) * kRate / 1000.0;
    };
    size_t pull = out ? out->pull_frames() : 0;
    uint32_t volume = g_volume.load(std::memory_order_relaxed);
    if (out) out->set_volume(volume & 0xff, (volume >> 8) != 0);
    uint32_t shape = g_shape.load(std::memory_order_relaxed);
    if (out) out->set_shape(shape_of(shape));
    // What the output has to say (no device, one lost, one playing again), in the log; the game goes on in any case.
    const auto log_notes = [&] {
        if (!out) return;
        for (const std::string& note : out->take_notes()) qilin::rt::log("%s", note.c_str());
        if (const std::string line = out->take_device_line(); !line.empty()) qilin::rt::log("%s", line.c_str());
    };
    log_notes();
    // The settings, taken up when they have changed.
    uint32_t devices_asked = 0, tests_asked = g_tests_asked.load(std::memory_order_relaxed);
    audio::TestSound test;
    const auto take_settings = [&] {
        if (const uint32_t asked = g_volume.load(std::memory_order_relaxed); out && asked != volume)
            volume = asked, out->set_volume(volume & 0xff, (volume >> 8) != 0);
        if (const uint32_t asked = g_shape.load(std::memory_order_relaxed); out && asked != shape) shape = asked, out->set_shape(shape_of(shape));
        if (const uint32_t asked = g_devices_asked.load(std::memory_order_acquire); asked != devices_asked) {
            devices_asked = asked;
            const std::lock_guard lock(g_device_mutex);
            if (out && g_device) out->set_device(*g_device);
        }
        if (const uint32_t asked = g_tests_asked.load(std::memory_order_relaxed); asked != tests_asked) tests_asked = asked, test.start();
    };
    qilin::host::AudioPacer::Config config;
    config.period_ns = int64_t{1'000'000'000} * kBlockSamples / kRate;  // (5,333,333 ns: 62 parts in a billion short, which the trim takes up)
    config.block_frames = kBlockSamples;
    config.target_frames = target_for(pull);
    qilin::host::AudioPacer pacer(config);
    if (out)
        qilin::rt::log("sound: out at %u Hz; the card takes %zu frames at a time; %.0f frames (%.1f ms) are kept queued for it", kRate, pull, config.target_frames,
                       config.target_frames * 1000.0 / kRate);
    else
        qilin::rt::log("sound: no output (RR7_QUIET): the ports are taken by the host's clock");

    std::array<double, kBlockSamples * 2> mix{};
    std::array<int16_t, kBlockSamples * 2> samples{};
    static constexpr std::array<int16_t, kBlockSamples * 2> silence{};
    Counts second;
    int64_t next_report = now_ns() + 1'000'000'000;
    std::array<int16_t, 2> last{};  // the last frame of the game's played
    // The card's request, once it has made some (its buffer's size was only a guess): the target follows it (not
    // the few frames a resampler's margin may add or take).
    const auto follow_card = [&](size_t now_pull) {
        pull = now_pull;
        config.target_frames = target_for(pull);
        pacer.set_target_frames(config.target_frames);
        qilin::rt::log("sound: the card takes %zu frames at a time; %.0f frames (%.1f ms) are kept queued for it", pull, config.target_frames,
                       config.target_frames * 1000.0 / kRate);
    };
    // The test sound while the game is paused: nothing else plays, and the card's queue alone sets the pace.
    const auto play_held_test = [&] {
        const int64_t give_up = now_ns() + 3'000'000'000;  // (on a device that won't open)
        for (bool first = true; test.playing() && pause_requested();) {
            take_settings();
            const auto queued = out->queue_depth();
            if (!queued || out->changing()) {
                if (now_ns() > give_up) return test.stop();
                out->put(nullptr, 0);
                first = true;
            }
            if (!queued || out->changing() || static_cast<double>(*queued) >= config.target_frames) {
                qilin::host::sleep_precisely_until(Clock::now() + std::chrono::milliseconds(3));
                continue;
            }
            samples.fill(0);
            test.add(samples.data(), kBlockSamples);
            out->put(samples.data(), kBlockSamples, first ? static_cast<size_t>(config.target_frames) : 0);
            first = false;
        }
        out->fade_out();
    };
    bool fade_in = false, prime = true;  // (the card's queue is primed with silence at the start, after a pause or a stall)
    pacer.reset(now_ns());
    for (;;) {
        // Held while the settings menu pauses the game (pause.hpp), here, before a block is taken: the game's ports
        // aren't read on, and its sound thread, which writes a block each time one is taken, waits. The card is given
        // a fade to silence first, and the schedule starts again afterwards, the first block faded in.
        if (pause_requested()) {
            if (out) out->fade_out();
            test.stop();
            const auto rest_after = [] { return std::chrono::milliseconds(g_rest_after_ms.load(std::memory_order_relaxed)); };
            auto rest_at = Clock::now() + rest_after();
            bool resting = false;
            for (;;) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(rest_at - Clock::now());
                if (!held_for(HoldPoint::sound, resting ? std::chrono::hours(1) : std::max(left, std::chrono::milliseconds(0)))) break;
                take_settings();
                if (out && test.playing()) {
                    play_held_test();
                    log_notes();
                    rest_at = Clock::now() + rest_after(), resting = false;
                } else if (out && !resting && Clock::now() >= rest_at) {
                    out->rest();
                    resting = true;
                }
            }
            test.stop();
            last = {};
            // The fade still ran if the pause was released before this thread could park.
            const int64_t resumed = now_ns();
            pacer.reset(resumed);
            fade_in = prime = true;
            next_report = resumed + 1'000'000'000;
            continue;
        }
        disturb::at(disturb::Place::sound);
        const int64_t woke_at = now_ns();
        TakenBlock taken;
        const auto step = [&] {
            if (woke_at < pacer.due()) return pacer.step(woke_at, false);
            const std::lock_guard lock(g_mutex);
            const auto decision = pacer.step(woke_at, blocks_ready());
            if (decision.kind == qilin::host::AudioPacer::Step::Kind::take) taken = take_blocks(mix);
            return decision;
        }();
        if (step.kind == qilin::host::AudioPacer::Step::Kind::wait) {
            qilin::host::sleep_precisely_until(Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(step.until))));
            continue;
        }
        take_settings();
        if (const uint32_t asked = g_extra_ms.load(std::memory_order_relaxed); out && asked != extra_ms) {
            extra_ms = asked;
            config.target_frames = target_for(pull);
            pacer.set_target_frames(config.target_frames);
        }
        second.missed += taken.missed;
        // (After a pause, a stall or a block that never came, the first is faded in.)
        const int16_t* pcm = silence.data();
        if (taken.mixed) {
            second.clipped += audio::to_s16(mix.data(), samples.data(), kBlockSamples, fade_in ? 1 : 0);
            pcm = samples.data();
            last = {samples[2 * kBlockSamples - 2], samples[2 * kBlockSamples - 1]};
        } else if (last != std::array<int16_t, 2>{}) {
            audio::fade_from(last[0], last[1], samples.data(), kBlockSamples);
            pcm = samples.data();
            last = {};
        }
        fade_in = !taken.mixed;
        if (test.playing()) {
            if (pcm == silence.data()) samples.fill(0);
            test.add(samples.data(), kBlockSamples);
            pcm = samples.data();
        }
        std::optional<double> queued;
        if (out) {
            out->put(pcm, kBlockSamples, prime ? static_cast<size_t>(config.target_frames) : 0);
            // (With no device playing, the blocks are taken by the host's clock alone, as with no output.)
            if (const auto frames = out->queue_depth()) queued = static_cast<double>(*frames);
        }
        const int64_t now = now_ns();
        prime = pacer.taken(now, step.forced, queued);
        fade_in = fade_in || prime;
        // A card that takes more at a time than the one before it (the system went over to a headset): what it needs is
        // queued at once. Looked at with the rest once a second, it ran dry at each request until then.
        if (const size_t now_pull = out ? out->pull_frames() : 0; now_pull > pull + 32) {
            follow_card(now_pull);
            if (queued && *queued < static_cast<double>(now_pull + kBlockSamples)) {
                if (last != std::array<int16_t, 2>{}) {  // (silence comes next: down to it first)
                    audio::fade_from(last[0], last[1], samples.data(), kBlockSamples);
                    out->put(samples.data(), kBlockSamples);
                    last = {};
                }
                prime = fade_in = true;
            }
        }
        if (now < next_report) continue;

        // Once a second: what went wrong, if anything.
        next_report = now + 1'000'000'000;
        const qilin::host::AudioPacer::Stats p = pacer.take_stats();
        second.blocks = p.blocks, second.late_wakes = p.late_wakes, second.max_late_ns = p.max_late_ns, second.waits = p.waits;
        second.max_wait_ns = p.max_wait_ns, second.forced = p.forced, second.resyncs = p.resyncs;
        log_notes();
        if (out) {
            const qilin::host::AudioOut::PacedStats o = out->take_paced_stats();
            second.underruns = o.underruns, second.short_frames = o.short_frames;
            // The card ran dry in this second: with the game's blocks on time, or only a little late, more is kept queued,
            // and less again after a calm minute (a slow or power-saving computer crackled for good).
            const auto now_ms = static_cast<uint64_t>(now / 1'000'000);
            // (A block given up on, or the schedule restarted: a load or a stall, which no cushion covers.)
            const bool stalled = second.forced || second.resyncs;
            const double latest_ms = stalled ? qilin::host::AudioCushion::kStallMs * 2 : double(std::max(second.max_wait_ns, second.max_late_ns)) / 1e6;
            for (uint32_t i = 0; i < std::min(o.underruns, 3u); ++i) cushion.dry(now_ms, latest_ms);
            if (const int now_cushion = cushion.ms(now_ms); now_cushion != cushion_ms) {
                qilin::rt::log("sound: %s: %d ms more than usual are kept queued", now_cushion > cushion_ms ? "the card keeps running dry" : "a calm minute",
                               now_cushion);
                cushion_ms = now_cushion;
                config.target_frames = target_for(pull);
                pacer.set_target_frames(config.target_frames);
            }
            // (A card that takes less at a time: less is kept queued.)
            if (const size_t now_pull = out->pull_frames(); now_pull + 32 < pull) follow_card(now_pull);
        }
        if (g_verbose || troubled(second)) log_counts("", second);
        if (g_verbose && p.queue_readings)
            qilin::rt::log("sound: the card's queue %.1f to %.1f ms, %.1f on average; the period at %.5f of its own", p.min_queued * 1000.0 / kRate,
                           p.max_queued * 1000.0 / kRate, p.sum_queued / p.queue_readings * 1000.0 / kRate, pacer.period_ratio());
        {
            const std::lock_guard lock(g_totals_mutex);
            add(g_totals, second);
        }
        second = {};
    }
}

// cellAudioInit(), cellAudioQuit()
void cellAudioInit(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (g_initialised) {
        c.r[3] = kAlreadyInit;
        return;
    }
    if (!g_output_set) { c.r[3] = kAudioSystem; return; }
    try {
        std::call_once(g_started, [] { std::thread(mixer).detach(); });
    } catch (const std::system_error& error) {
        qilin::rt::log("sound: could not start the mixer: %s", error.what());
        c.r[3] = kAudioSystem;
        return;
    }
    g_initialised = true;
    c.r[3] = kOk;
}
void cellAudioQuit(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInit;
        return;
    }
    for (Port& port : g_ports) port.status = kClosed;
    g_running_ports = 0;
    g_initialised = false;
    c.r[3] = kOk;
}

// cellAudioPortOpen(CellAudioPortParam* {channels, blocks, attributes (8 bytes each), level (a float)}, uint32_t* port)
void cellAudioPortOpen(Cpu& c) {
    const uint32_t param = static_cast<uint32_t>(c.r[3]), out = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInit;
        return;
    }
    if (!guest_span(param, 32) || !guest_span(out, 4)) {
        c.r[3] = kParam;
        return;
    }
    const uint64_t channels = load64(param), blocks = load64(param + 8), attributes = load64(param + 16);
    const float level = std::bit_cast<float>(load32(param + 24));
    if ((channels != 0 && channels != 2 && channels != 8) || blocks < 2 || blocks > 32 || !std::has_single_bit(blocks)) {
        c.r[3] = kParam;
        return;
    }
    for (uint32_t i = 0; i < kPorts; ++i) {
        Port& port = g_ports[i];
        if (port.status != kClosed) continue;
        const auto size = static_cast<uint32_t>(blocks * audio::block_bytes(static_cast<uint32_t>(std::max(uint64_t{1}, channels))));
        if (port.capacity < size) {
            const uint32_t buffer = try_allocate(size + (port.read_index ? 0u : 8u), 0x10000);
            if (!buffer) {
                c.r[3] = kSharedMemory;
                return;
            }
            port.buffer = buffer;
            port.capacity = size;
            if (!port.read_index) port.read_index = buffer + size;
        }
        port.channels = static_cast<uint32_t>(channels);
        port.blocks = static_cast<uint32_t>(blocks);
        port.routed = (attributes & kNoRoute) == 0;
        port.level = (attributes & kInitialLevel) && std::isfinite(level) && level >= 0.0f ? level : 1.0f;
        audio::mark_unwritten(guest_memory() + port.buffer, size);  // (no block written yet: audio_blocks.hpp)
        store64(port.read_index, 0);
        port.answering = false;
        port.status = kReady;
        store32(out, i);
        qilin::rt::log("the game opens sound port %u: %u channels, %u blocks, level %g", i, port.channels, port.blocks, static_cast<double>(port.level));
        c.r[3] = kOk;
        return;
    }
    c.r[3] = kPortFull;
}

Port* open_port(Cpu& c) {
    if (!g_initialised) {
        c.r[3] = kNotInit;
        return nullptr;
    }
    const uint32_t number = static_cast<uint32_t>(c.r[3]);
    if (number >= kPorts) {
        c.r[3] = kParam;
        return nullptr;
    }
    if (g_ports[number].status == kClosed) {
        c.r[3] = kPortNotOpen;
        return nullptr;
    }
    return &g_ports[number];
}

// cellAudioGetPortConfig(port, CellAudioPortConfig* config): where the read index is, the port's status (1 ready, 2
// running), its channels and blocks (8 bytes each), its buffer's size and address.
void cellAudioGetPortConfig(Cpu& c) {
    const uint32_t number = static_cast<uint32_t>(c.r[3]), config = static_cast<uint32_t>(c.r[4]);
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) { c.r[3] = kNotInit; return; }
    if (number >= kPorts || !guest_span(config, 32)) { c.r[3] = kParam; return; }
    const Port& port = g_ports[number];
    const bool open = port.status != kClosed;
    store32(config, open ? port.read_index : 0);
    store32(config + 4, port.status);
    store64(config + 8, open ? port.channels : 0);
    store64(config + 16, open ? port.blocks : 0);
    store32(config + 24, open ? port.size() : 0);
    store32(config + 28, open ? port.buffer : 0);
    c.r[3] = kOk;
}

// cellAudioPortStart(port), cellAudioPortStop(port), cellAudioPortClose(port)
void cellAudioPortStart(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Port* port = open_port(c);
    if (!port) return;
    if (port->status == kRunning) {
        c.r[3] = kPortAlreadyRun;
        return;
    }
    audio::mark_unwritten(guest_memory() + port->buffer, port->size());
    port->status = kRunning;
    g_running_ports |= 1u << (port - g_ports.data());
    port->answering = false;  // (until the game is seen to write a block)
    c.r[3] = kOk;
}
void cellAudioPortStop(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    const uint32_t number = static_cast<uint32_t>(c.r[3]);
    if (!g_initialised) { c.r[3] = kNotInit; return; }
    if (number >= kPorts) { c.r[3] = kParam; return; }
    Port& port = g_ports[number];
    if (port.status != kRunning) {
        c.r[3] = kPortNotRun;
        return;
    }
    port.status = kReady;
    g_running_ports &= ~(1u << number);
    c.r[3] = kOk;
}
void cellAudioPortClose(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Port* port = open_port(c);
    if (!port) return;
    port->status = kClosed;
    g_running_ports &= ~(1u << (port - g_ports.data()));
    c.r[3] = kOk;
}

void cellAudioSetPortLevel(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Port* port = open_port(c);
    if (!port) return;
    const float level = static_cast<float>(c.f[1]);
    if (std::isfinite(level) && level >= 0.0f) port->level = level;
    c.r[3] = kOk;
}

// cellAudioSetNotifyEventQueue(key), cellAudioRemoveNotifyEventQueue(key): a queue (by the key it was made with) to
// send an event to each time the ports' blocks have been taken.
void cellAudioSetNotifyEventQueue(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInit;
        return;
    }
    const uint64_t key = c.r[3];
    const uint32_t queue = event_queue_by_key(key);
    const auto existing = std::ranges::find(g_notify, key, &Notification::key);
    if (!queue || (existing != g_notify.end() && existing->queue == queue)) {
        c.r[3] = kTransferEvent;
        return;
    }
    if (existing != g_notify.end()) existing->queue = queue;
    else g_notify.push_back({key, queue});
    c.r[3] = kOk;
}
void cellAudioRemoveNotifyEventQueue(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kNotInit;
        return;
    }
    const uint64_t key = c.r[3];
    const uint32_t queue = event_queue_by_key(key);
    const auto existing = std::ranges::find(g_notify, key, &Notification::key);
    const bool registered = queue && existing != g_notify.end() && existing->queue == queue;
    if (existing != g_notify.end()) g_notify.erase(existing);
    c.r[3] = registered ? kOk : kTransferEvent;
}

constexpr NativeImport kImports[] = {
    {"cellAudio", "cellAudioInit", cellAudioInit},
    {"cellAudio", "cellAudioQuit", cellAudioQuit},
    {"cellAudio", "cellAudioPortOpen", cellAudioPortOpen},
    {"cellAudio", "cellAudioGetPortConfig", cellAudioGetPortConfig},
    {"cellAudio", "cellAudioPortStart", cellAudioPortStart},
    {"cellAudio", "cellAudioPortStop", cellAudioPortStop},
    {"cellAudio", "cellAudioPortClose", cellAudioPortClose},
    {"cellAudio", "cellAudioSetPortLevel", cellAudioSetPortLevel},
    {"cellAudio", "cellAudioSetNotifyEventQueue", cellAudioSetNotifyEventQueue},
    {"cellAudio", "cellAudioRemoveNotifyEventQueue", cellAudioRemoveNotifyEventQueue},
};

}  // namespace

void set_audio_volume(unsigned percent, bool muted) {
    g_volume.store(std::min(percent, 100u) | (muted ? 0x100u : 0u), std::memory_order_relaxed);
}

bool audio_muted() { return (g_volume.load(std::memory_order_relaxed) & 0x100u) != 0; }

void set_audio_shape(bool mono, bool night, int balance) {
    g_shape.store(static_cast<uint32_t>(std::clamp(balance, -100, 100) + 100) | (night ? 0x100u : 0u) | (mono ? 0x200u : 0u), std::memory_order_relaxed);
}

void set_audio_device(const std::string& name) {
    {
        const std::lock_guard lock(g_device_mutex);
        if (g_device == name) return;
        g_device = name;
        g_devices_asked.fetch_add(1, std::memory_order_release);
    }
    wake_held(HoldPoint::sound);
}

void set_audio_rest_after(unsigned ms) { g_rest_after_ms.store(ms, std::memory_order_relaxed); }

void play_test_sound() {
    g_tests_asked.fetch_add(1, std::memory_order_relaxed);
    wake_held(HoldPoint::sound);
}

void set_audio_extra_latency(unsigned ms) { g_extra_ms.store(std::min(ms, 100u), std::memory_order_relaxed); }

void set_audio_output(std::function<std::unique_ptr<qilin::host::AudioOut>()> open) {
    const std::lock_guard lock(g_mutex);
    g_output = std::move(open);
    g_output_set = true;
}

void audio_report() {
    Counts totals;
    {
        const std::lock_guard lock(g_totals_mutex);
        totals = g_totals;
    }
    if (totals.blocks) log_counts(", over the run", totals);
}

std::span<const NativeImport> audio_imports() { return kImports; }

}  // namespace rr7
