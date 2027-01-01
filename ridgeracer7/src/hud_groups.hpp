// Where a frame's 2D is put in a wider picture, or with insets (renderer_set_hud): its draws in groups that touch, each group at
// a side of the picture or in its middle. Apart from the renderer, so that a test can go through it (picture_rules_test).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

namespace rr7 {
// A 2D draw's place: the rectangle it spans, -1 to 1 each way, y down.
struct HudRect {
    float x0, x1, y0, y1;
    int across = 0, down = 0;  // its group's side: -1 left (top), 0 the middle, 1 right (bottom)
};
inline constexpr float kHudMiddle = 0.2f;  // (a group reaching into the middle fifth is the middle's: a message, a menu)
inline constexpr float kHudNear = 0.02f;   // (draws this near each other, or nearer, are one group)
// Whether a draw covers all of one player's half of a split screen: a viewport over the upper or lower half of the surface, from
// side to side, and in it a quad, or the one large triangle (-1,-1) (3,-1) (-1,3) the game's passes over a scene are. `box` is
// what its vertices span in the viewport's own -1 to 1. In a wider picture it is stretched as a pass over the whole picture is,
// whose corners alone the vertex programs know (rsx_spirv.cpp). A quad with a picture of the game's files in it (`from_memory`) is
// none: over the whole picture such a one keeps its shape as well.
struct HudWindow {
    uint32_t x0, y0, x1, y1;  // the viewport, in the surface's pixels
};
inline bool split_pass(const HudWindow& w, uint32_t width, uint32_t height, const HudRect& box, uint32_t vertices, bool from_memory) {
    constexpr float edge = 0.999f;
    if (w.x0 != 0 || w.x1 != width || height < 2 || (from_memory && vertices != 3)) return false;
    if (!(w.y0 == 0 && w.y1 == height / 2) && !(w.y0 == height / 2 && w.y1 == height)) return false;
    const float far_edge = vertices == 3 ? 3.0f * edge : edge;
    return (vertices == 3 || vertices == 4) && box.x0 <= -edge && box.y0 <= -edge && box.x1 >= far_edge && box.y1 >= far_edge;
}
inline bool hud_touch(const HudRect& a, const HudRect& b) {
    return a.x0 <= b.x1 + kHudNear && b.x0 <= a.x1 + kHudNear && a.y0 <= b.y1 + kHudNear && b.y0 <= a.y1 + kHudNear;
}
inline bool hud_within(const HudRect& r, const HudRect& in) {
    return r.x0 >= in.x0 - kHudNear && r.x1 <= in.x1 + kHudNear && r.y0 >= in.y0 - kHudNear && r.y1 <= in.y1 + kHudNear;
}

class HudGroups {
public:
    std::vector<HudRect> now;  // this frame's 2D so far

    // At a flip: this frame's draws grouped, each given its group's side, for the next frame's to be placed by.
    void turn() {
        const size_t n = now.size();
        if (n == 0) {
            last_.clear(), settled_.clear();
            return;
        }
        // What has stood at a side for a while stays there when a message comes to touch it (the course map jumped to the
        // middle with each "WRONG WAY", whose banner reaches from it across the picture): its draws are its own group's
        // alone, as long as they still fill its place.
        owner_.assign(n, kNone);
        for (size_t g = 0; g < settled_.size();) {
            Settled& s = settled_[g];
            if (s.frames < kSettled) {
                ++g;
                continue;
            }
            HudRect all = nothing();
            for (size_t i = 0; i < n; ++i)
                if (owner_[i] == kNone && hud_within(now[i], s.place)) add(all, now[i]), owner_[i] = g;
            if (same_place(all, s.place)) {
                s.seen = true, ++g;
                continue;
            }
            for (size_t i = 0; i < n; ++i)
                if (owner_[i] == g) owner_[i] = kNone;
            settled_.erase(settled_.begin() + static_cast<std::ptrdiff_t>(g));
        }
        group_draws(n);
        for (size_t i = 0; i < n; ++i) {
            if (owner_[i] != kNone) {
                now[i].across = settled_[owner_[i]].place.across, now[i].down = settled_[owner_[i]].place.down;
                continue;
            }
            HudRect& g = group_[find(i)];
            g.across = g.x1 <= -kHudMiddle ? -1 : g.x0 >= kHudMiddle ? 1 : 0;
            g.down = g.y1 <= -kHudMiddle ? -1 : g.y0 >= kHudMiddle ? 1 : 0;
            now[i].across = g.across, now[i].down = g.down;
        }
        // The groups at a side counted, each as long as it stays where it is.
        for (size_t i = 0; i < n; ++i) {
            const HudRect& g = group_[i];
            if (owner_[i] != kNone || find(i) != i || g.across == 0) continue;
            const auto known = std::find_if(settled_.begin(), settled_.end(), [&](const Settled& s) {
                return !s.seen && s.frames < kSettled && s.place.across == g.across && s.place.down == g.down && same_place(s.place, g);
            });
            if (known != settled_.end()) known->seen = true, ++known->frames;
            else if (settled_.size() < kMostSettled) settled_.push_back({g, 1, true});
        }
        std::erase_if(settled_, [](Settled& s) {
            const bool gone = !s.seen;
            s.seen = false;
            return gone;
        });
        std::swap(last_, now);
        now.clear();
    }

