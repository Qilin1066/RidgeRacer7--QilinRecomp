#include "qilin/host/audio.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <system_error>
#include <thread>
#include <utility>

#include "qilin/host/device_names.hpp"
#include "qilin/host/display_names.hpp"

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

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
    // (Counted without a lock: the card's thread never waits for the mixer's.)
    PacedCounts counts;
    PlayingDevice card;  // its format, as its requests last had it
    // The card's thread (another for each card the system moves the stream to), and that it is a new one: what it is called
    // is asked for there, as its format is, and kept for take_device_line().
    std::thread::id thread;
    std::mutex name_mutex;
    std::string name;
    std::atomic<bool> new_card{false};
};

// A stream being opened. The system can take half a second and more over it (a Bluetooth headset, a driver waking up), so
// once the game plays it is done on a thread of its own, and the mixer goes on dropping sound until it is there.
struct AudioOut::Opening {
    std::string wanted;        // the device by its name ("": the default)
    unsigned rate = 0;
    OpenFor why = OpenFor::nothing_plays;  // (named_is_back: the default plays, and goes on if the device won't open)
    SDL_AudioStream* stream = nullptr;
    std::string device;        // the one opened, by its name ("": the default)
    bool exact = true;         // by that very name (find_device)
    std::atomic<bool> settled{false};  // opened (the thread's word), or given up (rest's): whichever comes second closes it
    std::string error;         // SDL's, which it keeps apart for each thread
    std::atomic<bool> done{false};
    std::thread thread;
    void run();
    ~Opening() {
        if (thread.joinable()) thread.join();
        if (stream) SDL_DestroyAudioStream(stream);
    }
};

// A stream being closed. SDL waits for the card's thread to end, which is in the driver's hands (that of a headset just
// gone, a fifth of a second and more): the mixer, and with it the game's sound, doesn't wait along.
struct AudioOut::Closing {
    Closing(SDL_AudioStream* s, bool fading) : stream(s), play_out(fading) {
        try {
            thread = std::thread([this] { run(); });
        } catch (const std::system_error&) {
            run();
        }
    }
    ~Closing() { if (thread.joinable()) thread.join(); }
    void run() {
        // (Faded out: what is queued is played first, for a third of a second at most.)
        for (int i = 0; play_out && i < 60 && SDL_GetAudioStreamQueued(stream) > 0; ++i) SDL_Delay(5);
        SDL_DestroyAudioStream(stream);
        done.store(true, std::memory_order_release);
    }
    SDL_AudioStream* const stream;
    const bool play_out;
    std::atomic<bool> done{false};
    std::thread thread;
};

namespace {
// SDL's sound system started and stopped by one thread at a time: the menu's list of devices starts and stops it while
// the mixer opens the output, and SDL's count of its users isn't meant for two threads at once.
std::mutex& sdl_audio_mutex() {
    static std::mutex m;
    return m;
}
bool init_sdl_audio() {
    const std::lock_guard lock(sdl_audio_mutex());
    return SDL_InitSubSystem(SDL_INIT_AUDIO);
}
void quit_sdl_audio() {
    const std::lock_guard lock(sdl_audio_mutex());
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

// The playback devices, two of one name (a pair of the same headset) told apart by a number.
std::vector<std::string> device_names(std::vector<SDL_AudioDeviceID>& ids) {
    std::vector<std::string> names;
    ids.clear();
    int n = 0;
    if (SDL_AudioDeviceID* list = SDL_GetAudioPlaybackDevices(&n)) {
        for (int i = 0; i < n; ++i)
            if (const char* name = SDL_GetAudioDeviceName(list[i])) ids.push_back(list[i]), names.emplace_back(name);
        SDL_free(list);
    }
    number_display_names(names, "Sound device");
    return names;
}
SDL_AudioDeviceID device_named(const std::string& wanted, bool& exact) {
    std::vector<SDL_AudioDeviceID> ids;
    const std::vector<std::string> names = device_names(ids);
    const size_t i = find_device(names, wanted);
    exact = i < names.size() && names[i] == wanted;
    return i < ids.size() ? ids[i] : 0;
}

constexpr uint64_t kDeviceRemoved = uint64_t{1} << 32;
struct StreamLock {
    SDL_AudioStream* const stream;
    const bool locked;
    explicit StreamLock(SDL_AudioStream* s) : stream(s), locked(SDL_LockAudioStream(s)) {}
    ~StreamLock() { if (locked) SDL_UnlockAudioStream(stream); }
};

// The device `stream` plays on, as it is now. While playing only from its own callback, which has the device
// (playing_device.hpp).
PlayingDevice::Format device_of(SDL_AudioStream* stream) {
    SDL_AudioSpec spec{};
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream), &spec, &frames)) return {};
    return {spec.freq, frames, spec.channels};
}
size_t buffer_frames_at_rate(const PlayingDevice::Format& card, unsigned rate) {
    if (!card.known()) return 0;
    return static_cast<size_t>(std::llround(double(card.frames) * double(rate) / double(card.rate)));
}

