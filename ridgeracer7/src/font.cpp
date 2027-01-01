// cellFont and cellFontFT: the system's font library, which opens fonts
// (the console's own sets, or one the game hands it in memory) and draws
// their glyphs for the game to copy into its own buffers.
//
// The console's library is built on FreeType, and so is this (fetched and
// pinned by CMake). The console's own fonts are the player's to supply, as
// the game is: the `data/font` folder of a PS3's system software
// (docs/runtime.md says how to get it). Nothing stands in for them: a font
// set that is asked for and not there stops the game.
//
// **Stated choices, to be compared with the console's output (RPCS3):**
// glyphs are loaded unhinted; "scale pixel" is taken as the em's size in
// pixels; a rendered glyph is placed on whole pixels.
#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <bit>
#include <cmath>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "font_file.hpp"
#include "kernel.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/report.hpp"

namespace rr7 {

namespace {

using qilin::rt::fatal;

// The library's errors (the SDK's CELL_FONT_ERROR_...).
constexpr uint64_t kInvalidParameter = 0x80540002u, kUninitialised = 0x80540003u, kInitialiseFailed = 0x80540004u,
                   kAlreadyInitialised = 0x80540006u, kUnsupportedSet = 0x80540008u,
                   kFontOpenFailed = 0x8054000bu, kAlreadyOpen = 0x8054000fu, kNoCode = 0x80540011u, kNoGlyph = 0x80540012u,
                   kRendererBound = 0x80540020u, kRendererUnbound = 0x80540021u, kRendererAllocationFailed = 0x80540023u,
                   kUnsupportedSurface = 0x80540040u;

constexpr uint32_t kFontMagic = 0x51464e54u, kRendererMagic = 0x5146524eu;  // what marks the game's structures as holding one of ours

struct DoneFace {
    void operator()(FT_Face face) const { FT_Done_Face(face); }
};
using Face = std::unique_ptr<FT_FaceRec, DoneFace>;
// (A function object, not decltype(&std::fclose): GCC warns that the pointer type drops fclose's attributes.)
struct CloseFile {
    void operator()(std::FILE* file) const { std::fclose(file); }
};

// Whether a count fits FreeType's FT_Long (32 bits on Windows, 64 elsewhere). Taking the value as uint64_t keeps Clang
// from calling the check always false where FT_Long is 64 bits.
bool fits_ft_long(uint64_t value) { return value <= static_cast<uint64_t>(std::numeric_limits<FT_Long>::max()); }

// A glyph as FreeType gave it at one scale: its metrics and, once it has been drawn, its pixels, a byte of coverage each.
// The game measures and draws the same few characters again for every line it redraws, and each took FreeType through the
// character map, the outline and the rasteriser again.
struct Glyph {
    bool missing = false;  // no face has the character
    bool drawn = false;    // `left` to `coverage` are set
    bool readable = true;  // its bitmap was one copy_coverage knows
    FT_Glyph_Metrics metrics{};
    int left = 0, top = 0;
    uint32_t width = 0, rows = 0;
    std::vector<uint8_t> coverage;
};
struct GlyphKey {
    uint32_t code = 0;
    FT_F26Dot6 w = 0, h = 0;
    bool operator==(const GlyphKey&) const = default;
};
struct GlyphHash {
    size_t operator()(const GlyphKey& k) const {
        return static_cast<size_t>(((uint64_t{k.code} << 32) ^ (static_cast<uint64_t>(k.w) << 16) ^ static_cast<uint64_t>(k.h)) * 0x9E3779B97F4A7C15u >> 16);
    }
};
// What a font keeps of its glyphs, at most: a screen of text several times over. Past it they are let go of together.
constexpr size_t kMostGlyphs = 2048, kMostGlyphBytes = 1u << 20;

using FontFile = std::shared_ptr<const std::vector<uint8_t>>;

struct Font {
    std::vector<FontFile> files;  // a set's fonts, as read (FreeType reads from these)
    std::vector<Face> faces;      // in the order a glyph is looked for
    FT_F26Dot6 scale_w = 0, scale_h = 0;
    bool scaled = false;  // a scale has been set
    std::unordered_map<GlyphKey, Glyph, GlyphHash> glyphs;
    size_t glyph_bytes = 0;
    uint32_t renderer = 0;  // bound to this renderer, or 0
    bool console_set = false;  // one of the console's sets: a character it lacks is looked for in kMoreFonts
    size_t more_tried = 0;     // how many of those were
};
struct Renderer {
    uint32_t image = 0, capacity = 0;  // where a rendered glyph is left for the game, in guest memory
};

std::mutex g_mutex;  // FreeType's library object is used by one thread at a time
bool g_initialised = false;
uint32_t g_library = 0;  // the rasteriser's handle, in guest memory: the game holds a pointer to it
FT_Library g_freetype = nullptr;
std::map<uint32_t, Font> g_fonts;
// The console's font files that open fonts hold, by path: a set opened twice (3.4 MB of fonts) is read and held once.
std::map<std::filesystem::path, std::weak_ptr<const std::vector<uint8_t>>> g_font_files;
std::map<uint32_t, Renderer> g_renderers;
std::multimap<uint32_t, uint32_t> g_free_images;
uint32_t g_next_id = 1;

// The font sets this runtime knows, by the SDK's number for them, and the firmware's files each is made of.
struct FontSet {
    uint32_t type;
    const char* files[4];
};
constexpr FontSet kFontSets[] = {
    // 0x101, the SDK's "New Rodin gothic, Latin set" (its default gothic): New Rodin's own letters, with
    // its Japanese and the extra symbols behind them. *Which files the console makes this set of is
    // taken from the fonts' names, and to be compared with the console's picture.*
    {0x101, {"SCE-PS3-NR-R-JPN.TTF", "SCE-PS3-NR-R-EXT.TTF", nullptr}},
};

// Where a character the set lacks is looked for, in this order: the console's fonts for central and eastern Europe's
// letters (New Rodin has no Polish, Czech or Turkish ones), for Korean and for simplified Chinese, each only if the player's system software has it, and read when it is first needed. (Names
// hold them: a letter that no font has is left out by the game, with another's width.)
constexpr const char* kMoreFonts[] = {"SCE-PS3-RD-R-LATIN2.TTF", "SCE-PS3-VR-R-LATIN2.TTF", "SCE-PS3-YG-R-KOR.TTF", "SCE-PS3-DH-R-CGB.TTF"};

void store_float(uint32_t address, float value) { store32(address, std::bit_cast<uint32_t>(value)); }

bool font_span(uint32_t address, uint64_t size) {
    return address && size <= (uint64_t{1} << 32) - address;
}

uint64_t check_library(uint32_t address) {
    if (!g_initialised || !g_library) return kUninitialised;
    return address == g_library ? kOk : kInvalidParameter;
}

Font* font_of(uint32_t structure) {
    if (!font_span(structure, 8) || load32(structure) != kFontMagic) return nullptr;
    const auto it = g_fonts.find(load32(structure + 4));
    return it == g_fonts.end() ? nullptr : &it->second;
}
Renderer* renderer_of(uint32_t structure) {
    if (!font_span(structure, 8) || load32(structure) != kRendererMagic) return nullptr;
    const auto it = g_renderers.find(load32(structure + 4));
    return it == g_renderers.end() ? nullptr : &it->second;
}

void release_image(Renderer& renderer) {
    if (renderer.image) g_free_images.emplace(renderer.capacity, renderer.image);
    renderer = {};
}

bool allocate_image(Renderer& renderer, uint64_t pixels) {
    if (pixels <= renderer.capacity) return true;
    if (pixels > kRuntimeAreaEnd - kRuntimeArea) return false;
    const uint32_t size = std::max(static_cast<uint32_t>(pixels), 0x4000u);
    Renderer next;
    const auto reusable = g_free_images.lower_bound(size);
    if (reusable != g_free_images.end()) {
        next = {reusable->second, reusable->first};
        g_free_images.erase(reusable);
    } else {
        next = {try_allocate(size, 16), size};
        if (!next.image) return false;
    }
    release_image(renderer);
    renderer = next;
    return true;
}

bool apply_scale(Font& font, double width, double height) {
    if (width < 0 || height < 0) return false;
    const double limit = static_cast<double>(std::numeric_limits<FT_F26Dot6>::max());
    const double w = std::round(width * 64), h = std::round(height * 64);
    if (!std::isfinite(w) || !std::isfinite(h) || w >= limit || h >= limit) return false;
    const auto new_w = static_cast<FT_F26Dot6>(w), new_h = static_cast<FT_F26Dot6>(h);
    if (font.scaled && new_w == font.scale_w && new_h == font.scale_h) return true;  // (as it is already)
    for (const auto& face : font.faces) {
        if (FT_Set_Char_Size(face.get(), new_w, new_h, 72, 72)) {
            for (const auto& previous : font.faces) {
                if (previous == face) break;
                FT_Set_Char_Size(previous.get(), font.scale_w, font.scale_h, 72, 72);
            }
            return false;
        }
    }
    font.scale_w = new_w;
    font.scale_h = new_h;
    font.scaled = true;
    return true;
}

bool unicode_scalar(uint32_t code) { return code <= 0x10ffff && (code < 0xd800 || code > 0xdfff); }

bool copy_coverage(uint8_t* out, const FT_Bitmap& bitmap);
bool add_further_face(Font& font);

// The font's glyph for this character at its scale, with its pixels if `draw`; null if none of its faces gives one.
// Good until the font's next glyph is asked for.
const Glyph* glyph_of(Font& font, uint32_t code, bool draw) {
    const GlyphKey key{code, font.scale_w, font.scale_h};
    const auto known = font.glyphs.find(key);
    if (known != font.glyphs.end()) {
        if (known->second.missing) return nullptr;
        if (known->second.drawn || !draw) return &known->second;
    }
    Glyph glyph;
    bool found = false, given = false;
    for (size_t i = 0; i < font.faces.size() || (!found && add_further_face(font)); ++i) {
        const auto& face = font.faces[i];
        const FT_UInt index = FT_Get_Char_Index(face.get(), code);
        if (!index) continue;
        found = true;
        if (FT_Load_Glyph(face.get(), index, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) continue;
        const FT_GlyphSlot slot = face->glyph;
        if (draw && FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL)) continue;
        glyph.metrics = slot->metrics;
        if (draw) {
            glyph.drawn = true;
            glyph.left = slot->bitmap_left, glyph.top = slot->bitmap_top;
            glyph.width = slot->bitmap.width, glyph.rows = slot->bitmap.rows;
            if (glyph.width && glyph.rows) {
                glyph.coverage.resize(size_t{glyph.width} * glyph.rows);
                glyph.readable = copy_coverage(glyph.coverage.data(), slot->bitmap);
            }
        }
        given = true;
        break;
    }
    if (!given) {
        // (Kept only where no face has the character: one that failed, for want of memory say, is tried again.)
        if (found) return nullptr;
        glyph.missing = true;
    }
    if (known == font.glyphs.end() && (font.glyphs.size() >= kMostGlyphs || font.glyph_bytes + glyph.coverage.size() > kMostGlyphBytes)) {
        font.glyphs.clear();
        font.glyph_bytes = 0;
    }
    font.glyph_bytes += glyph.coverage.size();
    const Glyph& kept = font.glyphs.insert_or_assign(key, std::move(glyph)).first->second;
    return given ? &kept : nullptr;
}

// The same, and for a character that none of the console's fonts has, a question mark: the game gives one without a glyph
// the width of whatever it measured last, and the rest of the line was out of place.
const Glyph* glyph_or_stand_in(Font& font, uint32_t code, bool draw) {
    const Glyph* const glyph = glyph_of(font, code, draw);
    if (glyph || !font.console_set || !wants_stand_in(code)) return glyph;
    return glyph_of(font, '?', draw);
}

// CellFontGlyphMetrics: width, height; then bearing x, bearing y and advance, horizontal and vertical.
void store_metrics(uint32_t out, const FT_Glyph_Metrics& m) {
    const float values[] = {m.width / 64.0f,        m.height / 64.0f,       m.horiBearingX / 64.0f, m.horiBearingY / 64.0f,
                            m.horiAdvance / 64.0f, m.vertBearingX / 64.0f, m.vertBearingY / 64.0f, m.vertAdvance / 64.0f};
    for (uint32_t i = 0; i < 8; ++i) store_float(out + 4 * i, values[i]);
}

// cellFontInitializeWithRevision(revision, CellFontConfig* config)
// The configuration: a buffer for the library's file cache and its size, how many fonts the game may
// have open at once and the memory for them, and flags.
void cellFontInitializeWithRevision(Cpu& c) {
    const uint32_t config = static_cast<uint32_t>(c.r[4]);
    if (!config) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (g_initialised) {
        c.r[3] = kAlreadyInitialised;
        return;
    }
    if (FT_Init_FreeType(&g_freetype)) {
        c.r[3] = kInitialiseFailed;
        return;
    }
    g_initialised = true;
    c.r[3] = kOk;
}

// cellFontInitLibraryFreeTypeWithRevision(revision, CellFontLibraryConfigFT* config, const CellFontLibrary** library)
// Makes the rasteriser the library draws with, and hands back a handle to it.
void cellFontInitLibraryFreeTypeWithRevision(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[5]);
    if (!c.r[4] || !font_span(out, 4)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kUninitialised;
        return;
    }
    if (!g_library) g_library = try_allocate(16, 16);
    if (!g_library) {
        c.r[3] = kInitialiseFailed;
        return;
    }
    store32(out, g_library);
    c.r[3] = kOk;
}

void cellFontEnd(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    if (!g_initialised) {
        c.r[3] = kUninitialised;
        return;
    }
    g_fonts.clear();
    for (auto& [id, renderer] : g_renderers) release_image(renderer);
    g_renderers.clear();
    FT_Done_FreeType(g_freetype);
    g_freetype = nullptr;
    g_library = 0;
    g_initialised = false;
    c.r[3] = kOk;
}

// cellFontCreateRenderer(library, CellFontRendererConfig* config, CellFontRenderer* renderer)
// A renderer is what draws glyphs and holds the last one drawn. (The configuration is its buffer's
// sizes on a console; here the buffer is the runtime's and grows as glyphs need.)
void cellFontCreateRenderer(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[5]);
    if (!c.r[4] || !font_span(out, 8)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (const auto error = check_library(static_cast<uint32_t>(c.r[3])); error != kOk) {
        c.r[3] = error;
        return;
    }
    if (renderer_of(out)) {
        c.r[3] = kAlreadyOpen;
        return;
    }
    const uint32_t id = g_next_id++;
    g_renderers.emplace(id, Renderer{});
    store32(out, kRendererMagic);
    store32(out + 4, id);
    c.r[3] = kOk;
}

// cellFontEndLibrary(library): what cellFontInitLibraryFreeType made, given back; the game calls it as it ends, just
// before cellFontEnd (which it stopped short of, this one not being there).
void cellFontEndLibrary(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    c.r[3] = check_library(static_cast<uint32_t>(c.r[3]));
    if (c.r[3] == kOk) g_library = 0;
}

// cellFontDestroyRenderer(renderer)
void cellFontDestroyRenderer(Cpu& c) {
    const uint32_t structure = static_cast<uint32_t>(c.r[3]);
    const std::lock_guard lock(g_mutex);
    Renderer* renderer = renderer_of(structure);
    if (!renderer) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const uint32_t id = load32(structure + 4);
    for (auto& [font_id, font] : g_fonts)
        if (font.renderer == id) font.renderer = 0;
    release_image(*renderer);
    g_renderers.erase(id);
    store32(structure, 0);
    store32(structure + 4, 0);
    c.r[3] = kOk;
}

// A console font's file: as it is held, or read; `why` says what is wrong with it otherwise (an errno, or 0 for a file that
// isn't whole).
FontFile read_font(const std::filesystem::path& path, int& why) {
    if (FontFile held = g_font_files[path].lock()) return held;
    const std::unique_ptr<std::FILE, CloseFile> file(qilin::open_file(path, "rb"));
    if (!file) {
        why = errno ? errno : ENOENT;
        return {};
    }
    std::vector<uint8_t> bytes;
    uint8_t block[65536];
    for (size_t n; (n = std::fread(block, 1, sizeof block, file.get())) > 0;) bytes.insert(bytes.end(), block, block + n);
    if (std::ferror(file.get())) {
        why = EIO;
        return {};
    }
    why = 0;
    if (!fits_ft_long(bytes.size()) || !whole_font_file(bytes)) return {};
    auto read = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
    g_font_files[path] = read;
    return read;
}

// The next of kMoreFonts that is there, at the font's scale, behind its faces. False when there is none left.
bool add_further_face(Font& font) {
    while (font.console_set && font.more_tried < std::size(kMoreFonts)) {
        const char* const name = kMoreFonts[font.more_tried++];
        int why = 0;
        FontFile bytes = read_font(game().flash / "data" / "font" / name, why);
        FT_Face opened = nullptr;
        if (!bytes || FT_New_Memory_Face(g_freetype, bytes->data(), static_cast<FT_Long>(bytes->size()), 0, &opened)) continue;
        Face face(opened);
        if (font.scaled && FT_Set_Char_Size(face.get(), font.scale_w, font.scale_h, 72, 72)) continue;
        font.files.push_back(std::move(bytes));
        font.faces.push_back(std::move(face));
        return true;
    }
    return false;
}

uint32_t add_font(uint32_t structure, Font font) {
    const uint32_t id = g_next_id++;
    g_fonts.emplace(id, std::move(font));
    store32(structure, kFontMagic);
    store32(structure + 4, id);
    return id;
}

// cellFontOpenFontset(library, CellFontType* {type, map}, CellFont* font): one of the console's own sets of fonts.
void cellFontOpenFontset(Cpu& c) {
    const uint32_t type_at = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[5]);
    if (!font_span(type_at, 8) || !font_span(out, 8)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (const auto error = check_library(static_cast<uint32_t>(c.r[3])); error != kOk) {
        c.r[3] = error;
        return;
    }
    if (font_of(out)) {
        c.r[3] = kAlreadyOpen;
        return;
    }
    const uint32_t type = load32(type_at), map = load32(type_at + 4);
    const FontSet* set = nullptr;
    for (const FontSet& s : kFontSets)
        if (s.type == type) set = &s;
    if (!set || map != 1) {
        c.r[3] = kUnsupportedSet;
        return;
    }
    if (game().flash.empty())
        fatal("the game needs the console's own fonts, and no system software folder was given or found: start with --flash <dev_flash> (docs/runtime.md says how to get one)");
    // (Stops only where there is no drawing with it: FreeType can't open it, or a table it draws from is cut.)
    const auto damaged = [](const std::filesystem::path& path) {
        fatal("%s is damaged, most likely cut short in copying: copy it again from the PS3 system software's folder (dev_flash), or install the system software in RPCS3 again",
              qilin::utf8_path(path).c_str());
    };
    Font font;
    for (const char* name : set->files) {
        if (!name) break;
        const std::filesystem::path path = game().flash / "data" / "font" / name;
        int why = 0;
        FontFile bytes = read_font(path, why);
        if (!bytes) {
            // (There but not readable, another program holding it or no permission, was said to be missing.)
            std::error_code ec;
            if (!why) damaged(path);
            if (std::filesystem::exists(path, ec))
                fatal("%s can't be read (%s): the console's fonts are needed whole", qilin::utf8_path(path).c_str(), std::strerror(why));
            fatal("%s is not there: the console's fonts are needed whole", qilin::utf8_path(path).c_str());
        }
        FT_Face face = nullptr;
        if (FT_New_Memory_Face(g_freetype, bytes->data(), static_cast<FT_Long>(bytes->size()), 0, &face)) damaged(path);
        font.files.push_back(std::move(bytes));
        font.faces.push_back(Face(face));
    }
    font.console_set = true;
    add_font(out, std::move(font));
    c.r[3] = kOk;
}

// cellFontOpenFontMemory(library, address, size, sub-font number, unique id, CellFont* font): a font file the game holds in memory.
// (It is read where it is, as on the console: the game keeps it there while the font is open.)
void cellFontOpenFontMemory(Cpu& c) {
    const uint32_t address = static_cast<uint32_t>(c.r[4]), size = static_cast<uint32_t>(c.r[5]), sub = static_cast<uint32_t>(c.r[6]), out = static_cast<uint32_t>(c.r[8]);
    if (!size || !font_span(address, size) || !font_span(out, 8) ||
        !fits_ft_long(size) || !fits_ft_long(sub)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const std::lock_guard lock(g_mutex);
    if (const auto error = check_library(static_cast<uint32_t>(c.r[3])); error != kOk) {
        c.r[3] = error;
        return;
    }
    if (font_of(out)) {
        c.r[3] = kAlreadyOpen;
        return;
    }
    FT_Face face;
    if (FT_New_Memory_Face(g_freetype, guest_memory() + address, static_cast<FT_Long>(size), static_cast<FT_Long>(sub), &face)) {
        c.r[3] = kFontOpenFailed;
        return;
    }
    Font font;
    font.faces.push_back(Face(face));
    add_font(out, std::move(font));
    c.r[3] = kOk;
}

// cellFontCloseFont(font)
void cellFontCloseFont(Cpu& c) {
    const uint32_t structure = static_cast<uint32_t>(c.r[3]);
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(structure);
    if (!font) {
        c.r[3] = kInvalidParameter;
        return;
    }
    g_fonts.erase(load32(structure + 4));
    store32(structure, 0);
    store32(structure + 4, 0);
    c.r[3] = kOk;
}

// cellFontSetScalePixel(font, float width, float height)
void cellFontSetScalePixel(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(static_cast<uint32_t>(c.r[3]));
    if (!font) {
        c.r[3] = kInvalidParameter;
        return;
    }
    c.r[3] = apply_scale(*font, c.f[1], c.f[2]) ? kOk : kInvalidParameter;
}

// cellFontBindRenderer(font, renderer), cellFontUnbindRenderer(font)
void cellFontBindRenderer(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(static_cast<uint32_t>(c.r[3]));
    const uint32_t renderer = static_cast<uint32_t>(c.r[4]);
    if (!font || !renderer_of(renderer)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    if (font->renderer) {
        c.r[3] = kRendererBound;
        return;
    }
    font->renderer = load32(renderer + 4);
    c.r[3] = kOk;
}
void cellFontUnbindRenderer(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(static_cast<uint32_t>(c.r[3]));
    if (!font) {
        c.r[3] = kInvalidParameter;
        return;
    }
    if (!font->renderer) {
        c.r[3] = kRendererUnbound;
        return;
    }
    font->renderer = 0;
    c.r[3] = kOk;
}

// cellFontRenderSurfaceInit(CellFontRenderSurface* surface, buffer, bytes to a row, bytes to a pixel, width, height)
// The surface: buffer, bytes to a row, bytes to a pixel, width, height, then the scissor's x0, y0, x1, y1.
void cellFontRenderSurfaceInit(Cpu& c) {
    const uint32_t surface = static_cast<uint32_t>(c.r[3]);
    if (!font_span(surface, 36)) return;
    const auto width = std::max(0, static_cast<int32_t>(c.r[7])), height = std::max(0, static_cast<int32_t>(c.r[8]));
    for (uint32_t i = 0; i < 3; ++i) store32(surface + 4 * i, static_cast<uint32_t>(c.r[4 + i]));
    store32(surface + 12, static_cast<uint32_t>(width));
    store32(surface + 16, static_cast<uint32_t>(height));
    store32(surface + 20, 0);
    store32(surface + 24, 0);
    store32(surface + 28, static_cast<uint32_t>(width));
    store32(surface + 32, static_cast<uint32_t>(height));
}

// cellFontRenderSurfaceSetScissor(surface, x0, y0, width, height): kept within the surface.
void cellFontRenderSurfaceSetScissor(Cpu& c) {
    const uint32_t surface = static_cast<uint32_t>(c.r[3]);
    if (!font_span(surface, 36)) return;
    const int64_t width = load32(surface + 12), height = load32(surface + 16);
    const int64_t x = static_cast<int32_t>(c.r[4]), y = static_cast<int32_t>(c.r[5]);
    store32(surface + 20, static_cast<uint32_t>(std::clamp<int64_t>(x, 0, width)));
    store32(surface + 24, static_cast<uint32_t>(std::clamp<int64_t>(y, 0, height)));
    store32(surface + 28, static_cast<uint32_t>(std::clamp<int64_t>(x + static_cast<uint32_t>(c.r[6]), 0, width)));
    store32(surface + 32, static_cast<uint32_t>(std::clamp<int64_t>(y + static_cast<uint32_t>(c.r[7]), 0, height)));
}

// cellFontGetHorizontalLayout(font, CellFontHorizontalLayout* {baseline's y, line height, effect height})
// cellFontGetFontIdCode(CellFont*, character, uint32_t* font id, uint32_t* code in that font): which of a set's fonts has the
// character's glyph. *The id given is that font's place in the set, from 0, and the code the character itself: a stated
// reading (the SDK's numbering of fonts isn't known here; the game passes the id over and asks the glyph by character).*
// A character no font has gets the first font, as the glyph lookup's fallback does.
void cellFontGetFontIdCode(Cpu& c) {
    const uint32_t code = static_cast<uint32_t>(c.r[4]), id_at = static_cast<uint32_t>(c.r[5]), code_at = static_cast<uint32_t>(c.r[6]);
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(static_cast<uint32_t>(c.r[3]));
    if (!font || font->faces.empty() || (id_at && !font_span(id_at, 4)) || (code_at && !font_span(code_at, 4))) {
        c.r[3] = kInvalidParameter;
        return;
    }
    if (!unicode_scalar(code)) {
        c.r[3] = kNoCode;
        return;
    }
    uint32_t id = 0;
    for (uint32_t i = 0; i < font->faces.size(); ++i)
        if (FT_Get_Char_Index(font->faces[i].get(), code)) {
            id = i;
            break;
        }
    if (id_at) store32(id_at, id);
    if (code_at) store32(code_at, code);
    c.r[3] = kOk;
}

void cellFontGetHorizontalLayout(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(static_cast<uint32_t>(c.r[3]));
    const uint32_t out = static_cast<uint32_t>(c.r[4]);
    if (!font || font->faces.empty() || !font_span(out, 12)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const FT_Size_Metrics& m = font->faces[0]->size->metrics;
    store_float(out, m.ascender / 64.0f);
    store_float(out + 4, m.height / 64.0f);
    store_float(out + 8, (m.ascender - m.descender) / 64.0f);
    c.r[3] = kOk;
}

// cellFontGetCharGlyphMetrics(font, character, CellFontGlyphMetrics* metrics): the glyph's outline, at the font's scale.
// cellFontGetRenderCharGlyphMetrics: the same of the glyph as the bound renderer would draw it.
void glyph_metrics(Cpu& c, bool rendered) {
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(static_cast<uint32_t>(c.r[3]));
    const uint32_t code = static_cast<uint32_t>(c.r[4]), out = static_cast<uint32_t>(c.r[5]);
    if (!font || !font_span(out, 32)) {
        c.r[3] = kInvalidParameter;
        return;
    }
    if (rendered && !font->renderer) {
        c.r[3] = kRendererUnbound;
        return;
    }
    if (!unicode_scalar(code)) {
        c.r[3] = kNoCode;
        return;
    }
    const Glyph* const glyph = glyph_or_stand_in(*font, code, false);
    if (!glyph) {
        c.r[3] = kNoGlyph;
        return;
    }
    store_metrics(out, glyph->metrics);
    c.r[3] = kOk;
}
void cellFontGetCharGlyphMetrics(Cpu& c) { glyph_metrics(c, false); }
void cellFontGetRenderCharGlyphMetrics(Cpu& c) { glyph_metrics(c, true); }

bool copy_coverage(uint8_t* out, const FT_Bitmap& bitmap) {
    unsigned bits = 0;
    switch (bitmap.pixel_mode) {
    case FT_PIXEL_MODE_MONO: bits = 1; break;
    case FT_PIXEL_MODE_GRAY2: bits = 2; break;
    case FT_PIXEL_MODE_GRAY4: bits = 4; break;
    case FT_PIXEL_MODE_GRAY: bits = 8; break;
    default: return false;
    }
    const auto pitch = static_cast<std::size_t>(std::abs(int64_t{bitmap.pitch}));
    if (!bitmap.buffer || pitch < (uint64_t{bitmap.width} * bits + 7) / 8) return false;
    const unsigned mask = (1u << bits) - 1;
    for (unsigned y = 0; y < bitmap.rows; ++y) {
        const auto* row = bitmap.buffer + pitch * (bitmap.pitch < 0 ? bitmap.rows - y - 1 : y);
        if (bits == 8) {
            std::memcpy(out, row, bitmap.width);
        } else {
            for (unsigned x = 0; x < bitmap.width; ++x) {
                const uint64_t bit = uint64_t{x} * bits;
                const auto coverage = (row[bit / 8] >> (8 - bits - (bit % 8))) & mask;
                out[x] = static_cast<uint8_t>(coverage * 255 / mask);
            }
        }
        out += bitmap.width;
    }
    return true;
}

// cellFontRenderCharGlyphImage(font, character, surface, float x, float y, CellFontGlyphMetrics* metrics, CellFontImageTransInfo* info)
//
// Draws the glyph on the line whose top left is (x, y) and leaves it with the renderer, one byte of coverage to
// a pixel. It does not write to the surface: `info` tells the game what to copy where, already cut to
// the surface's scissor: the image's address, bytes to a row, width and height, then the address in
// the surface of its first pixel and the surface's bytes to a row. (Read off the game's own copying loop.)
void cellFontRenderCharGlyphImage(Cpu& c) {
    const std::lock_guard lock(g_mutex);
    Font* font = font_of(static_cast<uint32_t>(c.r[3]));
    const uint32_t code = static_cast<uint32_t>(c.r[4]), surface = static_cast<uint32_t>(c.r[5]), metrics = static_cast<uint32_t>(c.r[8]),
                   info = static_cast<uint32_t>(c.r[9]);
    const double x = std::floor(c.f[1]), y = std::floor(c.f[2]);
    if (!font || !font_span(surface, 36) || (metrics && !font_span(metrics, 32)) || (info && !font_span(info, 24)) ||
        !std::isfinite(x) || !std::isfinite(y) || x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX) {
        c.r[3] = kInvalidParameter;
        return;
    }
    const auto target = g_renderers.find(font->renderer);
    if (target == g_renderers.end()) {
        c.r[3] = kRendererUnbound;
        return;
    }
    if (!unicode_scalar(code)) {
        c.r[3] = kNoCode;
        return;
    }
    const uint32_t buffer = load32(surface), row_bytes = load32(surface + 4), pixel_bytes = load32(surface + 8);
    const uint32_t surface_w = load32(surface + 12), surface_h = load32(surface + 16);
    if (info && surface_w && surface_h &&
        (!pixel_bytes || uint64_t{pixel_bytes} * surface_w > row_bytes ||
         !font_span(buffer, uint64_t{surface_h - 1} * row_bytes + uint64_t{surface_w} * pixel_bytes))) {
        c.r[3] = kUnsupportedSurface;
        return;
    }
    Renderer& renderer = target->second;
    const Glyph* const glyph = glyph_or_stand_in(*font, code, true);
    if (!glyph) {
        c.r[3] = kNoGlyph;
        return;
    }
    if (metrics) store_metrics(metrics, glyph->metrics);
    if (!info) {
        c.r[3] = kOk;
        return;
    }
    const uint32_t width = glyph->width, height = glyph->rows;
    // Where it goes, and what the scissor leaves of it. (x, y) is the top left of the glyph's line: its baseline is the
    // font's ascender below (cellFontGetHorizontalLayout's baseline). Taken as the baseline itself, the glyphs sat a line
    // too high and the scissor cut them away: the player's name on "Welcome to Ridge State, ...!" showed as specks.
    const int64_t baseline = static_cast<int64_t>(y) + (font->faces[0]->size->metrics.ascender + 63) / 64;
    const int64_t left = static_cast<int64_t>(x) + glyph->left, top = baseline - glyph->top;
    const int64_t x0 = std::min(load32(surface + 20), surface_w), y0 = std::min(load32(surface + 24), surface_h);
    const int64_t x1 = std::min(load32(surface + 28), surface_w), y1 = std::min(load32(surface + 32), surface_h);
    const int64_t cut_left = std::max(left, x0), cut_top = std::max(top, y0);
    const int64_t cut_right = std::min(left + width, x1), cut_bottom = std::min(top + height, y1);
    if (cut_right <= cut_left || cut_bottom <= cut_top) {
        for (uint32_t i = 0; i < 6; ++i) store32(info + 4 * i, 0);
        store32(info, renderer.image);
        store32(info + 4, width);
        store32(info + 16, buffer);
        store32(info + 20, row_bytes);
    } else {
        if (!allocate_image(renderer, uint64_t{width} * height)) {
            c.r[3] = kRendererAllocationFailed;
            return;
        }
        if (!glyph->readable) {
            c.r[3] = kNoGlyph;
            return;
        }
        std::memcpy(guest_memory() + renderer.image, glyph->coverage.data(), glyph->coverage.size());
        store32(info, renderer.image + static_cast<uint32_t>(cut_top - top) * width + static_cast<uint32_t>(cut_left - left));
        store32(info + 4, width);
        store32(info + 8, static_cast<uint32_t>(cut_right - cut_left));
        store32(info + 12, static_cast<uint32_t>(cut_bottom - cut_top));
        store32(info + 16, buffer + static_cast<uint32_t>(cut_top) * row_bytes + static_cast<uint32_t>(cut_left) * pixel_bytes);
        store32(info + 20, row_bytes);
    }
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"cellFont", "cellFontInitializeWithRevision", cellFontInitializeWithRevision},
    {"cellFont", "cellFontEnd", cellFontEnd},
    {"cellFont", "cellFontEndLibrary", cellFontEndLibrary},
    {"cellFontFT", "cellFontInitLibraryFreeTypeWithRevision", cellFontInitLibraryFreeTypeWithRevision},
    {"cellFont", "cellFontCreateRenderer", cellFontCreateRenderer},
    {"cellFont", "cellFontDestroyRenderer", cellFontDestroyRenderer},
    {"cellFont", "cellFontOpenFontset", cellFontOpenFontset},
    {"cellFont", "cellFontOpenFontMemory", cellFontOpenFontMemory},
    {"cellFont", "cellFontCloseFont", cellFontCloseFont},
    {"cellFont", "cellFontSetScalePixel", cellFontSetScalePixel},
    {"cellFont", "cellFontBindRenderer", cellFontBindRenderer},
    {"cellFont", "cellFontUnbindRenderer", cellFontUnbindRenderer},
    {"cellFont", "cellFontRenderSurfaceInit", cellFontRenderSurfaceInit},
    {"cellFont", "cellFontRenderSurfaceSetScissor", cellFontRenderSurfaceSetScissor},
    {"cellFont", "cellFontGetHorizontalLayout", cellFontGetHorizontalLayout},
    {"cellFont", "cellFontGetFontIdCode", cellFontGetFontIdCode},
    {"cellFont", "cellFontGetCharGlyphMetrics", cellFontGetCharGlyphMetrics},
    {"cellFont", "cellFontGetRenderCharGlyphMetrics", cellFontGetRenderCharGlyphMetrics},
    {"cellFont", "cellFontRenderCharGlyphImage", cellFontRenderCharGlyphImage},
};

}  // namespace

std::span<const NativeImport> font_imports() { return kImports; }

}  // namespace rr7
