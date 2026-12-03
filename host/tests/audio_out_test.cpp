// The sound output when there is nothing to play on, and when what it plays on
// stops: the program goes on, says so once, and plays again when it can.
// SDL's "dummy" driver stands for the sound card (it takes sound in real time
// and plays it to nowhere), so no sound card is needed and nothing is heard.
#include <SDL3/SDL.h>

#include <cstdio>
#include <string>
#include <vector>

#include "qilin/host/audio.hpp"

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
}  // namespace

int main() {
    using qilin::host::AudioOut;
    constexpr size_t kBlock = 256, kPrime = 1024;
    const std::vector<int16_t> block(kBlock * 2, 1000);
    // No sound system at all (a driver SDL doesn't have): silent, said once, and nothing stops.
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "no-such-driver", SDL_HINT_OVERRIDE);
    {
        AudioOut out(48000);
        check(!out.playing(), "no sound system: the output is made all the same, silent");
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
        check(out.take_paced_stats().pulls > 0, "the card takes what is put");
    }
    {
        // A device asked for by a name nothing has: the system's default.
        AudioOut out(48000, "A device that isn't there");
        check(out.playing() && out.device().empty(), "a device that isn't connected: the system's default");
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
        for (int i = 0; i < 800 && notes.empty(); ++i) {
            out.put(block.data(), kBlock);
            notes = out.take_notes();
            SDL_Delay(5);
        }
        check(said(notes, "stopped taking sound"), "a device that goes silent is noticed within a few seconds");
        check(said(notes, "playing again") && out.playing(), "and another is opened in its place");
        out.take_paced_stats();
        for (int i = 0; i < 60; ++i) {
            out.put(block.data(), kBlock);
            SDL_Delay(5);
        }
        check(out.take_paced_stats().pulls > 0, "which takes what is put");
    }
    std::printf("audio_out_test: %s\n", g_failures ? "FAILED" : "passed");
    return g_failures ? 1 : 0;
}
