#include "two_players.hpp"

#include <atomic>

#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {
std::atomic<uint32_t> g_mode_at{0};
std::atomic<bool> g_said{false};
}  // namespace

void game_mode_at(uint32_t address) {
    g_mode_at.store(address, std::memory_order_relaxed);
    if (!address)
        qilin::rt::log("(controllers) this disc's program is another one than those known: every controller is player one's until \"Two play now\" is chosen on the settings menu's Controls page");
}

bool game_mode_known() { return g_mode_at.load(std::memory_order_relaxed) != 0; }
void say_two_play(bool two) { g_said.store(two, std::memory_order_relaxed); }
bool said_two_play() { return g_said.load(std::memory_order_relaxed); }

bool two_players_now() {
    const uint32_t at = g_mode_at.load(std::memory_order_relaxed);
    if (!at) return said_two_play();
    const uint8_t* const p = guest_memory() + at;
    return for_two(uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3]);
}

}  // namespace rr7
