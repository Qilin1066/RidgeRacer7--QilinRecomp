// The game's countdown of half-rate frames after a late one (late_frame.hpp).
#include "late_frame.hpp"

#include <cstdlib>
#include <string_view>

#include "qilin/rt/report.hpp"

namespace rr7 {
namespace {

constinit LateFrames g_late;

// RR7_LATE_FRAME=0, a development aid: the game's own rule, 15 pictures at 30 a second after every late frame.
bool own_rule() {
    static const bool own = [] {
        const char* const v = std::getenv("RR7_LATE_FRAME");
        if (!v || std::string_view(v) != "0") return false;
        qilin::rt::log("RR7_LATE_FRAME=0: a late frame is followed by the game's own 15 at half the rate");
        return true;
    }();
    return own;
}

}  // namespace

void late_frame_begin() { g_late.frame(); }
uint64_t late_frame_countdown(uint64_t own) { return own_rule() ? own : g_late.late(own); }

}  // namespace rr7
