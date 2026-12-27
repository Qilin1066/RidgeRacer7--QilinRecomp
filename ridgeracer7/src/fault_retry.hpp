// Whether an access that faulted is made again, when the page it was on is no longer one the renderer protects.
//
// Two threads can fault on one protected page together: the first makes it accessible, and by the time the second is
// looked at nothing is left to do but to make its access again. An access to memory the game doesn't have looks the same,
// but faults again at once, however often it is made. So one address is given up only after many faults in a row with next to no
// time between them. (It was given up at its second fault, however long after the first: a page protected again and again,
// a texture's that is written over at each loading, ended the game the second time two threads met on it.)
#pragma once

#include <cstdint>

namespace rr7 {

class FaultRetry {
public:
    static constexpr uint32_t kMost = 64;                 // faults in a row
    static constexpr uint64_t kAtOnce = 1'000'000;        // nanoseconds from one to the next
    // A fault at `address` at `now` (nanoseconds of a steady clock): whether to make the access again.
    bool again(uint64_t address, uint64_t now) {
        if (address != address_ || now - last_ > kAtOnce) address_ = address, count_ = 0;
        last_ = now;
        if (++count_ <= kMost) return true;
        count_ = 0;
        return false;
    }

private:
    uint64_t address_ = UINT64_MAX, last_ = 0;
    uint32_t count_ = 0;
};

}  // namespace rr7
