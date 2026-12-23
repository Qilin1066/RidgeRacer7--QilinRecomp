#include "qilin/host/audio.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace qilin::host {

// What the card's thread sees of its requests (on_pull), for put() and take_paced_stats().
struct AudioOut::Pulls {
    std::atomic<bool> expecting{false};  // sound is being put: the queue running dry is an underrun
    std::atomic<uint32_t> last_frames{0};
    std::atomic<uint32_t> alive{0};  // every request, never taken back to 0: a card that stops asking has stopped
    std::mutex mutex;
    PacedStats stats;
};

namespace {
constexpr uint64_t kDeviceRemoved = uint64_t{1} << 32;
struct StreamLock {
    SDL_AudioStream* const stream;
    const bool locked;
    explicit StreamLock(SDL_AudioStream* s) : stream(s), locked(SDL_LockAudioStream(s)) {}
    ~StreamLock() { if (locked) SDL_UnlockAudioStream(stream); }
};

size_t buffer_frames_at_rate(SDL_AudioDeviceID device, unsigned rate) {
    SDL_AudioSpec card{};
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(device, &card, &frames) || card.freq <= 0 || frames <= 0) return 0;
    return static_cast<size_t>(std::llround(double(frames) * double(rate) / double(card.freq)));
}

// Called by SDL on the card's thread before it takes from the stream, with the stream locked (SDL's locks are
// re-entrant, so its queue can be read here). `total` is what it takes, in the stream's own bytes (with a few frames
// of the resampler's margin when the card's rate differs); a queue short of it by more than that margin ran dry.
void SDLCALL on_pull(void* userdata, SDL_AudioStream* stream, int, int total) {
    auto& p = *static_cast<AudioOut::Pulls*>(userdata);
    constexpr int kFrameBytes = 4, kMarginFrames = 32;
    p.alive.fetch_add(1, std::memory_order_relaxed);
    p.last_frames.store(static_cast<uint32_t>(std::max(total, 0) / kFrameBytes), std::memory_order_relaxed);
    int short_bytes = 0;
    if (p.expecting.load(std::memory_order_relaxed)) {
        const int queued = SDL_GetAudioStreamQueued(stream);
        if (queued >= 0 && total > queued) short_bytes = total - queued;
    }
    const std::lock_guard lock(p.mutex);
    ++p.stats.pulls;
    if (short_bytes > kMarginFrames * kFrameBytes) {
        ++p.stats.underruns;
        p.stats.short_frames += static_cast<uint64_t>(short_bytes / kFrameBytes);
    }
}
// SDL_EVENT_AUDIO_DEVICE_REMOVED: SDL keeps a removed device's streams going (a "zombie" that takes the sound and drops
// it), so the card's requests never stop for ready() to see; SDL says so only with this event, which may come on any
// thread: it only sets a flag here.
bool SDLCALL removal_watch(void* self, SDL_Event* event) {
    if (event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED && !event->adevice.recording)
        static_cast<AudioOut*>(self)->device_removed(event->adevice.which);
    return true;
}
}  // namespace

void AudioOut::device_removed(uint32_t which) {
    if (!which) return;
    uint64_t expected = which;
    device_state_.compare_exchange_strong(expected, expected | kDeviceRemoved, std::memory_order_relaxed);
}

std::vector<std::string> AudioOut::playback_devices() {
    std::vector<std::string> names;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return names;
    int n = 0;
    if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
        for (int i = 0; i < n; ++i)
            if (const char* name = SDL_GetAudioDeviceName(ids[i])) names.emplace_back(name);
        SDL_free(ids);
    }
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    return names;
}

AudioOut::AudioOut(unsigned rate, const std::string& device) : wanted_(device), pulls_(std::make_unique<Pulls>()) {
    rate_ = rate;
    open();
}