    // A draw's side, by the groups of the last frame's draws it touches: one side if they all have it, else the middle (and
    // the middle where it touches none, a draw new this frame: placed from the next). In a settled group's place, that one's.
    void side(const HudRect& r, int& across, int& down) const {
        bool any = false;
        across = down = 0;
        for (const Settled& s : settled_)
            if (s.frames >= kSettled && hud_within(r, s.place)) {
                across = s.place.across, down = s.place.down;
                return;
            }
        for (const HudRect& last : last_) {
            if (!hud_touch(r, last)) continue;
            if (!any) across = last.across, down = last.down, any = true;
            else if (last.across != across || last.down != down) {
                across = down = 0;
                return;
            }
        }
    }

private:
    struct Settled {
        HudRect place;
        unsigned frames;
        bool seen;
    };
    static constexpr unsigned kSettled = 60;       // frames a group is at a side before it keeps it
    static constexpr float kHudSame = 0.05f;       // how far a group's edges move with it still the same
    static constexpr size_t kMostSettled = 32, kNone = SIZE_MAX;
    std::vector<HudRect> last_, group_;
    std::vector<Settled> settled_;
    std::vector<size_t> owner_, root_, by_left_;

    static HudRect nothing() { return {2.0f, -2.0f, 2.0f, -2.0f}; }
    static void add(HudRect& to, const HudRect& r) {
        to.x0 = std::min(to.x0, r.x0), to.x1 = std::max(to.x1, r.x1), to.y0 = std::min(to.y0, r.y0), to.y1 = std::max(to.y1, r.y1);
    }
    static bool same_place(const HudRect& a, const HudRect& b) {
        return std::fabs(a.x0 - b.x0) <= kHudSame && std::fabs(a.x1 - b.x1) <= kHudSame && std::fabs(a.y0 - b.y0) <= kHudSame && std::fabs(a.y1 - b.y1) <= kHudSame;
    }
    size_t find(size_t i) {
        while (root_[i] != i) i = root_[i] = root_[root_[i]];
        return i;
    }
    // The draws that touch, by way of each other, given one root, and its group's rectangle (those of a settled group left out).
    void group_draws(size_t n) {
        root_.resize(n);
        std::iota(root_.begin(), root_.end(), size_t{0});
        const auto join = [&](size_t i, size_t j, size_t component) {
            if (owner_[j] == kNone && root_[j] != component && hud_touch(now[i], now[j])) root_[find(j)] = component;
        };
        bool sweep = false;
        if (n >= 32) {
            // If every rectangle spans the same column, sorting by the left edge cannot skip any pairs.
            float latest_left = now.front().x0, earliest_right = now.front().x1;
            for (const HudRect& rect : now) latest_left = std::max(latest_left, rect.x0), earliest_right = std::min(earliest_right, rect.x1);
            sweep = latest_left > earliest_right + kHudNear;
        }
        if (!sweep) {
            for (size_t i = 0; i < n; ++i) {
                if (owner_[i] != kNone) continue;
                const size_t component = find(i);
                for (size_t j = i + 1; j < n; ++j) join(i, j, component);
            }
        } else {
            // Large HUDs include many rectangles that are too far apart to share a group.
            by_left_.resize(n);
            std::iota(by_left_.begin(), by_left_.end(), size_t{0});
            std::ranges::sort(by_left_, [&](size_t a, size_t b) { return now[a].x0 < now[b].x0; });
            for (size_t i = 0; i < n; ++i) {
                const size_t first = by_left_[i];
                if (owner_[first] != kNone) continue;
                const size_t component = find(first);
                const float right = now[first].x1 + kHudNear;
                for (size_t j = i + 1; j < n && now[by_left_[j]].x0 <= right; ++j) join(first, by_left_[j], component);
            }
        }
        group_.assign(n, nothing());
        for (size_t i = 0; i < n; ++i)
            if (owner_[i] == kNone) add(group_[find(i)], now[i]);
    }
};
}  // namespace rr7
