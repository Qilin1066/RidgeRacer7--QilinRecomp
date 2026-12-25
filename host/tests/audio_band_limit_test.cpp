// The low-pass in front of a sound device of a low rate (audio_band_limit.hpp): what such a device can't play
// goes, what it can stays, and any other device gets the very samples. No SDL and no device.
#include "qilin/host/audio_band_limit.hpp"

#include <cstdio>

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
    if (!ok) std::printf("FAIL %s\n", what), ++g_failures;
}
// The level a tone of `hz` comes out with, of the level it went in with, once settled.
double level(unsigned rate, unsigned device_rate, double hz, unsigned channels) {
    qilin::host::AudioBandLimit limit;
    limit.set(rate, device_rate);
    double in_sum = 0, out_sum = 0;
    size_t at = 0;
    std::vector<int16_t> block(size_t{160} * channels);
    for (int b = 0; b < 100; ++b) {
        for (size_t i = 0; i < 160; ++i, ++at)
            for (unsigned c = 0; c < channels; ++c)
                block[i * channels + c] = static_cast<int16_t>(std::lrint(12000 * std::sin(2 * 3.14159265358979 * hz * double(at) / rate)));
        const int16_t* out = limit.process(block.data(), 160, channels);
        for (size_t i = channels - 1; b >= 20 && i < block.size(); i += channels) in_sum += double(block[i]) * block[i], out_sum += double(out[i]) * out[i];
    }
    return std::sqrt(out_sum / in_sum);
}
}  // namespace

int main() {
    using qilin::host::AudioBandLimit;
    for (const unsigned rate : {32000u, 48000u})
        for (const unsigned device : {16000u, 22050u, 24000u, 32000u}) {
            if (device * 100 >= rate * 95) continue;
            for (const unsigned channels : {1u, 2u, 6u}) {
                check(std::fabs(level(rate, device, 1000, channels) - 1) < 0.01, "a tone a low-rate device can play is as loud as before");
                check(level(rate, device, device * 0.35, channels) > 0.9, "up to near its limit");
                if (device * 0.65 < rate * 0.5) check(level(rate, device, device * 0.65, channels) < 0.025, "one above half its rate, which came back mirrored, is gone");
            }
        }
    std::vector<int16_t> noise(2000);
    uint32_t seed = 1;
    for (int16_t& s : noise) s = static_cast<int16_t>((seed = seed * 1664525u + 1013904223u) >> 16);
    const std::vector<int16_t> before = noise;
    for (const unsigned device : {0u, 32000u, 40000u, 44100u, 48000u, 96000u, 192000u}) {
        AudioBandLimit limit;
        limit.set(device == 32000 ? 32000 : 48000, device);
        check(!limit.active() && limit.process(noise.data(), 1000, 2) == noise.data() && noise == before, "any other device gets the very samples");
    }
    {   // begun in the middle of a loud sound, and at a device's change: no click; and full scale doesn't wrap round
        AudioBandLimit limit;
        limit.set(48000, 16000);
        const std::vector<int16_t> loud(960, 32767);
        const int16_t* out = limit.process(loud.data(), 480, 2);
        bool level_kept = true;
        for (size_t i = 0; i < 960; ++i) level_kept = level_kept && out[i] >= 32766;
        check(level_kept, "begun in the middle of a sound, it goes on at its level");
        limit.set(48000, 48000);
        check(limit.process(loud.data(), 480, 2) == loud.data(), "back on a full-rate device, the very samples again");
        limit.set(48000, 24000);
        const std::vector<int16_t> low(960, -20000);
        out = limit.process(low.data(), 480, 2);
        check(std::abs(out[0] + 20000) <= 1 && std::abs(out[959] + 20000) <= 1, "and on a low one again, no trace of the old sound");
        std::vector<int16_t> square(960);
        for (size_t i = 0; i < 960; ++i) square[i] = i / 60 % 2 ? int16_t{32767} : int16_t{-32768};
        out = limit.process(square.data(), 480, 2);
        bool wrapped = false;
        for (size_t i = 0; i < 960; ++i) wrapped = wrapped || (i / 2 % 30 > 20 && (out[i] > 0) != (square[i] > 0));
        check(!wrapped, "an overshoot at full scale stops there");
    }
    std::printf("audio_band_limit_test: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
