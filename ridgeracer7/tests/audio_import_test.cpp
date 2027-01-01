// Exercise the imported guest ABI with the mixer and synthetic memory/event queues.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include "audio_blocks.hpp"
#include "events.hpp"
#include "kernel.hpp"
#include "pause.hpp"
#include "qilin/host/audio.hpp"
#include "sound_calls.hpp"

namespace {
using namespace std::chrono_literals;
std::vector<uint8_t> memory(2u << 20);
uint32_t next_address = 0x10000;
bool refuse_allocation = false;
std::atomic<bool> paused{true}, parked{false};
std::atomic<uint32_t> live_queue{0}, deliveries{0};
constexpr uint64_t key = 0x123456789abcdef0;
enum class QuickPause { inactive, requested, first_block, second_block, checked };
std::atomic quick_pause{QuickPause::inactive};
qilin::host::AudioOut* watched_output = nullptr;  // used on the mixer thread
size_t queued_on_resume = 0;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "audio import: %s\n", message);
    std::_Exit(1);
}

// Every use waits for something the mixer thread does: up to 30 s, a bound on a hang. 200 tries of 1 ms (about
// 200 ms) ran out when other builds kept the mixer thread from a core.
template <typename Predicate>
bool wait_for(Predicate predicate) {
    const auto until = std::chrono::steady_clock::now() + 30s;
    while (!predicate() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(1ms);
    return predicate();
}

uint64_t call(std::string_view name, uint64_t a = 0, uint64_t b = 0, double level = 0.0) {
    for (const rr7::NativeImport& entry : rr7::audio_imports()) {
        if (name != entry.name) continue;
        rr7::Cpu cpu;
        cpu.r[3] = a;
        cpu.r[4] = b;
        cpu.f[1] = level;
        entry.handler(cpu);
        return cpu.r[3];
    }
    check(false, "missing cellAudio import");
    return 0;
}

uint64_t open(uint64_t channels, uint64_t blocks, uint64_t flags = 0) {
    rr7::store64(0x1000, channels);
    rr7::store64(0x1008, blocks);
    rr7::store64(0x1010, flags);
    rr7::store32(0x1018, std::bit_cast<uint32_t>(std::numeric_limits<float>::infinity()));
    return call("cellAudioPortOpen", 0x1000, 0x1100);
}
}  // namespace

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
uint32_t allocate(uint32_t size, uint32_t alignment) {
    const uint32_t at = (next_address + alignment - 1) & ~(alignment - 1);
    next_address = at + size;
    check(next_address <= memory.size(), "guest allocation exceeded fixture");
    return at;
}
uint32_t try_allocate(uint32_t size, uint32_t alignment) {
    return refuse_allocation ? 0 : allocate(size, alignment);
}
uint32_t load32(uint32_t at) {
    check(at <= memory.size() - 4, "guest read exceeded fixture");
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value = (value << 8) | memory[at + i];
    return value;
}
void store32(uint32_t at, uint32_t value) {
    check(at <= memory.size() - 4, "guest write exceeded fixture");
    for (unsigned i = 0; i < 4; ++i) memory[at + i] = static_cast<uint8_t>(value >> (8 * (3 - i)));
}
uint64_t load64(uint32_t at) { return (uint64_t{load32(at)} << 32) | load32(at + 4); }
void store64(uint32_t at, uint64_t value) {
    store32(at, static_cast<uint32_t>(value >> 32));
    store32(at + 4, static_cast<uint32_t>(value));
}
bool pause_requested() { return paused.load() || quick_pause == QuickPause::requested; }
std::atomic<bool> woken{false}, seen_closed{false}, seen_open{false};
std::atomic<unsigned> holds{0};
std::atomic<bool> stall_device{false};
void wake_held(HoldPoint) { woken = true; }
bool held_for(HoldPoint, std::chrono::milliseconds most) {
    if (quick_pause == QuickPause::requested) {
        // The release arrived after the fade but before the mixer could park.
        check(wait_for([] { return watched_output->queue_depth() == size_t{0}; }), "host audio drains after the fade");
        watched_output->stop_device_for_test();
        quick_pause = QuickPause::first_block;
        return false;
    }
    parked = true;
    ++holds;
    if (watched_output && stall_device.exchange(false)) watched_output->stop_device_for_test();  // (on the mixer's thread)
    const auto until = std::chrono::steady_clock::now() + most;
    if (watched_output) (watched_output->playing() ? seen_open : seen_closed) = true;
    while (paused && !woken.exchange(false) && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(1ms);
    if (paused) return true;
    parked = false;
    return false;
}
uint32_t event_queue_by_key(uint64_t number) { return number == key ? live_queue.load() : 0; }
uint64_t send_event(uint32_t queue, const Event&) {
    if (quick_pause == QuickPause::first_block) quick_pause = QuickPause::second_block;
    else if (quick_pause == QuickPause::second_block) {
        // The mixer has submitted exactly one block since the fade.
        queued_on_resume = watched_output->queued_frames();
        quick_pause = QuickPause::checked;
    }
    if (queue == live_queue && queue != 0) { ++deliveries; return 0; }
    return 0x80010005;
}
}  // namespace rr7

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "quick-pause") {
        paused = false;
        rr7::set_audio_output([] {
            auto out = std::make_unique<qilin::host::AudioOut>(48000);
            check(out->playing(), "the dummy output starts");
            watched_output = out.get();
            return out;
        });
        live_queue = 5;
        check(call("cellAudioInit") == 0 && call("cellAudioSetNotifyEventQueue", key) == 0, "start the audio mixer");
        check(wait_for([] { return deliveries.load() >= 4; }), "the mixer submits audio before the pause");
        quick_pause = QuickPause::requested;
        check(wait_for([] { return quick_pause == QuickPause::checked; }) && queued_on_resume > rr7::audio::kBlockSamples,
              "a quickly released pause primes the host queue on the first resumed block");
        std::_Exit(0);
    }
    if (argc > 1 && std::string_view(argv[1]) == "long-pause") {
        paused = false;
        rr7::set_audio_rest_after(100);
        rr7::set_audio_output([] {
            auto out = std::make_unique<qilin::host::AudioOut>(48000);
            check(out->playing(), "the dummy output starts");
            watched_output = out.get();
            return out;
        });
        live_queue = 5;
        check(call("cellAudioInit") == 0 && call("cellAudioSetNotifyEventQueue", key) == 0, "start the audio mixer");
        check(wait_for([] { return deliveries.load() >= 4; }), "the mixer runs before the pause");
        paused = true;
        check(wait_for([] { return rr7::seen_closed.load(); }), "the device is closed after a while of pause");
        rr7::seen_open = false;
        rr7::play_test_sound();
        check(wait_for([] { return rr7::seen_open.load(); }), "the test sound opens it, while the game stays paused");
        check(wait_for([] { return deliveries.load() > 0; }) && parked, "the game is still held");
        rr7::seen_closed = false;
        check(wait_for([] { return rr7::seen_closed.load(); }), "and it is closed again after it");
        const uint32_t before = deliveries;
        paused = false;
        check(wait_for([&] { return deliveries.load() > before + 20; }), "the game goes on after the pause");
        quick_pause = QuickPause::first_block;  // (looked at on the mixer's thread, which the output belongs to)
        check(wait_for([] { return quick_pause == QuickPause::checked; }), "blocks are put");
        check(wait_for([] {
                  if (queued_on_resume > 0) return true;
                  quick_pause = QuickPause::second_block;
                  return false;
              }), "and the device plays them again");
        std::_Exit(0);
    }
    if (argc > 1 && std::string_view(argv[1]) == "stalled-test") {
        paused = false;
        rr7::set_audio_output([] {
            auto out = std::make_unique<qilin::host::AudioOut>(48000);
            watched_output = out.get();
            return out;
        });
        live_queue = 5;
        check(call("cellAudioInit") == 0 && call("cellAudioSetNotifyEventQueue", key) == 0, "start the audio mixer");
        check(wait_for([] { return deliveries.load() >= 4; }), "the mixer runs before the pause");
        rr7::stall_device = true, paused = true;
        check(wait_for([] { return !rr7::stall_device; }), "the device takes nothing more");
        const unsigned before = rr7::holds;
        rr7::play_test_sound();
        // (Played on another device opened in its place, or given up: over in any case, and the mixer held again.)
        const auto until = std::chrono::steady_clock::now() + 15s;
        while (rr7::holds == before && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(5ms);
        check(rr7::holds > before, "the test sound ends on a device that stopped, while the game stays paused");
        std::_Exit(0);
    }
    if (argc > 1 && std::string_view(argv[1]) == "failed-output") {
        rr7::set_audio_output([]() -> std::unique_ptr<qilin::host::AudioOut> {
            throw std::runtime_error("test audio device refused to open");
        });
        rr7::set_audio_rest_after(20);
        check(call("cellAudioInit") == 0 && wait_for([] { return parked.load(); }), "the mixer runs after host open throws");
        std::this_thread::sleep_for(150ms);
        check(rr7::holds < 10, "without an output a long pause is waited for, not looked at again and again");
        check(open(0, 2) == 0 && call("cellAudioPortStart", 0) == 0, "the guest can still start a clock-only port");
        live_queue = 5;
        check(call("cellAudioSetNotifyEventQueue", key) == 0, "register clock notifications after host failure");
        paused = false;
        check(wait_for([] { return deliveries.load() > 0; }), "a failed output still delivers the guest clock");
        std::_Exit(0);
    }
    check(call("cellAudioPortStart", 0) == 0x80310703, "uninitialised calls return NOT_INIT");
    check(call("cellAudioInit") == 0x80310702, "audio system setup failure has an error result");
    rr7::set_audio_output([] { return std::unique_ptr<qilin::host::AudioOut>{}; });
    check(call("cellAudioInit") == 0 && wait_for([] { return parked.load(); }), "initialise with a quiet mixer");
    check(call("cellAudioInit") == 0x80310701, "initialize twice");
    check(call("cellAudioGetPortConfig", 0, 0) == 0x80310704, "config validates its destination");
    check(call("cellAudioPortOpen", 0xfffffff0, 0x1100) == 0x80310704, "port parameters must fit in guest memory");
    check(call("cellAudioPortOpen", 0x1000, 0xffffffff) == 0x80310704, "the port number must fit in guest memory");
    check(call("cellAudioGetPortConfig", 0, 0xfffffff0) == 0x80310704, "the complete port configuration must fit in guest memory");
    check(call("cellAudioGetPortConfig", 0, 0x1200) == 0 && rr7::load32(0x1204) == 0x1010, "closed config returns a status");
    check(call("cellAudioPortStart", 0) == 0x80310707, "start checks the port is open");
    check(call("cellAudioPortStop", 0) == 0x80310708, "stop checks the port is running");
    check(open(6, 2) == 0x80310704 && open(2, 3) == 0x80310704, "invalid dimensions are rejected");
    rr7::store32(0x1100, 0xFEED);
    refuse_allocation = true;
    check(open(2, 2) == 0x8031070b && rr7::load32(0x1100) == 0xFEED, "allocation failure leaves the output untouched");
    check(call("cellAudioGetPortConfig", 0, 0x1200) == 0 && rr7::load32(0x1204) == 0x1010,
          "allocation failure leaves the port closed");
    refuse_allocation = false;
    check(open(0, 2) == 0, "clock-only port with two blocks opens");
    const uint32_t clock_port = rr7::load32(0x1100);
    check(call("cellAudioGetPortConfig", clock_port, 0x1200) == 0 &&
          rr7::load64(0x1208) == 0 && rr7::load32(0x1218) == 2048, "clock-only port exposes storage and zero channels");
    check(call("cellAudioPortStart", clock_port) == 0, "start clock-only port");
    check(open(2, 4, 0x101010) == 0, "open a small stereo port with routing and level flags");
    const uint32_t stereo_port = rr7::load32(0x1100);
    check(call("cellAudioGetPortConfig", stereo_port, 0x1200) == 0 && rr7::load64(0x1210) == 4, "four output blocks");
    const uint32_t buffer = rr7::load32(0x121c);
    std::fill_n(memory.data() + buffer, rr7::audio::block_bytes(2), uint8_t{0});
    check(rr7::audio::written(memory.data() + buffer, rr7::audio::block_bytes(2)), "prefill an old block");
    check(call("cellAudioPortStart", stereo_port) == 0 &&
          !rr7::audio::written(memory.data() + buffer, rr7::audio::block_bytes(2)), "restart marks prior samples unwritten");
    check(call("cellAudioSetPortLevel", stereo_port, 0, 0.25) == 0, "live port level is accepted");
    check(call("cellAudioSetPortLevel", stereo_port, 0, 0.0) == 0, "mute the running port");
    std::fill_n(memory.data() + buffer, rr7::audio::block_bytes(2), uint8_t{0});

    check(call("cellAudioSetNotifyEventQueue", key) == 0x80310709, "a missing queue is rejected");
    live_queue = 5;
    check(call("cellAudioSetNotifyEventQueue", key) == 0, "subscribe to the live queue");
    check(call("cellAudioSetNotifyEventQueue", key) == 0x80310709, "duplicate subscription is rejected");
    live_queue = 6;
    paused = false;
    check(wait_for([] { return !parked.load(); }), "run the mixer");
    std::this_thread::sleep_for(30ms);
    paused = true;
    check(wait_for([] { return parked.load(); }) &&
          !rr7::audio::written(memory.data() + buffer, rr7::audio::block_bytes(2)), "a muted running port still consumes its audio blocks");

    const uint32_t read_index = rr7::load32(0x1200);
    const auto stopped_index = rr7::load64(read_index);
    auto* stopped_block = memory.data() + buffer + stopped_index * rr7::audio::block_bytes(2);
    check(call("cellAudioPortStop", stereo_port) == 0, "stop a running stereo port");
    std::fill_n(stopped_block, rr7::audio::block_bytes(2), uint8_t{0});
    paused = false;
    check(wait_for([] { return !parked.load(); }), "run the mixer while stereo is stopped");
    std::this_thread::sleep_for(20ms);
    paused = true;
    check(wait_for([] { return parked.load(); }) && rr7::load64(read_index) == stopped_index &&
          rr7::audio::written(stopped_block, rr7::audio::block_bytes(2)), "a stopped port leaves its block and cursor alone");
    check(call("cellAudioPortStart", stereo_port) == 0 && call("cellAudioPortClose", stereo_port) == 0 &&
          open(2, 4, 0x101010) == 0 && rr7::load32(0x1100) == stereo_port, "close a running port and reopen its slot");
    const auto reopened_index = rr7::load64(read_index);
    paused = false;
    check(wait_for([] { return !parked.load(); }), "run the mixer after reopening stereo");
    std::this_thread::sleep_for(20ms);
    paused = true;
    check(wait_for([] { return parked.load(); }) && rr7::load64(read_index) == reopened_index,
          "reopening a port does not resume consuming until start");
    paused = false;
    check(deliveries == 0, "reusing a key does not redirect a subscription");
    check(call("cellAudioSetNotifyEventQueue", key) == 0 && wait_for([] { return deliveries.load() > 0; }), "replacement subscribes independently");
    check(call("cellAudioRemoveNotifyEventQueue", key) == 0, "remove registration");
    check(call("cellAudioRemoveNotifyEventQueue", key) == 0x80310709, "removing absent registration reports transfer error");
    check(call("cellAudioSetNotifyEventQueue", key) == 0, "register again before quit");
    check(call("cellAudioQuit") == 0 && call("cellAudioQuit") == 0x80310703, "quit resets initialisation state");
    const uint32_t count_at_quit = deliveries.load();
    std::this_thread::sleep_for(30ms);
    check(deliveries == count_at_quit, "audio quit stops notifications before returning");
    check(call("cellAudioInit") == 0 && call("cellAudioRemoveNotifyEventQueue", key) == 0,
          "guest-owned queue registration survives audio reinitialisation");
    std::_Exit(0);  // The runtime's mixer is process-lived, as it is in the player.
}
