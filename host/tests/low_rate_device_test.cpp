// AudioOut on a sound device of 16 kHz (a Bluetooth headset in its call mode), which SDL's dummy driver can't be:
// this program's audio.cpp is built with SDL_GetAudioDeviceFormat under another name, and is told so here. What
// it gives the device, read as it is mixed, mustn't have a tone the device can't play: that came back mirrored,
// as a false one. Told 48 kHz again while it plays, it gives it as ever. Nothing is heard.
#undef SDL_GetAudioDeviceFormat
#include "qilin/host/audio.hpp"
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {
std::atomic<int> g_told_rate{48000};
struct Heard {
    std::mutex mutex;
    double sum = 0;
    size_t samples = 0;
} g_heard;
void SDLCALL listen(void*, const SDL_AudioSpec*, float* data, int bytes) {
    const std::lock_guard lock(g_heard.mutex);
    for (size_t i = 0; i < static_cast<size_t>(bytes) / sizeof(float); ++i) g_heard.sum += double(data[i]) * double(data[i]), ++g_heard.samples;
}
}  // namespace
extern "C" bool SDLCALL low_rate_device_format(SDL_AudioDeviceID device, SDL_AudioSpec* spec, int* frames) {
    if (!SDL_GetAudioDeviceFormat(device, spec, frames)) return false;
    if (frames) *frames = static_cast<int>(int64_t{*frames} * g_told_rate / spec->freq);
    spec->freq = g_told_rate;
    return true;
}

int main() {
    using qilin::host::AudioOut;
    constexpr unsigned kRate = 48000;
    constexpr double kLoud = 16000, kPi = 3.14159265358979;
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
    int failures = 0;
    // The level a tone reaches the device with, of the level it was made with, `told` being its rate from here on: once it is
    // between `least` and `most` in two looks running, or else the last look's after ten seconds. (The rate is looked at
    // twice a second, and what was queued before is still played. Given by the clock instead, and measured after a set
    // time, the queue grew by whatever the dummy device fell behind: on a computer whose sleeps are long, half a second
    // and more of the tone before was measured as this one's.)
    const auto check = [&](const char* what, AudioOut& out, int told, double hz, double least, double most) {
        constexpr size_t kBlock = kRate / 200;
        g_told_rate = told;
        std::vector<int16_t> block(kBlock * 2);
        size_t at = 0, most_queued = 0;
        const uint64_t start = SDL_GetTicks(), until = start + 10'000;
        const auto play = [&](size_t frames) {
            for (size_t given = 0; given < frames && SDL_GetTicks() < until; given += kBlock) {
                for (size_t i = 0; i < kBlock; ++i, ++at)
                    block[2 * i] = block[2 * i + 1] = static_cast<int16_t>(std::lrint(kLoud * std::sin(2 * kPi * hz * double(at) / kRate)));
                out.put(block.data(), kBlock, 1024);
                most_queued = std::max(most_queued, out.queued_frames());
                while (out.queued_frames() > 2048 && SDL_GetTicks() < until) SDL_Delay(1);
            }
        };
        double got = -1;
        bool too_late = false;
        for (unsigned looks = 0; looks < 2 && !too_late;) {
            const SDL_AudioDeviceID on = out.stream_device_for_test();
            {
                const std::lock_guard lock(g_heard.mutex);
                g_heard.sum = 0, g_heard.samples = 0;
            }
            if (!on || !SDL_SetAudioPostmixCallback(on, listen, nullptr)) break;
            play(kRate / 5);
            (void)SDL_SetAudioPostmixCallback(on, nullptr, nullptr);
            too_late = SDL_GetTicks() >= until;
            if (too_late) break;  // (cut short: the look before it is the one to tell)
            const std::lock_guard lock(g_heard.mutex);
            got = g_heard.samples ? std::sqrt(g_heard.sum / double(g_heard.samples)) / (kLoud / 32768.0 / std::sqrt(2.0)) : -1.0;
            looks = got >= least && got <= most ? looks + 1 : 0;
        }
        const bool ok = !too_late && got >= least && got <= most;
        std::printf("%s %s: %.3f of its level, after %d ms, %d ms queued at most\n", ok ? "ok" : "FAIL", what, got, static_cast<int>(SDL_GetTicks() - start),
                    static_cast<int>(most_queued * 1000 / kRate));
        failures += !ok;
    };
    {
        g_told_rate = 16000;
        AudioOut out(kRate);
        check("16 kHz from the start, a tone of 1 kHz", out, 16000, 1000, 0.2, 1.2);
        check("16 kHz, one of 10.4 kHz, which it can't play", out, 16000, 10400, 0, 0.1);
        check("a device of 48 kHz from then on, the same", out, 48000, 10400, 0.2, 1.2);
        check("16 kHz again, while it plays", out, 16000, 10400, 0, 0.1);
    }
    std::printf("low_rate_device_test: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