// Called by SDL on the card's thread before it takes from the stream, with the stream locked (SDL's locks are
// re-entrant, so its queue can be read here). `total` is what it takes, in the stream's own bytes (with a few frames
// of the resampler's margin when the card's rate differs); a queue short of it by more than that margin ran dry.
void SDLCALL on_pull(void* userdata, SDL_AudioStream* stream, int, int total) {
    auto& p = *static_cast<AudioOut::Pulls*>(userdata);
    constexpr int kFrameBytes = 4, kMarginFrames = 32;
    p.alive.fetch_add(1, std::memory_order_relaxed);
    p.card.set(device_of(stream));
    if (const std::thread::id here = std::this_thread::get_id(); p.thread != here) {
        p.thread = here;
        const char* name = SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(stream));
        const std::lock_guard lock(p.name_mutex);
        p.name = name ? name : "";
        p.new_card.store(true, std::memory_order_release);
    }
    p.last_frames.store(static_cast<uint32_t>(std::max(total, 0) / kFrameBytes), std::memory_order_relaxed);
    int short_bytes = 0;
    if (p.expecting.load(std::memory_order_relaxed)) {
        const int queued = SDL_GetAudioStreamQueued(stream);
        if (queued >= 0 && total > queued) short_bytes = total - queued;
    }
    p.counts.add(short_bytes > kMarginFrames * kFrameBytes ? static_cast<uint32_t>(short_bytes / kFrameBytes) : 0);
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

// Samples at a steady gain of 0 to 1, rounded to nearest (ties to even, as lrint).
void scale_samples(const int16_t* from, int16_t* to, size_t samples, float gain) {
    if (gain == 0.0f) {
        std::fill_n(to, samples, int16_t{0});
        return;
    }
    size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64)
    const __m128 g = _mm_set1_ps(gain);
    for (; samples - i >= 8; i += 8) {
        const __m128i s = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + i));
        const __m128i low = _mm_srai_epi32(_mm_unpacklo_epi16(s, s), 16), high = _mm_srai_epi32(_mm_unpackhi_epi16(s, s), 16);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(to + i), _mm_packs_epi32(_mm_cvtps_epi32(_mm_mul_ps(_mm_cvtepi32_ps(low), g)),
                                                                             _mm_cvtps_epi32(_mm_mul_ps(_mm_cvtepi32_ps(high), g))));
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    for (; samples - i >= 8; i += 8) {
        const int16x8_t s = vld1q_s16(from + i);
        const float32x4_t low = vcvtq_f32_s32(vmovl_s16(vget_low_s16(s))), high = vcvtq_f32_s32(vmovl_s16(vget_high_s16(s)));
        vst1q_s16(to + i, vcombine_s16(vqmovn_s32(vcvtnq_s32_f32(vmulq_n_f32(low, gain))), vqmovn_s32(vcvtnq_s32_f32(vmulq_n_f32(high, gain)))));
    }
