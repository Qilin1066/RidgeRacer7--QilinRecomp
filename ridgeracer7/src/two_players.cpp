#include "two_players.hpp"

#include <atomic>

#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {
std::atomic<uint32_t> g_mode_at{0};
}  // namespace

void game_mode_at(uint32_t address) {
    g_mode_at.store(address, std::memory_order_relaxed);
    if (!address)
        qilin::rt::log("(controllers) this disc's program is another one than those known: the second controller is player two's in the menus and in every race too");
}

std::optional<bool> two_players_now() {
    const uint32_t at = g_mode_at.load(std::memory_order_relaxed);
    if (!at) return std::nullopt;
    const uint8_t* const p = guest_memory() + at;
    return for_two(uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3]);
}

}  // namespace rr7
