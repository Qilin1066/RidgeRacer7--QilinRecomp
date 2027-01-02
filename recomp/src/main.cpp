// qilin: Ridge Racer 7 (PS3) static recompiler (work in progress).
//
// <game> is your copy however you hold it: the disc's folder (the one holding
// PS3_GAME), PS3_GAME or USRDIR inside it, EBOOT.BIN, or the decrypted
// program (EBOOT.elf).
//
//   qilin info    <game> [--json out.json]   the disc's description, EBOOT.BIN's plain header, and
//                                            the program: hashes, supported build, entry point,
//                                            segments, sections, imports by library
//   qilin imports <game>                     every library imported and each function id taken from it
//   qilin exports <game>                     what the program offers the system
//   qilin sfo     <game>                     every entry of PARAM.SFO
//   qilin id      <name>                     the id a system function of that name has
//   qilin archive <game> [--files]           RR7.DAT's directory, read from the program: its packs, and every file
//   qilin data    <game>                     the game's own files, and the headers of its sound banks and films
//   qilin shaders <game> [--disasm] [--out folder]
//                                            the compiled shader programs the program carries; their SPIR-V translation
//   qilin spu     <game>                     the SPU programs the program carries
//   qilin cfg     <game>                     the control-flow pass: functions, switches, system calls, coverage
//   qilin spu-cfg     <game>                 the SPU programs' control flow: functions, coverage, channels
//   qilin spu-insns   <game>                 every word of the SPU programs' code
//   qilin spu-profile <game>                 how often the SPU programs use each instruction
//   qilin spu-disasm  <file> [--base address] [--ignore-reserved]   a file of raw SPU words
//   qilin lift    <game> [--out folder] [--per-file N] [--file-kb K] [--pc] [--registers] [--coverage]
//                                            lift the PPU code to C++: how many functions the lifter covers, and why not the
//                                            rest; with --out, a file holds the functions of one range of addresses, at
//                                            most N functions (4096 if not given) and K KiB of code (3072 if not given;
//                                            a larger function has a file to itself): what one compile of a file needs
//                                            grows with its size (lift_files.hpp)
//   qilin extract <disc image> --out <folder>
//                                            a PS3 disc image (.iso, whole or in parts) to a game folder (disc_image.hpp)
//   qilin identify <game folder> [--json] [--build <name>]
//                                            what the folder is, for the players' launcher (identify.hpp): one JSON object
//                                            on standard output with --json; exit 0 the supported build with everything the
//                                            game needs, 3 readable but not that, 2 unreadable
//   qilin fonts   <game folder>             the folder of the PS3's fonts the game would use (title.hpp's find_flash): "Play
//                                            on iPad" copies it with the game's; exit 1 when there is none
//   qilin dlc     <RPCS3 folder> [--rpcs3 <program>] [--to <dev_hdd0>]
//                                            the downloadable content installed in RPCS3, decrypted by RPCS3 into this
//                                            port's hard disk (content.hpp)
//   qilin dlc     --check|--unlock <game folder> --to <dev_hdd0>
//                                            the launcher's button: whether content is still encrypted, in this port's
//                                            hard disk or the RPCS3 found from the game folder (one sentence, or none),
//                                            and RPCS3 decrypting it, a line a file, the result last (content.hpp)
//   qilin decrypt <game folder> <RPCS3 folder> [--rpcs3 <program>]
//                                            EBOOT.elf, made by RPCS3 from the disc's EBOOT.BIN and put beside it
//                                            (content.hpp)
//   qilin insns   <game>                     every word of the program's code: address, word, instruction
//   qilin profile <game>                     how often the code uses each instruction, and what doesn't decode
//   qilin disasm  <file> [--base address]    a file of raw big-endian PPU words, as `insns` prints them
//
// EBOOT.BIN is encrypted and this project has no keys: `info` reads what its
// header leaves plain, and the rest needs the decrypted program
// (docs/elf-analysis.md says how to make it from your own disc).
// Exit status is non-zero on any error; nothing fails silently.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <system_error>
#include <vector>

#include "archive.hpp"
#include "bytes.hpp"
#include "cfg.hpp"
#include "code_shape.hpp"
#include "content.hpp"
#include "elf.hpp"
#include "disc_image.hpp"
#include "identify.hpp"
#include "json_text.hpp"
#include "import_names.hpp"
#include "lift.hpp"
#include "lift_files.hpp"
#include "parallel.hpp"
#include "qilin/command_line.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/shaders.hpp"
#include "media.hpp"
#include "ppu.hpp"
#include "self.hpp"
#include "sfo.hpp"
#include "spu.hpp"
#include "spu_cfg.hpp"
#include "spu_lift.hpp"
#include "rsx_program.hpp"
#include "rsx_spirv.hpp"
#include "shaders.hpp"
#include "spu_image.hpp"
#include "title.hpp"

#ifndef QILIN_VERSION
#define QILIN_VERSION "unknown"
#endif

using namespace qilin;
namespace fs = std::filesystem;

namespace {

struct Failure {
    std::string message;
};

int usage(std::FILE* to = stderr) {
    std::print(to,
               "qilin " QILIN_VERSION "\n"
               "usage (<game>: the disc's folder, EBOOT.BIN, or the decrypted EBOOT.elf):\n"
               "  qilin info    <game> [--json out.json]\n"
               "  qilin imports <game>\n"
               "  qilin exports <game>\n"
               "  qilin sfo     <game>\n"
               "  qilin id      <function name>\n"
               "  qilin archive <game> [--files]\n"
               "  qilin data    <game>\n"
               "  qilin shaders <game> [--disasm] [--out folder]\n"
               "  qilin spu     <game>\n"
               "  qilin cfg     <game>\n"
               "  qilin spu-cfg     <game>\n"
               "  qilin spu-insns   <game>\n"
               "  qilin spu-profile <game>\n"
               "  qilin spu-disasm  <file of big-endian words> [--base address] [--ignore-reserved]\n"
               "  qilin lift    <game> [--out folder] [--per-file N] [--file-kb K] [--pc] [--registers] [--coverage]\n"
               "  qilin identify <game folder> [--json] [--build <name>]\n"
               "  qilin fonts   <game folder>\n"
               "  qilin extract <disc image> --out <folder>\n"
               "  qilin dlc     <RPCS3 folder> [--rpcs3 <program>] [--to <dev_hdd0>]\n"
               "  qilin dlc     --check|--unlock <game folder> --to <dev_hdd0>\n"
               "  qilin decrypt <game folder> <RPCS3 folder> [--rpcs3 <program>]\n"
               "  qilin insns   <game>\n"
               "  qilin profile <game>\n"
               "  qilin disasm  <file of big-endian words> [--base address]\n"
               "  qilin --version\n");
    return to == stderr ? 2 : 0;
}

struct Args {
    std::string command, input;
    std::optional<std::string> json, out;
    uint32_t base = 0;
    size_t per_file = 4096;               // lift: functions to a file at most
    size_t file_bytes = size_t{3} << 20;  // lift: and this much code (docs/toolchain.md, "The lifted files")
    bool list_files = false, ignore_reserved = false, keep_pc = false, keep_registers = false, disasm = false, coverage = false;
};

uint32_t parse_address(std::string_view text) {
    const std::string_view all = text;
    const bool hex = text.starts_with("0x") || text.starts_with("0X");
    if (hex) text.remove_prefix(2);
    uint32_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, hex ? 16 : 10);
    if (text.empty() || error != std::errc() || end != text.data() + text.size()) throw Failure{std::format("not an address: {}", all)};
    return value;
}

// The options each command reads (any other is refused: taken and ignored, `imports --json x.json` wrote nothing and
// said nothing).
bool takes(std::string_view command, std::string_view option) {
    if (option == "--json") return command == "info";
    if (option == "--out") return command == "lift" || command == "shaders";
    if (option == "--base") return command == "disasm" || command == "spu-disasm";
    if (option == "--files") return command == "archive";
    if (option == "--per-file" || option == "--file-kb" || option == "--pc" || option == "--registers" || option == "--coverage") return command == "lift";
    if (option == "--disasm") return command == "shaders";
    if (option == "--ignore-reserved") return command == "spu-disasm";
    return true;  // (not an option: said below)
}

bool has_option_value(std::span<char*> argv, size_t option) {
    return option + 1 < argv.size() && !std::string_view(argv[option + 1]).starts_with("--");
}

Args parse_args(std::span<char*> argv) {
    Args a;
    a.command = argv[1];
    a.input = argv[2];
    for (size_t i = 3; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        if (!takes(a.command, arg)) throw Failure{std::format("{} {}: `qilin {}` doesn't take it", a.command, arg, a.command)};
        if ((arg == "--json" || arg == "--out" || arg == "--base" || arg == "--per-file" || arg == "--file-kb") && !has_option_value(argv, i))
            throw Failure{std::format("{} needs a value after it", arg)};
        if (arg == "--json" && i + 1 < argv.size()) a.json = argv[++i];
        else if (arg == "--out" && i + 1 < argv.size()) a.out = argv[++i];
        else if (arg == "--base" && i + 1 < argv.size()) a.base = parse_address(argv[++i]);
        else if (arg == "--files") a.list_files = true;
        else if (arg == "--per-file" && i + 1 < argv.size()) {
            const std::string_view n = argv[++i];
            const auto [end, error] = std::from_chars(n.data(), n.data() + n.size(), a.per_file);
            if (n.empty() || error != std::errc() || end != n.data() + n.size() || a.per_file == 0 || a.per_file > 65536)
                throw Failure{std::format("--per-file takes a count of functions from 1 to 65536, not {}", n)};
        } else if (arg == "--file-kb" && i + 1 < argv.size()) {
            const std::string_view n = argv[++i];
            size_t kb = 0;
            const auto [end, error] = std::from_chars(n.data(), n.data() + n.size(), kb);
            if (n.empty() || error != std::errc() || end != n.data() + n.size() || kb == 0 || kb > (size_t{1} << 20))
                throw Failure{std::format("--file-kb takes a size in KiB from 1 to 1048576, not {}", n)};
            a.file_bytes = kb << 10;
        }
        else if (arg == "--disasm") a.disasm = true;
        else if (arg == "--pc") a.keep_pc = true;
        else if (arg == "--registers") a.keep_pc = a.keep_registers = true;
        else if (arg == "--coverage") a.coverage = true;
        else if (arg == "--ignore-reserved") a.ignore_reserved = true;
        else throw Failure{std::format("unknown argument {}", arg)};
    }
    return a;
}

GameFiles files_of(const Args& a) {
    auto files = find_game(native_path(a.input));
    if (!files) throw Failure{files.error()};
    return *files;
}

Elf elf_of(const GameFiles& files) {
    auto elf = load_game_elf(files);
    if (!elf) throw Failure{elf.error()};
    return std::move(*elf);
}

std::string segment_type(uint32_t type) {
    switch (type) {
        case kPtLoad: return "load";
        case kPtTls: return "tls";
        case kPtProcParam: return "process";
        case kPtProcPrx: return "prx";
        default: return std::format("{:#x}", type);
    }
}

std::string permissions(uint32_t flags) {
    return std::format("{}{}{}", flags & kPfRead ? 'r' : '-', flags & kPfWrite ? 'w' : '-', flags & kPfExec ? 'x' : '-');
}

std::string known(std::string_view sha256, bool self) {
    const KnownBuild* b = known_build(sha256);
    if (b && b->self == self) return std::format("supported build: {}", b->name);
    return "not a build this port has recorded";
}

void print_layout(const ElfLayout& l, const std::vector<SelfSegment>* stored) {
    std::println("  program headers:");
    for (size_t i = 0; i < l.segments.size(); ++i) {
        const ElfSegment& s = l.segments[i];
        std::print("    {:2} {:8} {} {:#010x}  in file {:#9x}  in memory {:#9x}  flags {:#x}", i, segment_type(s.type),
                   permissions(s.flags), s.address, s.file_size, s.memory_size, s.flags);
        if (stored && (*stored)[i].encryption == 1) std::print("  encrypted");
        std::println("");
    }
    if (l.sections.empty()) return;
    std::println("  sections:");
    for (const ElfSection& s : l.sections) {
        if (s.type == kShtNull) continue;
        std::println("    {:2} {:#010x} {:#9x}  {}{}{} {}{}", s.index, s.address, s.size, s.flags & kShfAlloc ? 'a' : '-',
                     s.flags & kShfWrite ? 'w' : '-', s.flags & kShfExec ? 'x' : '-', s.type == kShtNobits ? "(zero-filled) " : "",
                     s.name);
    }
}

