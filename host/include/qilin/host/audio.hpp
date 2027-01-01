// Sound out: interleaved 16-bit stereo through an SDL audio stream on the
// default playback device. push() may be called from any thread.
//
// The guest makes sound by the host's clock and the sound card plays it by its
// own crystal; the two differ by up to a few hundred parts per million, so a
// plain queue slowly fills (latency creeps up) or drains (gaps). push() keeps
// the queue near kTargetMs by playing up to 0.5% faster or slower (a pitch
// change far below hearing), steered by the queue's smoothed length. Only a
// stall that leaves more than kDropMs queued drops sound.
//
// A producer that paces itself by the card (audio_pacer.hpp) uses put()
// instead: nothing is steered or dropped, and the card's requests are
// watched for finding the queue short (underruns).
//
// Nothing here stops the game: with no playback device at the start, or one
// that fails or is unplugged later, the sound put is let go, the output says
// so (take_notes) and opens a device again when it can. One object is used by
// one thread at a time (the mixer's); set_volume, put, push and the rest are
// not to be called together.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "qilin/host/audio_band_limit.hpp"
#include "qilin/host/audio_shape.hpp"
#include "qilin/host/playing_device.hpp"

struct SDL_AudioStream;

namespace qilin::host {

class AudioOut {
public:
    static constexpr double kTargetMs = 40.0;  // queued sound aimed for: the latency it adds
    static constexpr double kDropMs = 200.0;   // more than this queued (a stall): drop it

    AudioOut() : AudioOut(32000) {}
    // On the playback device by that name (SDL's), or the system's default where it's empty or not there now. With
    // no playback device at all it is silent (playing() is false) and tries again every three seconds.
    explicit AudioOut(unsigned rate, const std::string& device = {});
    // Another device, by its name ("" for the system's default), from the next put on: opened on a thread of its own, the one
    // in use playing on until it has. One that isn't there, or won't open: the system's default, as at the start.
    void set_device(const std::string& name);
    // Whether a device is being opened or about to be.
    bool changing() const { return change_ || opening_ != nullptr; }
    // For a long pause: the device is closed (an open one, though silent, keeps a computer from sleeping and a wireless
    // headset or a phone's sound awake), and opened again at the next put.
    void rest();
    // What is played on, whenever that is new (opened, or moved to by the system): its name, rate, channels and buffer, for
    // the log. Empty otherwise.
    std::string take_device_line();
    // Whether there is a device playing what is put. While there is none, queued_frames() is 0 and means nothing.
    bool playing() const { return stream_ != nullptr; }
    // What happened to the output since the last call, for the log: no device, one lost, one found again.
    std::vector<std::string> take_notes();
    // For the test: the device stops asking for sound, as an unplugged one does.
    void stop_device_for_test();
    // SDL removed device `which` (its event watch, any thread): if the stream plays on it, the next look opens the
    // system's default (as Billy Hatcher's).
    void device_removed(uint32_t which);
    // For the test: the device the stream plays on (SDL's id, 0 with none).
    uint32_t stream_device_for_test() const { return static_cast<uint32_t>(device_state_.load(std::memory_order_acquire)); }
    // The playback devices' names now, for a menu to offer.
    static std::vector<std::string> playback_devices();
    // The device in use, by its name ("" when it's the system's default).
    const std::string& device() const { return device_; }
    // Loudness, 0 to 100% of the sound as made, or silent (`muted`).
    void set_volume(unsigned percent, bool muted = false);
    // Mono, balance and night mode (audio_shape.hpp): with none of them the samples pass untouched.
    void set_shape(const AudioShape& shape) { shape_ = shape; }
    ~AudioOut();
    AudioOut(const AudioOut&) = delete;
    AudioOut& operator=(const AudioOut&) = delete;

    // Queue `frames` left/right pairs at `rate` Hz.
    void push(const int16_t* left_right, size_t frames, unsigned rate);

    // Since the last call (any thread): how much was queued on average and at
    // most, the playback speed, and how often the queue ran dry or was dropped.
    struct Stats {
        double average_ms = 0, max_ms = 0, ratio = 1;
        uint32_t pushes = 0, empty = 0, dropped = 0;
    };
    Stats take_stats();

