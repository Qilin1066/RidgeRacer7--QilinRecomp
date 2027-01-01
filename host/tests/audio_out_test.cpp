// The sound output when there is nothing to play on, and when what it plays on
// stops: the program goes on, says so once, and plays again when it can.
// SDL's "dummy" driver stands for the sound card (it takes sound in real time
// and plays it to nowhere), so no sound card is needed and nothing is heard.
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "qilin/host/audio.hpp"
#include "qilin/host/device_names.hpp"

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}
bool said(const std::vector<std::string>& notes, const char* text) {
    for (const std::string& note : notes)
        if (note.find(text) != std::string::npos) return true;
    return false;
}
// The paced stats since the last read, once the device has asked for samples: SDL's dummy driver asks from its own
// thread, which a computer busy with builds can keep from a core for far longer than a fixed wait. Waits at least
// `at_least_ms`, then until a pull, for up to 30 s (a bound on a hang, not a measure).
qilin::host::AudioOut::PacedStats paced_stats_after(qilin::host::AudioOut& out, Uint32 at_least_ms) {
    SDL_Delay(at_least_ms);
    qilin::host::AudioOut::PacedStats sum = out.take_paced_stats();
    for (const Uint64 until = SDL_GetTicks() + 30'000; sum.pulls == 0 && SDL_GetTicks() < until;) {
        SDL_Delay(5);
        const auto more = out.take_paced_stats();
        sum.pulls += more.pulls, sum.underruns += more.underruns, sum.short_frames += more.short_frames;
    }
    return sum;
}

// Every sample there is, at the volumes the menu has: as the plain arithmetic gives it, and nothing past the end written.
void volume() {
    std::vector<int16_t> all(65536 + 3), got(all.size() + 1, 77);  // (3 more: not a whole number of vectors)
    for (size_t i = 0; i < all.size(); ++i) all[i] = static_cast<int16_t>(static_cast<int>(i & 0xffff) - 32768);
    bool same = true;
    for (unsigned percent = 0; percent <= 100; ++percent) {
        const float gain = static_cast<float>(percent) / 100.0f;
        qilin::host::scale_samples(all.data(), got.data(), all.size(), gain);
        for (size_t i = 0; i < all.size(); ++i) same &= got[i] == static_cast<int16_t>(std::lrint(all[i] * gain));
    }
    check(same && got.back() == 77, "every sample at every volume");
}

// The card's requests counted on one thread as fast as it can and taken on two others: each is taken whole, and none is
// lost. (By the real card's few requests a second a request that comes apart shows once in thousands of runs.)
void paced_counts() {
    using Counts = qilin::host::AudioOut::PacedCounts;
    Counts counts;
    constexpr uint32_t kTakes = 300'000, kShort = 7;  // (every third request is short, by 7)
    std::atomic<bool> stop{false}, whole{true};
    std::atomic<uint64_t> pulls{0}, underruns{0}, frames{0};
    const auto take = [&] {
        const auto s = counts.take();
        // (Three in a row hold one short one.)
        if (s.underruns > s.pulls || s.short_frames != uint64_t{s.underruns} * kShort) whole = false;
        if (s.underruns > s.pulls / 3 + 1 || s.underruns < s.pulls / 3) whole = false;
        pulls += s.pulls, underruns += s.underruns, frames += s.short_frames;
    };
    std::vector<std::thread> takers;
    for (int i = 0; i < 2; ++i)
        takers.emplace_back([&] {
            for (uint32_t k = 0; k < kTakes; ++k) take();
            stop = true;
        });
    uint64_t made = 0;
    while (!stop.load(std::memory_order_relaxed)) {
        if (made - pulls > Counts::kMost / 2) std::this_thread::yield();  // (the takers have no core: none is to reach its most)
        else counts.add(made++ % 3 == 0 ? kShort : 0);
    }
    for (std::thread& t : takers) t.join();
    take();
    check(whole, "a request is taken whole: with its underrun and its frames");
    check(pulls == made && underruns == (made + 2) / 3 && frames == underruns * kShort, "and none is lost or taken twice");
    for (uint32_t i = 0; i < Counts::kMost + 10; ++i) counts.add(0xffffffffu);
    const auto most = counts.take(), none = counts.take();
    check(most.pulls == Counts::kMost && most.underruns == Counts::kMost && most.short_frames == 0xffffffffu &&
              none.pulls == 0 && none.underruns == 0 && none.short_frames == 0, "counts nobody takes stop at their most");
}
}  // namespace