void write_json(const std::string& path, const std::optional<Sfo>& sfo, const std::optional<Self>& self, const Elf* elf) {
    std::string j = "{\n";
    j += std::format("  \"qilin\": {}", json_string(QILIN_VERSION));
    if (sfo) {
        j += ",\n  \"sfo\": {";
        for (size_t i = 0; i < sfo->entries.size(); ++i) {
            const SfoEntry& e = sfo->entries[i];
            j += std::format("{}\n    {}: {}", i ? "," : "", json_string(e.key), e.integer ? std::to_string(e.number) : json_string(e.text));
        }
        j += "\n  }";
    }
    const auto layout = [&](const ElfLayout& l) {
        std::string s = std::format("\"entry\": {}, \"segments\": [", l.entry);
        for (size_t i = 0; i < l.segments.size(); ++i) {
            const ElfSegment& g = l.segments[i];
            s += std::format("{}\n      {{\"type\": {}, \"flags\": {}, \"address\": {}, \"file_size\": {}, \"memory_size\": {}}}", i ? "," : "",
                             g.type, g.flags, g.address, g.file_size, g.memory_size);
        }
        s += "],\n    \"sections\": [";
        for (size_t i = 0; i < l.sections.size(); ++i) {
            const ElfSection& c = l.sections[i];
            s += std::format("{}\n      {{\"name\": {}, \"type\": {}, \"flags\": {}, \"address\": {}, \"size\": {}}}", i ? "," : "",
                             json_string(c.name), c.type, c.flags, c.address, c.size);
        }
        return s + "]";
    };
    if (self) {
        j += std::format(",\n  \"self\": {{\n    \"sha256\": {}, \"size\": {}, \"key_revision\": {}, \"type\": {},\n    ",
                         json_string(self->sha256), self->file_size, self->key_revision, self->self_type);
        j += layout(self->elf) + ",\n    \"libraries\": [";
        for (size_t i = 0; i < self->libraries.size(); ++i) {
            const SdkLibrary& l = self->libraries[i];
            j += std::format("{}\n      {{\"name\": {}, \"version\": {}, \"objects\": {}}}", i ? "," : "", json_string(l.name),
                             json_string(l.version), l.objects);
        }
        j += "]\n  }";
    }
    if (elf) {
        j += std::format(",\n  \"elf\": {{\n    \"sha256\": {}, \"size\": {}, \"entry_code\": {}, \"toc\": {},\n    ",
                         json_string(elf->sha256()), elf->file_size(), elf->entry_code(), elf->entry_toc());
        j += layout(elf->layout());
        if (const auto& p = elf->process_param())
            j += std::format(",\n    \"process\": {{\"sdk_version\": {}, \"priority\": {}, \"stack_size\": {}, \"malloc_page_size\": {}}}",
                             p->sdk_version, p->primary_priority, p->primary_stack_size, p->malloc_page_size);
        j += ",\n    \"imports\": [";
        for (size_t i = 0; i < elf->imports().size(); ++i) {
            const ImportLibrary& l = elf->imports()[i];
            j += std::format("{}\n      {{\"library\": {}, \"functions\": [", i ? "," : "", json_string(l.name));
            for (size_t k = 0; k < l.functions.size(); ++k)
                j += std::format("{}{{\"id\": {}, \"slot\": {}, \"stub\": {}}}", k ? ", " : "", l.functions[k].id, l.functions[k].slot,
                                 l.functions[k].stub ? l.functions[k].initial : 0);
            j += std::format("], \"variables\": {}}}", l.variables.size());
        }
        j += "]\n  }";
    }
    j += "\n}\n";
    std::ofstream f(native_path(path), std::ios::binary);
    f << j;
    f.close();
    if (!f) throw Failure{std::format("cannot write {}", path)};
}

int cmd_info(const Args& a) {
    const GameFiles files = files_of(a);
    std::optional<Sfo> sfo;
    if (!files.sfo.empty()) {
        auto read = Sfo::load(files.sfo);
        if (!read) throw Failure{read.error()};
        sfo = std::move(*read);
        std::println("{}", utf8_path(files.sfo));
        std::println("  title          {}", sfo->text("TITLE").value_or("(none)"));
        std::println("  title id       {}", sfo->text("TITLE_ID").value_or("(none)"));
        std::println("  version        {}", sfo->text("VERSION").value_or("(none)"));
        std::println("  system version {}", sfo->text("PS3_SYSTEM_VER").value_or("(none)"));
        if (const auto r = sfo->number("RESOLUTION")) std::println("  picture        {}", sfo_resolutions(*r));
        if (const auto s = sfo->number("SOUND_FORMAT")) std::println("  sound          {}", sfo_sound_formats(*s));
    }
    std::optional<Self> self;
    if (!files.self.empty()) {
        auto read = Self::load(files.self);
        if (!read) throw Failure{read.error()};
        self = std::move(*read);
        std::println("{}", utf8_path(files.self));
        std::println("  SHA-256        {}", self->sha256);
        std::println("  {}", known(self->sha256, true));
        std::println("  SELF: {} bytes, key revision {:#x}, type {}, authentication id {:#018x}", self->file_size, self->key_revision,
                     self->self_type, self->authentication_id);
        std::println("  what its header leaves plain (the program itself is encrypted):");
        std::println("  entry point's descriptor {:#x}", self->elf.entry);
        print_layout(self->elf, &self->segments);
        if (!self->libraries.empty()) {
            std::println("  linked from these SDK libraries (name, version, object files):");
            for (const SdkLibrary& l : self->libraries) std::println("    {:36} {:8} {:4}", l.name, l.version, l.objects);
        }
    }
    if (files.elf.empty()) {
        if (a.json) write_json(*a.json, sfo, self, nullptr);
        if (files.self.empty()) return 0;  // PARAM.SFO alone
        std::fflush(stdout);
        throw Failure{how_to_decrypt(files.self)};
    }
    const Elf elf = elf_of(files);
    std::println("{}", utf8_path(files.elf));
    std::println("  SHA-256        {}", elf.sha256());
    std::println("  {}", known(elf.sha256(), false));
    if (self) std::println("  the same program as EBOOT.BIN's plain headers describe");
    std::println("  entry point    descriptor {:#x}: code {:#x}, r2 {:#x}", elf.entry_descriptor(), elf.entry_code(), elf.entry_toc());
    if (const auto& p = elf.process_param())
        std::println("  process        SDK version {:#x}, main thread priority {}, stack {:#x}, malloc page size {:#x}", p->sdk_version,
                     p->primary_priority, p->primary_stack_size, p->malloc_page_size);
    if (const auto& t = elf.tls())
        std::println("  thread-local   at {:#x}: {:#x} bytes initialised, {:#x} in all, aligned to {}", t->address, t->file_size,
                     t->memory_size, t->align);
    print_layout(elf.layout(), nullptr);
    if (std::ranges::all_of(elf.sections(), [](const ElfSection& s) { return s.name.empty(); }) && !elf.sections().empty())
        std::println("  (no section names: the table of names is empty in this file, as RPCS3 writes it)");
    if (const auto images = find_spu_images(elf)) std::println("  SPU programs carried: {}", images->size());
    else throw Failure{images.error()};
    size_t functions = 0, variables = 0, stubs = 0, named = 0;
    std::println("  imports:");
    for (const ImportLibrary& l : elf.imports()) {
        std::println("    {:28} {:4} functions {:3} variables", l.name, l.functions.size(), l.variables.size());
        functions += l.functions.size();
        variables += l.variables.size() + l.tls_variables;
        for (const ImportFunction& f : l.functions) {
            stubs += f.stub;
            named += !import_name(l.name, f.id).empty();
        }
    }
    std::println("  {} libraries, {} functions, {} variables; {} of the functions' slots point at a stub that calls through them",
                 elf.imports().size(), functions, variables, stubs);
    std::println("  {} of the functions have a name", named);
    size_t exported = 0;
    for (const ExportLibrary& l : elf.exports()) exported += l.functions.size() + l.variables.size();
    std::println("  exports: {} entries, {} symbols", elf.exports().size(), exported);
    if (a.json) write_json(*a.json, sfo, self, &elf);
    return 0;
}

int cmd_imports(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    for (const ImportLibrary& l : elf.imports()) {
        std::println("{} (version {:#x}, attributes {:#x}, entry at {:#x})", l.name, l.version, l.attributes, l.entry);
        for (const ImportFunction& f : l.functions) {
            const std::string_view name = import_name(l.name, f.id);
            std::println("  function {:08x}  slot {:#x}  {}  {}", f.id, f.slot,
                         f.stub ? std::format("stub {:#x}", f.initial) : std::format("holds {:#x} (not a stub)", f.initial),
                         name.empty() ? "(no name)" : name);
        }
        for (const ImportVariable& v : l.variables) std::println("  variable {:08x}  slot {:#x}", v.id, v.slot);
        if (l.tls_variables) std::println("  {} thread-local variables", l.tls_variables);
    }
    return 0;
}

int cmd_exports(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    for (const ExportLibrary& l : elf.exports()) {
        std::println("{} (version {:#x}, attributes {:#x})", l.name.empty() ? "(the program's own)" : l.name, l.version, l.attributes);
        for (const ExportedSymbol& s : l.functions) std::println("  function {:08x}  {:#x}", s.id, s.address);
        for (const ExportedSymbol& s : l.variables) std::println("  variable {:08x}  {:#x}", s.id, s.address);
    }
    return 0;
}

int cmd_sfo(const Args& a) {
    const GameFiles files = files_of(a);
    if (files.sfo.empty()) throw Failure{std::format("no PARAM.SFO found for {}", a.input)};
    auto sfo = Sfo::load(files.sfo);
    if (!sfo) throw Failure{sfo.error()};
    for (const SfoEntry& e : sfo->entries) {
        if (e.integer) std::println("{:16} {} ({:#x})", e.key, e.number, e.number);
        else std::println("{:16} {}", e.key, e.text);
    }
    return 0;
}

// The program's code: its executable sections, or its executable segments
// if it has no section table. Each is a whole number of words.
struct CodeRange {
    uint32_t address = 0;
    std::span<const uint8_t> bytes;
};

std::vector<CodeRange> code_of(const Elf& elf) {
    std::vector<CodeRange> code;
    const auto add = [&](uint64_t address, uint64_t size, std::string_view what) {
        if (size == 0) return;
        const auto bytes = elf.bytes_at(address, size);
        if (bytes.empty()) throw Failure{std::format("{} at {:#x} ({:#x} bytes) isn't in the file", what, address, size)};
        if (address % 4 || size % 4)
            throw Failure{std::format("{} at {:#x} ({:#x} bytes) isn't a whole number of words", what, address, size)};
        code.push_back({static_cast<uint32_t>(address), bytes});
    };
    for (const ElfSection& s : elf.sections())
        if (s.type == kShtProgbits && (s.flags & kShfAlloc) && (s.flags & kShfExec)) add(s.address, s.size, "code section");
    if (code.empty())
        for (const ElfSegment& s : elf.segments())
            if (s.type == kPtLoad && (s.flags & kPfExec)) add(s.address, s.file_size & ~uint64_t{3}, "code segment");
    if (code.empty()) throw Failure{"the program has no code"};
    return code;
}

void print_insns(const CodeRange& range) {
    std::string out;
    for (size_t i = 0; i + 4 <= range.bytes.size(); i += 4) {
        const uint32_t pc = range.address + static_cast<uint32_t>(i), word = read_be32(range.bytes.data() + i);
        out += std::format("{:08x} {:08x} {}\n", pc, word, ppu::disasm(ppu::decode(word), pc));
        if (out.size() >= 1 << 16) {
            std::fwrite(out.data(), 1, out.size(), stdout);
            out.clear();
        }
    }
    std::fwrite(out.data(), 1, out.size(), stdout);
}

int cmd_insns(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    for (const CodeRange& range : code_of(elf)) print_insns(range);
    return 0;
}

int cmd_disasm(const Args& a) {
    const auto file = read_file(native_path(a.input));
    if (!file) throw Failure{file.error()};
    if (file->size() % 4) throw Failure{std::format("{} is {} bytes: not a whole number of words", a.input, file->size())};
    print_insns({a.base, *file});
    return 0;
}

