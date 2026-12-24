// The cushion that grows while the sound keeps running dry (qilin/host/audio_cushion.hpp).
#include "qilin/host/audio_cushion.hpp"

#include <cstdio>

int main() {
    using qilin::host::AudioCushion;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
        if (!ok) ++failures;
    };
    {
        AudioCushion c;
        check(!c.dry(1000, 6) && !c.dry(2000, 6) && c.ms(2000) == 0, "two dry moments change nothing");
        check(c.dry(3000, 6) && c.ms(3000) == 10, "the third within ten seconds adds 10 ms");
        for (uint64_t t = 4000; t < 60'000; t += 1000) c.dry(t, 6);
        check(c.ms(60'000) == AudioCushion::kMostMs, "at most 40 ms, however long it goes on");
        check(c.ms(118'000) == 40 && c.ms(119'000) == 30, "a calm minute takes 10 ms off");
        for (uint64_t t = 120'000; t < 123'000; t += 1000) c.dry(t, 6);
        check(c.ms(123'000) == 40, "too soon: it grows again");
        check(c.ms(122'000 + 119'000) == 40 && c.ms(122'000 + 120'000) == 30, "... and is then kept twice as long");
    }
    {
        AudioCushion c;
        check(!c.dry(1000, 6) && !c.dry(7000, 6) && !c.dry(12'000, 6) && c.ms(12'000) == 0, "three in more than ten seconds are nothing");
    }
    {
        AudioCushion c;
        for (uint64_t t = 1000; t < 9000; t += 1000) c.dry(t, 400);
        check(c.ms(9000) == 0, "stalls (a load) don't count");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
