// test_driver.hpp: a run's commands (RR7_DRIVER), without the game.
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "test_driver.hpp"

namespace {
void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}
using Names = std::vector<std::string>;
}  // namespace

int main() {
    check(!rr7::driver_file(nullptr, "60") && !rr7::driver_file("", "60") && !rr7::driver_file("run.txt", nullptr) && !rr7::driver_file("run.txt", "") &&
              std::string(rr7::driver_file("run.txt", "60")) == "run.txt",
          "a driver only in a timed run");
    std::map<uint32_t, uint32_t> memory{{0x100, 0x200}, {0x204, 5}, {0x110, 0}};
    std::vector<uint64_t> pictures;
    Names said;
    bool ended = false;
    rr7::TestDriver driver({.readable = [&](uint32_t at) { return memory.contains(at); },
                            .read = [&](uint32_t at) { return memory.at(at); },
                            .write = [&](uint32_t at, uint32_t value) { memory.at(at) = value; },
                            .picture = [&](uint64_t flip) { pictures.push_back(flip); },
                            .dump = [&](const std::string& file) { said.push_back("dump " + file); },
                            .say = [&](const std::string& text) { said.push_back(text); },
                            .speed = [&](int times) { return (times == 3 || times == -2) && (said.push_back("speed"), true); },
                            .set = [&](const std::string& setting) { said.push_back("set " + setting); },
                            .pair = [&](unsigned many) { said.push_back("pair " + std::to_string(many)); },
                            .end = [&] { ended = true; }},
                           {"cross", "start", "left"});
    check(driver.step(1).empty(), "nothing asked for, nothing held");
    // A press, let go again, then the next; a line is taken only when whole.
    driver.add("press cross 2 3  # yes\npress sta");
    check(driver.step(10) == Names{"cross"} && driver.step(11) == Names{"cross"}, "held for two flips");
    check(driver.step(12).empty() && driver.step(14).empty(), "then let go");
    driver.add("rt\n");
    check(driver.step(14).empty() && driver.step(15) == Names{"start"}, "and the next, once it is a whole line");
    // A press while another is held.
    driver.add("drop\nhold cross\npress left+start 1 1\nwait 5\nhold none\n");
    check(driver.step(20) == Names{"cross", "left", "start"} && driver.step(21) == Names{"cross"} && driver.step(22) == Names{"cross"} && driver.step(26) == Names{"cross"}, "held through a press");
    check(driver.step(27).empty(), "none");
    // Places in memory: through pointers, none where one is empty or leads nowhere.
    check(driver.resolve("204") == 0x204u && driver.resolve("100>4") == 0x204u, "a place, and through a pointer");
    check(!driver.resolve("110>4") && !driver.resolve("100>40") && !driver.resolve("x") && !driver.resolve("101") && !driver.resolve(""), "no place");
    driver.add("keep 100>4 1f\nkeep 110>4 1\nuntil 100>4 20 50\npress cross\n");
    check(driver.step(30).empty(), "not there yet");
    driver.step(30);
    check(memory.at(0x204) == 0x1f, "written");
    memory.at(0x204) = 0x20;
    driver.step(30);
    check(driver.step(30) == Names{"cross"}, "there: goes on");
    driver.step(31);
    check(memory.at(0x204) == 0x1f, "kept each flip");
    driver.add("drop\nkeep 100>4 2 110 1\n");
    driver.step(32), driver.step(33);
    check(memory.at(0x204) == 0x1f, "not while the other place holds something else");
    memory.at(0x110) = 1;
    driver.step(34);
    check(memory.at(0x204) == 2, "while it holds it");
    memory.at(0x110) = 0, memory.at(0x204) = 0x1f;
    driver.add("drop\nfree\nuntil 100>4 77 5\nsay 100>4 110>4\nevery 10\nwait 25\nevery 0\nslow 2\nspeed 9\nwalk\nend\n");
    driver.step(40), driver.step(44);
    check(said.back().starts_with("until: 100>4 is there"), "not yet given up");
    driver.step(45);
    check(said.back() == "flip 45 100>4=0000001f 110>4 is nothing", "given up, then said");
    for (uint64_t flip = 46; flip <= 70; ++flip) driver.step(flip);
    check(pictures == std::vector<uint64_t>{46, 56, 66}, "a picture every ten flips");
    check(said.size() > 2 && said[said.size() - 3] == "speed" && said[said.size() - 2] == "not a command: speed 9", "the speed, or none");
    check(said.back() == "not a command: walk" && ended, "a wrong line is said, the rest goes on");
    driver.add("drop\nset fsr3=quality\nset fsr3\n");
    driver.step(80);
    check(said.size() > 1 && said[said.size() - 2] == "set fsr3=quality" && said.back() == "not a command: set fsr3", "a setting, with its value");
    driver.add("pair\npair 6\npair 0\n");
    driver.step(90);
    check(said.size() > 2 && said[said.size() - 3] == "pair 1" && said[said.size() - 2] == "pair 6" && said.back() == "not a command: pair 0", "pictures with those between them");
    return 0;
}