    // ---- Paced by the producer (audio_pacer.hpp) ----
    // Queue `frames` left/right pairs at the rate opened with; silence first, if fewer than `prime_frames` would be
    // queued with them, to make that many (the producer asks for it at its start, after a pause, after a stall).
    void put(const int16_t* left_right, size_t frames, size_t prime_frames = 0);
    size_t queued_frames();
    // Available only while the queue depth can be read from the playback device.
    std::optional<size_t> queue_depth();
    // How much the card takes at a time, in this stream's frames: its last request, or its buffer's size until then.
    size_t pull_frames() const;
    // Before a pause: a ramp from the last sample put down to silence (so the stop doesn't click); the card running
    // dry after it is not an underrun.
    void fade_out();
    // Since the last call (any thread): the card's requests, how many found the queue short and by how many frames.
    struct PacedStats {
        uint32_t pulls = 0, underruns = 0;
        uint64_t short_frames = 0;
    };
    PacedStats take_paced_stats();
    // ... counted by the card's thread, which must not wait for a lock, and taken by any other: all three in one word, so
    // that a request is taken whole. Each in a word of its own, a request between two of the takes came apart: an underrun
    // without its request or its frames, the rest at the next take. Each stops at its most (requests nobody has taken for
    // ten minutes).
    class PacedCounts {
    public:
        static constexpr uint32_t kMost = 0xffff;  // requests and underruns
        void add(uint32_t short_frames) {          // a request; 0: it found enough
            uint64_t was = word_.load(std::memory_order_relaxed), now;
            do {
                PacedStats s = unpacked(was);
                s.pulls = std::min(s.pulls + 1, kMost);
                if (short_frames) s.underruns = std::min(s.underruns + 1, kMost);
                s.short_frames = std::min<uint64_t>(s.short_frames + short_frames, 0xffffffffu);
                now = uint64_t{s.pulls} << 48 | uint64_t{s.underruns} << 32 | s.short_frames;
            } while (!word_.compare_exchange_weak(was, now, std::memory_order_relaxed));
        }
        PacedStats take() { return unpacked(word_.exchange(0, std::memory_order_relaxed)); }

    private:
        static PacedStats unpacked(uint64_t w) {
            PacedStats s;
            s.pulls = static_cast<uint32_t>(w >> 48), s.underruns = static_cast<uint32_t>(w >> 32) & 0xffff, s.short_frames = w & 0xffffffffu;
            return s;
        }
        static_assert(std::atomic<uint64_t>::is_always_lock_free);
        std::atomic<uint64_t> word_{0};
    };

    struct Pulls;  // what the card's thread sees (audio.cpp)

private:
    struct Opening;  // a device being opened, on a thread of its own once the game plays (audio.cpp)
    enum class OpenFor : uint8_t { nothing_plays, named_is_back, another_asked_for };
    void open_aside(OpenFor why);
    void close_stream(bool fading = false);
    bool send_fade();
    bool take_opened();
    bool adopt(Opening& opening);
    bool start_audio();
    bool unavailable(const char* why, const std::string& error);
    void lost(const char* why, bool sdl_failed = true);
    bool ready();
    const int16_t* gained(const int16_t* lr, size_t frames);
    bool send(const int16_t* lr, size_t frames);
    void take_card();  // its buffer in this stream's frames, and the band it can play