// How often each instruction occurs (with its suffixes: "addo." apart from
// "add"), by family, and the words that don't decode. A code section holds
// data too (jump tables, constants), so some invalid words are expected:
// the control-flow pass says which are reached.
int cmd_profile(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    struct Count {
        std::string name;
        size_t count = 0;
        uint32_t first = 0;
    };
    std::vector<std::vector<Count>> by_op(static_cast<size_t>(ppu::Op::count_));
    size_t words = 0, invalid = 0, zero = 0, vector = 0, fp = 0, wide = 0;
    std::vector<std::pair<uint32_t, uint32_t>> first_invalid;
    for (const CodeRange& range : code_of(elf)) {
        for (size_t i = 0; i + 4 <= range.bytes.size(); i += 4) {
            const uint32_t pc = range.address + static_cast<uint32_t>(i), word = read_be32(range.bytes.data() + i);
            const ppu::Insn in = ppu::decode(word);
            ++words;
            if (!in.valid()) {
                ++invalid;
                if (word == 0) ++zero;
                else if (first_invalid.size() < 16) first_invalid.emplace_back(pc, word);
                continue;
            }
            const uint32_t flags = ppu::spec(in.op).flags;
            vector += (flags & ppu::kVector) != 0;
            fp += (flags & ppu::kFloat) != 0;
            wide += (flags & ppu::k64) != 0;
            auto& forms = by_op[static_cast<size_t>(in.op)];
            std::string name = ppu::mnemonic(in);
            auto it = std::ranges::find(forms, name, &Count::name);
            if (it == forms.end()) it = forms.insert(forms.end(), Count{std::move(name), 0, pc});
            ++it->count;
        }
    }
    std::vector<Count> all;
    size_t unused = 0;
    for (size_t i = 1; i < by_op.size(); ++i) {
        unused += by_op[i].empty();
        all.insert(all.end(), by_op[i].begin(), by_op[i].end());
    }
    std::ranges::sort(all, [](const Count& x, const Count& y) { return x.count != y.count ? x.count > y.count : x.name < y.name; });
    std::println("{} words of code: {} decode, {} don't ({} of those are zero)", words, words - invalid, invalid, zero);
    std::println("{} floating-point, {} VMX, {} 64-bit-only instructions", fp, vector, wide);
    std::println("{} of the decoder's {} instructions are used; {} are not", by_op.size() - 1 - unused, by_op.size() - 1, unused);
    for (const Count& c : all) std::println("{:9} {:12} first at {:#x}", c.count, c.name, c.first);
    if (!first_invalid.empty()) {
        std::println("the first non-zero words that don't decode:");
        for (const auto& [pc, word] : first_invalid) std::println("  {:#x} {:08x}", pc, word);
    }
    std::println("not used:");
    std::string line;
    for (size_t i = 1; i < by_op.size(); ++i) {
        if (!by_op[i].empty()) continue;
        const std::string_view name = ppu::spec(static_cast<ppu::Op>(i)).name;
        if (line.size() + name.size() > 96) {
            std::println(" {}", line);
            line.clear();
        }
        line += std::format(" {}", name);
    }
    if (!line.empty()) std::println(" {}", line);
    return 0;
}