#endif
    for (; i < samples; ++i) to[i] = static_cast<int16_t>(std::lrint(std::clamp(from[i] * gain, -32768.0f, 32767.0f)));
}

void AudioOut::device_removed(uint32_t which) {
    if (!which) return;
    const std::lock_guard lock(removed_mutex_);
    if (removed_.size() >= 256) removed_.erase(removed_.begin());
    removed_.push_back(which);
    uint64_t expected = which;
    device_state_.compare_exchange_strong(expected, expected | kDeviceRemoved, std::memory_order_relaxed);
}

std::vector<std::string> AudioOut::playback_devices() {
    if (!init_sdl_audio()) return {};
    std::vector<SDL_AudioDeviceID> ids;
    std::vector<std::string> names = device_names(ids);
    quit_sdl_audio();
    return names;
}

AudioOut::AudioOut(unsigned rate, const std::string& device) : wanted_(device), pulls_(std::make_unique<Pulls>()) {
    rate_ = rate;
    // (The first is opened here: nothing plays yet, and the game's start waits for the card's size.)
    retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    if (!start_audio()) return;
    Opening first;
    first.wanted = wanted_, first.rate = rate_;
    first.run();
    adopt(first);
}

bool AudioOut::start_audio() {
    if (audio_up_) return true;
    if (!init_sdl_audio()) return unavailable("SDL's sound can't start", SDL_GetError());
    audio_up_ = true;
    // A failed audio initialization can shut down SDL's event subsystem and clear its watches.
    (void)SDL_AddEventWatch(removal_watch, this);
    return true;
}

// A stream on the device asked for by its name, if it's there now; else on the system's default, which follows the
// system's changes. Not started yet (adopt).
void AudioOut::Opening::run() {
    const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, static_cast<int>(rate)};
    if (!wanted.empty())
        if (const SDL_AudioDeviceID id = device_named(wanted, exact)) {
            stream = SDL_OpenAudioDeviceStream(id, &spec, nullptr, nullptr);
            if (stream) device = wanted;
        }
    // (Connected, but it won't open: the default, as Billy Hatcher's.)
    if (!stream && why != OpenFor::named_is_back) stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (!stream) error = SDL_GetError();
    if (settled.exchange(true) && stream) SDL_DestroyAudioStream(std::exchange(stream, nullptr));
    done.store(true, std::memory_order_release);
}

void AudioOut::set_device(const std::string& name) {
    if (name == wanted_) return;
    wanted_ = name;
    fallback_ = false;
    change_ = true;
    retry_at_ = {};
}

void AudioOut::rest() {
    // (One still being opened isn't waited for: the pause may end meanwhile.)
    if (opening_ && !opening_->settled.exchange(true)) given_up_.push_back(std::move(opening_));
    opening_.reset();
    close_stream();
    device_state_.store(0, std::memory_order_release);
    started_ = false;
    last_ = {};
    pulls_->expecting.store(false, std::memory_order_relaxed);
    retry_at_ = {};
}

// The stream in use closed, aside; `fading`: after a fade, for another that is ready to play on.
void AudioOut::close_stream(bool fading) {
    std::erase_if(given_up_, [](const auto& o) { return o->done.load(std::memory_order_acquire); });
    std::erase_if(closing_, [](const auto& c) { return c->done.load(std::memory_order_acquire); });
    fading = fading && stream_ && started_ && send_fade();
    last_ = {};
    SDL_AudioStream* const stream = std::exchange(stream_, nullptr);
    if (!stream) return;
    (void)SDL_SetAudioStreamGetCallback(stream, nullptr, nullptr);  // (its card's thread counts nothing more for the next)
    closing_.push_back(std::make_unique<Closing>(stream, fading));
}

