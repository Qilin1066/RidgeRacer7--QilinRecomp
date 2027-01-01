#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string_view>

#include <filesystem>
#include <vector>

#include "font_file.hpp"
#include "kernel.hpp"

namespace {
std::array<uint8_t, 65536> memory{};
uint32_t next = 8192;
bool refuse = false;

// A one-glyph bitmap font for the fixture. Its diagonal strokes use both
// set and clear bits in every row.
constexpr std::string_view bdf = R"(STARTFONT 2.1
FONT -qilin-fixture-medium-r-normal--8-80-72-72-c-80-iso10646-1
SIZE 8 72 72
FONTBOUNDINGBOX 8 8 0 0
STARTPROPERTIES 4
FONT_ASCENT 8
FONT_DESCENT 0
CHARSET_REGISTRY "ISO10646"
CHARSET_ENCODING "1"
ENDPROPERTIES
CHARS 1
STARTCHAR A
ENCODING 65
SWIDTH 1000 0
DWIDTH 8 0
BBX 8 8 0 0
BITMAP
18
24
42
7E
42
42
42
00
ENDCHAR
ENDFONT
)";

constexpr uint32_t config = 16, library_out = 32, renderer = 64, font = 128, metrics = 160, info = 256, surface = 320;
constexpr uint32_t pixels = 512, font_data = 1024;
constexpr uint64_t invalid = 0x80540002u, uninitialised = 0x80540003u;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

uint64_t call(std::string_view name, std::initializer_list<uint64_t> args = {}, double f1 = 0, double f2 = 0) {
    rr7::Cpu cpu;
    std::copy(args.begin(), args.end(), cpu.r + 3);
    cpu.f[1] = f1;
    cpu.f[2] = f2;
    for (const auto& import : rr7::font_imports()) if (name == import.name) {
        import.handler(cpu);
        return cpu.r[3];
    }
    check(false, "missing font import");
    return 0;
}
}

namespace rr7 {
uint8_t* guest_memory() { return memory.data(); }
GameInfo game_info{};
const GameInfo& game() { return game_info; }
uint32_t try_allocate(uint32_t bytes, uint32_t alignment) {
    if (refuse) return 0;
    const uint32_t at = (next + alignment - 1) & ~(alignment - 1);
    if (at + bytes > memory.size()) return 0;
    next = at + bytes;
    return at;
}
void store32(uint32_t address, uint32_t value) {
    for (uint32_t i = 0; i < 4; ++i) memory.at(address + i) = static_cast<uint8_t>(value >> (24 - 8 * i));
}
uint32_t load32(uint32_t address) {
    uint32_t result = 0;
    for (uint32_t i = 0; i < 4; ++i) result = (result << 8) | memory.at(address + i);
    return result;
}
}

// A font file's table of contents, with one table said to be longer than the file.
void damaged_file() {
    std::vector<uint8_t> file(12 + 16 + 100);
    file[5] = 1;                 // one table
    std::memcpy(file.data() + 12, "glyf", 4);
    file[12 + 11] = 28;          // at 28
    file[12 + 15] = 100;         // of 100 bytes
    check(rr7::whole_font_file(file), "a whole font file");
    for (size_t size = 0; size < file.size(); ++size)
        if (rr7::whole_font_file(std::span(file).first(size))) check(false, "a font file cut short anywhere is known for it");
    std::memcpy(file.data() + 12, "DSIG", 4);
    check(rr7::whole_font_file(std::span(file).first(60)), "a table nothing is drawn from may be cut");
    check(rr7::wants_stand_in(0x1f3ce) && rr7::wants_stand_in(0x0e01), "an emoji and a letter no font has are shown as a question mark");
    for (const uint32_t unseen : {0x0au, 0x200du, 0xfe0fu, 0xe001u, 0x1f3fbu, 0x301u})
        check(!rr7::wants_stand_in(unseen), "what was never to be seen stays unseen");
}

