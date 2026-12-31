// The force commands of Logitech's steering wheels, as the game's own wheel driver sends them (usbd.cpp), read into the
// forces they ask for. Seven bytes each: the first has the force slots it is for in its high half (four slots, a bit
// each) and what to do in its low half; a force's kind and its numbers follow.
//
// What is read here is what the game's own library writes, from its code (the USA program's from 0x3A0308 on: the
// start and the stops, pushes of kind 8, springs of kinds 1 and 11, dampers of kinds 2 and 12), and nothing else: a
// command it hasn't is left out and said in the log.
//
// No SDL and no guest memory here: logitech_force_test.cpp checks it.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

#include "qilin/host/wheel_effects.hpp"

namespace rr7 {

class LogitechForces {
public:
    // One command. False: one this doesn't know (left out).
    bool command(std::span<const uint8_t> bytes) {
        std::array<uint8_t, 7> b{};
        if (bytes.empty()) return false;
        std::copy_n(bytes.begin(), std::min(bytes.size(), b.size()), b.begin());
        const unsigned slots = b[0] >> 4;
        const auto each = [&](auto&& change) {
            for (unsigned i = 0; i < forces_.size(); ++i)
                if (slots >> i & 1u) change(forces_[i]);
        };
        switch (b[0] & 0x0f) {
        case 0x1:  // loaded and started, or its numbers changed as it plays
            if (!known(b[1])) return false;
            each([&](Force& f) { f.bytes = b, f.playing = true; });
            return true;
        case 0x3: each([](Force& f) { f.playing = false; }); return true;
        case 0x4: centring_ = true; return true;
        case 0x5: centring_ = false; return true;
        case 0x8: return true;  // the wheel's range
        default: return false;
        }
    }

    // Everything as when the wheel is plugged in.
    void reset() { *this = {}; }

    qilin::host::WheelForces forces() const {
        qilin::host::WheelForces out;
        for (unsigned i = 0; i < forces_.size(); ++i) {
            const Force& f = forces_[i];
            if (!f.playing) continue;
            const auto& b = f.bytes;
            using Condition = qilin::host::WheelForces::Condition;
            const auto put = [](Condition& to, const Condition& c) {  // (two of a kind: the steeper)
                if (!to.on || std::max(std::fabs(c.left), std::fabs(c.right)) > std::max(std::fabs(to.left), std::fabs(to.right))) to = c;
            };
            const auto steep = [](unsigned k, unsigned most, bool other_way) {
                const float v = static_cast<float>(k) / static_cast<float>(most);
                return other_way ? -v : v;
            };
            const auto place = [](unsigned v, unsigned most) { return static_cast<float>(v) / static_cast<float>(most) * 2 - 1; };
            const auto part = [](unsigned v) { return static_cast<float>(v) / 255.0f; };
            Condition c;
            c.on = true;
            switch (b[1]) {
            case 0x08: out.push += push(b[i & 1u ? 3 : 2]); break;       // two levels: slots 1 and 3, slots 2 and 4
            case 0x01:  // a spring between two places, 8 bits each
                c.from = place(b[2], 255), c.to = place(b[3], 255);
                c.left = steep(b[4] & 7u, 7, b[5] & 1u), c.right = steep(b[4] >> 4 & 7u, 7, b[5] >> 4 & 1u);
                c.most_left = c.most_right = part(b[6]);
                put(out.spring, c);
                break;
            case 0x0b:  // the same with sixteen steps of steepness
                c.from = place(b[2], 255), c.to = place(b[3], 255);
                c.left = steep(b[4] & 15u, 15, b[5] & 1u), c.right = steep(b[4] >> 4, 15, b[5] >> 4 & 1u);
                c.most_left = c.most_right = part(b[6]);
                put(out.spring, c);
                break;
            case 0x02:  // a damper: each way's strength and sign
                c.left = steep(b[2] & 7u, 7, b[3] & 1u), c.right = steep(b[4] & 7u, 7, b[5] & 1u);
                put(out.damper, c);
                break;
            case 0x0c:
                c.left = steep(b[2] & 15u, 15, b[3] & 1u), c.right = steep(b[4] & 15u, 15, b[5] & 1u);
                c.most_left = c.most_right = part(b[6]);
                put(out.damper, c);
                break;
            default: break;
            }
        }
        if (centring_ && !out.spring.on) out.spring = {true, 0, 0, 0.5f, 0.5f, 1, 1};  // (a gentle one: *a stated choice*)
        out.push = std::clamp(out.push, -1.0f, 1.0f);
        return out;
    }

private:
    struct Force {
        bool playing = false;
        std::array<uint8_t, 7> bytes{};
    };

    static bool known(uint8_t kind) {
        switch (kind) {
        case 0x01: case 0x02: case 0x08: case 0x0b: case 0x0c: return true;
        default: return false;
        }
    }
    // 0x80 is no force, below it is to the right, above it to the left: so the wheel's bytes are described in public
    // (wiibrew.org, Logitech USB steering wheel), and so the game knocks the wheel away from a wall: above 0x80 as the car
    // runs into the one on its right, below as into the one on its left (tried with RR7_WHEEL=1).
    static float push(uint8_t level) { return std::clamp((128.0f - static_cast<float>(level)) / 127.0f, -1.0f, 1.0f); }

    std::array<Force, 4> forces_{};
    bool centring_ = false;
};

}  // namespace rr7