// A stream on the device asked for by its name, if it's there now (and wasn't lost: fallback_); else on the system's
// default, which follows the system's changes. False, and said once, if there is none: tried again in three seconds.
bool AudioOut::open() {
    using namespace std::chrono;
    retry_at_ = steady_clock::now() + seconds(3);
    if (!audio_up_) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return unavailable("SDL's sound can't start");
        audio_up_ = true;
        // A failed audio initialization can shut down SDL's event subsystem and clear its watches.
        (void)SDL_AddEventWatch(removal_watch, this);
    }
    const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, static_cast<int>(rate_)};
    SDL_AudioDeviceID id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    device_.clear();
    if (!wanted_.empty() && !fallback_) {
        int n = 0;
        if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
            for (int i = 0; i < n; ++i)
                if (const char* name = SDL_GetAudioDeviceName(ids[i]); name && wanted_ == name) id = ids[i], device_ = wanted_;
            SDL_free(ids);
        }
    }
    stream_ = SDL_OpenAudioDeviceStream(id, &spec, nullptr, nullptr);
    if (!stream_ && id != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) {  // (connected, but it won't open: the default, as Billy Hatcher's)
        device_.clear();
        stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    }
    if (!stream_) return unavailable("there is no sound output device");
    const SDL_AudioDeviceID opened = SDL_GetAudioStreamDevice(stream_);
    device_state_.store(opened, std::memory_order_release);
    // The card's buffer, in this stream's frames: what it takes at a time until it has said.
    device_frames_ = buffer_frames_at_rate(opened, rate_);
    pulls_->last_frames.store(0, std::memory_order_relaxed);
    pulls_->expecting.store(false, std::memory_order_relaxed);
    started_ = false;
    if (!SDL_SetAudioStreamGetCallback(stream_, on_pull, pulls_.get()) ||
        !SDL_ResumeAudioStreamDevice(stream_)) {
        unavailable("the sound output device won't start");
        device_state_.store(0, std::memory_order_release);
        SDL_DestroyAudioStream(stream_);
        stream_ = nullptr;
        return false;
    }
    fresh_ = true;
    silent_ = 0;
    checked_ = steady_clock::now();
    alive_seen_ = pulls_->alive.load(std::memory_order_relaxed);
    smoothed_ms_ = kTargetMs, ratio_ = 1.0;
    ratio_ppm_.store(1000000, std::memory_order_relaxed);
    if (warned_) notes_.push_back("sound: playing again, on " + (device_.empty() ? std::string("the system's default device") : "\"" + device_ + "\""));
    warned_ = false;
    return true;
}

bool AudioOut::unavailable(const char* why) {
    if (!warned_)
        notes_.push_back(std::string("sound: ") + why + " (" + SDL_GetError() + "): the game goes on without sound, and it is tried again every few seconds");
    warned_ = true;
    return false;
}

// The stream is no use any more (a call of SDL's failed on it, or its card stopped asking): closed, and another is
// opened at the next put or push, on the system's default if this one's device was chosen by name.
// `sdl_failed`: a call of SDL's said why (SDL's error is then that); otherwise SDL's last error is another thing's, not said.
void AudioOut::lost(const char* why, bool sdl_failed) {
    notes_.push_back("sound: " + (device_.empty() ? std::string("the output") : "\"" + device_ + "\"") + " " + why +
                     (sdl_failed ? std::string(" (") + SDL_GetError() + ")" : std::string()) +
                     (device_.empty() ? ": opening it again" : ": opening the system's default device"));
    device_state_.store(0, std::memory_order_release);
    if (stream_) SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
    started_ = false;
    pulls_->expecting.store(false, std::memory_order_relaxed);
    pulls_->last_frames.store(0, std::memory_order_relaxed);
    device_frames_ = 0;
    if (!device_.empty()) fallback_ = true;
    device_.clear();
    warned_ = true;  // (so that playing again is said too)
    retry_at_ = {};
}