std::string AudioOut::take_device_line() {
    if (!stream_ || !pulls_->new_card.exchange(false, std::memory_order_acquire)) return {};
    const PlayingDevice::Format card = pulls_->card.get();
    const std::lock_guard lock(pulls_->name_mutex);
    return "sound: playing on \"" + pulls_->name + "\"" + (device_.empty() ? " (the system's default)" : "") + ": " + std::to_string(card.rate) + " Hz, " +
           std::to_string(card.channels) + " channels, " + std::to_string(card.frames) + " frames at a time";
}

void AudioOut::open_aside(OpenFor why) {
    if (opening_) return;
    retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    if (!start_audio()) return;
    {
        const std::lock_guard lock(removed_mutex_);
        removed_.clear();
    }
    opening_ = std::make_unique<Opening>();
    opening_->wanted = fallback_ && why == OpenFor::nothing_plays ? std::string() : wanted_;  // (the one lost isn't asked for at once again)
    opening_->rate = rate_, opening_->why = why;
    if (!stream_) change_ = false;  // (it is opened as now asked for)
    try {
        opening_->thread = std::thread([o = opening_.get()] { o->run(); });
    } catch (const std::system_error&) {
        opening_->run();  // (no thread to be had: here, as it was done before)
    }
}

// What was being opened, once it has: false while there is nothing new.
bool AudioOut::take_opened() {
    if (!opening_ || !opening_->done.load(std::memory_order_acquire)) return false;
    const std::unique_ptr<Opening> opened = std::move(opening_);
    if (opened->thread.joinable()) opened->thread.join();
    if (opened->rate != rate_) {  // (the rate changed meanwhile: again, at the new one)
        retry_at_ = {};
        change_ = change_ || opened->why == OpenFor::another_asked_for;
        return false;
    }
    if (opened->why == OpenFor::another_asked_for && stream_) {
        if (!opened->stream) {
            notes_.push_back("sound: the device asked for can't be opened (" + opened->error + "): the one in use plays on");
            return false;
        }
        close_stream(true);
        fallback_ = false;
    }
    if (opened->why == OpenFor::named_is_back) {
        // (There but refusing to open: the default goes on, and it isn't tried every three seconds.)
        if (!opened->stream) {
            wanted_checked_ = std::chrono::steady_clock::now() + std::chrono::seconds(57);
            return false;
        }
        close_stream(true);
        fallback_ = false;
        warned_ = true;  // (so that playing on it again is said)
    }
    if (stream_) return false;
    return adopt(*opened);
}

// The stream just opened becomes the one played on. False, and said once, if there is none, or it won't start: tried
// again in three seconds.
bool AudioOut::adopt(Opening& opening) {
    using namespace std::chrono;
    stream_ = std::exchange(opening.stream, nullptr);
    device_ = opening.device, exact_ = opening.exact;
    if (!stream_) return unavailable("there is no sound output device", opening.error);
    const SDL_AudioDeviceID opened = SDL_GetAudioStreamDevice(stream_);
    bool gone = false;  // (removed since it was opened, a whole pause ago maybe: the next ready() leaves it)
    {
        const std::lock_guard lock(removed_mutex_);
        gone = std::find(removed_.begin(), removed_.end(), opened) != removed_.end();
        device_state_.store(opened | (gone ? kDeviceRemoved : 0), std::memory_order_release);
    }
    // The card's buffer, in this stream's frames: what it takes at a time until it has said.
    device_frames_ = 0;
    pulls_->card.set(device_of(stream_));  // (just opened)
    take_card();
    pulls_->last_frames.store(0, std::memory_order_relaxed);
    pulls_->expecting.store(false, std::memory_order_relaxed);
    started_ = false;
    pulls_->thread = {};
    if (!SDL_SetAudioStreamGetCallback(stream_, on_pull, pulls_.get()) ||
        !SDL_ResumeAudioStreamDevice(stream_)) {
        unavailable("the sound output device won't start", SDL_GetError());
        device_state_.store(0, std::memory_order_release);
        close_stream();
        return false;
    }
    fresh_ = ramp_ = true;
    silent_ = 0;
    checked_ = steady_clock::now();
    alive_seen_ = pulls_->alive.load(std::memory_order_relaxed);
    smoothed_ms_ = kTargetMs, ratio_ = 1.0;
    ratio_ppm_.store(1000000, std::memory_order_relaxed);
    if (warned_ && !gone) notes_.push_back("sound: playing again, on " + (device_.empty() ? std::string("the system's default device") : "\"" + device_ + "\""));
    if (!gone) warned_ = false;
    return true;
}

