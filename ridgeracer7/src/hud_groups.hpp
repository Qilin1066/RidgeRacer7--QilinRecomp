// Where a frame's 2D is put in a wider picture, or with insets (renderer_set_hud): its draws in groups that touch, each group at
// a side of the picture or in its middle. Apart from the renderer, so that a test can go through it (picture_rules_test).
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <numeric>
#include <optional>
#include <vector>

namespace rr7 {
// A 2D draw's place: the rectangle it spans, -1 to 1 each way, y down.
struct HudRect {
    float x0, x1, y0, y1;
    int across = 0, down = 0;  // its group's side: -1 left (top), 0 the middle, 1 right (bottom)
};
inline constexpr float kHudMiddle = 0.2f;  // (a group reaching into the middle fifth is the middle's: a message, a menu)
inline constexpr float kHudNear = 0.02f;   // (draws this near each other, or nearer, are one group)
// The game lays its 2D out on 1280 by 720, half a pixel to the right and up: three quarters of one of its 1920 by 1080. Its films,
// the menus' backdrops and the fades so end short of the picture's left and bottom edges, by a line of black that a television hid
// behind its frame and a monitor shows. Where a rectangle of four corners is meant to span the picture, from side to side and from top
// to bottom, none of its edges more than a pixel short of it: what its viewport is made larger by and moved by, in the viewport's sizes, to end there.
struct EdgeFit {
    float scale_x = 1, scale_y = 1, move_x = 0, move_y = 0;
    bool any() const { return scale_x != 1 || scale_y != 1 || move_x != 0 || move_y != 0; }
};
inline EdgeFit whole_picture_fit(const HudRect& place, uint32_t vertices, uint32_t width, uint32_t height) {
    EdgeFit fit;
    if (vertices != 4 || !width || !height) return fit;
    const auto near_edges = [](float low, float high, uint32_t size) {
        const float pixel = 2.0f / static_cast<float>(size);
        return low + 1 <= pixel && 1 - high <= pixel;
    };
    if (!near_edges(place.x0, place.x1, width) || !near_edges(place.y0, place.y1, height)) return fit;
    const auto along = [](float low, float high, float& scale, float& move) {
        if (low <= -1 && high >= 1) return;
        const float from = std::min(low, -1.0f), to = std::max(high, 1.0f);  // (what reaches past the picture stays there)
        scale = (to - from) / (high - low), move = (1 + from - scale * (1 + low)) / 2;
    };
    along(place.x0, place.x1, fit.scale_x, fit.move_x), along(place.y0, place.y1, fit.scale_y, fit.move_y);
    return fit;
}
// A frame's 2D quads so far, and where a new one's sides are to lie so that it meets them (above the game's own resolution).
// The game puts a button's frame, a panel, together from pieces that don't quite meet: one ends at 709.0, the next begins at
// 709.3. At its own size no pixel's middle lies between the two; drawn twice as large one does, and a dark line ran through every
// button of the pause menu. So where two that stand in one row (or column) have sides that the game's own pixels can't tell
// apart, the later one's goes to the earlier one's; the same for two that lie over each other by as little, a line twice as bright.
class HudSeams {
public:
    void begin() { drawn_.clear(); }
    // `place` as it is to be drawn on a picture of `width` by `height` of the game's pixels; remembered as that.
    HudRect met(HudRect place, uint32_t width, uint32_t height) {
        constexpr size_t kMost = 1024;  // (a frame has some hundreds)
        if (!width || !height || !(place.x1 > place.x0) || !(place.y1 > place.y0)) return place;
        const HudRect was = place;
        for (size_t i = drawn_.size(); i-- > 0;) {
            const HudRect& d = drawn_[i];
            if (level(d.y0, was.y0, height) && level(d.y1, was.y1, height)) join(was.x0, was.x1, d.x0, d.x1, width, place.x0, place.x1);
            if (level(d.x0, was.x0, width) && level(d.x1, was.x1, width)) join(was.y0, was.y1, d.y0, d.y1, height, place.y0, place.y1);
        }
        if (drawn_.size() < kMost) drawn_.push_back(place);
        return place;
    }
    // What the viewport is made larger by and moved by for `from` to be drawn at `to`; across, the vertex program has divided by `narrowed`.
    static EdgeFit fit(const HudRect& from, const HudRect& to, float narrowed = 1.0f) {
        EdgeFit out;
        const auto along = [](float low, float high, float to_low, float to_high, float by, float& scale, float& move) {
            if (low == to_low && high == to_high) return;
            scale = (to_high - to_low) / (high - low), move = (1 - scale + (to_low - scale * low) / by) / 2;
        };
        along(from.x0, from.x1, to.x0, to.x1, narrowed, out.scale_x, out.move_x), along(from.y0, from.y1, to.y0, to.y1, 1.0f, out.scale_y, out.move_y);
        return out;
    }

private:
    static float pixels(float at, uint32_t size) { return (at + 1) / 2 * static_cast<float>(size); }
    // (The first of the game's pixels whose middle is not before `at`.)
    static bool same_pixel(float a, float b, uint32_t size) { return std::ceil(pixels(a, size) - 0.5f) == std::ceil(pixels(b, size) - 0.5f); }
    static bool level(float a, float b, uint32_t size) { return std::fabs(pixels(a, size) - pixels(b, size)) < 1.0f; }
    // (Only a piece of some size: one of a pixel or two would be half gone.)
    static void join(float low, float high, float other_low, float other_high, uint32_t size, float& to_low, float& to_high) {
        if (pixels(high, size) - pixels(low, size) < 2.0f) return;
        if (low == to_low && low != other_high && same_pixel(low, other_high, size)) to_low = other_high;
        if (high == to_high && high != other_low && same_pixel(high, other_low, size)) to_high = other_low;
    }
    std::vector<HudRect> drawn_;
};
// Whether a quad reaches from side to side of the game's picture, to within a pixel: a shade over the race, a band above and below it.
inline bool side_to_side(const HudRect& place, uint32_t vertices, uint32_t width) {
    const float pixel = width ? 2.0f / static_cast<float>(width) : 0.0f;
    return vertices == 4 && width && place.x0 <= pixel - 1 && place.x1 >= 1 - pixel;
}
inline bool top_to_bottom(const HudRect& place, uint32_t height) {
    const float pixel = height ? 2.0f / static_cast<float>(height) : 0.0f;
    return height && place.y0 <= pixel - 1 && place.y1 >= 1 - pixel;
}
// Whether what a quad shows of its texture (RGBA8, from u0 to u1 and v0 to v1 of it) has no shape to lose by being made wider: one
// colour all along each row, or one that passes smoothly into another. Such a shade or band is stretched to a wider picture's edges,
// where a picture of the game's keeps its shape.
inline bool smooth_along_rows(const uint8_t* rgba, uint32_t width, uint32_t height, float u0, float u1, float v0, float v1) {
    constexpr int near = 10;  // (of 255, from a texel to the next: a compressed texture's smooth passage goes in steps of up to 8)
    const auto inside = [](float at) { return at >= -0.01f && at <= 1.01f; };
    if (!width || !height || !inside(u0) || !inside(u1) || !inside(v0) || !inside(v1)) return false;
    const auto texels = [](float a, float b, uint32_t size) {
        const float last = static_cast<float>(size - 1);
        const float from = std::clamp(std::min(a, b) * static_cast<float>(size), 0.0f, last), to = std::clamp(std::max(a, b) * static_cast<float>(size) - 0.5f, 0.0f, last);
        return std::array{static_cast<uint32_t>(from), static_cast<uint32_t>(std::max(from, to))};
    };
    const auto across = texels(u0, u1, width), down = texels(v0, v1, height);
    for (uint32_t y = down[0]; y <= down[1]; ++y) {
        const uint8_t* const row = rgba + size_t{y} * width * 4;
        for (size_t x = across[0] + size_t{1}; x <= across[1]; ++x)
            for (size_t c = 0; c < 4; ++c)
                if (std::abs(int{row[x * 4 + c]} - int{row[(x - 1) * 4 + c]}) > near) return false;
    }
    return true;
}
// Whether a draw covers all of one player's half of a split screen: a viewport over the upper or lower half of the surface, from
// side to side, and in it a quad, or the one large triangle (-1,-1) (3,-1) (-1,3) the game's passes over a scene are. `box` is
// what its vertices span in the viewport's own -1 to 1. In a wider picture it is stretched as a pass over the whole picture is,
// whose corners alone the vertex programs know (rsx_spirv.cpp). A quad with a picture of the game's files in it (`from_files`) is
// none: over the whole picture such a one keeps its shape as well. (A picture the game copied off the screen is no such one:
// ScreenCopies.)
struct HudWindow {
    uint32_t x0, y0, x1, y1;  // the viewport, in the surface's pixels
};
inline bool split_pass(const HudWindow& w, uint32_t width, uint32_t height, const HudRect& box, uint32_t vertices, bool from_files) {
    constexpr float edge = 0.999f;
    if (w.x0 != 0 || w.x1 != width || height < 2 || (from_files && vertices != 3)) return false;
    if (!(w.y0 == 0 && w.y1 == height / 2) && !(w.y0 == height / 2 && w.y1 == height)) return false;
    const float far_edge = vertices == 3 ? 3.0f * edge : edge;
    return (vertices == 3 || vertices == 4) && box.x0 <= -edge && box.y0 <= -edge && box.x1 >= far_edge && box.y1 >= far_edge;
}
// Whether what a mesh of any number of vertices spans reaches every edge of the picture.
inline bool whole_mesh(const HudRect& box) {
    constexpr float edge = 0.999f;
    return box.x0 <= -edge && box.y0 <= -edge && box.x1 >= edge && box.y1 >= edge;
}
// Whether a 2D draw is the scene's own, and isn't narrowed into the middle of a wider picture: the screen's own wider surface
// (`screen`) drawn again over all of it (`box`) by more than its corners. The nitrous' streaks are that, a disc of 585 vertices with
// a file's texture of noise: they pressed the race into the middle 16:9 for as long as they were drawn, an old picture at both sides
// (issue 57).
inline bool screen_again(bool screen, const HudRect& box) { return screen && whole_mesh(box); }
// The pictures the game copied off the screen into textures, rows from side to side (the NV3089's: renderer_screen_copied). In guest
// memory such a picture is the game's size, whatever the screen's is: all the wider picture's width pressed into it, so that it
// is right only where it is stretched again. On the split screen each frame draws one player's half anew and puts the other's
// there as the frame before left it, by such a copy: kept in its shape, as a picture of the game's files is, it stood in the
// middle with nothing at its sides, each half in turn. What tells the two apart is that the copy was seen being made, and that
// what the texture is read from still holds it: some of its bytes are compared, as the game can load a file there later. (The
// game's library copies 1,024 pixels across at most: such a picture comes in two strips, side by side.)
class ScreenCopies {
public:
    struct Picture {
        uint32_t address = 0, pitch = 0, bytes = 0, rows = 0;  // `bytes` to a row
        bool operator==(const Picture&) const = default;
    };
    // Where on the screen a strip was copied from: how far into its rows, of how many bytes, and where the first of those is.
    struct Strip {
        uint32_t across = 0, width = 0, row = 0;
    };
    // `memory`: where guest address 0 is; `wide`: how much wider than the game's the screen was.
    void copied(const uint8_t* memory, const Picture& strip, const Strip& from, float wide) {
        if (from.across != 0) {
            Kept& k = kept_[(next_ - 1) % kept_.size()];  // (the strip before it, just copied)
            if (k.picture.rows != strip.rows || k.picture.pitch != strip.pitch || k.picture.bytes != from.across || k.picture.address + from.across != strip.address ||
                k.row != from.row || k.width != from.width || k.wide != wide)
                return forget(strip);
            k.picture.bytes += strip.bytes;
            if (k.picture.bytes == k.width) k.mark = mark(memory, k.picture);
            return;
        }
        forget(strip);
        kept_[next_++ % kept_.size()] = {strip, strip.bytes == from.width ? mark(memory, strip) : 0, from.width, from.row, wide};
    }
    // Something else was written over it.
    void forget(const Picture& over) {
        const auto end = [](const Picture& p) { return uint64_t{p.address} + uint64_t{p.rows - 1} * p.pitch + p.bytes; };
        for (Kept& k : kept_)
            if (k.picture.rows && over.rows && k.picture.address < end(over) && over.address < end(k.picture)) k = {};
    }
    // Whether a texture is such a picture, of a screen as wide as the one it is now drawn on.
    bool holds(const uint8_t* memory, const Picture& texture, float wide) const {
        for (const Kept& k : kept_)
            if (k.picture.rows && k.picture.bytes == k.width && k.picture == texture) return k.wide == wide && k.mark == mark(memory, texture);
        return false;
    }

private:
    struct Kept {
        Picture picture;
        uint64_t mark = 0;  // (once all its width is there)
        uint32_t width = 0, row = 0;
        float wide = 1.0f;
    };
    std::array<Kept, 8> kept_{};
    size_t next_ = 0;

