// The force commands of Logitech's steering wheels, as the game's own wheel driver sends them (usbd.cpp), read into the
// forces they ask for. Seven bytes each: the first has the force slots it is for in its high half (four slots, a bit
// each) and what to do in its low half; a force's kind and its numbers follow.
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
        case 0x0:  // loaded, not started
        case 0x1:  // loaded and started
        case 0xc:  // its numbers changed
            if (!known(b[1])) return false;
            each([&](Force& f) {
                f.bytes = b;
                if ((b[0] & 0x0f) == 0x1) f.playing = true;
            });
            return true;
        case 0x2: each([](Force& f) { f.playing = true; }); return true;
        case 0x3: each([](Force& f) { f.playing = false; }); return true;
        case 0x4: centring_ = true; return true;
        case 0x5: centring_ = false; return true;
        case 0xe:  // the wheel's own centring: how steep each way, and the most
            centring_bytes_ = b;
            return true;
        case 0x8:  // the wheel's mode and range
        case 0x9:  // its lights
        case 0xa:  // its watchdog
        case 0xd:  // its loop's pace
        case 0xf:  // its dead band
            return true;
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
            case 0x00: out.push += push(b[2 + i]); break;                // a level for each slot
            case 0x08: out.push += push(b[i & 1u ? 3 : 2]); break;       // two levels: slots 1 and 3, slots 2 and 4
            case 0x01:  // a spring between two places, 8 bits each
                c.from = place(b[2], 255), c.to = place(b[3], 255);
                c.left = steep(b[4] & 7u, 7, b[5] & 1u), c.right = steep(b[4] >> 4 & 7u, 7, b[5] >> 4 & 1u);
                c.most_left = c.most_right = part(b[6]);
                put(out.spring, c);
                break;
            case 0x0b:  // the same, 11 bits
                c.from = place(b[2] * 8u + (b[5] >> 1 & 7u), 2047), c.to = place(b[3] * 8u + (b[5] >> 5 & 7u), 2047);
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
            case 0x0e:
                c.left = part(b[2]), c.right = part(b[3]);
                c.most_left = c.most_right = part(b[4]);
                if (b[5] & 0x01u) c.left = -c.left;
                if (b[5] & 0x10u) c.right = -c.right;
                put(out.friction, c);
                break;
            case 0x03: put(out.spring, centring(b, 7)); break;
            case 0x0d: put(out.spring, centring(b, 15)); break;
            default: break;
            }
        }
        if (centring_ && !out.spring.on) out.spring = centring(centring_bytes_, centring_bytes_[1] == 0x0d ? 15 : 7);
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
        case 0x00: case 0x01: case 0x02: case 0x03: case 0x08: case 0x0b: case 0x0c: case 0x0d: case 0x0e: return true;
        default: return false;
        }
    }
    // 0x80 is no force; above it to the right.
    static float push(uint8_t level) { return std::clamp((static_cast<float>(level) - 128.0f) / 127.0f, -1.0f, 1.0f); }
    // A spring about the middle: each way's steepness and the most of both.
    static qilin::host::WheelForces::Condition centring(const std::array<uint8_t, 7>& b, unsigned most) {
        qilin::host::WheelForces::Condition c;
        c.on = true;
        c.left = static_cast<float>(std::min<unsigned>(b[2], most)) / static_cast<float>(most);
        c.right = static_cast<float>(std::min<unsigned>(b[3], most)) / static_cast<float>(most);
        c.most_left = c.most_right = static_cast<float>(b[4]) / 255.0f;
        return c;
    }

    std::array<Force, 4> forces_{};
    bool centring_ = false;
    std::array<uint8_t, 7> centring_bytes_{0xfe, 0x03, 0x04, 0x04, 0xff, 0, 0};  // (until the game sets it: a gentle one)
};

}  // namespace rr7