bool AudioOut::unavailable(const char* why, const std::string& error) {
    if (!warned_)
        notes_.push_back(std::string("sound: ") + why + " (" + error + "): the game goes on without sound, and it is tried again every few seconds");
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
    close_stream();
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
        // (The default device changed, or its buffer: SDL moves the stream, and the size kept here was still the old
        // one's, too little queued for a headset with a larger buffer.)
        if (const SDL_AudioDeviceID on = SDL_GetAudioStreamDevice(stream_)) {
            uint64_t was = device_state_.load(std::memory_order_relaxed);
            const bool moved_on = !(was & kDeviceRemoved) && static_cast<uint32_t>(was) != on;
            if (moved_on) device_state_.compare_exchange_strong(was, on, std::memory_order_relaxed);
            const size_t before = device_frames_;
            take_card();
            if (moved_on || before != device_frames_) pulls_->last_frames.store(0, std::memory_order_relaxed);  // (until the new one has asked)
        }
        const uint32_t alive = pulls_->alive.load(std::memory_order_relaxed);
        const bool moved = alive != alive_seen_;
        alive_seen_ = alive;
        // (A long time since the last look: this thread didn't run either, the game paused or the PC asleep: not the card's fault.)
        if (moved || since > seconds(2)) silent_ = 0;
        else if (++silent_ >= (device_.empty() ? kSilentLooksOnDefault : kSilentLooks)) lost("stopped taking sound (unplugged?)", false);
    }
    // (Before the look for a device by name below, which would open the one just asked for too.)
    if (stream_ && change_ && !opening_) {
        change_ = false;
        wanted_checked_ = now;
        open_aside(OpenFor::another_asked_for);
    }
    // On the default while the device chosen by name is away (lost, or not there at the start): looked for every three
    // seconds and gone back to once it is there again, where the default was kept until the game was restarted.
    // (So is one of the very name, where that of another port was taken for it: two headsets of a kind.)
    if (stream_ && !opening_ && !wanted_.empty() && (device_.empty() || !exact_) && now - wanted_checked_ >= seconds(3)) {
        wanted_checked_ = now;
        bool exact = false;
        if (device_named(wanted_, exact) && (device_.empty() || exact)) open_aside(OpenFor::named_is_back);  // (the default plays on until it has opened)
    }
    if (!stream_ && !opening_ && now >= retry_at_) open_aside(OpenFor::nothing_plays);
    take_opened();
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
    shaper_.set(shape_);
    if (!shaper_.idle()) {
        shaped_.assign(lr, lr + frames * 2);
        shaper_.set_rate(rate_);
        shaper_.process(shaped_.data(), frames);
        lr = shaped_.data();
    }
    if (gain_ == 1.0f && gain_applied_ == 1.0f) return lr;
    gained_.resize(frames * 2);
    const size_t ramp = std::max<size_t>(1, rate_ / 100);
    const float from = gain_applied_, to = gain_;
    const size_t ramped = from != to ? std::min(ramp, frames) : 0;
    for (size_t i = 0; i < ramped; ++i) {
        const float g = from + (to - from) * static_cast<float>(i + 1) / static_cast<float>(ramp);
        for (size_t k = 0; k < 2; ++k) gained_[2 * i + k] = static_cast<int16_t>(std::lrint(std::clamp(lr[2 * i + k] * g, -32768.0f, 32767.0f)));
    }
    scale_samples(lr + 2 * ramped, gained_.data() + 2 * ramped, 2 * (frames - ramped), to);
    gain_applied_ = frames >= ramp ? to : from + (to - from) * static_cast<float>(frames) / static_cast<float>(ramp);
    return gained_.data();
}