    std::string wanted_;  // the device asked for by name ("": the default)
    std::string device_;  // the device asked for by name and found ("": the default)
    SDL_AudioStream* stream_ = nullptr;  // null while there is no device to play on
    bool audio_up_ = false;   // SDL's audio subsystem is started (and is this object's to stop)
    bool fallback_ = false;   // the device asked for by name was lost (or not there): the default until it is back
    bool exact_ = true;       // the device playing has the very name asked for (not that of another port)
    bool change_ = false;     // another device was asked for (set_device) and isn't being opened yet
    bool warned_ = false;     // having no device was said (once, until one plays again)
    bool fresh_ = true;       // the stream was just opened: its queue is still to be primed
    bool ramp_ = true;        // and the first sound put to it faded in
    std::vector<int16_t> ramped_;
    unsigned silent_ = 0;     // looks in a row that found the card not asking
    uint32_t alive_seen_ = 0;
    float gain_ = 1.0f;          // the volume asked for (0 muted)
    float gain_applied_ = 1.0f;  // the volume the last frame put was given: the next frames ramp from it to gain_
    std::vector<int16_t> gained_;
    AudioShape shape_;
    AudioShaper shaper_;
    std::vector<int16_t> shaped_;
    AudioBandLimit band_limit_;  // what a low-rate card can't play, taken out last (send)
    size_t primed_ = 0;       // what put() was last asked to prime the queue to
    // put()'s own: the card's requests as it last saw them, since when there were none, and when it was last called.
    uint32_t requests_seen_ = 0;
    uint64_t still_since_ = 0, put_at_ = 0;
    std::chrono::steady_clock::time_point retry_at_{}, checked_{}, wanted_checked_{};
    std::vector<std::string> notes_;
    std::unique_ptr<Pulls> pulls_;
    std::unique_ptr<Opening> opening_;
    std::vector<std::unique_ptr<Opening>> given_up_;  // no longer wanted while it opened (rest)
    struct Closing;  // a stream being closed, on a thread of its own (audio.cpp)
    std::vector<std::unique_ptr<Closing>> closing_;
    size_t device_frames_ = 0;
    std::array<int16_t, 2> last_{};  // the last frame put
    bool started_ = false;
    unsigned rate_ = 0;
    double smoothed_ms_ = kTargetMs, ratio_ = 1.0;  // the guest thread's own
    std::vector<int16_t> silence_;
    // The device the stream plays on (SDL's id; 0 with none). A device chosen by name and unplugged goes on taking the
    // sound and dropping it (SDL's zombie device), so its card never stops asking: SDL says so only by an event
    // (audio.cpp's removal_watch). Bit 32 records removal of the ID in the low word.
    std::atomic<uint64_t> device_state_{0};
    // The devices removed since the last opening began: one removed between its opening and its being played on isn't
    // device_state_'s yet, and SDL says it only once (adopt).
    std::mutex removed_mutex_;
    std::vector<uint32_t> removed_;
    std::mutex stats_mutex_;
    uint64_t sum_us_ = 0;
    uint32_t max_us_ = 0, pushes_ = 0, empty_ = 0, dropped_ = 0;
    std::atomic<uint32_t> ratio_ppm_{1000000};
};

// The playback speed for a queue of `smoothed_ms` against `target_ms`: up to
// 0.5% faster when over, slower when under; 0.4% per target's worth of error,
// so 40 ms too much drains in about 10 s.
inline double audio_rate_ratio(double smoothed_ms, double target_ms) {
    if (!std::isfinite(smoothed_ms) || !std::isfinite(target_ms) || target_ms <= 0.0) return 1.0;
    const double err = (smoothed_ms - target_ms) / target_ms;
    return 1.0 + std::clamp(0.004 * err, -0.005, 0.005);
}

// What a volume does to the samples put (AudioOut): `samples` of them at a steady gain of 0 to 1, each rounded to nearest
// (ties to even).
void scale_samples(const int16_t* from, int16_t* to, size_t samples, float gain);

// ---- The threads that make sound ----
enum class AudioThread {
    mixer,   // wakes on time and does little: the host's highest priority short of real time (and on Windows the
             // multimedia scheduler's "Pro Audio" class)
    worker,  // makes the sound the mixer waits for (a guest's sound core): above the other threads, below the mixer
};
// For the calling thread. False if the system refused (on Linux without the rights to): it runs on as it was.
bool set_audio_thread_priority(AudioThread role);

// Sleeps until `when`, to within a fraction of a millisecond (on Windows a high-resolution waitable timer: a plain
// sleep there is 1 ms at best, 15.6 ms when the system's timer resolution isn't raised).
void sleep_precisely_until(std::chrono::steady_clock::time_point when);

}  // namespace qilin::host