// The game's own files (USRDIR): each one's size, and what the headers of the
// sound banks and the films say.
int cmd_data(const Args& a) {
    const GameFiles files = files_of(a);
    if (files.usrdir.empty()) throw Failure{std::format("{} is one file: give the disc's folder", a.input)};
    // (An unreadable folder or entry said with its path, where it was an "internal error".)
    std::vector<fs::path> paths;
    std::error_code ec;
    for (auto it = fs::directory_iterator(files.usrdir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code entry_error;
        if (it->is_regular_file(entry_error)) paths.push_back(it->path());
    }
    if (ec) throw Failure{std::format("{} can't be listed: {}", utf8_path(files.usrdir), ec.message())};
    std::ranges::sort(paths);
    const auto lower = [](std::string s) {
        for (char& c : s) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        return s;
    };
    for (const fs::path& path : paths) {
        const std::string name = utf8_path(path.filename()), kind = lower(utf8_path(path.extension()));
        const std::uintmax_t size = fs::file_size(path, ec);
        if (ec) throw Failure{std::format("{} can't be read: {}", utf8_path(path), ec.message())};
        std::println("{:20} {:13} bytes", name, size);
        if (kind == ".nub") {
            const auto bank = NubBank::load(path);
            if (!bank) throw Failure{bank.error()};
            std::println("  sound bank {:#x}: {} sounds, their data {:#x} bytes at {:#x}", bank->id, bank->sounds.size(), bank->data_size,
                         bank->data_at);
            // The sounds by format: how many, and how long they play in all.
            struct Format {
                NubCodec codec;
                uint16_t channels;
                uint32_t rate, bytes_per_second;
                uint16_t block;
                size_t count = 0;
                uint64_t bytes = 0;
            };
            std::vector<Format> formats;
            for (const NubSound& s : bank->sounds) {
                auto it = std::ranges::find_if(formats, [&](const Format& f) {
                    return f.codec == s.codec && f.channels == s.channels && f.rate == s.sample_rate &&
                           f.bytes_per_second == s.bytes_per_second && f.block == s.block_align;
                });
                if (it == formats.end())
                    it = formats.insert(formats.end(), Format{s.codec, s.channels, s.sample_rate, s.bytes_per_second, s.block_align});
                ++it->count;
                it->bytes += s.data_size;
            }
            for (const Format& f : formats)
                std::println("  {:5} x {}, {} channels, {} Hz, {} bytes a second in blocks of {}: {:.0f} seconds in all", f.count,
                             f.codec == NubCodec::atrac3plus ? "ATRAC3plus" : "16-bit big-endian PCM", f.channels, f.rate,
                             f.bytes_per_second, f.block, static_cast<double>(f.bytes) / f.bytes_per_second);
        } else if (kind == ".pam") {
            const auto film = Pamf::load(path);
            if (!film) throw Failure{film.error()};
            std::println("  film (PAMF {}): {:.1f} seconds, at most {} bytes a second, the stream {:#x} bytes at {:#x}", film->version,
                         film->seconds(), uint64_t{film->mux_rate} * 50, film->data_size, film->data_at);
            for (const PamfStream& s : film->streams) {
                if (s.video()) std::println("  stream {:#04x}: {}, {} x {}", s.stream_id, pamf_coding_name(s.coding), s.width, s.height);
                else std::println("  stream {:#04x} {:#04x}: {}", s.stream_id, s.sub_id, pamf_coding_name(s.coding));
            }
        }
    }
    return 0;
}

// The SPU programs the program carries: where each lies, its name, its size in an SPU's memory.
int cmd_spu(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    const auto images = find_spu_images(elf);
    if (!images) throw Failure{images.error()};
    uint64_t code = 0, bytes = 0;
    for (const SpuImage& image : *images) {
        uint32_t low = kSpuMemory, high = 0;
        for (const SpuSegment& s : image.segments) {
            if (s.type != kPtLoad) continue;
            low = std::min(low, s.address);
            high = std::max(high, s.address + s.memory_size);
        }
        std::println("{:#010x} {:#8x} bytes  entry {:#7x}  memory {:#x}-{:#x}  code {:6} words  {}", image.address, image.size, image.entry, low,
                     high, image.code_size() / 4, image.name.empty() ? "(no name)" : image.name);
        code += image.code_size();
        bytes += image.size;
    }
    std::println("{} SPU programs, {} bytes, {} words of code", images->size(), bytes, code / 4);
    return 0;
}

int cmd_cfg(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    const auto cfg = Cfg::build(elf);
    if (!cfg) throw Failure{cfg.error()};
    std::print("{}", cfg->summary());
    return 0;
}

// The archive's directory, which the program holds: the packs, the files in
// them, and whether RR7.DAT is the size the directory says.
int cmd_archive(const Args& a) {
    const GameFiles files = files_of(a);
    const Elf elf = elf_of(files);
    const auto found = find_archive(elf);
    if (!found) throw Failure{found.error()};
    const Archive& archive = *found;
    size_t compressed = 0, loose = 0;
    uint64_t stored = 0, unpacked = 0, plain = 0;
    for (const ArchivePack& p : archive.packs) {
        if (p.compressed) {
            ++compressed;
            stored += p.stored_size;
            unpacked += p.size;
        } else {
            plain += p.size;
        }
    }
    for (const ArchiveFile& f : archive.files) loose += f.pack == ArchiveFile::kNoPack;
    std::println("the directory: {} files at {:#x}, {} packs at {:#x}", archive.files.size(), archive.files_at, archive.packs.size(),
                 archive.packs_at);
    std::println("{} packs are compressed: {} bytes stored, {} unpacked; {} are stored plain: {} bytes", compressed, stored, unpacked,
                 archive.packs.size() - compressed, plain);
    std::println("{} files are in no pack", loose);
    std::println("the archive is {} bytes by its directory", archive.size());
    // RR7.DAT beside the program, if it is there: a program given on its own (an EBOOT.elf in Downloads) has none, which
    // stopped the command before --files listed anything. A size that differs still fails it, after the listing.
    std::string wrong_size;
    if (!files.usrdir.empty()) {
        std::error_code ec;
        const fs::path dat = files.usrdir / "RR7.DAT";
        const uint64_t size = fs::file_size(dat, ec);
        if (ec) std::println("{} can't be checked: {}", utf8_path(dat), ec.message());
        else if (size != archive.size()) wrong_size = std::format("{} is {} bytes, and the program's directory describes {}", utf8_path(dat), size, archive.size());
        else std::println("{} is that size", utf8_path(dat));
    }
    if (a.list_files) {
        for (const ArchivePack& p : archive.packs) {
            std::println("{} (sector {}, {} sectors{})", p.name, p.sector, p.sectors,
                         p.compressed ? std::format(", {} bytes stored, {} unpacked", p.stored_size, p.size) : std::string(", plain"));
            for (uint32_t i = p.first_file; i < p.first_file + p.files; ++i)
                std::println("  {:#10x} {:9}  {}", archive.files[i].offset, archive.files[i].size, archive.files[i].name);
        }
        if (!wrong_size.empty()) throw Failure{wrong_size};
        return 0;
    }
    if (!wrong_size.empty()) throw Failure{wrong_size};
    // The files by name: how many of each, and their bytes.
    struct Kind {
        std::string name;
        size_t count = 0;
        uint64_t bytes = 0;
    };
    std::vector<Kind> kinds;
    for (const ArchiveFile& f : archive.files) {
        auto it = std::ranges::find(kinds, f.name, &Kind::name);
        if (it == kinds.end()) it = kinds.insert(kinds.end(), Kind{f.name});
        ++it->count;
        it->bytes += f.size;
    }
    std::ranges::sort(kinds, [](const Kind& x, const Kind& y) { return x.bytes > y.bytes; });
    std::println("{} different file names; the largest in all:", kinds.size());
    for (size_t i = 0; i < kinds.size() && i < 30; ++i) std::println("  {:6} x {:24} {:12} bytes", kinds[i].count, kinds[i].name, kinds[i].bytes);
    return 0;
}

int cmd_shaders(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    const auto programs = find_shader_programs(elf);
    if (!programs) throw Failure{programs.error()};
    size_t vertex = 0;
    uint64_t bytes = 0, microcode = 0, parameters = 0;
    for (const ShaderProgram& s : *programs) {
        std::println("{:#010x} {:8} {:6} bytes  {:3} parameters  {:5} bytes of microcode", s.address, s.vertex() ? "vertex" : "fragment", s.size,
                     s.parameters, s.microcode_size);
        vertex += s.vertex();
        bytes += s.size;
        microcode += s.microcode_size;
        parameters += s.parameters;
    }
    std::println("{} compiled shader programs: {} vertex, {} fragment; {} bytes, {} of them microcode; {} parameters", programs->size(), vertex,
                 programs->size() - vertex, bytes, microcode, parameters);

    // Each program decoded and checked against its own header and parameters (rsx_program.hpp).
    std::map<std::string, size_t> used;  // operations, by name, in how many programs
    size_t wrong_programs = 0, instructions = 0;
    for (const ShaderProgram& s : *programs) {
        const auto binary = elf.bytes_at(s.address, s.size);
        const auto p = rsx::parse_cg(binary, s.address);
        if (!p) throw Failure{p.error()};
        const std::vector<std::string> wrong = rsx::check_program(*p);
        std::set<std::string> here;
        std::string text;
        if (p->vertex) {
            for (size_t i = 0; i + 16 <= p->microcode.size(); i += 16) {
                uint32_t w[4];
                for (unsigned k = 0; k < 4; ++k) w[k] = read_be32(p->microcode.data() + i + 4 * k);
                const rsx::VpInsn in = rsx::decode_vp(std::span<const uint32_t, 4>(w, 4));
                if (in.vec_op) here.insert(std::format("vp {}", rsx::vp_vector_name(in.vec_op) ? rsx::vp_vector_name(in.vec_op) : "?"));
                if (in.sca_op) here.insert(std::format("vp {}", rsx::vp_scalar_name(in.sca_op) ? rsx::vp_scalar_name(in.sca_op) : "?"));
                if (in.cond_test || in.cond_update) here.insert("vp (condition codes)");
                if (in.index_const || in.index_input) here.insert("vp (indexed by A0)");
                if (in.saturate) here.insert("vp (saturate)");
                if (in.vec_result && in.vec_temp != 0x3F && in.vec_op) here.insert("vp (output and temp at once)");
                ++instructions;
                text += std::format("    {:3}  {:08x} {:08x} {:08x} {:08x}  {}\n", i / 16, w[0], w[1], w[2], w[3], rsx::disasm(in));
            }
        } else {
            size_t slot = 0;
            for (const rsx::FpInsn& in : rsx::decode_fp(p->microcode)) {
                const char* name = in.branch ? rsx::fp_branch_name(in.op) : rsx::fp_name(in.op);
                here.insert(std::format("fp {}", name ? name : "?"));
                if (!in.branch && in.precision) here.insert(std::format("fp (precision {})", in.precision));
                if (!in.branch && in.scale) here.insert("fp (result scale)");
                if (!in.branch && (in.cond_write || in.cond != 7)) here.insert("fp (condition codes)");
                if (!in.branch && in.out_half) here.insert("fp (fp16 destination)");
                ++instructions;
                text += std::format("    {:3}  {:08x} {:08x} {:08x} {:08x}  {}\n", slot, in.w[0], in.w[1], in.w[2], in.w[3], rsx::disasm(in));
                slot += in.has_constant ? 2 : 1;
            }
        }
        for (const std::string& u : here) ++used[u];
        if (!wrong.empty()) ++wrong_programs;
        if (a.disasm || !wrong.empty()) {
            std::println("{:#010x} {} program, header {}", s.address, p->vertex ? "vertex" : "fragment",
                         [&] { std::string h; for (const uint32_t v : p->header) h += std::format(" {:#x}", v); return h; }());
            for (const rsx::CgParameter& c : p->parameters)
                std::println("    {} {}{}: type {:#x} resource {:#x} index {} {}{}", c.direction == 0x1002 ? "out" : c.direction == 0x1001 ? "in " : "   ",
                             c.variability == 0x1006 ? "uniform " : "", c.name, c.type, c.resource, c.resource_index, c.semantic,
                             c.referenced ? "" : " (unused)");
            for (const std::string& w : wrong) std::println("    WRONG: {}", w);
            if (a.disasm) std::print("{}", text);
        }
    }
    std::println("decoded: {} instructions; {} of {} programs disagree with their own tables", instructions, wrong_programs, programs->size());
    // Each translated to SPIR-V (rsx_spirv.hpp), with the other forms it needs for draw state (its Variants).
    std::map<std::string, size_t> refusals;
    size_t translated = 0, variants = 0;
    std::string table;
    std::vector<std::string> modules;
    const auto module_of = [](const std::string& name, const std::vector<uint32_t>& spirv) {
        std::string text = spirv_definition(name, spirv);
        if (text.empty()) throw Failure{std::format("the translated shader {} is no SPIR-V module", name)};
        return text;
    };
    // (A two-sided form is of use only if some vertex program writes a back colour, BFC0 or BFC1: outputs 3 and 4.)
    bool back_colours = false;
    std::set<uint64_t> shader_keys;
    for (const ShaderProgram& s : *programs) {
        const auto p = rsx::parse_cg(elf.bytes_at(s.address, s.size), s.address);
        if (!p) throw Failure{p.error()};
        shader_keys.insert(rsx::program_key(*p));
        if (p->vertex)
            if (const auto t = rsx::translate(*p); t && (t->outputs & 0x18)) back_colours = true;
    }
    const auto emit = [&](const rsx::CgProgram& p, const rsx::Translation& t, uint64_t key, std::optional<uint32_t> cubes) {
        // The forms it needs: a fragment program that reads a colour, a flat one, and two-sided ones where a vertex program
        // writes a back colour; a vertex program that writes a clip plane's distance, a clip one, and a 3D one (four
        // constants or more: a matrix to place things by), a motion one (FSR 3's motion vectors); and those whose own
        // parameters name a cylinder's coordinate (TexCoordCylinder), one round a cylinder: 14 fragment programs look a
        // texture up by TEXCOORD1 and 77 vertex programs write it, and the game asks for the wrap with these alone. And
        // a vertex program that writes nothing but the position has one for points of a size: the game draws points in one
        // place, one point with such a program (docs/runtime.md, Points).
        static_assert(rsx::kVariants == rt::kShaderForms && rsx::variant_of(true, rt::kWrapForm).wrap && rsx::variant_of(false, rt::kWrapForm).wrap &&
                      rsx::variant_of(true, rt::kPointsForm).points);
        const bool cylinder = t.wraps && std::ranges::any_of(p.parameters, [](const rsx::CgParameter& c) { return c.name.ends_with("TexCoordCylinder"); });
        const std::string plain = std::format("kSpirv{}", modules.size());
        std::array<std::string, rsx::kVariants> variant_words{spirv_words(plain)};
        std::array<size_t, rsx::kVariants> variant_sizes{t.spirv.size()};
        std::string variant_text;
        for (unsigned n = 1; n < rsx::kVariants; ++n) {
            rsx::Variant v = rsx::variant_of(p.vertex, n);
            v.cube_textures = cubes;
            // (A number whose form isn't defined yet comes back as another's.)
            const bool wanted = rsx::variant_number(v) == n &&
                                (v.points ? t.outputs == 1
                                 : v.wrap ? cylinder
                                 : p.vertex ? (v.clip && t.clip_planes) || (v.motion && t.constants_end >= t.constants_first + 4)
                                          : (t.inputs & 6) && (!v.two_sided || back_colours));
            if (!wanted) continue;
            const auto form = rsx::translate(p, v);
            if (!form) throw Failure{std::format("{} (its form {})", form.error(), n)};
            if (a.out) {
                const std::string name = std::format("{}v{}", plain, n);
                variant_words[n] = spirv_words(name);
                variant_sizes[n] = form->spirv.size();
                variant_text += module_of(name, form->spirv);
            }
            if (!cubes) ++variants;
        }
        if (a.out) {
            modules.push_back(module_of(plain, t.spirv) + variant_text);
            std::string slots;
            for (const uint32_t o : t.constant_slots) slots += std::format("{}, ", o);
            if (!slots.empty()) modules.back() += std::format("const uint32_t kSlots{}[] = {{{}}};\n", modules.size() - 1, slots);
            std::string forms, sizes;
            for (unsigned n = 0; n < rsx::kVariants; ++n) {
                forms += std::format("{}{}", n ? ", " : "", variant_words[n].empty() ? "nullptr" : variant_words[n]);
                sizes += std::format("{}{}", n ? ", " : "", variant_sizes[n]);
            }
            const std::string source_key = cubes ? std::format(", 0x{:016x}ull", rsx::program_key(p)) : "";
            table += std::format("    {{0x{:016x}ull, {}, 0x{:08x}u, {}, {}, 0x{:x}u, 0x{:x}u, 0x{:x}u, 0x{:x}u, {}, {}, {{{}}}, {{{}}}, 0x{:x}u, {}u, {}u{}}},\n",
                                 key, p.vertex ? "true" : "false", p.address, variant_words[0], variant_sizes[0], t.inputs, t.outputs, t.textures,
                                 t.cube_textures, slots.empty() ? "nullptr" : std::format("kSlots{}", modules.size() - 1), t.constant_slots.size(), forms, sizes,
                                 t.clip_planes, t.constants_first, t.constants_end, source_key);
        }
    };
    std::set<std::pair<uint64_t, uint32_t>> texture_forms;
    size_t texture_variants = 0;
    for (const ShaderProgram& s : *programs) {
        const auto p = rsx::parse_cg(elf.bytes_at(s.address, s.size), s.address);
        const auto t = rsx::translate(*p);
        if (!t) {
            std::string why = t.error();
            // (A reason with no ": " is kept whole: npos + 2 cut its first letter.)
            if (const size_t n = why.find(": "); n != std::string::npos) why = why.substr(n + 2);
            if (why.starts_with("instruction ")) {
                if (const size_t n = why.find(": "); n != std::string::npos) why = why.substr(n + 2);
            }
            ++refusals[why];
            if (a.disasm) std::println("REFUSED {}", t.error());
            continue;
        }
        ++translated;
        const uint64_t key = rsx::program_key(*p);
        emit(*p, *t, key, std::nullopt);
        if (!a.out || p->vertex) continue;
        // The RSX takes sampler dimensions from texture state. Prepare forms for a sampled unit whose dimension
        // differs from the Cg declaration. A combination that reads an invalid register view is not emitted.
        // (And one with every unit 2D: a draw whose kinds have no form takes the nearest without a cube too many, texture_forms.hpp.)
        std::vector<uint32_t> kinds;
        for (uint32_t units = t->textures; units; units &= units - 1) kinds.push_back(t->cube_textures ^ (1u << std::countr_zero(units)));
        if (std::popcount(t->cube_textures) > 1) kinds.push_back(0);
        for (const uint32_t cubes : kinds) {
            if (texture_forms.contains({key, cubes})) continue;
            const auto alternate = rsx::translate(*p, rsx::Variant{.cube_textures = cubes});
            if (!alternate) continue;
            const uint64_t alternate_key = rt::fragment_texture_key(key, cubes);
            if (!shader_keys.insert(alternate_key).second)
                throw Failure{std::format("fragment texture form at {:#x} has a duplicate shader key", p->address)};
            emit(*p, *alternate, alternate_key, cubes);
            texture_forms.emplace(key, cubes);
            ++texture_variants;
        }
    }
    std::println("translated to SPIR-V: {} of {}, with {} other forms for draw state", translated, programs->size(), variants);
    if (a.out) std::println("translated {} fragment forms for alternate texture dimensions", texture_variants);
    for (const auto& [why, n] : refusals) std::println("  {:4}  refused: {}", n, why);
    if (a.out) {
        const fs::path folder = native_path(*a.out);
        std::error_code ec;
        fs::create_directories(folder, ec);
        if (ec) throw Failure{std::format("cannot make {}: {}", utf8_path(folder), ec.message())};
        std::string text = "// Translated from the game's shaders by qilin: do not share.\n#include <iterator>\n#include \"qilin/rt/shaders.hpp\"\n\nnamespace {\n";
        for (const std::string& m : modules) text += m;
        text += "}  // namespace\n\nnamespace qilin::rt {\nconst TranslatedShader kTranslatedShaders[] = {\n" + table + "};\nconst size_t kTranslatedShaderCount = std::size(kTranslatedShaders);\n}  // namespace qilin::rt\n";
        // A file that already says the same is left alone, as lift's are: rewritten every time, the build compiled it and
        // linked the game again at every update, with nothing changed.
        const auto changed = write_if_changed(folder / "shaders.cpp", text);
        if (!changed) throw Failure{changed.error()};
        std::println("{}{}", *changed ? "written to " : "up to date: ", utf8_path(folder / "shaders.cpp"));
    }
    if (translated != programs->size()) return 1;
    std::println("what the programs use, in how many:");
    for (const auto& [what, n] : used) std::println("  {:4}  {}", n, what);
    return wrong_programs ? 1 : 0;
}

// ---- the SPU programs' code ----

void print_spu_insns(uint32_t address, std::span<const uint8_t> bytes, bool ignore_reserved) {
    std::string out;
    for (size_t i = 0; i + 4 <= bytes.size(); i += 4) {
        const uint32_t pc = address + static_cast<uint32_t>(i), word = read_be32(bytes.data() + i);
        out += std::format("{:08x} {:08x} {}\n", pc, word, spu::disasm(spu::decode(word, ignore_reserved), pc));
        if (out.size() >= 1 << 16) {
            std::fwrite(out.data(), 1, out.size(), stdout);
            out.clear();
        }
    }
    std::fwrite(out.data(), 1, out.size(), stdout);
}

int cmd_spu_disasm(const Args& a) {
    const auto file = read_file(native_path(a.input));
    if (!file) throw Failure{file.error()};
    if (file->size() % 4) throw Failure{std::format("{} is {} bytes: not a whole number of words", a.input, file->size())};
    print_spu_insns(a.base, *file, a.ignore_reserved);
    return 0;
}

// Each SPU program's executable sections: the image, the section's address in an SPU's memory, its bytes.
struct SpuCode {
    const SpuImage* image;
    uint32_t address;
    std::span<const uint8_t> bytes;
};

std::vector<SpuCode> spu_code_of(const Elf& elf, const std::vector<SpuImage>& images) {
    std::vector<SpuCode> code;
    for (const SpuImage& image : images)
        for (const SpuSection& s : image.sections) {
            if (s.type != kShtProgbits || !(s.flags & kShfExec) || s.size == 0 || s.name == ".SpuGUID") continue;  // (16 bytes that aren't code)
            const auto bytes = elf.bytes_at(uint64_t{image.address} + s.offset, s.size);
            if (bytes.empty()) throw Failure{std::format("SPU program {}: its section {} isn't in the file", image.name, s.name)};
            code.push_back({&image, s.address, bytes});
        }
    return code;
}

int cmd_spu_insns(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    const auto images = find_spu_images(elf);
    if (!images) throw Failure{images.error()};
    for (const SpuCode& c : spu_code_of(elf, *images)) {
        std::println("# {} {}", c.image->name, c.image->section(".text") && c.image->section(".text")->address == c.address ? ".text" : "(code)");
        std::fflush(stdout);
        print_spu_insns(c.address, c.bytes, false);
    }
    return 0;
}

int cmd_spu_profile(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    const auto images = find_spu_images(elf);
    if (!images) throw Failure{images.error()};
    std::vector<size_t> count(static_cast<size_t>(spu::Op::count_));
    std::vector<size_t> programs_using(count.size());
    size_t words = 0, invalid = 0, zero = 0;
    std::vector<std::string> first_invalid;
    const SpuImage* current = nullptr;
    std::vector<bool> seen(count.size());
    for (const SpuCode& c : spu_code_of(elf, *images)) {
        if (c.image != current) {
            current = c.image;
            seen.assign(count.size(), false);
        }
        for (size_t i = 0; i + 4 <= c.bytes.size(); i += 4) {
            const uint32_t word = read_be32(c.bytes.data() + i);
            const spu::Insn in = spu::decode(word);
            ++words;
            if (!in.valid()) {
                ++invalid;
                if (word == 0) ++zero;
                else if (first_invalid.size() < 16)
                    first_invalid.push_back(std::format("{} {:#x} {:08x}", c.image->name, c.address + i, word));
                continue;
            }
            const auto op = static_cast<size_t>(in.op);
            ++count[op];
            if (!seen[op]) {
                seen[op] = true;
                ++programs_using[op];
            }
        }
    }
    std::vector<size_t> order;
    size_t unused = 0;
    for (size_t i = 1; i < count.size(); ++i) {
        if (count[i]) order.push_back(i);
        else ++unused;
    }
    std::ranges::sort(order, [&](size_t x, size_t y) { return count[x] != count[y] ? count[x] > count[y] : x < y; });
    std::println("{} SPU programs, {} words of code: {} decode, {} don't ({} of those are zero)", images->size(), words, words - invalid, invalid,
                 zero);
    std::println("{} of the decoder's {} instructions are used; {} are not", order.size(), count.size() - 1, unused);
    for (const size_t i : order)
        std::println("{:9} {:10} in {:2} programs", count[i], spu::spec(static_cast<spu::Op>(i)).name, programs_using[i]);
    if (!first_invalid.empty()) {
        std::println("the first non-zero words that don't decode:");
        for (const std::string& line : first_invalid) std::println("  {}", line);
    }
    std::println("not used:");
    std::string line;
    for (size_t i = 1; i < count.size(); ++i) {
        if (count[i]) continue;
        const std::string_view name = spu::spec(static_cast<spu::Op>(i)).name;
        if (line.size() + name.size() > 96) {
            std::println(" {}", line);
            line.clear();
        }
        line += std::format(" {}", name);
    }
    if (!line.empty()) std::println(" {}", line);
    return 0;
}

int cmd_spu_cfg(const Args& a) {
    const Elf elf = elf_of(files_of(a));
    const auto images = find_spu_images(elf);
    if (!images) throw Failure{images.error()};
    std::vector<SpuCfg> programs;
    for (const SpuImage& image : *images) {
        auto cfg = SpuCfg::build(image, elf.bytes_at(image.address, image.size));
        if (!cfg) throw Failure{cfg.error()};
        programs.push_back(std::move(*cfg));
    }
    std::print("{}", spu_cfg_summary(programs));
    return 0;
}

// `code` with `mark` at the start of the function whose first line is `head` (--coverage: which functions a run entered,
// runtime/include/qilin/rt/coverage.hpp). A test build's: the game's own is lifted without.
std::string mark_entered(std::string code, const std::string& head, const std::string& mark) {
    const size_t at = code.find("\n" + head);
    const size_t start = code.starts_with(head) ? 0 : at == std::string::npos ? at : at + 1;
    if (start == std::string::npos) throw Failure{std::format("--coverage: {} isn't in its own code", head)};
    return code.insert(start + head.size(), mark);
}

// Lifts every function the control-flow pass found. Says how many the
// lifter's slice covers, and for the rest the reason, most frequent first.
// With --out, writes the lifted code there (derived from the game: keep it
// out of the repository), laid out in files as lift_files.hpp says.
int cmd_lift(const Args& a) {
    const std::string covers = a.coverage ? "#include \"qilin/rt/coverage.hpp\"\n" : "";
    // How long each part took, said at the end: the launcher's build log has it, from the player's own computer.
    using Clock = std::chrono::steady_clock;
    const Clock::time_point began = Clock::now();
    const auto seconds = [](Clock::time_point from, Clock::time_point to) { return std::chrono::duration<double>(to - from).count(); };
    const Elf elf = elf_of(files_of(a));
    const auto cfg = Cfg::build(elf);
    if (!cfg) throw Failure{cfg.error()};
    struct Reason {
        std::string why;
        size_t functions = 0;
        uint32_t first = 0;
    };
    std::vector<Reason> reasons;
    size_t lifted = 0, words = 0, lifted_words = 0, catching = 0, pads = 0, eh_returns = 0, unwinders = 0;
    std::string stubs, table;
    // What each function may read and write of the registers (lift.hpp), for its callers' calls: not with --registers,
    // whose reports want every register in the Cpu.
    // The two 01.02 executables have the same projection routine and distance loads, shifted by 0xa4.
    const auto word_at = [&](uint32_t address) {
        const auto bytes = elf.bytes_at(address, 4);
        return bytes.size() == 4 ? read_be32(bytes.data()) : 0u;
    };
    struct DistanceLoad { uint32_t address, instruction; };
    constexpr DistanceLoad kDistanceLoads[] = {
        {0x000CBCC0u, 0xC1BE8064u}, {0x000CDA1Cu, 0xC05E8064u}, {0x000CE28Cu, 0xC03E8064u},
        {0x000CF68Cu, 0xC05E8064u}, {0x000CFEE4u, 0xC13E802Cu}, {0x000CFF6Cu, 0xC13E802Cu},
    };
    std::optional<uint32_t> camera_shift;
    for (const uint32_t shift : {0u, 0xA4u}) {
        const uint32_t projection = 0x000D038Cu + shift;
        if (word_at(projection) != 0xF821FF41u || word_at(projection + 0x10) != 0x88C30100u ||
            word_at(projection + 0x2E0) != 0xC3FF019Cu) continue;
        if (!std::ranges::all_of(kDistanceLoads, [&](auto load) { return word_at(load.address + shift) == load.instruction; }))
            continue;
        camera_shift = shift;
        break;
    }
    // The C library's memcpy, as the PS3's SDK builds it into a program: known by a hash (64-bit FNV-1a) of its
    // instructions and their count, wherever it lies. The game calls it from 882 places, the course's load among them
    // (a backward copy of 48 bytes a round, each doubleword loaded and stored through a byte swap): the host's copy runs
    // instead (lift.hpp's NativeBody). The same goes for memmove and memset, the last called from 261 places.
    // (The game's archive unpacker is lifted like the rest. qilin/rt/native_unpack.hpp has a host's version, taken out for
    // the abort of issue 49; that abort was the car scene's, below, and came without it too.)
    struct KnownBody { uint64_t hash; uint32_t words; NativeBody host; const char* name; };
    constexpr KnownBody kKnownBodies[] = {
        {0x7D5753C11D755AEEull, 485, {"#include \"qilin/rt/native_calls.hpp\"", "native_copy"}, "the C library's memcpy"},
        {0xDC6FDF33BE58562Cull, 1152, {"#include \"qilin/rt/native_calls.hpp\"", "native_move"}, "the C library's memmove"},
        {0x71EBD579E1BF8FD4ull, 72, {"#include \"qilin/rt/native_calls.hpp\"", "native_set"}, "the C library's memset"},
    };
    const auto code_hash = [&](const Function& f) {
        const auto bytes = elf.bytes_at(f.start, uint64_t{f.end} - f.start);
        uint64_t h = 0xCBF29CE484222325ull;
        for (const uint8_t b : bytes) h = (h ^ b) * 0x100000001B3ull;
        return h;
    };
    // (A development aid: a function's hash, shape and count, to add one above or below; addresses split by commas.)
    std::vector<uint32_t> hash_of;
    if (const char* const list = std::getenv("QILIN_LIFT_HASH"))
        for (const char* p = list; *p;) {
            char* end = nullptr;
            hash_of.push_back(static_cast<uint32_t>(std::strtoul(p, &end, 16)));
            p = end == p ? p + 1 : end;
            while (*p == ',' || *p == ' ') ++p;
        }
    // The functions below are known by their shape (code_shape.hpp), which leaves out where their calls go and what the linker
    // put in: one hash for the USA's and Japan's programs (each is there once in both, December 2026), and for any other
    // region's that the same source was compiled into the same way.
    const auto shape_of = [&](const Function& f) { return code_shape(elf.bytes_at(f.start, uint64_t{f.end} - f.start)); };
    // The game's heap of 128-byte-rounded blocks (its nodes, from the C library's malloc, are next, previous, size and
    // address, each a big-endian word; a heap holds the free list's sentinel at +0 and the used list's at +16). Its
    // allocation and its free find a block's place in the used list, kept in address order, by walking it from the
    // start: in a course's load the list is thousands long, and that walk (at 000C1B50) was 14 of the main thread's
    // 33 samples in its longest gap. rr7::heap_* (ridgeracer7/src/heap_index.cpp) keep an index of each list beside
    // it and start the walk at the node just before the place, so the lifted code still does the walk's last step
    // and its compares, and every register and memory write is the walk's own. `at` is from the function's start.
    struct HostBefore { uint32_t at; const char* code; };
    struct HeapFunction { uint64_t shape; uint32_t words; std::vector<HostBefore> before; };
    const std::vector<HeapFunction> heap_functions = {
        // The heap's set-up (r3 the heap): a new list, so its index starts again.
        {0x38A141CF2D40DAD1ull, 25, {{0x0, "    rr7::heap_reset(m, r3);\n"}}},
        // Allocation (r27 the heap, r31 the block's node): at the walk's first compare, r3 the list's first node; at
        // the insert, r3 the node it goes before.
        {0xDE0E1138BB3F111Dull, 105, {{0x74, "    r3 = rr7::heap_used_from(m, r27, r31, r3);\n"}, {0x88, "    rr7::heap_used_insert(m, r27, r31, r3);\n"}}},
        // Free (r7 the heap, r4 the block's address): at the walk's first compare, r3 the list's first node; where it
        // finds the node, and where it doesn't.
        {0xE3DA5B56F8EF80C5ull, 120, {{0x20, "    r3 = rr7::heap_used_find(m, r7, r4, r3);\n"}, {0x44, "    rr7::heap_used_remove(m, r7, r3);\n"},
                     {0x1B0, "    rr7::heap_used_lost(m, r7);\n"}}},
    };
    constexpr const char* kHeapDeclarations =
        "namespace rr7 {\nvoid heap_reset(uint8_t*, uint64_t);\nuint64_t heap_used_from(uint8_t*, uint64_t, uint64_t, uint64_t);\n"
        "void heap_used_insert(uint8_t*, uint64_t, uint64_t, uint64_t);\nuint64_t heap_used_find(uint8_t*, uint64_t, uint64_t, uint64_t);\n"
        "void heap_used_remove(uint8_t*, uint64_t, uint64_t);\nvoid heap_used_lost(uint8_t*, uint64_t);\n}\n";
    size_t heap_hooked = 0;
    // The game's table of textures by id: its look-up, removal and insertion each write the id they look for into the
    // one node every branch ends at, and two of its threads come there without a lock (ridgeracer7/src/resource_table.hpp).
    // Each is held to one thread at a time from its first instruction to where it has what it returns, on both of its
    // ways out; the calls change no register.
    struct TableFunction { uint64_t shape; uint32_t words; std::vector<uint32_t> leaves; };
    const std::vector<TableFunction> table_functions = {
        {0x29B05FCB486D2843ull, 38, {0x58}},
        {0xE86B01C96EE6B86Eull, 75, {0xFC}},
        {0x1A86DF44A2477D06ull, 68, {0x34, 0xF8}},
    };
    constexpr const char* kTableDeclarations = "namespace rr7 {\nvoid resource_table_enter();\nvoid resource_table_leave();\n}\n";
    size_t table_hooked = 0;
    // What else the game keeps its textures in, used by the same two threads without a lock (ridgeracer7/src/
    // texture_lists.hpp): the list of cells, the list of groups, and the number the ids are marked with, which each
    // thread reads back as it set it itself. The first two functions, the mark's, are small enough to be copied into their
    // callers: the code goes into each copy too.
    struct TextureFunction { uint64_t shape; uint32_t words; std::vector<HostBefore> before; };
    const std::vector<TextureFunction> texture_functions = {
        // The mark set (before its store, r3 the mark), and an id marked (after its load into r0).
        {0x62ECD358508836D1ull, 7, {{0x14, "    rr7::texture_id_mark_set(r3);\n"}}},
        {0x6A5755C113FD1C33ull, 12, {{0x20, "    r0 = rr7::texture_id_mark();\n"}}},
        // An entry put in its group (its id marked too), a group emptied, a group's nth entry.
        {0xDB396FED2FDFFEE9ull, 98, {{0x0, "    rr7::texture_groups_enter();\n"}, {0xD0, "    r0 = rr7::texture_id_mark();\n"},
                     {0x128, "    rr7::texture_groups_leave();\n"}, {0x158, "    rr7::texture_groups_leave();\n"}}},
        {0xDF74EFB70B222AA5ull, 70, {{0x0, "    rr7::texture_groups_enter();\n"}, {0x68, "    rr7::texture_groups_leave();\n"}}},
        {0xBF5C0D61B6F54CF3ull, 30, {{0x0, "    rr7::texture_groups_enter();\n"}, {0x6C, "    rr7::texture_groups_leave();\n"}}},
        // A cell taken, and given back if the table refuses the id: not across the table's insertion or the allocator.
        {0x053D1C475DF58EE9ull, 90, {{0x20, "    rr7::texture_cells_enter();\n"}, {0x80, "    rr7::texture_cells_leave();\n"},
                     {0xA0, "    rr7::texture_cells_enter();\n"}, {0xB4, "    rr7::texture_cells_leave();\n"}}},
        // A texture freed: its cell looked for and given back; the way out at 0x11C is shared with ways that didn't go in.
        {0xD51A8F9A5C165435ull, 102, {{0x94, "    rr7::texture_cells_enter();\n"}, {0xE0, "    rr7::texture_cells_leave();\n"},
                     {0x11C, "    rr7::texture_cells_leave();\n"}, {0x188, "    rr7::texture_cells_leave();\n"}}},
    };
    constexpr const char* kTextureDeclarations =
        "namespace rr7 {\nvoid texture_cells_enter();\nvoid texture_cells_leave();\nvoid texture_groups_enter();\nvoid texture_groups_leave();\n"
        "void texture_id_mark_set(uint64_t);\nuint64_t texture_id_mark();\n}\n";
    // The voices of the game's sound library, taken by several of its threads and given back by another without a lock (issue 58;
    // ridgeracer7/src/sound_voices.hpp): one taken whole, on both of its ways out (0038FDAC); one given back, from where it is
    // said to be free (in 00390A74) until its caller has put its request to stop back too (in 0038FF14, its only caller).
    const std::vector<TextureFunction> voice_functions = {
        {0x1CD13CCD586393B2ull, 49, {{0x0, "    rr7::sound_voices_enter();\n"}, {0x94, "    rr7::sound_voices_leave();\n"}, {0xC0, "    rr7::sound_voices_leave();\n"}}},
        {0xF2692BF7E35DF26Full, 37, {{0x70, "    rr7::sound_voices_enter();\n"}}},
        {0x100E12D41403CD5Bull, 122, {{0x16C, "    rr7::sound_voices_leave();\n"}}},
    };
    constexpr const char* kVoiceDeclarations = "namespace rr7 {\nvoid sound_voices_enter();\nvoid sound_voices_leave();\n}\n";
    std::map<uint32_t, const TextureFunction*> voice_hooks;
    std::vector<size_t> voice_found(voice_functions.size());
    for (const auto& [start, f] : cfg->functions())
        for (const TextureFunction& v : voice_functions)
            if (f.landing_pads.empty() && v.words == f.words && f.end - f.start == f.words * 4 && shape_of(f) == v.shape) {
                voice_hooks.emplace(start, &v);
                ++voice_found[static_cast<size_t>(&v - voice_functions.data())];
            }
    // (All or none: the lock is taken in one of them and let go of in another.)
    const size_t voices_known = static_cast<size_t>(std::ranges::count_if(voice_found, [](size_t n) { return n != 0; }));
    if (!each_found_once(voice_found)) voice_hooks.clear();
    std::map<uint32_t, const TextureFunction*> texture_hooks;
    for (const auto& [start, f] : cfg->functions())
        for (const TextureFunction& t : texture_functions) {
            if (t.words != f.words || f.end - f.start != f.words * 4) continue;
            if (shape_of(f) == t.shape) texture_hooks.emplace(start, &t);
        }
    // (All or none: a mark set for the thread but read from the game's global would be another one.)
    if (texture_hooks.size() != texture_functions.size()) texture_hooks.clear();
    // The game's frame function (000BDB84): a frame the RSX was too late for starts a countdown of 30 in which every second
    // frame isn't drawn. Counted from its first instruction; before the countdown's store (r0 the 30) the host says whether
    // it is to start (ridgeracer7/src/late_frame.hpp).
    const HeapFunction frame_function = {0x310CC4E8E16139F9ull, 145,
                                         {{0x0, "    rr7::late_frame_begin();\n"}, {0x208, "    r0 = rr7::late_frame_countdown(r0);\n"}}};
    constexpr const char* kFrameDeclarations = "namespace rr7 {\nvoid late_frame_begin();\nuint64_t late_frame_countdown(uint64_t);\n}\n";
    size_t frame_hooked = 0;
    // The scene of the cars shown in the menus: its next car may be put in before the last one is destroyed, which ends the
    // game (issues 49 and 54; ridgeracer7/src/car_scene.hpp). Before the scene is made (r3 the scene); before a viewer makes
    // it for its car; before a part's material is noted in the scene's table (r29 the free place, r9 its address); before one of
    // the models all scenes share is set (r9 their table); and around
    // the frame's countdown and the destruction, which are run on the scenes set aside too.
    struct CarFunction { uint64_t shape; uint32_t words; std::vector<HostBefore> before; const char* around; };
    const std::vector<CarFunction> car_functions = {
        {0x858E238F0433AF30ull, 168, {{0x0, "    rr7::car_scene_create(m, r3);\n"}}, nullptr},
        {0x1D2320182E9474E6ull, 39, {{0x40, "    rr7::car_viewer_create(m, r3);\n"}}, nullptr},
        {0xF5775C2643A20F48ull, 70, {{0xD0, "    r9 = rr7::car_part_place(r29, r9, r1);\n"}}, nullptr},
        {0x45E0AA9A7F26C199ull, 59, {}, "rr7::car_scene_frame"},
        {0x6BABFB27E94CCF8Bull, 67, {{0x40, "    rr7::car_models_set(m, r9);\n"}}, nullptr},
        {0xC298AD4EFC83CDA7ull, 120, {}, "rr7::car_scene_destroy"},
    };
    constexpr const char* kCarDeclarations =
        "namespace rr7 {\nvoid car_models_set(uint8_t*, uint64_t);\nvoid car_scene_create(uint8_t*, uint64_t);\nvoid car_viewer_create(uint8_t*, uint64_t);\n"
        "uint64_t car_part_place(uint64_t, uint64_t, uint64_t);\nvoid car_scene_frame(Cpu&, void (*)(Cpu&));\n"
        "void car_scene_destroy(Cpu&, void (*)(Cpu&));\n}\n";
    std::map<uint32_t, const CarFunction*> car_hooks;
    for (const auto& [start, f] : cfg->functions())
        for (const CarFunction& k : car_functions)
            if ((f.landing_pads.empty() || !k.around) && k.words == f.words && f.end - f.start == f.words * 4 && shape_of(f) == k.shape) car_hooks.emplace(start, &k);
    // (All or none: a scene set aside that no frame counts down would stay for ever, and one whose models stay behind would
    // take the next car's. The part's place needs no other: it keeps the C library's mark whole by itself.)
    std::vector<size_t> car_found(car_functions.size());
    for (const auto& hook : car_hooks) ++car_found[static_cast<size_t>(hook.second - car_functions.data())];
    const size_t cars_known = static_cast<size_t>(std::ranges::count_if(car_found, [](size_t n) { return n != 0; }));
    const bool cars_mended = each_found_once(car_found);
    if (!cars_mended) std::erase_if(car_hooks, [&](const auto& hook) { return hook.second != &car_functions[2]; });
    // The C library's free: where the mark of a block or of the one after it is written over, it calls abort() (its call at
    // 0x17C, to which every such branch goes). Here it leaves the block as it is instead, by its own way out, which gives the
    // heap's lock back (at 0x1B4): what the menus' cars spoil then costs some memory, not the game, on a disc whose functions
    // above aren't found too: the library is the console maker's, not the game's (ridgeracer7/src/heap_guard.hpp).
    constexpr uint64_t kFreeShape = 0x93C0711AB493E0B1ull;
    constexpr uint32_t kFreeWords = 546, kFreeAborts = 0x17C, kFreeLeaves = 0x1B4;
    size_t free_hooked = 0;
    size_t native_copies = 0;
    std::vector<LiftInput> inputs;
    for (const auto& [start, f] : cfg->functions()) {
        auto& input = inputs.emplace_back(lift_input(*cfg, f));
        input.keep_pc = a.keep_pc;
        input.keep_registers = a.keep_registers;
        if (std::ranges::find(hash_of, start) != hash_of.end())
            std::println("function {:08X}: hash {:016X}, shape {:016X}, {} words, {} bytes", start, code_hash(f), shape_of(f), f.words, f.end - f.start);
        if (f.landing_pads.empty())
            for (const KnownBody& known : kKnownBodies)
                if (known.words == f.words && known.hash == code_hash(f)) input.native = known.host, ++native_copies;
        if (f.landing_pads.empty())
            for (const HeapFunction& h : heap_functions) {
                if (h.words != f.words) continue;
                if (f.end - f.start != f.words * 4 || shape_of(f) != h.shape) continue;
                // Each place must be an instruction of the function's (the shape pins them, so this holds).
                if (!std::ranges::all_of(h.before, [&](const HostBefore& b) {
                        return std::ranges::any_of(input.insns, [&](const auto& i) { return i.first == start + b.at; });
                    }))
                    break;
                for (const HostBefore& b : h.before) input.host_before.emplace_back(start + b.at, b.code);
                input.declarations = kHeapDeclarations;
                ++heap_hooked;
                break;
            }
        if (f.landing_pads.empty())
            for (const TableFunction& t : table_functions) {
                if (t.words != f.words || f.end - f.start != f.words * 4 || t.shape != shape_of(f)) continue;
                input.host_before.emplace_back(start, "    rr7::resource_table_enter();\n");
                for (const uint32_t at : t.leaves) input.host_before.emplace_back(start + at, "    rr7::resource_table_leave();\n");
                input.declarations = kTableDeclarations;
                ++table_hooked;
                break;
            }
        if (const auto it = voice_hooks.find(start); it != voice_hooks.end()) {
            for (const HostBefore& h : it->second->before) input.host_before.emplace_back(start + h.at, h.code);
            input.declarations = kVoiceDeclarations;
        }
        if (f.landing_pads.empty() && f.words == frame_function.words)
            if (f.end - f.start == f.words * 4 && shape_of(f) == frame_function.shape) {
                for (const HostBefore& b : frame_function.before) input.host_before.emplace_back(start + b.at, b.code);
                input.declarations = kFrameDeclarations;
                ++frame_hooked;
            }
        if (f.landing_pads.empty() && f.words == kFreeWords && f.end - f.start == f.words * 4 && shape_of(f) == kFreeShape) {
            input.host_before.emplace_back(start + kFreeAborts, std::format("    if (rr7::heap_block_left(r31)) goto L_{:08X};\n", start + kFreeLeaves));
            input.declarations = "namespace rr7 {\nbool heap_block_left(uint64_t);\n}\n";
            ++free_hooked;
        }
        if (const auto it = car_hooks.find(start); it != car_hooks.end()) {
            for (const HostBefore& b : it->second->before) input.host_before.emplace_back(start + b.at, b.code);
            if (it->second->around) input.around = it->second->around;
            input.declarations = kCarDeclarations;
        }
        const auto hook_textures = [&](uint32_t of, uint32_t at) {
            const auto it = texture_hooks.find(of);
            if (it == texture_hooks.end()) return;
            for (const HostBefore& h : it->second->before) input.host_before.emplace_back(at + h.at, h.code);
            input.declarations = kTextureDeclarations;
        };
        hook_textures(start, start);
        for (const InlineCopy& copy : input.copies) hook_textures(copy.of, copy.at);
        if (!camera_shift) continue;
        input.rr7_camera_update = start == 0x000D038Cu + *camera_shift;
        for (const auto& load : kDistanceLoads) {
            const uint32_t pc = load.address + *camera_shift;
            if (start <= pc && pc < f.bound) input.rr7_distance_loads.push_back(pc);
        }
    }
    // What the game is in (a race of Arcade's, one for two players, the menus...) is the word its save begins with, after the
    // save's mark: the function that reads the save (00281768) loads the word's address at 0x60 and 0xC8. From it the runtime
    // knows when a second controller is player two's (ridgeracer7/src/two_players.hpp).
    std::vector<uint32_t> modes_at;
    for (const auto& [start, f] : cfg->functions())
        if (f.words == 2166 && f.end - f.start == f.words * 4 && shape_of(f) == 0x3008187B9ECDADF1ull)
            modes_at.push_back( loaded_address(elf.entry_toc(), word_at(start + 0x60), word_at(start + 0xC8), [&](uint32_t at) { return elf.read32(at); }));
    // (The runtime reads it at every look: only a word of the program's own variables will do.)
    const uint32_t mode_at = the_one_variable(modes_at, [&](uint32_t at) {
        return std::ranges::any_of(elf.segments(), [&](const ElfSegment& s) { return s.type == 1 && (s.flags & 2) && s.contains(at) && s.contains(uint64_t{at} + 3); });
    });
    // What was found goes into the program too, said in the player's log as it starts: a report from a disc whose program is
    // another one than those known then shows which mends it runs without.
    if (const auto entry = std::ranges::find(inputs, elf.entry_code(), &LiftInput::start); entry != inputs.end()) {
        entry->host_before.emplace_back(entry->start,
                                        std::format("    rr7::lifted_places({}, \"heap {}/{}, texture table {}/{}, texture lists {}/{}, sound voices {}/{}, frames {}/1, menu cars {}/{}, memory guard {}/1\");\n",
                                                    cars_mended, heap_hooked, heap_functions.size(), table_hooked, table_functions.size(), texture_hooks.size(), texture_functions.size(),
                                                    voices_known, voice_functions.size(), frame_hooked, cars_known, car_functions.size(), free_hooked) +
                                            std::format("    rr7::game_mode_at(0x{:08X}u);\n", mode_at));
        entry->declarations += "namespace rr7 {\nvoid lifted_places(bool, const char*);\nvoid game_mode_at(uint32_t);\n}\n";
    }
    const Clock::time_point functions_found = Clock::now();
    const EffectsTable effects = a.keep_registers ? EffectsTable{} : register_effects(inputs);
    // A function run as the host's own leaves the registers its lifted body would change (all but r3, the result) as they
    // were. Those the ABI keeps, the body gives back as it found them (memcpy and memset touch none, the unpacker's one
    // return restores r23 to r31 and the stack pointer: read off their code, which the hash pins). The volatile ones
    // compiled code doesn't read after a call without writing them first: each of its calls is checked for that
    // (lift.hpp's read_after_return), and a function any of whose callers might read one keeps its lifted body alone.
    size_t native_dropped = 0;
    const EffectsTable own_effects = a.keep_registers && native_copies ? register_effects(inputs) : EffectsTable{};
    const EffectsTable& body_effects = a.keep_registers ? own_effects : effects;
    std::vector<Replaced> replaced;
    for (const LiftInput& input : inputs) {
        if (!input.native.function) continue;
        const auto it = body_effects.find(input.start);
        std::bitset<kRegisterSlots> left = it == body_effects.end() ? ~std::bitset<kRegisterSlots>{} : it->second.writes;
        std::bitset<kRegisterSlots> kept = abi_after_return();
        kept.reset(32 + 1);  // (f1, a result)
        left &= ~kept;
        replaced.push_back({input.start, left});
    }
    const bool explain = std::getenv("QILIN_LIFT_READ_AFTER") != nullptr;  // (a development aid: every call, and where)
    const std::vector<ReadAfter> read_after = replaced.empty() ? std::vector<ReadAfter>{} : read_after_return(inputs, replaced, explain);
    for (size_t r = 0; r < replaced.size(); ++r) {
        LiftInput& input = *std::ranges::find(inputs, replaced[r].start, &LiftInput::start);
        const ReadAfter& after = read_after[r];
        const char* const name = std::ranges::find_if(kKnownBodies, [&](const KnownBody& k) { return k.host.function == input.native.function; })->name;
        size_t reading = 0, passing = 0;
        for (const ReadAfter::Site& site : after.sites) {
            const bool passes = (site.live & replaced[r].watched).any();
            reading += site.read.any();
            passing += passes;
            if (explain && (site.read.any() || passes)) {
                std::string read;
                for (size_t slot = 0; slot < kRegisterSlots; ++slot)
                    if (site.read[slot]) read += std::format(" {}", slot);
                std::println("function {:08X}, its call at {:08X}{}{}:{}", input.start, site.at, read.empty() ? "" : ", read after it:", read, site.where);
            }
        }
        std::println("function {:08X}, {}, as the host's own: {} calls, {} of them followed by reading what its lifted body leaves, {} by passing it on unset",
                     input.start, name, after.sites.size(), reading, passing);
        if (!reading && after.unread.empty()) continue;
        std::println("function {:08X} kept lifted: {} callers read what it leaves, {} callers' code unread", input.start, reading, after.unread.size());
        input.native = {}, --native_copies, ++native_dropped;
    }
    size_t narrowed = 0, calls_known = 0;
    for (const auto& [address, e] : effects) calls_known += e.reads.count() < kRegisterSlots || e.writes.count() < kRegisterSlots;
    const Clock::time_point effects_known = Clock::now();
    // Each function on its own, on every processor: what one gives depends on its own input and the finished effects.
    std::vector<Lifted> all(inputs.size());
    for_each_index(inputs.size(), [&](size_t i) {
        if (!a.keep_registers) inputs[i].effects = &effects;
        all[i] = lift(inputs[i]);
        inputs[i].insns = {};  // (the instructions of a function that is lifted aren't read again)
        if (!a.out) all[i].code = {};
    });
    std::vector<LiftedSize> sizes;  // of the lifted ones, in address order, and which of `all` each is
    std::vector<size_t> lifted_ones;
    size_t which = 0;
    for (const auto& [start, f] : cfg->functions()) {
        if (a.out) table += std::format("    {{0x{:08X}u, &{}}},\n", start, fn_name(start));
        words += f.words;
        pads += f.landing_pads.size();
        // A landing pad must be entered in the lifted function that has it, which a start inside the guest's function
        // (cutting it in two) would prevent: not a case this game has.
        if (!f.pads_beyond.empty())
            throw Failure{std::format("the function at {:#x} ends at {:#x}, before its landing pad at {:#x}: the lifter can't enter it there", start, f.bound,
                                      f.pads_beyond[0])};
        const Lifted& l = all[which++];
        narrowed += l.narrowed;
        if (l.ok) {
            ++lifted;
            lifted_words += f.words;
            catching += l.catches;
            eh_returns += l.eh_returns;
            unwinders += l.eh_returns > 0;
            if (a.out) {
                if (a.coverage) all[which - 1].code = mark_entered(std::move(all[which - 1].code), "void " + fn_name(start) + "(Cpu& c) {", std::format(" entered(0x{:08X}u);", start));
                sizes.push_back({start, l.code.size()});
                lifted_ones.push_back(which - 1);
            }
            continue;
        }
        if (a.out) {
            // Not lifted: a function that stops the game, saying why, if it is ever called.
            stubs += std::format("void {}(Cpu& c) {{ c.hooks->trap(c, 0x{:08X}u, \"this function is not lifted yet: {} at {:08X}\"); }}\n", fn_name(start),
                                 start, l.why, l.why_at);
        }
        auto it = std::ranges::find(reasons, l.why, &Reason::why);
        // Reasons that name an address are one reason.
        if (it == reasons.end()) it = reasons.insert(reasons.end(), Reason{l.why, 0, l.why_at});
        ++it->functions;
    }
    std::ranges::sort(reasons, [](const Reason& x, const Reason& y) { return x.functions > y.functions; });
    std::println("{} of {} functions lifted ({} of {} instructions)", lifted, cfg->functions().size(), lifted_words, words);
    std::println("calls: {} of the lifted functions read and write less than everything; {} calls sync only what their callee may read or write",
                 calls_known, narrowed);
    std::println("functions run as the host's own: {}, {} more kept lifted for what their callers read", native_copies, native_dropped);
    std::println("the game's heap: {} of its 3 functions found, their used list's walk started from rr7::heap_* (ridgeracer7/src/heap_index.cpp)", heap_hooked);
    std::println("the game's table of textures: {} of its 3 functions found, one thread at a time in them (ridgeracer7/src/resource_table.cpp)", table_hooked);
    std::println("the game's lists of textures: {} of their {} functions found, one thread at a time in them (ridgeracer7/src/texture_lists.cpp)",
                 texture_hooks.size(), texture_functions.size());
    std::println("the game's sound voices: {} of their {} functions found, {} (ridgeracer7/src/sound_voices.hpp)", voices_known, voice_functions.size(),
                 voice_hooks.empty() ? "not each of them once: NO lock on them" : "one taken or given back at a time");
    std::println("the game's frames: {} of its 1 function found, one late frame costing one (ridgeracer7/src/late_frame.hpp)", frame_hooked);
    std::println("the menus' cars: {} of their {} functions found, {} (ridgeracer7/src/car_scene.hpp)", cars_known, car_functions.size(),
                 cars_mended ? "a car let go of set aside until it is destroyed" : "not each of them once: NO car is set aside");
    std::println("the C library's free: {} of 1 found, a block whose mark was written over left as it is (ridgeracer7/src/heap_guard.hpp)", free_hooked);
    std::println("what the game is in: {} (ridgeracer7/src/two_players.hpp)", mode_at ? std::format("the word at {:08X}", mode_at) : "NOT found");
    std::println("C++ exceptions: {} functions with {} landing pads, each enterable at its pads; {} __builtin_eh_return epilogues in {} functions (the unwinder)",
                 catching, pads, eh_returns, unwinders);
    // Landing pads with no epilogue to reach them: the unwinder's shape isn't the one the lifter knows, and a throw
    // would go on as a plain return. Stop rather than lift a program whose exceptions can't work.
    if (pads && !eh_returns)
        throw Failure{std::format("the program has {} landing pads but no __builtin_eh_return epilogue (add r1,r1,rX; blr): its unwinder has a shape the lifter "
                                  "doesn't know",
                                  pads)};
    std::println("not lifted, by the first instruction outside the slice:");
    for (size_t i = 0; i < reasons.size() && i < 40; ++i)
        std::println("  {:6}  {} (first at {:#x})", reasons[i].functions, reasons[i].why, reasons[i].first);
    // The SPU programs, each in a namespace of its own, several of the small ones to a file (split_programs).
    const auto images = find_spu_images(elf);
    if (!images) throw Failure{images.error()};
    std::vector<std::pair<std::string, std::string>> spu_files;  // name, text
    std::string spu_table, spu_declarations;
    {
        std::vector<Reason> spu_reasons;
        size_t spu_lifted = 0, spu_functions = 0;
        // Each program on its own, on every processor; what they come to is put together after, in their order.
        struct Program {
            size_t functions = 0, lifted = 0;
            std::vector<SpuLifted> refused;  // (their code left empty)
            bool host_loops = false;
            std::string text;
        };
        std::vector<Program> programs(images->size());
        for_each_index(images->size(), [&](size_t index) {
            const SpuImage& image = (*images)[index];
            Program& p = programs[index];
            const auto program = SpuCfg::build(image, elf.bytes_at(image.address, image.size));
            if (!program) throw Failure{program.error()};
            const std::string space = std::format("spu_p{:02}", index);
            std::string own, definitions, cases;
            for (const auto& [start, f] : program->functions()) {
                ++p.functions;
                own += std::format("void {}(Spu& s);\n", spu_fn_name(start));
                cases += std::format("    case 0x{:05X}u: {}(s); return;\n", start, spu_fn_name(start));
                SpuLifted l = spu_lift(*program, f);
                p.host_loops |= l.host_loops;
                if (l.ok) {
                    ++p.lifted;
                    if (a.coverage) l.code = mark_entered(std::move(l.code), "void " + spu_fn_name(start) + "(Spu& s) {", std::format(" entered_spu({}u, 0x{:05X}u);", index, start));
                    definitions += "\n" + l.code;
                    continue;
                }
                definitions += std::format("\nvoid {}(Spu& s) {{ s.hooks->halt(s, 0x{:05X}u, \"this function is not lifted yet: {} at {:05X}\"); }}\n",
                                           spu_fn_name(start), start, l.why, l.why_at);
                l.code.clear();
                p.refused.push_back(std::move(l));
            }
            if (a.out)
                p.text = std::format("\nnamespace {} {{\n\nvoid call(Spu& s, uint32_t target, uint32_t pc);\n{}{}\n"
                                     "// The function at an address the program worked out.\nvoid call(Spu& s, uint32_t target, uint32_t pc) {{\n    switch (target) {{\n{}"
                                     "    default: s.hooks->native_call(s, target, pc);\n    }}\n}}\n\n}}  // namespace {}\n",
                                     space, own, definitions, cases, space);
        });
        for (size_t index = 0; index < programs.size(); ++index) {
            const SpuImage& image = (*images)[index];
            Program& p = programs[index];
            const std::string space = std::format("spu_p{:02}", index);
            spu_functions += p.functions;
            spu_lifted += p.lifted;
            for (const SpuLifted& l : p.refused) {
                auto it = std::ranges::find(spu_reasons, l.why, &Reason::why);
                if (it == spu_reasons.end()) it = spu_reasons.insert(spu_reasons.end(), Reason{l.why, 0, l.why_at});
                ++it->functions;
            }
            spu_declarations += std::format("namespace {} {{ void call(Spu& s, uint32_t target, uint32_t pc); }}\n", space);
            spu_table += std::format("    {{0x{:08X}u, 0x{:X}u, 0x{:05X}u, &{}::call}},\n", image.address, image.size, image.entry, space);
        }
        std::vector<size_t> program_bytes;
        for (const Program& p : programs) program_bytes.push_back(p.text.size());
        for (const LiftedFile& file : a.out ? split_programs(program_bytes) : std::vector<LiftedFile>{}) {
            bool host_loops = false;
            std::string body;
            for (size_t i = file.first; i < file.last; ++i) {
                host_loops |= programs[i].host_loops;
                body += programs[i].text;
                programs[i].text = {};
            }
            spu_files.emplace_back(std::format("spu_p{:02}.cpp", file.first),
                                   std::format("// Lifted from the game's SPU programs by qilin: do not share.\n#include \"qilin/rt/spu.hpp\"\n#include \"qilin/rt/spu_fp.hpp\"\n{}"
                                               "using namespace qilin::rt;\n{}",
                                               (host_loops ? std::string("#include \"qilin/rt/spu_loops.hpp\"\n") : std::string()) + covers, body));
        }
        std::ranges::sort(spu_reasons, [](const Reason& x, const Reason& y) { return x.functions > y.functions; });
        std::println("SPU: {} of {} functions lifted, in {} programs", spu_lifted, spu_functions, images->size());
        for (size_t i = 0; i < spu_reasons.size() && i < 40; ++i)
            std::println("  {:6}  {} (first at {:#x})", spu_reasons[i].functions, spu_reasons[i].why, spu_reasons[i].first);
    }
    const Clock::time_point code_made = Clock::now();
    if (a.out) {
        const fs::path folder = native_path(*a.out);
        std::error_code ec;
        fs::create_directories(folder, ec);
        // (Said: it failed later with "cannot write .../functions.hpp", the reason lost.)
        if (ec) throw Failure{std::format("cannot make {}: {}", utf8_path(folder), ec.message())};
        // The PPU files, each with the declarations of what it calls: put together, compared with what is there and
        // written side by side (the reading and writing is most of it), each function's text let go once it is in one.
        const std::vector<LiftedFile> files = split_lifted(sizes, a.per_file, a.file_bytes);
        std::atomic<size_t> rewritten{0};
        const auto write = [&](const std::string& name, const std::string& text) {
            const auto changed = write_if_changed(folder / name, text);
            if (!changed) throw Failure{changed.error()};
            rewritten += *changed;
        };
        // An earlier lift's other files first, so that a full disk has their room.
        std::set<std::string> written;
        for (const LiftedFile& file : files) written.insert(lifted_file_name(file.range));
        for (const auto& [name, text] : spu_files) written.insert(name);
        const auto removed = remove_stale_lift(folder, written);
        if (!removed) throw Failure{removed.error()};
        // (Four at a time: each holds its file's text twice, and the disk is one.)
        for_each_index(files.size(), [&](size_t n) {
            const LiftedFile& file = files[n];
            std::string body;
            size_t bytes = 0;
            for (size_t i = file.first; i < file.last; ++i) bytes += sizes[i].bytes + 1;
            body.reserve(bytes);
            for (size_t i = file.first; i < file.last; ++i) {
                std::string& code = all[lifted_ones[i]].code;
                body += '\n';
                body += code;
                code = {};
            }
            write(lifted_file_name(file.range), "// Lifted from the game's program by qilin: do not share.\n#include <bit>\n#include \"qilin/rt/cpu.hpp\"\n" + covers + "using namespace qilin::rt;\n" +
                                                    declarations_for(body) + body);
        }, std::min<size_t>(4, std::thread::hardware_concurrency()));
        write("stubs.cpp", "// The functions qilin doesn't lift yet: each stops the game if called.\n#include \"qilin/rt/cpu.hpp\"\nusing namespace qilin::rt;\n" + declarations_for(stubs) + "\n" + stubs);
        // Every function by address, in order, and which program they were lifted from.
        write("table.cpp", std::format("// Lifted from the game's program by qilin: do not share.\n#include \"qilin/rt/lifted.hpp\"\nusing namespace qilin::rt;\n{}\n"
                                       "namespace qilin::rt {{\nconst LiftedFunction kLiftedFunctions[] = {{\n{}}};\n"
                                       "const size_t kLiftedFunctionCount = {};\nconst char kLiftedFrom[] = \"{}\";\n}}  // namespace qilin::rt\n",
                                       declarations_for(table), table, cfg->functions().size(), elf.sha256()));
        for (const auto& [name, text] : spu_files) write(name, text);
        write("spu_table.cpp", std::format("// Lifted from the game's program by qilin: do not share.\n#include \"qilin/rt/lifted.hpp\"\nusing namespace qilin::rt;\n\n{}\n"
                                           "namespace qilin::rt {{\nconst LiftedSpuProgram kLiftedSpuPrograms[] = {{\n{}}};\n"
                                           "const size_t kLiftedSpuProgramCount = {};\n}}  // namespace qilin::rt\n",
                                           spu_declarations, spu_table, images->size()));
        std::println("{} functions written to {} in {} files, with {} that stop if called, and the table of all {}", sizes.size(), utf8_path(folder), files.size(),
                     cfg->functions().size() - sizes.size(), cfg->functions().size());
        std::println("{} files were new or changed, {} of an earlier lift's removed", rewritten.load(), *removed);
    }
    std::println("lifted in {:.1f} s on {} processors: the program read and its functions found in {:.1f}, what each call must keep {:.1f}, the code {:.1f}, the files {:.1f}",
                 seconds(began, Clock::now()), std::max(1u, std::thread::hardware_concurrency()), seconds(began, functions_found), seconds(functions_found, effects_known), seconds(effects_known, code_made),
                 seconds(code_made, Clock::now()));
    return 0;
}

// `qilin identify <game folder> [--json] [--build <name>]` (identify.hpp). Whatever happens, the launcher gets its
// answer: a failure of the tool itself is an unreadable folder (exit 2), its reason on standard error.
int cmd_identify(std::span<char*> argv) {
    bool json = false;
    std::string build, wrong;
    for (size_t i = 3; i < argv.size(); ++i) json |= std::string_view(argv[i]) == "--json";
    for (size_t i = 3; i < argv.size() && wrong.empty(); ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--json") continue;
        else if (arg == "--build" && has_option_value(argv, i)) build = argv[++i];
        else if (arg == "--build") wrong = "--build needs a name after it";
        else wrong = std::format("unknown argument {}", arg);
    }
    Identity id;
    if (!wrong.empty()) {
        // (The launcher's answer even so: with --json it had nothing on standard output to read.)
        std::println(stderr, "qilin identify: {}", wrong);
        if (!json) return usage();
        std::println("{}", to_json(Identity{2, false, "", "", "", "qilin identify was run wrongly: " + wrong + "."}));
        return 2;
    }
    try {
        id = identify(native_path(argv[2]), {.want = build});
    } catch (const std::exception& e) {
        std::println(stderr, "qilin identify: {}", e.what());
        id = Identity{2, false, "", "", "", "The game folder can't be read (" + std::string(e.what()) + ")."};
    }
    if (json) std::println("{}", to_json(id));
    else std::println("{}", id.message);
    return id.code;
}

int cmd_fonts(std::span<char*> argv) {
    if (argv.size() != 3) return usage();
    std::error_code ec;
    const auto files = find_game(native_path(argv[2]));
    if (!files) {
        std::println(stderr, "qilin fonts: {}", files.error());
        return 1;
    }
    const std::filesystem::path flash = find_flash(*files);
    if (flash.empty()) {
        std::println(stderr, "qilin fonts: {}", how_to_get_fonts());
        return 1;
    }
    const std::filesystem::path fonts = std::filesystem::absolute(flash / "data" / "font", ec);
    std::println("{}", utf8_path(ec ? flash / "data" / "font" : fonts));
    return 0;
}

int cmd_extract(std::span<char*> argv) {
    std::optional<std::filesystem::path> out;
    for (size_t i = 3; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--out" && has_option_value(argv, i)) {
            out = native_path(argv[++i]);
        } else if (arg == "--out") {
            std::println(stderr, "qilin extract: --out needs a folder after it");
            return 2;
        } else {
            std::println(stderr, "qilin extract: unknown argument {}", arg);
            return usage();
        }
    }
    if (!out) {
        std::println(stderr, "qilin extract: needs --out <folder>");
        return usage();
    }
    try {
        std::print("{}", extract_image(native_path(argv[2]), *out));
        return 0;
    } catch (const std::exception& e) {
        std::println(stderr, "qilin extract: {}", e.what());
        return 1;
    }
}