// The card as its own thread last had it, for the rate it is given sound at now: its buffer, in this stream's frames, and
// the band it can play (AudioBandLimit).
void AudioOut::take_card() {
    const PlayingDevice::Format card = pulls_->card.get();
    if (const size_t frames = buffer_frames_at_rate(card, rate_)) device_frames_ = frames;
    if (card.rate > 0) band_limit_.set(rate_, static_cast<unsigned>(card.rate));
}
bool AudioOut::send(const int16_t* lr, size_t frames) {
    return SDL_PutAudioStreamData(stream_, band_limit_.process(lr, frames, 2), static_cast<int>(frames * 4));
}

AudioOut::~AudioOut() {
    if (audio_up_) SDL_RemoveEventWatch(removal_watch, this);
    opening_.reset();  // (waited for)
    given_up_.clear();
    closing_.clear();
    if (stream_) SDL_DestroyAudioStream(stream_);
    if (audio_up_) quit_sdl_audio();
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
        if (stream_) take_card();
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
            if (!send(silence_.data(), silence_.size() / 2)) return lost("can't be given sound");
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
    if (!send(gained(lr, frames), frames)) lost("can't be given sound");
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
        const int queued = SDL_GetAudioStreamQueued(stream_);
        if (queued < 0) return "can't say what it has queued";
        size_t queued_frames = static_cast<size_t>(queued) / 4;
        // The card takes nothing: SDL holds it while a new default one opens (a Bluetooth headset, for a second or two).
        // All that came meanwhile stayed queued, and the sound was late by as long for seconds after: only the newest is kept.
        constexpr uint64_t kHeldMs = 250;
        const uint64_t now = SDL_GetTicks();
        const uint32_t requests = pulls_->alive.load(std::memory_order_relaxed);
        if (std::exchange(requests_seen_, requests) != requests || now - put_at_ > kHeldMs) still_since_ = now;
        put_at_ = now;
        if (now - still_since_ >= kHeldMs && queued_frames > primed_) {
            if (!SDL_ClearAudioStream(stream_)) return "can't let go of late sound";
            queued_frames = 0;
            prime_frames = std::max(prime_frames, primed_);
        }
        if (queued_frames + frames < prime_frames) {
            silence_.assign((prime_frames - queued_frames - frames) * 2, 0);
            if (!send(silence_.data(), silence_.size() / 2))
                return "can't be given priming silence";
        }
        if (frames) lr = gained(lr, frames);
        // A device just opened begins with silence, and the block that is there by then is any: faded in, over 5.3 ms.
        if (frames && std::exchange(ramp_, false)) {
            ramped_.assign(lr, lr + frames * 2);
            const size_t ramp = std::min(frames, std::max(size_t{1}, size_t(rate_) * 256 / 48000));
            for (size_t i = 0; i < ramp * 2; ++i) ramped_[i] = static_cast<int16_t>(ramped_[i] * (double(i / 2 + 1) / double(ramp)));
            lr = ramped_.data();
        }
        if (frames && !send(lr, frames)) return "can't be given sound";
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
    if (stream_ && !send_fade()) lost("can't be given sound");
    last_ = {};
}

// From the last frame put down to silence.
bool AudioOut::send_fade() {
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
    return send(silence_.data(), silence_.size() / 2);
}

AudioOut::PacedStats AudioOut::take_paced_stats() { return pulls_->counts.take(); }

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