// Whether there is a stream to play on, looking after it first: a card that has stopped asking for sound for a second
// while sound was being put (unplugged, a Bluetooth headset gone, its driver restarted) is left (SDL moves a stream on
// the default device by itself, but one on a device chosen by name just goes quiet); and with none, one is opened when
// it is time to try again. Nothing here stops the game.
bool AudioOut::ready() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    if (stream_ && (device_state_.load(std::memory_order_relaxed) & kDeviceRemoved))
        lost("was disconnected", false);
    if (stream_ && now - checked_ >= milliseconds(500)) {
        const auto since = now - checked_;
        checked_ = now;
        const uint32_t alive = pulls_->alive.load(std::memory_order_relaxed);
        const bool moved = alive != alive_seen_;
        alive_seen_ = alive;
        // (A long time since the last look: this thread didn't run either, the game paused or the PC asleep: not the card's fault.)
        if (moved || since > seconds(2)) silent_ = 0;
        else if (++silent_ >= 2) lost("stopped taking sound (unplugged?)", false);
    }
    // On the default while the device chosen by name is away (lost, or not there at the start): looked for every three
    // seconds and gone back to once it is there again, where the default was kept until the game was restarted.
    if (stream_ && !wanted_.empty() && device_.empty() && now - wanted_checked_ >= seconds(3)) {
        wanted_checked_ = now;
        bool back = false;
        int n = 0;
        if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
            for (int i = 0; i < n && !back; ++i)
                if (const char* name = SDL_GetAudioDeviceName(ids[i]); name && wanted_ == name) back = true;
            SDL_free(ids);
        }
        if (back) {
            SDL_DestroyAudioStream(stream_);
            stream_ = nullptr;
            device_state_.store(0, std::memory_order_release);
            fallback_ = false;
            warned_ = true;  // (so that playing on it again is said)
            // (There but refusing to open: on the default again, and not tried every three seconds, each a gap.)
            if (open() && device_.empty()) wanted_checked_ = now + seconds(57);
        }
    }
    if (!stream_ && now >= retry_at_) open();
    return stream_ != nullptr;
}

std::vector<std::string> AudioOut::take_notes() { return std::exchange(notes_, {}); }

void AudioOut::stop_device_for_test() {
    if (stream_) SDL_PauseAudioStreamDevice(stream_);
}

// The volume is applied to the frames as they are put, ramped over 10 ms from the last: SDL's stream gain stepped at
// once, a click at every change (muting when the window loses the keyboard clicked at every Alt+Tab).
void AudioOut::set_volume(unsigned percent, bool muted) { gain_ = muted ? 0.0f : static_cast<float>(std::min(percent, 100u)) / 100.0f; }

const int16_t* AudioOut::gained(const int16_t* lr, size_t frames) {
    if (gain_ == 1.0f && gain_applied_ == 1.0f) return lr;
    gained_.resize(frames * 2);
    const size_t ramp = std::max<size_t>(1, rate_ / 100);
    const float from = gain_applied_, to = gain_;
    for (size_t i = 0; i < frames; ++i) {
        const float g = i < ramp && from != to ? from + (to - from) * static_cast<float>(i + 1) / static_cast<float>(ramp) : (i < ramp ? from : to);
        for (size_t k = 0; k < 2; ++k) gained_[2 * i + k] = static_cast<int16_t>(std::lrint(std::clamp(lr[2 * i + k] * g, -32768.0f, 32767.0f)));
    }
    gain_applied_ = frames >= ramp ? to : from + (to - from) * static_cast<float>(frames) / static_cast<float>(ramp);
    return gained_.data();
}

