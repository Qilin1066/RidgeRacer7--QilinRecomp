// Which faults are made again (ridgeracer7/src/fault_retry.hpp).
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "fault_retry.hpp"

namespace {

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "fault_retry_test: %s\n", message);
    std::exit(1);
}

}  // namespace

int main() {
    constexpr uint64_t kPage = 0x220e2000, kMillisecond = 1'000'000;
    // Two threads meeting on one page, a loading apart, as often as you like: always made again.
    rr7::FaultRetry met;
    for (uint64_t i = 1; i <= 1000; ++i) check(met.again(kPage, i * 20 * kMillisecond), "a second meeting on a page ended the game");
    // A page protected again right after: a few faults in a row are no stray access yet.
    rr7::FaultRetry close;
    for (uint64_t i = 1; i <= 8; ++i) check(close.again(kPage, i * 5000), "a few faults in a row were given up");
    // Memory the game doesn't have: it faults again at once, every time, and is given up.
    rr7::FaultRetry stray;
    uint32_t made = 0;
    while (made < 10000 && stray.again(kPage, uint64_t{made} * 5000)) ++made;
    check(made == rr7::FaultRetry::kMost, "an access to memory the game doesn't have isn't given up");
    // Another address begins anew.
    rr7::FaultRetry other;
    for (uint32_t i = 0; i < rr7::FaultRetry::kMost; ++i) check(other.again(kPage, uint64_t{i} * 5000), "given up early");
    check(other.again(kPage + 0x1000, uint64_t{rr7::FaultRetry::kMost} * 5000), "another address took over the count");
    std::puts("fault_retry_test: ok");
}
