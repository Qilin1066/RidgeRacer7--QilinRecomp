// AudioOut on a sound device of 16 kHz (a Bluetooth headset in its call mode), which SDL's dummy driver can't be:
// this program's audio.cpp is built with SDL_GetAudioDeviceFormat under another name, and is told so here. What
// it gives the device, read as it is mixed, mustn't have a tone the device can't play: that came back mirrored,
// as a false one. Told 48 kHz again while it plays, it gives it as ever. Nothing is heard.
#undef SDL_GetAudioDeviceFormat
#include "qilin/host/audio.hpp"
#include <SDL3/SDL.h>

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
    // The level a tone reaches the device with, of the level it was made with, `told` being its rate from here on.
    const auto level = [&](AudioOut& out, int told, double hz) {
        g_told_rate = told;
        std::vector<int16_t> block(size_t{kRate / 200} * 2);
        size_t at = 0;
        const auto play_for = [&](uint64_t ms) {
            const uint64_t start = SDL_GetTicks();
            for (uint64_t given = 0; given < ms; given += 5) {
                for (size_t i = 0; i < block.size() / 2; ++i, ++at)
                    block[2 * i] = block[2 * i + 1] = static_cast<int16_t>(std::lrint(kLoud * std::sin(2 * kPi * hz * double(at) / kRate)));
                out.put(block.data(), block.size() / 2, 1024);
                while (SDL_GetTicks() - start < given + 5) SDL_Delay(1);
            }
        };
        play_for(900);  // (the device's rate is looked at twice a second)
        const SDL_AudioDeviceID on = out.stream_device_for_test();
        {
            const std::lock_guard lock(g_heard.mutex);
            g_heard.sum = 0, g_heard.samples = 0;
        }
        if (!on || !SDL_SetAudioPostmixCallback(on, listen, nullptr)) return -1.0;
        play_for(400);
        (void)SDL_SetAudioPostmixCallback(on, nullptr, nullptr);
        const std::lock_guard lock(g_heard.mutex);
        return g_heard.samples ? std::sqrt(g_heard.sum / double(g_heard.samples)) / (kLoud / 32768.0 / std::sqrt(2.0)) : -1.0;
    };
    const auto check = [&](const char* what, double got, double least, double most) {
        const bool ok = got >= least && got <= most;
        std::printf("%s %s: %.3f of its level\n", ok ? "ok" : "FAIL", what, got);
        failures += !ok;
    };
    {
        g_told_rate = 16000;
        AudioOut out(kRate);
        check("16 kHz from the start, a tone of 1 kHz", level(out, 16000, 1000), 0.2, 1.2);
        check("16 kHz, one of 10.4 kHz, which it can't play", level(out, 16000, 10400), 0, 0.1);
        check("a device of 48 kHz from then on, the same", level(out, 48000, 10400), 0.2, 1.2);
        check("16 kHz again, while it plays", level(out, 16000, 10400), 0, 0.1);
    }
    std::printf("low_rate_device_test: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