// A device chosen by name, after Windows has given it the number of another port.
void names() {
    using qilin::host::find_device;
    const std::vector<std::string> now{"Speakers (Realtek(R) Audio)", "Headset (2- Pad Audio)", "Headphones (Pad Audio)", "Line (3- Box)", "Line (4- Box)"};
    check(find_device(now, "Headphones (Pad Audio)") == 2 && find_device(now, "Line (4- Box)") == 4, "a device by its very name");
    check(find_device(now, "Headset (Pad Audio)") == 1 && find_device(now, "Headset (3- Pad Audio)") == 1, "one that came back in another port");
    check(find_device(now, "Line (Box)") == now.size() && find_device(now, "Headset (Box)") == now.size() && find_device({}, "Headset") == 0,
          "two that fit, and none: no device");
}

int main() {
    using qilin::host::AudioOut;
    volume();
    names();
    paced_counts();
    constexpr size_t kBlock = 256, kPrime = 1024;
    const std::vector<int16_t> block(kBlock * 2, 1000);
    // No sound system at all (a driver SDL doesn't have): silent, said once, and nothing stops.
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "no-such-driver", SDL_HINT_OVERRIDE);
    {
        AudioOut out(48000);
        check(!out.playing() && !out.queue_depth(), "no sound system: output is silent and has no queue reading");
        check(said(out.take_notes(), "goes on without sound"), "and says so");
        for (int i = 0; i < 20; ++i) out.put(block.data(), kBlock, i == 0 ? kPrime : 0);
        out.set_volume(50);
        out.fade_out();
        check(out.queued_frames() == 0 && !out.playing() && out.take_notes().empty(), "sound put to it is let go, without another word");
        // A sound system appears: found at the next try (every three seconds), and primed as it was asked at the start.
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
        for (int i = 0; i < 600 && !out.playing(); ++i) {
            out.put(block.data(), kBlock);
            SDL_Delay(10);
        }
        check(out.playing(), "a device that appears later is played on");
        check(said(out.take_notes(), "playing again"), "and that is said");
        out.take_paced_stats();
        for (int i = 0; i < 60; ++i) {
            out.put(block.data(), kBlock);
            SDL_Delay(5);
        }
        check(paced_stats_after(out, 0).pulls > 0, "the card takes what is put");
        SDL_Event removed{};
        removed.type = SDL_EVENT_AUDIO_DEVICE_REMOVED;
        removed.adevice.which = out.stream_device_for_test();
        check(SDL_PushEvent(&removed), "post a device removal after recovering from startup failure");
        out.put(block.data(), kBlock);
        check(said(out.take_notes(), "was disconnected"), "recovery installs the device removal watch");
    }
    {
        AudioOut out(48000);
        out.put(nullptr, 0, kBlock);
        for (unsigned i = 0; i < 20; ++i) {
            out.put(nullptr, 0);
            SDL_Delay(10);
        }
        const auto idle = paced_stats_after(out, 0);
        check(idle.pulls > 0 && idle.underruns == 0 && idle.short_frames == 0, "idle probes and a silence-only prime do not count underruns");
        const volatile double zero_target = 0;
        check(qilin::host::audio_rate_ratio(0, zero_target) == 1.0, "an invalid queue target leaves the nominal rate alone");
    }
    {
        // A device asked for by a name nothing has: the system's default.
        AudioOut out(48000, "A device that isn't there");
        check(out.playing() && out.device().empty(), "a device that isn't connected: the system's default");
    }
    {
        // The menu's list of devices starts and stops SDL's sound while outputs open and close on another thread.
        std::atomic<bool> stop{false};
        std::thread lister([&] {
            while (!stop.load()) (void)AudioOut::playback_devices();
        });
        bool all = true;
        for (int i = 0; i < 10; ++i) {
            AudioOut out(48000);
            all &= out.playing();
        }
        stop = true;
        lister.join();
        check(all, "outputs open while another thread lists the devices");
    }
    {
        AudioOut out(48000);
        out.put(block.data(), kBlock);
        std::atomic<bool> coherent{true}, underrun{false};
        const auto sample = [&] {
            const auto stats = out.take_paced_stats();
            if (stats.underruns > stats.pulls || (stats.underruns == 0) != (stats.short_frames == 0)) coherent = false;
            if (stats.underruns) underrun = true;
        };
        std::atomic<bool> stop_reader{false};
        std::thread reader([&] {
            while (!stop_reader.load(std::memory_order_relaxed)) {
                sample();
                std::this_thread::yield();
            }
        });
        for (const auto deadline = SDL_GetTicks() + 30'000; !underrun && SDL_GetTicks() < deadline;) {
            sample();
            SDL_Delay(1);
        }
        stop_reader.store(true, std::memory_order_relaxed);
        reader.join();
        check(underrun, "a card that finds the queue short counts an underrun");  // (30 s: a bound on a hang, not a measure)
        check(coherent, "each stats reader gets complete pull and underrun counts");
    }
    {
        AudioOut out(48000);
        out.stop_device_for_test();
        out.put(block.data(), kBlock);
        const auto before = out.queued_frames();
        check(out.queue_depth() == std::optional{before}, "an available stream reports its exact queue depth");
        out.fade_out();
        const auto faded = out.queued_frames();
        out.fade_out();
        check(faded > before && out.queued_frames() == faded, "a stream fades only once until given new samples");
        const std::vector<int16_t> silence(kBlock * 2, 0);
        out.put(silence.data(), kBlock);
        const auto silent_before = out.queued_frames();
        out.fade_out();
        check(out.queued_frames() == silent_before + kBlock, "a silent stream keeps the duration of the fade block");
    }
    {
        AudioOut out(48000);
        out.stop_device_for_test();
        out.put(nullptr, 1);
        out.put(nullptr, 0, std::numeric_limits<size_t>::max());
        out.push(block.data(), 1, 0);
        out.push(nullptr, 1, 48000);
        out.push(block.data(), std::numeric_limits<size_t>::max(), 48000);
        check(out.queue_depth() == std::optional<size_t>{0} && out.take_notes().size() == 5,
              "invalid input and priming buffers are rejected before touching SDL");
        const std::vector<int16_t> previous(12000, 1);
        out.put(previous.data(), previous.size() / 2);
        const auto before = out.queued_frames();
        out.push(block.data(), kBlock, 44100);
        check(before >= previous.size() / 2 && out.queued_frames() < before,
              "a new sample rate discards samples queued at the previous rate");
        SDL_AudioSpec card{};
        int device_frames = 0;
        const bool have_format = SDL_GetAudioDeviceFormat(out.stream_device_for_test(), &card, &device_frames);
        check(have_format && card.freq > 0 && device_frames > 0 &&
                  out.pull_frames() == static_cast<size_t>(std::llround(double(device_frames) * 44100 / card.freq)),
              "pending requests are measured in the new input rate before the next device callback");
    }
    {
        AudioOut out(48000);
        out.stop_device_for_test();
        const std::vector<int16_t> backlog(2 * 12000, 1000);
        out.put(backlog.data(), backlog.size() / 2);
        out.push(block.data(), kBlock, 48000);
        const auto frames = out.queued_frames();
        check(out.take_stats().dropped == 1 && frames >= 1919 && frames <= 1920,
              "dropping a 250 ms backlog leaves a primed 40 ms queue");
    }
    {
        AudioOut out(48000);
        constexpr uint32_t pushes = 2000;
        std::atomic<bool> done{false};
        std::thread producer([&] {
            for (uint32_t i = 0; i < pushes; ++i) out.push(block.data(), kBlock, 48000);
            done = true;
        });
        uint32_t observed = 0;
        bool coherent = true;
        const auto sample = [&] {
            const auto stats = out.take_stats();
            observed += stats.pushes;
            coherent &= stats.average_ms <= stats.max_ms && stats.dropped <= stats.empty && stats.empty <= stats.pushes &&
                        (stats.pushes != 0 || stats.max_ms == 0);
        };
        while (!done.load()) {
            sample();
            std::this_thread::yield();
        }
        producer.join();
        sample();
        check(coherent && observed == pushes, "concurrent stats reads keep samples and their counts in the same batch");
    }
    {
        // A device that stops asking for sound (unplugged) is left for the default, while the game puts on.
        AudioOut out(48000);
        check(out.playing(), "a device at the start");
        out.take_notes();
        for (int i = 0; i < 240; ++i) {  // 1.2 s of a live device
            out.put(block.data(), kBlock, i == 0 ? kPrime : 0);
            SDL_Delay(5);
        }
        check(out.playing() && out.take_notes().empty(), "a playing device isn't taken for lost");
        out.stop_device_for_test();
        std::vector<std::string> notes;
        for (int i = 0; i < 800 && !said(notes, "playing again"); ++i) {  // (the next is opened on a thread of its own)
            const Uint64 before = SDL_GetTicks();
            out.put(nullptr, 0);
            if (SDL_GetTicks() - before > 1000) ++g_failures, std::puts("FAIL a put waited for the device to open");
            for (std::string& note : out.take_notes()) notes.push_back(std::move(note));
            SDL_Delay(5);
        }
        check(said(notes, "stopped taking sound"), "a device that goes silent is noticed within a few seconds");
        check(said(notes, "playing again") && out.playing(), "and another is opened in its place");
        out.take_paced_stats();
        check(paced_stats_after(out, 300).pulls > 0, "the new device asks for samples");
        out.stop_device_for_test();
        const auto restored = out.queued_frames();
        out.fade_out();
        check(out.queued_frames() == restored, "a replacement device does not fade samples from the old stream");
    }
    {
        // A device that goes on asking for sound once it is gone (SDL's zombie device, which a device chosen by name and
        // unplugged becomes): only SDL's removal event says so, and it is left for the default all the same.
        AudioOut out(48000);
        out.take_notes();
        for (int i = 0; i < 40; ++i) {
            out.put(block.data(), kBlock, i == 0 ? kPrime : 0);
            SDL_Delay(5);
        }
        const uint32_t device = out.stream_device_for_test();
        check(device != 0, "the stream's device is known");
        SDL_Event other{};
        other.type = SDL_EVENT_AUDIO_DEVICE_REMOVED;
        other.adevice.which = device + 1000;
        SDL_PushEvent(&other);
        out.put(block.data(), kBlock);
        check(out.playing() && out.take_notes().empty(), "another device removed changes nothing");
        SDL_Event removed{};
        removed.type = SDL_EVENT_AUDIO_DEVICE_REMOVED;
        removed.adevice.which = device;
        SDL_PushEvent(&removed);
        out.put(block.data(), kBlock);
        std::vector<std::string> notes = out.take_notes();
        for (int i = 0; i < 100 && !said(notes, "playing again"); ++i) {
            SDL_Delay(5);
            out.put(nullptr, 0);
            for (std::string& note : out.take_notes()) notes.push_back(std::move(note));
        }
        check(said(notes, "was disconnected"), "a device SDL says was removed is noticed at once, though it still asks");
        check(said(notes, "playing again") && out.playing(), "and another is opened in its place");
        out.take_notes();
        if (out.stream_device_for_test() != device) {
            SDL_PushEvent(&removed);
            out.put(block.data(), kBlock);
            check(out.playing() && out.take_notes().empty(), "a late removal event leaves the replacement device alone");
        }
    }
    {
        // Another device asked for while the game plays; and a long pause, in which there is none.
        const std::vector<std::string> devices = AudioOut::playback_devices();
        check(!devices.empty(), "the dummy device has a name");
        AudioOut out(48000);
        out.put(block.data(), kBlock, kPrime);
        bool silent = false;
        const auto play_until = [&](auto done) {
            for (const Uint64 end = SDL_GetTicks() + 10'000; SDL_GetTicks() < end; SDL_Delay(5)) {
                if (done()) return true;  // (asked once: what is told is told only once)
                out.put(block.data(), kBlock);
                silent |= !out.playing();
            }
            return false;
        };
        std::string line;
        check(play_until([&] { return !(line = out.take_device_line()).empty(); }) && line.find(devices[0]) != std::string::npos &&
                  line.find("48000 Hz") != std::string::npos,
              "what is played on is told, by its name and rate");
        check(out.take_device_line().empty(), "once");
        out.take_notes();
        std::vector<uint32_t> played_on{out.stream_device_for_test()};
        const auto look = [&] {
            if (const uint32_t on = out.stream_device_for_test(); on && on != played_on.back()) played_on.push_back(on);
        };
        out.set_device(devices[0]);
        check(out.changing() && play_until([&] { return look(), !out.changing() && out.device() == devices[0]; }), "another device is gone over to");
        for (const Uint64 end = SDL_GetTicks() + 200; SDL_GetTicks() < end; SDL_Delay(5)) out.put(block.data(), kBlock), look();
        check(played_on.size() == 2 && out.take_notes().empty(), "opened once, with no word of playing again");
        check(!silent, "the one before it plays on until then");
        check(play_until([&] { return !out.take_device_line().empty(); }), "and the new one is told");
        out.set_device("A device that isn't there");
        check(play_until([&] { return !out.changing() && out.device().empty(); }) && !silent, "one that isn't there: the system's default");
        out.take_notes();
        out.rest();
        check(!out.playing() && !out.queue_depth(), "at rest no device is open");
        out.put(block.data(), kBlock, kPrime);
        check(play_until([&] { return out.playing(); }) && out.take_notes().empty(), "the next put opens it again, and nothing was wrong");
        out.take_paced_stats();
        check(play_until([&] { return out.take_paced_stats().pulls > 0; }), "and it plays");
    }
    {
        // A device unplugged after it was opened and before it is played on (the game paused between the two): SDL says so
        // once, and it is left for the default.
        AudioOut out(48000);
        out.put(block.data(), kBlock, kPrime);
        const uint32_t before = out.stream_device_for_test();
        out.take_notes();
        out.set_device(AudioOut::playback_devices().at(0));
        out.put(block.data(), kBlock);  // (its opening begins)
        for (uint32_t i = 1; i <= 128; ++i) out.device_removed(before + i);  // (its number isn't known out here: among the next)
        std::vector<std::string> notes;
        for (const Uint64 end = SDL_GetTicks() + 2'000; SDL_GetTicks() < end && !said(notes, "playing again"); SDL_Delay(5)) {
            out.put(block.data(), kBlock);
            for (std::string& note : out.take_notes()) notes.push_back(std::move(note));
        }
        check(said(notes, "was disconnected") && said(notes, "playing again, on the system's default") && out.device().empty(),
              "a device removed between its opening and its first sound is left for the default");
    }
    {
        // What the cards themselves are given as the game goes over to another device, and after a long pause: no step
        // between neighbouring samples larger than a fade's. (Up to four times: on a busy computer this thread comes too late now
        // and then, and a card that ran dry has steps of its own.)
        struct Heard {
            std::mutex mutex;
            std::vector<float> left;
            static void SDLCALL listen(void* self, const SDL_AudioSpec* spec, float* data, int bytes) {
                Heard& h = *static_cast<Heard*>(self);
                const std::lock_guard lock(h.mutex);
                for (size_t i = 0; i < static_cast<size_t>(bytes) / sizeof(float); i += static_cast<size_t>(spec->channels)) h.left.push_back(data[i]);
            }
            float last() {
                const std::lock_guard lock(mutex);
                return left.empty() ? -1.0f : left.back();
            }
            float step() {
                const std::lock_guard lock(mutex);
                float most = 0;
                for (size_t i = 1; i < left.size(); ++i) most = std::max(most, std::fabs(left[i] - left[i - 1]));
                return most;
            }
        };
        const std::vector<int16_t> loud(kBlock * 2, 16000);
        constexpr float kLoud = 16000.0f / 32768.0f, kStep = kLoud / 200;
        bool plays = false, takes_over = false, faded_out = false, faded_in = false;
        for (int round = 0; round < 4 && !(plays && takes_over && faded_out && faded_in); ++round) {
            Heard old, back;  // (before the output, whose cards' threads write to them)
            AudioOut out(48000);
            const auto play_until = [&](auto done) {
                for (const Uint64 end = SDL_GetTicks() + 3'000; SDL_GetTicks() < end; SDL_Delay(5)) {
                    if (done()) return true;
                    while (out.queued_frames() < 4800 && out.playing()) out.put(loud.data(), kBlock);
                    out.put(nullptr, 0);
                }
                return false;
            };
            out.put(loud.data(), kBlock, kPrime);
            const SDL_AudioDeviceID first = out.stream_device_for_test();
            plays = SDL_SetAudioPostmixCallback(first, Heard::listen, &old) && play_until([&] { return old.last() > kLoud * 0.99f; });
            out.set_device(AudioOut::playback_devices().at(0));
            takes_over = play_until([&] { return !out.changing() && out.stream_device_for_test() != first; });
            faded_out = play_until([&] { return old.last() == 0; }) && old.step() < kStep;
            out.fade_out();
            out.rest();
            out.put(loud.data(), kBlock, 9600);  // (a fifth of a second of silence first, to listen from the start)
            for (const Uint64 end = SDL_GetTicks() + 3'000; !out.playing() && SDL_GetTicks() < end; SDL_Delay(1)) out.put(loud.data(), kBlock);
            faded_in = out.playing() && SDL_SetAudioPostmixCallback(out.stream_device_for_test(), Heard::listen, &back) &&
                       play_until([&] { return back.last() > kLoud * 0.99f; }) && back.step() < kStep;
            if (!faded_out || !faded_in)
                std::printf("     round %d: the one left ends at %f, its largest step %f; the one opened at %f, %f\n", round + 1, double(old.last()), double(old.step()),
                            double(back.last()), double(back.step()));
        }
        check(plays, "the first device plays");
        check(takes_over, "another takes over");
        check(faded_out, "the one left is faded out");
        check(faded_in, "and the one opened after a pause is faded in");
    }
    {
        // SDL waits for two of the card's buffers, and for its thread, as it closes one (a quarter of a second here): the put
        // that finds its device gone doesn't.
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "8192");
        Uint64 fastest = UINT64_MAX;
        for (int i = 0; i < 3; ++i) {
            AudioOut out(48000);
            out.put(block.data(), kBlock, kPrime);
            SDL_Delay(20);
            out.device_removed(out.stream_device_for_test());
            const Uint64 from = SDL_GetTicks();
            out.put(block.data(), kBlock);
            fastest = std::min(fastest, SDL_GetTicks() - from);
        }
        SDL_ResetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES);
        std::printf("     the put that lost its device: %d ms\n", static_cast<int>(fastest));
        check(fastest < 50, "a put doesn't wait for a device to close");
    }
    {
        // SDL opens a new default device with the old one held, for as long as that takes (a Bluetooth headset): the mixer
        // mustn't wait for it, nor take the output for lost. (Here a second stream on the same device whose mix takes 1.8 s:
        // SDL holds the device meanwhile.)
        AudioOut out(48000);
        out.put(block.data(), kBlock, 2400);
        const auto play_for = [&](Uint64 ms) {  // the longest put
            Uint64 longest = 0;
            for (const Uint64 end = SDL_GetTicks() + ms; SDL_GetTicks() < end; SDL_DelayPrecise(5'000'000)) {
                const Uint64 from = SDL_GetTicks();
                out.put(block.data(), kBlock);
                longest = std::max(longest, SDL_GetTicks() - from);
            }
            return longest;
        };
        play_for(400);
        out.take_notes();
        static std::atomic<bool> held{false};
        SDL_AudioStream* other = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr, nullptr, nullptr);
        check(other && SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(other), [](void*, const SDL_AudioSpec*, float*, int) {
                  if (!held.exchange(true)) SDL_Delay(1800);
              }, nullptr) && SDL_ResumeAudioStreamDevice(other), "a second stream on the device");
        const Uint64 longest = play_for(2100);
        std::printf("     a device held for 1.8 s: the longest put %d ms\n", static_cast<int>(longest));
        check(held.load() && longest <= 700, "a put doesn't wait for a device SDL holds");
        const size_t left = out.queued_frames();
        std::printf("     %d ms queued after it\n", static_cast<int>(left / 48));
        check(left < 48 * 300, "and what came meanwhile isn't played late");
        check(out.playing() && out.take_notes().empty(), "and the device isn't taken for lost");
        SDL_DestroyAudioStream(other);
    }
    std::printf("audio_out_test: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
