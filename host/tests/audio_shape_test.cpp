// Mono, balance and night mode on the finished mix (audio_shape.hpp): no sound device.
#include "qilin/host/audio_shape.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

int main() {
    using namespace qilin::host;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) std::printf("FAIL %s\n", what), ++failures;
    };
    // Mono, balance and night mode.
    {
        AudioShaper s;
        s.set_rate(48000);
        std::vector<int16_t> data(2 * 4800);
        for (size_t i = 0; i < data.size() / 2; ++i) data[2 * i] = 20000, data[2 * i + 1] = -4000;
        auto copy = data;
        s.process(copy.data(), 4800);
        check(copy == data && s.idle(), "without a shape the samples pass as they are");
        s.set({.mono = true});
        s.process(copy.data(), 4800);
        bool smooth = true;
        for (size_t i = 1; i < 4800; ++i) smooth &= std::abs(copy[2 * i] - copy[2 * (i - 1)]) <= 20000 / 480 * 32;
        check(smooth && copy[2 * 4799] == 8000 && copy[2 * 4799 + 1] == 8000, "mono: both sides reach their middle in small steps");
        s.jump({.balance = 50});
        copy = data;
        s.process(copy.data(), 4800);
        check(copy[0] == 10000 && copy[1] == -4000, "balance to the right takes from the left only");
        s.jump({.balance = -100});
        copy = data;
        s.process(copy.data(), 4800);
        check(copy[0] == 20000 && copy[1] == 0, "all the way left: the right is silent");
        s.jump({.night = true});
        std::vector<int16_t> loud(2 * 48000), quiet(2 * 48000);
        for (size_t i = 0; i < 48000; ++i) {
            loud[2 * i] = loud[2 * i + 1] = i % 100 < 50 ? 32767 : -32768;
            quiet[2 * i] = quiet[2 * i + 1] = i % 100 < 50 ? 1000 : -1000;
        }
        s.process(loud.data(), 48000);
        check(std::abs(loud[2 * 47000]) > 10000 && std::abs(loud[2 * 47000]) < 16000, "night mode brings loud sound down");
        s.jump({.night = true});
        s.process(quiet.data(), 48000);
        check(std::abs(quiet[2 * 47000]) == 2000, "and quiet sound up");
        // A loud sound after a quiet moment: raised with it, it went past full scale for the first milliseconds.
        for (const size_t callback : {size_t(4800), size_t(480), size_t(441)}) {
            s.jump({.night = true});
            std::vector<float> onset(2 * 9600);
            for (size_t i = 0; i < 9600; ++i)
                onset[2 * i] = onset[2 * i + 1] = (i < 4810 ? 300.0f : 30000.0f) * std::sin(float(i) * 0.05f);
            const auto game = onset;
            for (size_t at = 0; at < 9600; at += callback) s.process(onset.data() + 2 * at, std::min(callback, 9600 - at));
            size_t flat = 0;
            for (size_t i = 0; i < onset.size(); ++i) flat += std::fabs(onset[i]) >= 32767.0f;
            check(flat == 0, "night mode doesn't cut a sudden loud sound off");
            check(onset[2 * 4700] == game[2 * 4700] * 2, "the quiet before it is raised");
        }
        // In floating point it rounds nothing.
        s.jump({.balance = 50});
        std::vector<float> fine(2 * 480);
        for (size_t i = 0; i < 480; ++i) fine[2 * i] = 1001, fine[2 * i + 1] = -777;
        s.process(fine.data(), 480);
        check(std::fabs(fine[900] - 500.5f) < 1e-3f && fine[901] == -777, "the fractions are kept");
        std::vector<int16_t> six = {100, 200, 300, 400, 500, 700};
        s.jump({.mono = true});
        s.process(six.data(), 1, 6);
        check(six == std::vector<int16_t>({150, 150, 300, 400, 600, 600}), "5.1: the front and rear pairs, the centre left alone");
        s.jump({.mono = true});
        s.process(six.data(), 6, 1);
        check(six[0] == 150, "one channel has no sides");
    }
    {
        // A steady sound while the balance, mono and night mode are moved about: no step to be heard in it.
        AudioShaper shaper;
        std::vector<float> part;
        unsigned seed = 7;
        const auto next = [&](unsigned n) { return (seed = seed * 1103515245u + 12345u) / 65536u % n; };
        float last[2] = {8000, -2000}, step = 0;
        for (int k = 0; k < 4000; ++k) {
            if (next(6) == 0) shaper.set({next(2) != 0, next(2) != 0, int(next(201)) - 100});
            const size_t frames = 1 + next(700);
            part.resize(frames * 2);
            for (size_t i = 0; i < frames; ++i) part[i * 2] = 8000, part[i * 2 + 1] = -2000;
            shaper.process(part.data(), frames);
            for (size_t i = 0; i < part.size(); ++i) step = std::max(step, std::fabs(part[i] - std::exchange(last[i & 1], part[i])));
        }
        std::printf("the largest step while the sound's settings change: %.1f of 8000\n", double(step));
        check(step < 120, "changing the balance, mono and night mode makes no steps");
    }
    if (!failures) std::puts("ok");
    return failures != 0;
}