AudioOut::~AudioOut() {
    if (audio_up_) SDL_RemoveEventWatch(removal_watch, this);
    if (stream_) SDL_DestroyAudioStream(stream_);
    if (audio_up_) SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

void AudioOut::push(const int16_t* lr, size_t frames, unsigned rate) {
    if (!frames) return;
    constexpr size_t max_frames = static_cast<size_t>(std::numeric_limits<int>::max()) / 4;
    if (!lr || !rate || rate > 192000 || frames > max_frames) {
        notes_.emplace_back("sound: cannot push an invalid buffer or sample rate");
        return;
    }
    if (rate != rate_) {
        rate_ = rate;  // (a stream opened later is opened at it)
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, static_cast<int>(rate)};
        if (stream_ && (!SDL_ClearAudioStream(stream_) || !SDL_SetAudioStreamFormat(stream_, &spec, nullptr) ||
                        !SDL_SetAudioStreamFrequencyRatio(stream_, 1.0f))) {
            lost("can't change its rate");
        }
        if (stream_) device_frames_ = buffer_frames_at_rate(SDL_GetAudioStreamDevice(stream_), rate_);
        smoothed_ms_ = kTargetMs;
        ratio_ = 1.0;
        ratio_ppm_.store(1000000, std::memory_order_relaxed);
        pulls_->last_frames.store(0, std::memory_order_relaxed);
    }
    if (!ready()) return;
    fresh_ = false;
    int queued = SDL_GetAudioStreamQueued(stream_);
    if (queued < 0) return lost("can't say what it has queued");
    double ms = double(queued) / 4.0 * 1000.0 / double(rate);
    const bool drop = ms > kDropMs;
    if (drop) {
        if (!SDL_ClearAudioStream(stream_)) return lost("can't clear its backlog");
        queued = 0;
        ms = 0, smoothed_ms_ = kTargetMs;
    }
    const bool dry = queued == 0;
    if (dry) {
        // Ran dry (or the start): a cushion of silence first, so the device has
        // the target's worth queued at once rather than gap after small gap.
        const double sound_ms = double(frames) * 1000.0 / double(rate);
        if (sound_ms < kTargetMs) {
            silence_.assign(static_cast<size_t>((kTargetMs - sound_ms) * double(rate) / 1000.0) * 2, 0);
            if (!SDL_PutAudioStreamData(stream_, silence_.data(), static_cast<int>(silence_.size() * 2))) return lost("can't be given sound");
            ms = kTargetMs - sound_ms, smoothed_ms_ = kTargetMs;
        }
    }
    // Smoothed over about 50 pushes (a quarter second at 5 ms each): the drift is slow.
    smoothed_ms_ += (ms - smoothed_ms_) * 0.02;
    const double ratio = audio_rate_ratio(smoothed_ms_, kTargetMs);
    if (std::fabs(ratio - ratio_) >= 0.0001) {  // SDL rebuilds its resampler: not for every push
        if (!SDL_SetAudioStreamFrequencyRatio(stream_, static_cast<float>(ratio))) return lost("can't change its speed");
        ratio_ = ratio;
        ratio_ppm_.store(static_cast<uint32_t>(std::lround(ratio * 1e6)), std::memory_order_relaxed);
    }
    const auto us = static_cast<uint32_t>(ms * 1000.0);
    {
        const std::lock_guard lock(stats_mutex_);
        sum_us_ += us;
        max_us_ = std::max(max_us_, us);
        ++pushes_;
        empty_ += dry;
        dropped_ += drop;
    }
    if (!SDL_PutAudioStreamData(stream_, gained(lr, frames), static_cast<int>(frames * 4))) lost("can't be given sound");
}

AudioOut::Stats AudioOut::take_stats() {
    const std::lock_guard lock(stats_mutex_);
    Stats s;
    s.pushes = std::exchange(pushes_, 0);
    const uint64_t sum = std::exchange(sum_us_, 0);
    s.average_ms = s.pushes ? double(sum) / double(s.pushes) / 1000.0 : 0;
    s.max_ms = std::exchange(max_us_, 0) / 1000.0;
    s.empty = std::exchange(empty_, 0);
    s.dropped = std::exchange(dropped_, 0);
    s.ratio = ratio_ppm_.load(std::memory_order_relaxed) / 1e6;
    return s;
}

void AudioOut::put(const int16_t* lr, size_t frames, size_t prime_frames) {
    constexpr size_t max_frames = static_cast<size_t>(std::numeric_limits<int>::max()) / 4;
    if ((frames && !lr) || frames > max_frames || prime_frames > max_frames) {
        notes_.emplace_back("sound: cannot put a missing or oversized buffer");
        return;
    }
    if (prime_frames) primed_ = prime_frames;
    if (!ready() || (!frames && !prime_frames)) return;
    const auto submit = [&]() -> const char* {
        const StreamLock lock(stream_);
        if (!lock.locked) return "can't lock its stream";
        if (std::exchange(fresh_, false)) prime_frames = std::max(prime_frames, primed_);
        const int queued = prime_frames ? SDL_GetAudioStreamQueued(stream_) : 0;
        if (queued < 0) return "can't say what it has queued";
        const size_t queued_frames = static_cast<size_t>(queued) / 4;
        if (queued_frames + frames < prime_frames) {
            silence_.assign((prime_frames - queued_frames - frames) * 2, 0);
            if (!SDL_PutAudioStreamData(stream_, silence_.data(), static_cast<int>(silence_.size() * 2)))
                return "can't be given priming silence";
        }
        if (frames) lr = gained(lr, frames);
        if (frames && !SDL_PutAudioStreamData(stream_, lr, static_cast<int>(frames * 4))) return "can't be given sound";
        if (frames) {
            last_ = {lr[2 * (frames - 1)], lr[2 * (frames - 1) + 1]};
            if (!started_) {
                started_ = true;
                pulls_->expecting.store(true, std::memory_order_relaxed);
            }
        }
        return nullptr;
    };
    if (const char* reason = submit()) lost(reason);
}

