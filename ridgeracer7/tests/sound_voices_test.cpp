// The free voices of the game's sound library under several threads (ridgeracer7/src/sound_voices.hpp). The two functions are
// written out here with the calls qilin lift puts in at the same places (giving back is two functions of the game's). First the fault itself, step by step and without the
// lock; then three threads at once with it: no voice may be handed out twice, and each keeps the two addresses of its place.
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "sound_voices.hpp"

namespace {

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "sound_voices_test: %s\n", message);
    std::exit(1);
}

// (Words that two threads may touch at once, as the guest's are: relaxed atomics, so that the test itself has no race.)
struct Word {
    std::atomic<uint32_t> v{0};
    operator uint32_t() const { return v.load(std::memory_order_relaxed); }
    void operator=(uint32_t x) { v.store(x, std::memory_order_relaxed); }
    void operator=(const Word& o) { *this = static_cast<uint32_t>(o); }
};

constexpr uint32_t kVoices = 8;

struct Voice {
    std::array<Word, 100> words;  // (the byte at +64 in use, +392 its record's address, here a number never 0; +68 for the byte at +65)
    Word record;                  // the record's first word, the place of its decoder's state: never 0 either
    Word& used() { return words[16]; }
    Word& stop() { return words[17]; }
    Word& record_at() { return words[98]; }
};

struct Voices {
    std::array<Voice, kVoices> all;

    Voices() {
        for (uint32_t n = 0; n < kVoices; ++n) all[n].record_at() = n + 1, all[n].record = n + 1;
    }
    static void clear(Voice& v) {
        for (Word& w : v.words) w = 0;
    }
    // 0038FDAC, with 003904DC and 0039045C in it.
    uint32_t take() {
        rr7::sound_voices_enter();
        for (uint32_t n = 0; n < kVoices; ++n) {
            Voice& v = all[n];
            if (v.used()) continue;
            const uint32_t record_at = v.record_at();
            clear(v);
            v.record_at() = record_at;
            v.used() = 1;
            rr7::sound_voices_leave();
            return n;
        }
        rr7::sound_voices_leave();
        return kVoices;
    }
    // 00390548 as the owner stops it, and 0038FF14 with 00390A74 as the library's thread comes to it.
    void give(uint32_t n) {
        Voice& v = all[n];
        v.stop() = 1;
        const uint32_t first = v.record;
        v.record = 0;
        rr7::sound_voices_enter();
        v.used() = 0;
        v.record = first;
        v.stop() = 0;
        rr7::sound_voices_leave();
    }
};

}  // namespace

int main() {
    {
        // One thread has the voice at zero when the other reads it.
        Voices v;
        Voice& one = v.all[0];
        const bool first_free = !one.used();
        const uint32_t first_reads = one.record_at();
        Voices::clear(one);
        const bool second_free = !one.used();
        const uint32_t second_reads = one.record_at();
        one.record_at() = first_reads;
        one.used() = 1;
        Voices::clear(one);
        one.record_at() = second_reads;
        one.used() = 1;
        check(first_free && second_free && one.record_at() == 0, "the voices' fault no longer shows");

        // Two owners of one voice, each starting its sound: the word one reads while the other has it at zero stays so.
        Voice& two = v.all[1];
        const uint32_t a = two.record;
        two.record = 0;
        const uint32_t b = two.record;
        two.record = a;
        two.record = 0;
        two.record = b;
        check(two.record == 0, "the fault's second form no longer shows");
    }

    static Voices voices;
    static std::array<Word, kVoices> owner;
    std::atomic<int> ready{0};
    const auto body = [&](uint32_t who) {
        ready.fetch_add(1);
        while (ready.load() < 3) std::this_thread::yield();
        for (uint32_t round = 0; round < 30'000; ++round) {
            std::array<uint32_t, 2> mine{};
            for (uint32_t& n : mine) {
                n = voices.take();
                check(n < kVoices, "no free voice where there must be one");
                check(owner[n] == 0, "one voice handed out twice");
                owner[n] = who;
                check(voices.all[n].record_at() == n + 1 && voices.all[n].record == n + 1, "a voice without its record's address");
                voices.all[n].stop() = who;
            }
            for (const uint32_t n : mine) {
                check(owner[n] == who, "a voice changed hands");
                check(voices.all[n].stop() == who, "a voice's request to stop was lost");
                owner[n] = 0;
                voices.give(n);
            }
        }
    };
    std::thread stream(body, 1u), effect(body, 2u);
    body(3u);
    stream.join();
    effect.join();
    for (uint32_t n = 0; n < kVoices; ++n)
        check(!voices.all[n].used() && voices.all[n].record_at() == n + 1 && voices.all[n].record == n + 1, "a voice isn't whole at the end");
    std::puts("sound_voices_test: ok");
    return 0;
}
