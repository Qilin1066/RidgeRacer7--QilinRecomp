// The disturber of the game's timing (ridgeracer7/src/disturb.hpp): what a seed gives, how the environment is read, and that
// nothing is delayed when nothing is asked for. `on`: run with RR7_SECONDS, RR7_DISTURB=7:read and RR7_DISK_SPEED=100.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "disturb.hpp"

namespace {

namespace disturb = rr7::disturb;
using disturb::Place;
using disturb::Plan;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "disturb_test: %s\n", message);
    std::exit(1);
}

void plans() {
    for (const char* wrong : {"", "x", "7x", "7:", "7:read,", "7:nothing", ":read", "-1", "7@", "7@x", "@3"}) check(!Plan::parse(wrong), "a wrong RR7_DISTURB is taken");
    const auto all = Plan::parse("7"), same = Plan::parse("7"), other = Plan::parse("8"), some = Plan::parse("7:read,blank");
    check(all && same && other && some, "a right RR7_DISTURB is refused");
    const auto later = Plan::parse("7@16:sound");
    check(later && later->seed == 7 && later->from == 16 && later->places == 1u << 8 && !all->from, "7@16:sound isn't read right");
    uint64_t delayed = 0, differ = 0;
    int64_t most = 0;
    for (uint64_t n = 0; n < 100'000; ++n) {
        const int64_t us = all->delay(Place::read, n).count();
        check(us == same->delay(Place::read, n).count(), "one seed gives two answers");
        check(us == some->delay(Place::read, n).count(), "naming the places changes what a seed gives");
        check(some->delay(Place::rsx, n).count() == 0, "a place not named is delayed");
        delayed += us != 0, differ += us != other->delay(Place::read, n).count();
        if (us > most) most = us;
    }
    check(delayed > 23'000 && delayed < 27'000, "not one read in four is delayed");
    check(differ > 20'000, "two seeds give the same");
    check(most > 100'000 && most < 120'000, "the longest delay isn't 120 ms");
}

void is_on() {
    using namespace std::chrono;
    check(disturb::g_on && disturb::g_asked.plan->seed == 7 && disturb::g_asked.disk_speed == 100 && !disturb::g_asked.wrong, "the environment isn't read");
    const auto began = steady_clock::now();
    disturb::disk_read(began, 5'000'000, true);
    check(steady_clock::now() - began >= milliseconds(50), "5 MB are read faster than 100 MB a second");
    disturb::disk_read(steady_clock::now() - seconds(1), 5'000'000, false);  // (taken longer already: not waited for)
    for (int i = 0; i < 20; ++i) disturb::at(Place::read), disturb::at(Place::rsx);
    const auto count = [](Place place) { return disturb::g_counts[static_cast<size_t>(place)].delayed.load(); };
    check(count(Place::read) > 0 && count(Place::rsx) == 0, "the wrong places are delayed");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && !std::strcmp(argv[1], "on")) {
        is_on();
    } else {
        plans();
        check(!disturb::g_on && !disturb::g_asked.disk_speed, "disturbed without being asked, or outside a timed run");
        for (int i = 0; i < 1000; ++i) disturb::at(Place::read);
        check(disturb::g_counts[0].events.load() == 0, "a place looks further than its flag");
    }
    std::puts("disturb_test: ok");
    return 0;
}