// The launcher's (game.txt's content_check and content_unlock): everything on standard output, flushed a line at a time,
// for it shows the last line, as progress and then as the result.
int cmd_dlc_launcher(std::span<char*> argv) {
    const bool unlock = std::string_view(argv[2]) == "--unlock";
    if (argv.size() != 6 || std::string_view(argv[4]) != "--to") {
        std::println(stderr, "qilin dlc: {} needs <game folder> --to <dev_hdd0>", argv[2]);
        return 2;
    }
    const std::filesystem::path game = native_path(argv[3]), hdd = native_path(argv[5]);
    try {
        if (!unlock) {
            if (const std::string waiting = content_waiting(game, hdd); !waiting.empty()) std::println("{}", waiting);
            return 0;
        }
        const std::string done = unlock_content(game, hdd, [](const std::string& line) {
            std::println("{}", line);
            std::fflush(stdout);
        });
        std::println("{}", done);
        return 0;
    } catch (const std::exception& e) {
        std::println("{}", e.what());
        return 1;
    }
}

int cmd_dlc(std::span<char*> argv) {
    if (std::string_view(argv[2]) == "--check" || std::string_view(argv[2]) == "--unlock") return cmd_dlc_launcher(argv);
    ContentOptions o;
    o.rpcs3 = native_path(argv[2]);
    for (size_t i = 3; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--rpcs3" && has_option_value(argv, i)) o.program = native_path(argv[++i]);
        else if (arg == "--to" && has_option_value(argv, i)) o.hdd = native_path(argv[++i]);
        else if (arg == "--rpcs3" || arg == "--to") {
            std::println(stderr, "qilin dlc: {} needs a folder after it", arg);  // (it said "unknown argument")
            return 2;
        } else {
            std::println(stderr, "qilin dlc: unknown argument {}", arg);
            return usage();
        }
    }
    try {
        std::print("{}", install_content(o));
        return 0;
    } catch (const std::exception& e) {
        std::println(stderr, "qilin dlc: {}", e.what());
        return 1;
    }
}