    // Sixteen pixels of each of sixteen rows spread over it.
    static uint64_t mark(const uint8_t* memory, const Picture& p) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint64_t y = 0; y < 16; ++y)
            for (uint64_t x = 0; x < 16; ++x) {
                const uint8_t* const at = memory + p.address + y * p.rows / 16 * p.pitch + x * (p.bytes / 4) / 16 * 4;
                for (size_t i = 0; i < 4; ++i) h = (h ^ at[i]) * 0x100000001b3ull;
            }
        return h;
    }
};
// Where on the surface at `address` a copy's rows are from; nothing if they aren't rows of it.
inline std::optional<ScreenCopies::Strip> strip_of_screen(uint32_t from, uint32_t from_pitch, uint32_t bytes, uint32_t rows, uint32_t address, uint32_t pitch,
                                                          uint32_t width_bytes, uint32_t height) {
    if (from < address || from_pitch != pitch || !pitch || !bytes || !rows) return std::nullopt;
    const uint32_t across = (from - address) % pitch, down = (from - address) / pitch;
    if (uint64_t{across} + bytes > width_bytes || uint64_t{down} + rows > height) return std::nullopt;
    return ScreenCopies::Strip{across, width_bytes, from - across};
}
// Whether such a strip is of one player's half of a split screen: the rows of the screen's upper or lower half, all of them.
constexpr bool strip_of_half(const ScreenCopies::Strip& strip, uint32_t rows, uint32_t address, uint32_t pitch, uint32_t height) {
    return rows && rows * 2 == height && (strip.row == address || strip.row == address + rows * pitch);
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
    HudSeams seams;

    // A frame's drawing begins, and a picture's between two; then each 2D draw as it comes; then a shade over the whole picture.
    // What comes after a shade with 2D under it is a menu over the race (the pause): it stays together in the middle, and is none of
    // the HUD's groups. (The pause's title, where the course map had long stood, went to the side with it, "MENU" left behind.)
    void begin() { drawn_ = over_ = false, backdrop_ = 0, seams.begin(); }
    void drew() { drawn_ = true; }
    void shade() { over_ = drawn_; }
    bool over() const { return over_; }
    // A picture of the game's files over the whole surface at `address`, kept in the middle: a menu's backdrop. What the menu has of
    // 3D on it ends where the backdrop does, as at the game's own edges. (The car of the last page before a race stood out past it.)
    void backdrop(uint32_t address) { backdrop_ = uint64_t{address} + 1; }
    bool on_backdrop(uint32_t address) const { return backdrop_ == uint64_t{address} + 1; }

    // At a flip: this frame's draws grouped, each given its group's side, for the next frame's to be placed by.
    void turn() {
        begin();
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
    bool drawn_ = false, over_ = false;
    uint64_t backdrop_ = 0;  // (its address and 1: 0 is none)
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