size_t AudioOut::queued_frames() { return queue_depth().value_or(0); }

std::optional<size_t> AudioOut::queue_depth() {
    if (!stream_) return std::nullopt;
    const int queued = SDL_GetAudioStreamQueued(stream_);
    if (queued < 0) {
        lost("can't say what it has queued");
        return std::nullopt;
    }
    return static_cast<size_t>(queued) / 4;
}

size_t AudioOut::pull_frames() const {
    const uint32_t last = pulls_->last_frames.load(std::memory_order_relaxed);
    return last ? last : device_frames_;
}

void AudioOut::fade_out() {
    if (!std::exchange(started_, false)) return;
    pulls_->expecting.store(false, std::memory_order_relaxed);
    const size_t frames = std::max(size_t{1}, (size_t(rate_) * 256 + 24000) / 48000);  // 5.3 ms
    if (last_[0] || last_[1]) {
        silence_.resize(frames * 2);
        const auto fade_sample = [](int16_t sample, double gain) {
            const double scaled = sample * gain;
            const int whole = static_cast<int>(scaled);
            const double fraction = scaled - whole;
            return static_cast<int16_t>(whole + (fraction >= 0.5) - (fraction <= -0.5));
        };
        for (size_t i = 0; i < frames; ++i) {
            const double k = 1.0 - double(i + 1) / double(frames);
            silence_[2 * i] = fade_sample(last_[0], k);
            silence_[2 * i + 1] = fade_sample(last_[1], k);
        }
    } else {
        silence_.assign(frames * 2, 0);
    }
    last_ = {};
    if (stream_ && !SDL_PutAudioStreamData(stream_, silence_.data(), static_cast<int>(silence_.size() * 2))) lost("can't be given sound");
}

AudioOut::PacedStats AudioOut::take_paced_stats() {
    const std::lock_guard lock(pulls_->mutex);
    return std::exchange(pulls_->stats, {});
}

bool set_audio_thread_priority(AudioThread role) {
    const bool mixer = role == AudioThread::mixer;
    bool ok = SDL_SetCurrentThreadPriority(mixer ? SDL_THREAD_PRIORITY_TIME_CRITICAL : SDL_THREAD_PRIORITY_HIGH);
#ifdef _WIN32
    // The multimedia class scheduler: a "Pro Audio" thread isn't starved by the system's busy threads. (Loaded as
    // SDL's own sound thread loads it: avrt.dll is not linked.)
    if (mixer) {
        using SetCharacteristics = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        static const SetCharacteristics set_characteristics = [] {
            // (From System32 only: by name alone, an avrt.dll in the game's or the current folder was loaded first.)
            const HMODULE avrt = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return avrt ? reinterpret_cast<SetCharacteristics>(reinterpret_cast<void*>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"))) : nullptr;
        }();
        DWORD task = 0;
        ok = set_characteristics && set_characteristics(L"Pro Audio", &task) && ok;
    }
#endif
    return ok;
}

void sleep_precisely_until(std::chrono::steady_clock::time_point when) {
    const auto left = when - std::chrono::steady_clock::now();
    if (left <= std::chrono::steady_clock::duration::zero()) return;
    // SDL_DelayNS is a high-resolution waitable timer on Windows, nanosleep elsewhere.
    SDL_DelayNS(static_cast<Uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(left).count()));
}

}  // namespace qilin::host
