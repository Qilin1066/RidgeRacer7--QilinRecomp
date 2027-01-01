// Two of the game's loops sleep until a word the RSX writes, and are known by their own code: the USA's, Japan's and Asia's
// programs hold each once, at other addresses (000BD904 and 003A710C in the USA's, 000BD9A8 and 003A757C in Japan's), and
// Europe's wherever it is, if its compiler made the same of it.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace rr7 {

enum class PollLoop { none, label, reference };

// Which of them the sleep is in, by the return address of its function's last call (LR). `word`: the program's word at an
// address. The words are those after that address: the label's by way of r30 and the table of contents (its two loads' places
// differ from program to program and are left out), then the same test, sleep and branch back.
template <class Word>
PollLoop poll_loop(uint32_t lr, const Word& word) {
    constexpr uint32_t kFirst = 0xE8410028u;  // ld r2, 40(r1): after a call to an import, or through a linkage stub
    constexpr std::array<uint32_t, 12> kLabel = {  // from LR + 8
        0x812B0000u, 0x80090000u, 0x2FA00000u, 0x409E0024u, 0x7D7F5B78u, 0x38601388u,
        0x3960008Du, 0x44000002u, 0x83BF0000u, 0x801D0000u, 0x2FA00000u, 0x419EFFE8u,
    };
    constexpr std::array<uint32_t, 10> kReference = {  // from LR + 4
        0x80030008u, 0x7C7F1B78u, 0x7F9E0040u, 0x419E001Cu, 0x3860001Eu, 0x3960008Du, 0x44000002u, 0x83BF0008u, 0x7F9EE840u, 0x409EFFECu,
    };
    if (lr % 4 || word(lr) != kFirst) return PollLoop::none;
    const auto holds = [&](uint32_t at, const auto& code) { return std::ranges::all_of(code, [&](uint32_t w) { const bool same = word(at) == w; at += 4; return same; }); };
    if (holds(lr + 8, kLabel)) return PollLoop::label;
    return holds(lr + 4, kReference) ? PollLoop::reference : PollLoop::none;
}

}  // namespace rr7