// With the folder of a PS3's system software (the owner's, never in CI): letters New Rodin hasn't.
void real_fonts(const char* flash) {
    rr7::game_info.flash = flash;
    const auto library = rr7::load32(library_out);
    constexpr auto measure = "cellFontGetCharGlyphMetrics";
    rr7::store32(config, 0x101), rr7::store32(config + 4, 1);
    check(call("cellFontOpenFontset", {library, config, font}) == 0 && call("cellFontSetScalePixel", {font}, 24, 24) == 0, "open the console's set");
    for (const uint32_t code : {0x41u, 0x3042u, 0x142u, 0x11bu, 0x15fu, 0xd55cu, 0x4eecu})
        check(call(measure, {font, code, metrics}) == 0 && std::bit_cast<float>(rr7::load32(metrics)) > 0, "a Latin, Japanese, Polish, Czech, Turkish, Korean and Chinese letter");
    check(call(measure, {font, '?', metrics}) == 0 && call(measure, {font, 0x1f3ce, info}) == 0 && rr7::load32(metrics + 16) == rr7::load32(info + 16),
          "an emoji is as wide as the question mark shown for it");
    check(call(measure, {font, 0xfe0f, metrics}) == 0x80540012u, "a variation mark stays unseen");
    check(call("cellFontCloseFont", {font}) == 0, "close the set");
}

