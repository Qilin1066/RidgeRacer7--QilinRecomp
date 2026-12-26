// How long a download goes on trying after its connection broke (platform.hpp's download).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace qilin::launcher {

// A computer back from sleep has its network again after some seconds, a router started anew after
// minutes. So once something has arrived, the rest is asked for until nothing more has come for
// five minutes. A download that never began ends after two more tries: the player is waiting to
// hear that this computer is offline.
class DownloadTries {
public:
    static constexpr std::int64_t kPatience = 5 * 60 * 1000;

    // A try has just failed, with `have` bytes there by now, at `now` (awake_ms, which doesn't
    // count a sleep): how many ms to wait before the next one, or nothing to give up.
    std::optional<std::int64_t> again(std::uint64_t have, std::int64_t now) {
        // (Only more than ever before counts: a server that always starts over could go on for good.)
        if (have > most_) {
            most_ = have;
            since_ = now;
            tries_ = 0;
        } else if (most_ ? now - since_ >= kPatience : tries_ >= 2) {
            return std::nullopt;
        }
        return std::min<std::int64_t>(std::int64_t{2000} << std::min(tries_++, 3), 15000);
    }

private:
    std::uint64_t most_ = 0;
    std::int64_t since_ = 0;
    int tries_ = 0;
};

// Hands a server's answer to `sink` piece by piece and says how it ended. `read`: into a buffer, how
// many bytes came (0: no more), or nothing when the connection failed. `size`: how many the server
// said there are. A connection closed before that many is a broken one: WinHTTP calls it the end,
// and a download cut short counted as whole.
enum class BodyEnd { Whole, Lost, CutShort, Stopped };
template <class Read, class Sink>
BodyEnd read_body(const std::optional<std::uint64_t>& size, Read&& read, Sink&& sink) {
    std::vector<char> buffer(1 << 16);
    std::uint64_t have = 0;
    for (;;) {
        const std::optional<std::size_t> got = read(buffer.data(), buffer.size());
        if (!got) return BodyEnd::Lost;
        if (*got == 0) return have < size.value_or(0) ? BodyEnd::CutShort : BodyEnd::Whole;
        have += *got;
        if (!sink(buffer.data(), *got)) return BodyEnd::Stopped;
    }
}

}  // namespace qilin::launcher