int cmd_decrypt(std::span<char*> argv) {
    if (argv.size() < 4) {
        std::println(stderr, "qilin decrypt: needs <game folder> <RPCS3 folder>");  // (the usage alone said nothing of why)
        return usage();
    }
    ContentOptions o;
    o.rpcs3 = native_path(argv[3]);
    for (size_t i = 4; i < argv.size(); ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--rpcs3" && has_option_value(argv, i)) o.program = native_path(argv[++i]);
        else if (arg == "--rpcs3") {
            std::println(stderr, "qilin decrypt: --rpcs3 needs a program after it");
            return 2;
        } else {
            std::println(stderr, "qilin decrypt: unknown argument {}", arg);
            return usage();
        }
    }
    try {
        std::print("{}", decrypt_program(native_path(argv[2]), o));
        return 0;
    } catch (const std::exception& e) {
        std::println(stderr, "qilin decrypt: {}", e.what());
        return 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    // Windows: the arguments in UTF-8 from the UTF-16 command line, not the ANSI code page (a game folder named in
    // Japanese, or one with accents the code page lacks). Every argument naming a file goes through native_path.
    const CommandLine command_line(argc, argv);
    argc = command_line.count();
    argv = command_line.values();
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::println("qilin " QILIN_VERSION);
        return 0;
    }
    // (Asked for, the usage is no error: it went to standard error with exit 2.)
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) return usage(stdout);
    if (argc < 3) return usage();
    if (std::string_view(argv[1]) == "identify") return cmd_identify(std::span(argv, static_cast<size_t>(argc)));
    if (std::string_view(argv[1]) == "fonts") return cmd_fonts(std::span(argv, static_cast<size_t>(argc)));
    if (std::string_view(argv[1]) == "extract") return cmd_extract(std::span(argv, static_cast<size_t>(argc)));
    if (std::string_view(argv[1]) == "dlc") return cmd_dlc(std::span(argv, static_cast<size_t>(argc)));
    if (std::string_view(argv[1]) == "decrypt") return cmd_decrypt(std::span(argv, static_cast<size_t>(argc)));
    // A command run wrongly (an option it doesn't take, one missing its value or with a value that doesn't read) is a
    // usage error, 2, as for identify, dlc and decrypt and as with no command; it was 1, a missing file's.
    Args a;
    try {
        a = parse_args(std::span(argv, static_cast<size_t>(argc)));
    } catch (const Failure& f) {
        std::println(stderr, "qilin: {}", f.message);
        return 2;
    }
    try {
        if (a.command == "info") return cmd_info(a);
        if (a.command == "imports") return cmd_imports(a);
        if (a.command == "exports") return cmd_exports(a);
        if (a.command == "sfo") return cmd_sfo(a);
        if (a.command == "id") {
            std::println("{:08x} {}", import_id(a.input), a.input);
            return 0;
        }
        if (a.command == "archive") return cmd_archive(a);
        if (a.command == "data") return cmd_data(a);
        if (a.command == "shaders") return cmd_shaders(a);
        if (a.command == "spu") return cmd_spu(a);
        if (a.command == "cfg") return cmd_cfg(a);
        if (a.command == "spu-cfg") return cmd_spu_cfg(a);
        if (a.command == "spu-insns") return cmd_spu_insns(a);
        if (a.command == "spu-profile") return cmd_spu_profile(a);
        if (a.command == "spu-disasm") return cmd_spu_disasm(a);
        if (a.command == "lift") return cmd_lift(a);
        if (a.command == "insns") return cmd_insns(a);
        if (a.command == "profile") return cmd_profile(a);
        if (a.command == "disasm") return cmd_disasm(a);
        return usage();
    } catch (const Failure& f) {
        std::println(stderr, "qilin: {}", f.message);
        return 1;
    } catch (const std::exception& e) {
        std::println(stderr, "qilin: internal error: {}", e.what());
        return 1;
    }
}