int main(int argc, char** argv) {
    damaged_file();
    constexpr auto init = "cellFontInitializeWithRevision", ft = "cellFontInitLibraryFreeTypeWithRevision";
    constexpr auto open = "cellFontOpenFontMemory", make = "cellFontCreateRenderer", scale = "cellFontSetScalePixel";
    constexpr auto bind = "cellFontBindRenderer", unbind = "cellFontUnbindRenderer", destroy = "cellFontDestroyRenderer";
    constexpr auto surface_init = "cellFontRenderSurfaceInit", scissor = "cellFontRenderSurfaceSetScissor";
    constexpr auto draw = "cellFontRenderCharGlyphImage", measure = "cellFontGetCharGlyphMetrics";
    check(call(make, {1, config, renderer}) == uninitialised, "renderer needs a library");
    check(call(init, {0, config}) == 0 && call(init, {0, config}) == 0x80540006u, "initialization status");
    refuse = true;
    check(call(ft, {0, config, library_out}) == 0x80540004u && rr7::load32(library_out) == 0, "library allocation failure");
    refuse = false;
    check(call(ft, {0, config, library_out}) == 0, "init FreeType handle");
    const auto library = rr7::load32(library_out);
    check(call(make, {library + 1, config, renderer}) == invalid, "foreign library handle");
    check(call(open, {library, UINT32_MAX - 3, 32, 0, 0, font}) == invalid, "font span stays in guest address space");
    check(call(open, {library, font_data, 12, 0, 0, font}) == 0x8054000bu && rr7::load32(font) == 0, "invalid font data fails without publication");
    check(call("cellFontOpenFontset", {library, config, font}) == 0x80540008u, "unsupported font set returns its error");
    if (argc > 1) real_fonts(argv[1]);
    std::memcpy(memory.data() + font_data, bdf.data(), bdf.size());
    check(call(open, {library, font_data, bdf.size(), 0, 0, font}) == 0, "open bitmap font");
    const auto opened = rr7::load32(font + 4);
    check(call(open, {library, font_data, bdf.size(), 0, 0, font}) == 0x8054000fu && rr7::load32(font + 4) == opened,
          "an open handle stays live after a repeated open");
    check(call(scale, {font}, 8, 8) == 0 && call(measure, {font, 65, metrics}) == 0 &&
          std::bit_cast<float>(rr7::load32(metrics)) == 8, "scale and read glyph metrics");
    check(call(scale, {font}, std::numeric_limits<double>::quiet_NaN(), 8) == invalid &&
          call(scale, {font}, std::numeric_limits<double>::max(), 8) == invalid &&
          call(scale, {font}, -0.001, 8) == invalid &&
          call(measure, {font, 65, metrics}) == 0 && std::bit_cast<float>(rr7::load32(metrics)) == 8, "bad scale preserves metrics");
    check(call(measure, {font, 66, metrics}) == 0x80540012u, "missing glyph returns its own error");
    check(call(measure, {font, 0x110000, metrics}) == 0x80540011u, "non-Unicode code returns its own error");
    check(call("cellFontGetFontIdCode", {font, 65, info, info + 4}) == 0 && rr7::load32(info + 4) == 65 &&
          call("cellFontGetFontIdCode", {UINT32_MAX, 65, info, info + 4}) == invalid, "font ID and code query");
    check(call(make, {library, config, renderer}) == 0 && call(make, {library, config, renderer}) == 0x8054000fu &&
          call(unbind, {font}) == 0x80540021u &&
          call(bind, {font, renderer}) == 0 && call(bind, {font, renderer}) == 0x80540020u, "renderer ownership");
    call(surface_init, {surface, pixels, 12, 1, UINT32_MAX, 12});
    check(rr7::load32(surface + 12) == 0 && rr7::load32(surface + 28) == 0, "negative surface width initializes empty");
    call(surface_init, {surface, pixels, 12, 1, 12, 12});
    call(scissor, {surface, 0xfffffffd, 0xfffffffe, 8, 9});
    check(rr7::load32(surface + 20) == 0 && rr7::load32(surface + 28) == 5 && rr7::load32(surface + 32) == 7,
          "scissor retains the unclamped origin while clipping");
    call(scissor, {surface, 2, 3, UINT32_MAX, UINT32_MAX});
    check(rr7::load32(surface + 28) == 12 && rr7::load32(surface + 32) == 12, "huge scissor sizes saturate");
    call(scissor, {surface, 0, 0, 12, 12});
    check(call(draw, {font, 65, surface, 0, 0, metrics, info}, std::numeric_limits<double>::infinity(), 8) == invalid,
          "nonfinite raster position fails safely");
    rr7::store32(surface + 4, 1);
    check(call(draw, {font, 65, surface, 0, 0, metrics, info}, 0, 8) == 0x80540040u, "surface row must fit");
    rr7::store32(surface + 4, 12);
    refuse = true;
    check(call(draw, {font, 65, surface, 0, 0, metrics, info}, 0, 8) == 0x80540023u, "glyph allocation failure returns to the guest");
    refuse = false;
    // (x, y) is the top left of the glyph's line: its baseline is the font's ascent (8) below, so the 8-pixel A is at row 0.
    check(call(draw, {font, 65, surface, 0, 0, metrics, info}, 0, 0) == 0, "draw bitmap glyph");
    const auto image = rr7::load32(info);
    check(rr7::load32(info + 4) == 8 && rr7::load32(info + 8) == 8 && rr7::load32(info + 12) == 8 &&
          rr7::load32(info + 16) == pixels && memory.at(image) == 0 && memory.at(image + 3) == 255,
          "packed monochrome scanline expands into byte coverage");
    // Drawn again, from what the font kept of it: the renderer's image, overwritten meanwhile, and the metrics are whole.
    std::array<uint8_t, 64> first{};
    std::memcpy(first.data(), memory.data() + image, first.size());
    std::memset(memory.data() + image, 0x5a, first.size());
    std::memset(memory.data() + metrics, 0x5a, 32);
    check(call(measure, {font, 65, info + 32}) == 0 && call(scale, {font}, 8, 8) == 0 &&
          call(draw, {font, 65, surface, 0, 0, metrics, info}, 0, 0) == 0 && rr7::load32(info) == image &&
          std::memcmp(first.data(), memory.data() + image, first.size()) == 0 && rr7::load32(metrics) == rr7::load32(info + 32) &&
          std::bit_cast<float>(rr7::load32(metrics)) == 8, "a glyph drawn again is the same");
    check(call(measure, {font, 66, metrics}) == 0x80540012u && call(measure, {font, 66, metrics}) == 0x80540012u &&
          call(draw, {font, 66, surface, 0, 0, metrics, info}, 0, 0) == 0x80540012u, "a missing glyph stays missing");
    check(call(destroy, {renderer}) == 0 && call(draw, {font, 65, surface, 0, 0, metrics, info}, 0, 8) == 0x80540021u,
          "destroy invalidates bindings");
    refuse = true;
    check(call(make, {library, config, renderer}) == 0 && call(bind, {font, renderer}) == 0 &&
          call(draw, {font, 65, surface, 0, 0, metrics, info}, 0, 8) == 0 && rr7::load32(info) == image,
          "a replacement renderer reuses completed scratch storage");
    refuse = false;
    check(call("cellFontEnd") == 0 && call("cellFontEnd") == uninitialised && call(init, {0, config}) == 0 &&
          call(ft, {0, config, library_out}) == 0 && rr7::load32(library_out) != library, "font library can end and restart");
    const auto made = rr7::load32(library_out);
    check(call("cellFontEndLibrary", {made + 1}) == invalid && call("cellFontEndLibrary", {made}) == 0 && call("cellFontEndLibrary", {made}) == uninitialised,
          "the rasteriser is given back once, as the game does on its way out");
    check(call("cellFontEnd") == 0, "release the new library");
}
