#include "cfg.hpp"

#include <algorithm>
#include <format>

#include "bytes.hpp"
#include "import_names.hpp"
#include "syscall_names.hpp"

namespace qilin {

using ppu::Insn;
using ppu::Op;

namespace {

enum : uint8_t { kNone, kCode, kTable };

constexpr uint32_t kNop = 0x60000000;  // ori r0,r0,0
constexpr unsigned kCtr = 9;           // the count register's number, for mtspr

// ---- DWARF's exception-handling pointer encodings ----
constexpr uint8_t kEncAbsolute = 0x00, kEncPcRelative = 0x10, kEncIndirect = 0x80, kEncOmit = 0xff;

// The size of a pointer of this encoding's format (0: one the reader doesn't know).
size_t encoded_size(uint8_t encoding) {
    switch (encoding & 0x0f) {
    case 0x00: return 8;  // a native pointer: this is a 64-bit ELF
    case 0x02: case 0x0a: return 2;
    case 0x03: case 0x0b: return 4;
    case 0x04: case 0x0c: return 8;
    default: return 0;
    }
}

uint64_t read_encoded(const uint8_t* p, uint8_t encoding) {
    switch (encoding & 0x0f) {
    case 0x02: return read_be16(p);
    case 0x0a: return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(read_be16(p))));
    case 0x03: return read_be32(p);
    case 0x0b: return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(read_be32(p))));
    default: return read_be64(p);
    }
}

bool read_uleb(std::span<const uint8_t> s, size_t& at, uint64_t& value);

// A value of any encoding's format, LEB128 among them, at `at`, which moves past it.
bool read_value(std::span<const uint8_t> s, size_t& at, uint8_t encoding, uint64_t& value) {
    const uint8_t format = encoding & 0x0f;
    if (format == 0x01) return read_uleb(s, at, value);
    if (format == 0x09) {  // signed LEB128
        value = 0;
        unsigned shift = 0;
        uint8_t byte = 0x80;
        while ((byte & 0x80) && at < s.size() && shift < 64) {
            byte = s[at++];
            if (shift == 63 && byte != 0 && byte != 0x7f) return false;
            value |= uint64_t{byte & 0x7fu} << shift;
            shift += 7;
        }
        if (byte & 0x80) return false;
        if ((byte & 0x40) && shift < 64) value |= ~uint64_t{0} << shift;
        return true;
    }
    const size_t size = encoded_size(encoding);
    if (size == 0 || at + size > s.size()) return false;
    value = read_encoded(s.data() + at, encoding);
    at += size;
    return true;
}

bool read_uleb(std::span<const uint8_t> s, size_t& at, uint64_t& value) {
    value = 0;
    for (unsigned shift = 0; at < s.size() && shift < 64; shift += 7) {
        const uint8_t byte = s[at++];
        if (shift == 63 && byte > 1) return false;
        value |= uint64_t{byte & 0x7fu} << shift;
        if (!(byte & 0x80)) return true;
    }
    return false;
}

std::unexpected<std::string> eh_error(size_t at, std::string_view what) {
    return std::unexpected(std::format("unwinding tables: at {:#x}: {}", at, what));
}

}  // namespace

std::expected<std::vector<UnwindRange>, std::string> parse_eh_frame(std::span<const uint8_t> s, uint32_t address) {
    std::vector<UnwindRange> ranges;
    struct Cie {
        uint8_t addresses = kEncAbsolute, lsda = kEncOmit;  // how its FDEs encode each
        bool sized = false;                                  // its FDEs have augmentation data
    };
    std::map<size_t, Cie> cies;  // by offset
    size_t at = 0;
    while (at + 4 <= s.size()) {
        const uint32_t length = read_be32(s.data() + at);
        if (length == 0) break;  // the terminator
        if (length == 0xffffffff) return eh_error(at, "a 64-bit record");
        const size_t body = at + 4, end = body + length;
        if (length < 4 || end > s.size()) return eh_error(at, "a record that runs past the section");
        const uint32_t id = read_be32(s.data() + body);
        if (id == 0) {  // a CIE
            size_t p = body + 4;
            if (p >= end) return eh_error(at, "an empty CIE");
            const uint8_t version = s[p++];
            if (version != 1 && version != 3) return eh_error(at, std::format("a CIE of version {}", version));
            const size_t text = p;
            while (p < end && s[p]) ++p;
            if (p >= end) return eh_error(at, "a CIE whose augmentation has no end");
            const std::string_view augmentation(reinterpret_cast<const char*>(s.data() + text), p - text);
            ++p;
            uint64_t skipped = 0;
            if (!read_uleb(s.first(end), p, skipped) || !read_value(s.first(end), p, 0x09, skipped))
                return eh_error(at, "a CIE cut short");
            if (version == 1) {
                if (p >= end) return eh_error(at, "a CIE cut short");
                ++p;
            }
            else if (!read_uleb(s.first(end), p, skipped)) return eh_error(at, "a CIE cut short");
            Cie cie;
            uint8_t& encoding = cie.addresses;
            if (!augmentation.empty()) {
                cie.sized = true;
                if (augmentation[0] != 'z') return eh_error(at, std::format("a CIE with the augmentation \"{}\"", augmentation));
                if (!read_uleb(s.first(end), p, skipped) || skipped > end - p) return eh_error(at, "a CIE cut short");
                const size_t augmentation_end = p + static_cast<size_t>(skipped);
                for (const char letter : augmentation.substr(1)) {
                    if (letter == 'S') continue;  // no associated bytes
                    if (p >= augmentation_end) return eh_error(at, "a CIE augmentation cut short");
                    if (letter == 'R') encoding = s[p++];
                    else if (letter == 'L') cie.lsda = s[p++];
                    else if (letter == 'P') {
                        const uint8_t personality = s[p++];
                        const size_t size = encoded_size(personality);
                        if (size == 0 || size > augmentation_end - p)
                            return eh_error(at, std::format("a personality pointer encoded as {:#x} that is invalid or cut short", personality));
                        p += size;
                    } else return eh_error(at, std::format("a CIE with the augmentation \"{}\"", augmentation));
                }
            }
            const uint8_t how = encoding & 0x70;
            if (encoding == kEncOmit || (encoding & kEncIndirect) || encoded_size(encoding) == 0 || (how != kEncAbsolute && how != kEncPcRelative))
                return eh_error(at, std::format("addresses encoded as {:#x}", encoding));
            if (cie.lsda != kEncOmit && ((cie.lsda & kEncIndirect) || encoded_size(cie.lsda) == 0))
                return eh_error(at, std::format("exception tables' addresses encoded as {:#x}", cie.lsda));
            cies[at] = cie;
        } else {  // an FDE: `id` is how far back its CIE starts
            if (id > body) return eh_error(at, "an FDE whose CIE is before the section");
            const auto cie = cies.find(body - id);
            if (cie == cies.end()) return eh_error(at, "an FDE whose CIE wasn't read");
            const uint8_t encoding = cie->second.addresses;
            const size_t size = encoded_size(encoding), p = body + 4;
            if (p + 2 * size > end) return eh_error(at, "an FDE cut short");
            uint64_t begin = read_encoded(s.data() + p, encoding);
            // The PS3 linker emits some relative displacements in guest-width arithmetic, even in an eight-byte field.
            if ((encoding & 0x70) == kEncPcRelative) begin = static_cast<uint32_t>(begin + address + p);
            const uint64_t size_of = read_encoded(s.data() + p + size, encoding & 0x0f);
            if (begin > UINT32_MAX || size_of == 0 || size_of > UINT32_MAX - begin)
                return eh_error(at, std::format("an FDE for {:#x} bytes at {:#x}", size_of, begin));
            UnwindRange range{static_cast<uint32_t>(begin), static_cast<uint32_t>(begin + size_of), 0};
            if (cie->second.sized) {
                size_t q = p + 2 * size;
                uint64_t augmentation_size = 0, lsda = 0;
                if (!read_uleb(s.first(end), q, augmentation_size) || augmentation_size > end - q)
                    return eh_error(at, "an FDE augmentation cut short");
                const size_t field = q;
                if (cie->second.lsda != kEncOmit &&
                    !read_value(s.first(q + static_cast<size_t>(augmentation_size)), q, cie->second.lsda, lsda))
                    return eh_error(at, "an FDE augmentation cut short");
                if (lsda != 0) {
                    if ((cie->second.lsda & 0x70) == kEncPcRelative)
                        lsda = static_cast<uint32_t>(lsda + address + field);
                    else if ((cie->second.lsda & 0x70) != kEncAbsolute) return eh_error(at, std::format("an exception table's address encoded as {:#x}", cie->second.lsda));
                    if (lsda > UINT32_MAX) return eh_error(at, "an exception table outside the guest address space");
                    range.lsda = static_cast<uint32_t>(lsda);
                }
            }
            ranges.push_back(range);
        }
        at = end;
    }
    return ranges;
}

std::expected<std::vector<uint32_t>, std::string> parse_exception_table(std::span<const uint8_t> s, uint32_t address, uint32_t function) {
    const auto fail = [&](std::string_view what) {
        return std::unexpected(std::format("the exception table at {:#x} (of the function at {:#x}): {}", address, function, what));
    };
    std::vector<uint32_t> pads;
    size_t at = 0;
    uint64_t value = 0;
    if (s.size() < 4) return fail("cut short");
    uint64_t base = function;  // what landing pads are measured from
    if (const uint8_t encoding = s[at++]; encoding != kEncOmit) {
        const size_t field = at;
        if ((encoding & kEncIndirect) || ((encoding & 0x70) != kEncAbsolute && (encoding & 0x70) != kEncPcRelative) ||
            !read_value(s, at, encoding, base)) return fail(std::format("a base encoded as {:#x}", encoding));
        if ((encoding & 0x70) == kEncPcRelative) base = static_cast<uint32_t>(base + address + field);
    }
    if (at >= s.size()) return fail("cut short");
    if (s[at++] != kEncOmit && !read_uleb(s, at, value)) return fail("cut short");  // the types' table: not needed
    if (at >= s.size()) return fail("cut short");
    const uint8_t encoding = s[at++];
    uint64_t length = 0;
    if (!read_uleb(s, at, length) || length > s.size() - at) return fail("its call sites run past the section");
    if ((encoding & (0x70 | kEncIndirect)) != kEncAbsolute) return fail(std::format("call sites encoded as {:#x}", encoding));
    const auto sites = s.first(at + static_cast<size_t>(length));
    while (at < sites.size()) {
        uint64_t start = 0, size = 0, pad = 0, action = 0;
        if (!read_value(sites, at, encoding, start) || !read_value(sites, at, encoding, size) || !read_value(sites, at, encoding, pad) ||
            !read_uleb(sites, at, action))
            return fail(std::format("a call site cut short, or encoded as {:#x}", encoding));
        if (pad != 0) {
            if (base > UINT32_MAX || pad > UINT32_MAX - base) return fail("a landing pad outside the guest address space");
            pads.push_back(static_cast<uint32_t>(base + pad));
        }
    }
    std::ranges::sort(pads);
    pads.erase(std::unique(pads.begin(), pads.end()), pads.end());
    return pads;
}

const char* origin_name(Origin o) {
    switch (o) {
    case Origin::Entry: return "the entry point";
    case Origin::Stub: return "import stubs";
    case Origin::Descriptor: return "descriptors";
    case Origin::Unwind: return "unwinding tables";
    case Origin::Call: return "direct calls";
    case Origin::TailCall: return "tail calls";
    }
    return "";
}

// ---------------------------------------------------------------- set-up

std::expected<Cfg, std::string> Cfg::build(const Elf& elf) {
    Cfg cfg(elf);
    if (auto error = cfg.prepare()) return std::unexpected(std::move(*error));
    cfg.run();
    cfg.account();
    return cfg;
}

const Cfg::CodeSpan* Cfg::span_at(uint32_t a) const {
    if (a % 4) return nullptr;
    if (code_.size() == 1) return a >= code_.front().lo && a < code_.front().hi ? &code_.front() : nullptr;
    const auto next = std::ranges::upper_bound(code_, a, {}, &CodeSpan::lo);
    if (next == code_.begin() || a >= (next - 1)->hi) return nullptr;
    return &*(next - 1);
}

size_t Cfg::word_index(uint32_t a) const {
    const auto* span = span_at(a);
    return span ? span->index + (a - span->lo) / 4 : decoded_.size();
}

ppu::Insn Cfg::insn(uint32_t a) const {
    const size_t index = word_index(a);
    return index < decoded_.size() ? decoded_[index] : Insn{};
}

bool Cfg::in_code(uint32_t a) const { return span_at(a) != nullptr; }

void Cfg::add_start(uint32_t a, Origin o) {
    const auto [it, added] = starts_.try_emplace(a, o);
    if (!added && o < it->second) it->second = o;
}

std::optional<std::string> Cfg::prepare() {
    const Elf& elf = *elf_;
    // The code: the executable sections, or the executable segments of a program without sections.
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    const auto add_range = [&](uint64_t address, uint64_t size) {
        const uint64_t extent = size & ~uint64_t{3};
        if (address > UINT32_MAX || extent > UINT32_MAX - address || address % 4) return false;
        ranges.emplace_back(static_cast<uint32_t>(address), static_cast<uint32_t>(address + extent));
        return true;
    };
    for (const ElfSection& s : elf.sections())
        if (s.type == kShtProgbits && (s.flags & kShfAlloc) && (s.flags & kShfExec) && s.size >= 4)
            if (!add_range(s.address, s.size)) return std::format("invalid executable section range at {:#x}", s.address);
    if (ranges.empty())
        for (const ElfSegment& s : elf.segments())
            if (s.type == kPtLoad && (s.flags & kPfExec) && s.file_size >= 4)
                if (!add_range(s.address, s.file_size)) return std::format("invalid executable segment range at {:#x}", s.address);
    if (ranges.empty()) return "the program has no code";
    std::ranges::sort(ranges);
    for (const auto& [lo, hi] : ranges) {
        if (!code_.empty() && lo <= code_.back().hi) code_.back().hi = std::max(code_.back().hi, hi);
        else code_.push_back({lo, hi, 0});
    }
    size_t words = 0;
    for (auto& span : code_) {
        span.index = words;
        words += (span.hi - span.lo) / 4;
    }
    decoded_.assign(words, Insn{});
    kind_.assign(decoded_.size(), kNone);
    for (const auto& [lo, hi] : ranges) {
        const auto bytes = elf.bytes_at(lo, hi - lo);
        if (bytes.empty()) return std::format("the code at {:#x} isn't in the file", lo);
        const size_t first = word_index(lo);
        for (size_t i = 0; i < bytes.size() / 4; ++i) decoded_[first + i] = ppu::decode(read_be32(bytes.data() + i * 4));
    }

    toc_ = elf.entry_toc();
    if (!in_code(elf.entry_code())) return std::format("the entry point {:#x} isn't in the code", elf.entry_code());
    add_start(elf.entry_code(), Origin::Entry);

    // The descriptors: the section holding the entry point's, if all of it is
    // descriptors (pairs of a code address and the one TOC).
    for (const ElfSection& s : elf.sections()) {
        const uint64_t entry = elf.entry_descriptor();
        if (s.type != kShtProgbits || entry < s.address || entry - s.address >= s.size || s.size % 8) continue;
        const auto bytes = elf.bytes_at(s.address, s.size);
        if (bytes.empty()) continue;
        std::vector<uint32_t> codes;
        for (size_t i = 0; i < bytes.size(); i += 8) {
            const uint32_t code = read_be32(bytes.data() + i), toc = read_be32(bytes.data() + i + 4);
            if (!in_code(code) || toc != toc_) {
                codes.clear();
                break;
            }
            codes.push_back(code);
        }
        descriptors_ = codes.size();
        for (const uint32_t code : codes) add_start(code, Origin::Descriptor);
    }

    // The unwinding tables: the section so named, or (the names may be
    // missing) the read-only one that begins with a CIE.
    for (const ElfSection& s : elf.sections()) {
        if (s.type != kShtProgbits || !(s.flags & kShfAlloc) || (s.flags & (kShfExec | kShfWrite)) || s.size < 16) continue;
        const auto bytes = elf.bytes_at(s.address, s.size);
        if (bytes.empty()) continue;
        const bool named = s.name == ".eh_frame";
        const bool looks = read_be32(bytes.data()) >= 8 && read_be32(bytes.data() + 4) == 0 && bytes[8] == 1 && bytes[9] == 'z';
        if (!named && !(s.name.empty() && looks)) continue;
        const auto ranges_found = parse_eh_frame(bytes, static_cast<uint32_t>(s.address));
        if (!ranges_found) return ranges_found.error();
        for (const UnwindRange& r : *ranges_found) {
            const auto* span = span_at(r.begin);
            if (!span || r.end % 4 || r.end > span->hi)
                return std::format("unwinding tables: a function at {:#x}-{:#x}, which isn't code", r.begin, r.end);
            unwind_[r.begin] = r.end;
            add_start(r.begin, Origin::Unwind);
            if (!r.lsda) continue;
            // The exception table: read from its address to the end of the section it is in.
            std::span<const uint8_t> table;
            for (const ElfSection& t : elf.sections())
                if (t.type == kShtProgbits && r.lsda >= t.address && r.lsda - t.address < t.size)
                    table = elf.bytes_at(r.lsda, t.address + t.size - r.lsda);
            if (table.empty()) return std::format("the function at {:#x} has its exception table at {:#x}, which is in no section", r.begin, r.lsda);
            auto pads = parse_exception_table(table, r.lsda, r.begin);
            if (!pads) return pads.error();
            for (const uint32_t pad : *pads)
                if (pad < r.begin || pad >= r.end || pad % 4)
                    return std::format("the function at {:#x}-{:#x} has a landing pad at {:#x}", r.begin, r.end, pad);
            pads_[r.begin] = std::move(*pads);
        }
        break;
    }

    for (const ImportLibrary& library : elf.imports())
        for (const ImportFunction& f : library.functions)
            if (f.stub && in_code(f.initial)) {
                stubs_[f.initial] = &f;
                add_start(f.initial, Origin::Stub);
                // What never returns to its caller, by the system's definition: the process's end and the thread's.
                const std::string_view name = import_name(library.name, f.id);
                if (name == "sys_process_exit" || name == "sys_ppu_thread_exit") exit_stubs_.insert(f.initial);
            }

    // Every direct call's target.
    for (const auto& span : code_)
        for (uint32_t a = span.lo; a < span.hi; a += 4) {
            const Insn in = decoded_[span.index + (a - span.lo) / 4];
            if (in.op == Op::b && in.lk() && !in.link_next(a) && in_code(in.branch_target(a)))
                add_start(in.branch_target(a), Origin::Call);
        }
    return std::nullopt;
}

// ---------------------------------------------------------------- exploring

uint32_t Cfg::bound_of(uint32_t start) const {
    const auto* span = span_at(start);
    uint32_t bound = span ? span->hi : start;
    if (const auto next = starts_.upper_bound(start); next != starts_.end()) bound = std::min(bound, next->first);
    if (const auto u = unwind_.find(start); u != unwind_.end()) bound = std::min(bound, u->second);
    return bound;
}

// The switch whose `bctr` is at `at`: the idiom in cfg.hpp, on the straight line into it.
bool Cfg::read_table(uint32_t at, uint32_t start, uint32_t bound, JumpTable& out) const {
    if (at < start + 16) return false;
    const Insn move = insn(at - 4), sum = insn(at - 8);
    if (move.op != Op::mtspr || move.spr() != kCtr) return false;
    const unsigned target = move.rd();
    if (sum.op != Op::add || sum.rc() || sum.oe() || sum.rd() != target) return false;
    unsigned base;
    if (sum.ra() == target) base = sum.rb();
    else if (sum.rb() == target) base = sum.ra();
    else return false;
    uint32_t a = at - 12;
    if (insn(a).op == Op::extsw && insn(a).ra() == target && insn(a).rd() == target) a -= 4;
    const Insn load = insn(a);
    if ((load.op != Op::lwzx && load.op != Op::lwax) || load.rd() != target || (load.ra() != base && load.rb() != base)) return false;
    // The table's address: the nearest `lwz base, d(rX)` above, read from the TOC.
    uint32_t table = 0, table_load = 0;
    for (uint32_t back = a - 4; back >= start && back + 40 >= a; back -= 4) {
        const Insn in = insn(back);
        if (!in.valid() || (ppu::spec(in.op).flags & ppu::kBranch)) return false;
        if (in.op == Op::lwz && in.rd() == base) {
            // From the TOC itself (r2), or from the file's own table of
            // constants, whose address the function took from the TOC into
            // a register it keeps (`lwz rX, d(r2)`, once, in its prologue).
            uint32_t from = toc_;
            if (in.ra() != 2) {
                std::optional<uint32_t> kept;
                for (uint32_t above = start; above < back; above += 4) {
                    const Insn set = insn(above);
                    if (set.op != Op::lwz || set.rd() != in.ra() || set.ra() != 2) continue;
                    const auto value = elf_->read32(toc_ + static_cast<uint32_t>(set.simm()));
                    if (!value || (kept && *kept != *value)) return false;
                    kept = value;
                }
                if (!kept) return false;
                from = *kept;
            }
            const auto slot = elf_->read32(from + static_cast<uint32_t>(in.simm()));
            if (!slot) return false;
            table = *slot;
            table_load = back;
            break;
        }
        if (back == start) break;
    }
    if (!table_load || table % 4 || table < start || table >= bound) return false;

    // The bound: `cmplwi crN, rI, n`, and a branch on crN's "greater" bit.
    // The nearest compare into that CR field above a branch, anywhere on its
    // straight line (the compiler hoists it into the prologue, past the
    // register saves). Anything else that writes that CR field on the way
    // (a record form, a CR move or logical operation, a vector compare, a
    // store conditional) ends the search.
    const auto may_write_cr = [](const Insn& in, unsigned cr_field) {
        switch (in.op) {
        case Op::crand: case Op::crandc: case Op::creqv: case Op::crnand: case Op::crnor: case Op::cror: case Op::crorc: case Op::crxor:
            return in.rd() / 4 == cr_field;  // the target bit's field
        case Op::mcrf: case Op::mcrfs: case Op::mcrxr: case Op::fcmpu: case Op::fcmpo: return in.crfd() == cr_field;
        case Op::mtcrf: case Op::mtocrf: return ((in.word >> 12) & 0xFFu & (0x80u >> cr_field)) != 0;  // FXM
        case Op::stwcx_rc: case Op::stdcx_rc: return cr_field == 0;
        default: break;
        }
        if (ppu::spec(in.op).name.starts_with("vcmp")) return cr_field == 6;
        if ((ppu::spec(in.op).flags & ppu::kRc) && in.rc()) return cr_field == ((ppu::spec(in.op).flags & ppu::kFloat) ? 1u : 0u);
        return false;
    };
    const auto bound_above = [&](uint32_t branch, unsigned field) -> std::optional<uint32_t> {
        for (uint32_t above = branch - 4; above >= start; above -= 4) {
            const Insn compare = insn(above);
            if (!compare.valid() || (ppu::spec(compare.op).flags & ppu::kBranch)) break;
            const bool compares = compare.op == Op::cmpli || compare.op == Op::cmpi || compare.op == Op::cmpl || compare.op == Op::cmp;
            if (compares && compare.crfd() == field) {
                if (compare.op == Op::cmpli && !compare.l()) return compare.uimm() + 1;
                break;
            }
            if (may_write_cr(compare, field)) break;
            if (above == start) break;
        }
        return std::nullopt;
    };
    const auto on_greater = [](const Insn& in, unsigned options) { return in.op == Op::bc && !in.lk() && (in.rd() & ~3u) == options && in.ra() % 4 == 1; };
    // Either `bgt crN, default` on the straight line into the switch ...
    uint32_t checked = 0;  // how many entries the code allows; 0: no check found
    uint32_t head = table_load;  // the first instruction of that straight line
    for (uint32_t back = table_load - 4; back >= start; back -= 4) {
        const Insn in = insn(back);
        // (It bounds the index only if it leaves this line: one to an instruction further down it reaches the jump all the same.)
        const bool leaves = in.valid() && on_greater(in, 12) && (in.branch_target(back) <= back || in.branch_target(back) > at);
        if (leaves) checked = bound_above(back, in.ra() / 4).value_or(0);
        if (!in.valid() || (ppu::spec(in.op).flags & ppu::kBranch)) break;
        head = back;
        if (back == start) break;
    }
    // ... or the switch is a block of its own, entered only by `ble crN` after the compare (or a `b` straight after `bgt crN`).
    const Insn before = insn(head - 4);
    // Nothing falls into `head` from above: an unconditional jump, a call of a function that never returns (the
    // previous round's no_return_: the out-of-range index's `abort()`), or another switch's table (each word up to
    // `head` an offset to a target in this function, straight after an unconditional bctr).
    const auto after_table = [&]() {
        for (uint32_t x = head - 4; x > start && x + 4 * 512 >= head; x -= 4) {
            const Insn in = insn(x);
            if (in.op != Op::bcctr || in.lk() || (in.rd() & 0x14) != 0x14) continue;
            if (x + 4 == head) return false;
            for (uint32_t entry = x + 4; entry < head; entry += 4) {
                const auto offset = elf_->read32(entry);
                const uint32_t to = x + 4 + (offset ? *offset : 1u);
                if (!offset || to % 4 || to < start || to >= bound) return false;
            }
            return true;
        }
        return false;
    };
    const bool own_block = head > start && ((!before.lk() && (before.op == Op::b || ((before.op == Op::bclr || before.op == Op::bcctr || before.op == Op::bc) && (before.rd() & 0x14) == 0x14))) ||
                                            (before.op == Op::b && before.lk() && no_return_.contains(before.branch_target(head - 4))) || after_table());
    if (!checked && own_block) {
        bool agreed = true;
        for (uint32_t from = start; from < bound && agreed; from += 4) {
            const Insn in = insn(from);
            if ((in.op != Op::b && in.op != Op::bc) || in.lk()) continue;
            const uint32_t to = in.branch_target(from);
            if (to < head || to > table_load) continue;
            // `ble crN` after the compare, or `bgt crN, default` and then `b` here (reached only when not greater).
            std::optional<uint32_t> n;
            if (on_greater(in, 4)) n = bound_above(from, in.ra() / 4);
            else if (in.op == Op::b && !in.aa() && from >= start + 4 && on_greater(insn(from - 4), 12)) n = bound_above(from - 4, insn(from - 4).ra() / 4);
            if (!n || (checked && checked != *n)) agreed = false;
            checked = n.value_or(0);
        }
        if (!agreed) checked = 0;
    }

    // Entries are offsets from the table. Its end, where the code doesn't
    // say: the first address some entry jumps to past the table's start.
    out = JumpTable{at, table, {}, false};
    uint32_t limit = bound;
    for (uint32_t entry = table; entry < limit; entry += 4) {
        if (checked && out.targets.size() == checked) break;
        if (entry != table && starts_.contains(entry)) break;
        const auto offset = elf_->read32(entry);
        if (!offset) break;
        const uint32_t to = table + *offset;
        if (to % 4 || to < start || to >= bound) break;
        if (to > entry) limit = std::min(limit, to);
        out.targets.push_back(to);
    }
    if (out.targets.empty()) return false;
    out.proven = checked && out.targets.size() == checked;
    return true;
}

Function Cfg::explore(uint32_t start, Origin origin, std::vector<uint32_t>& found) {
    Function f;
    f.start = start;
    f.origin = origin;
    f.bound = bound_of(start);
    f.unwind = unwind_.contains(start);
    if (const auto stub = stubs_.find(start); stub != stubs_.end()) f.stub = stub->second;
    f.end = start;
    std::vector<uint32_t> work{start};
    if (const auto pads = pads_.find(start); pads != pads_.end()) {
        for (const uint32_t pad : pads->second) {
            if (pad < f.bound) {
                f.landing_pads.push_back(pad);
                work.push_back(pad);
            } else {
                f.pads_beyond.push_back(pad);  // (a start inside the function cut it short: the pad is in its other part)
            }
        }
    }
    const auto leave = [&](uint32_t to) {  // a branch, not a call, to `to`
        if (to >= start && to < f.bound) {
            work.push_back(to);
            return;
        }
        f.tails.insert(to);
        if (in_code(to)) found.push_back(to);
        else f.bad.push_back(to);
    };
    while (!work.empty()) {
        uint32_t pc = work.back();
        work.pop_back();
        for (;; pc += 4) {
            if (pc >= f.bound) {
                f.runs_off = true;
                break;
            }
            const size_t word = word_index(pc);
            if (word == decoded_.size()) {
                f.bad.push_back(pc);
                break;
            }
            uint8_t& kind = kind_[word];
            if (kind == kCode) break;
            const Insn in = decoded_[word];
            if (kind != kNone || !in.valid()) {  // a jump table, a gap between sections, or not an instruction
                f.bad.push_back(pc);
                break;
            }
            kind = kCode;
            ++f.words;
            f.insns.push_back(pc);
            f.end = std::max(f.end, pc + 4);
            if (in.link_next(pc)) continue;
            const bool always = (in.rd() & 0x14) == 0x14;  // of a conditional branch's BO
            if (in.op == Op::b) {
                const uint32_t to = in.branch_target(pc);
                if (in.lk()) {
                    f.calls.insert(to);
                    if (!in_code(to)) f.bad.push_back(pc);
                    continue;
                }
                leave(to);
                break;
            }
            if (in.op == Op::bc) {
                const uint32_t to = in.branch_target(pc);
                if (in.lk()) {
                    f.calls.insert(to);
                    if (!in_code(to)) f.bad.push_back(pc);
                    continue;
                }
                leave(to);
                if (always) break;
                continue;
            }
            if (in.op == Op::bclr) {
                if (in.lk()) f.indirect_calls.push_back(pc);
                else if (always) break;
                continue;
            }
            if (in.op == Op::bcctr) {
                if (in.lk()) {
                    f.indirect_calls.push_back(pc);
                    continue;
                }
                JumpTable table;
                if (always && read_table(pc, start, f.bound, table)) {
                    for (uint32_t entry = table.table; entry < table.end(); entry += 4) {
                        uint8_t& k = kind_[word_index(entry)];
                        if (k == kCode) f.bad.push_back(entry);  // a table over instructions already reached
                        else k = kTable;
                    }
                    for (const uint32_t to : table.targets) work.push_back(to);
                    f.tables.push_back(std::move(table));
                } else {
                    f.indirect_tails.push_back(pc);
                }
                if (always) break;
                continue;
            }
            if (in.op == Op::sc) {
                f.system_calls.push_back({pc, std::nullopt});
                continue;
            }
            // A trap that always fires: nothing runs after it.
            if ((in.op == Op::tw || in.op == Op::td || in.op == Op::twi || in.op == Op::tdi) && in.rd() == 31) break;
        }
    }
    std::ranges::sort(f.insns);
    std::ranges::sort(f.tables, {}, &JumpTable::at);
    std::ranges::sort(f.system_calls, {}, &SystemCall::at);
    if (!f.system_calls.empty()) number_system_calls(f);
    std::ranges::sort(f.indirect_calls);
    std::ranges::sort(f.indirect_tails);
    std::ranges::sort(f.bad);
    return f;
}

// Might the instruction write GPR r? (Conservative: the string and multiple
// loads count as writing anything.)
static bool writes_gpr(const Insn& in, unsigned r) {
    const ppu::Spec& s = ppu::spec(in.op);
    if (in.op == Op::lmw) return r >= in.rd();
    if (in.op == Op::lswi || in.op == Op::lswx) return true;
    const bool update = s.flags & (ppu::kRaNonZero | ppu::kRaNotZeroOrRd);  // the forms that write their base back
    if (update && in.ra() == r) return true;
    if (s.flags & ppu::kStore) return false;  // a store's first operand is what it stores
    switch (s.operands[0]) {
    case ppu::Opnd::rD: return in.rd() == r;
    case ppu::Opnd::rA: return in.ra() == r;
    default: return false;
    }
}

// The system call's number is the value of r11 at the `sc`. The compiler
// sets it with `li r11, n`, usually just above but sometimes before a branch
// or a join, so: the constant in r11 along every path through the function.
// A call may change r11, and so may anything that writes it otherwise.
void Cfg::number_system_calls(Function& f) const {
    constexpr int64_t kVaries = -1;
    std::map<uint32_t, int64_t> at_entry;  // r11 on reaching each instruction
    std::vector<uint32_t> work;
    const auto reach = [&](uint32_t pc, int64_t value) {
        if (pc < f.start || pc >= f.bound) return;
        const auto [it, added] = at_entry.try_emplace(pc, value);
        if (added) work.push_back(pc);
        else if (it->second != value && it->second != kVaries) {
            it->second = kVaries;
            work.push_back(pc);
        }
    };
    reach(f.start, kVaries);
    for (const uint32_t pad : f.landing_pads) reach(pad, kVaries);
    while (!work.empty()) {
        const uint32_t pc = work.back();
        work.pop_back();
        const Insn in = insn(pc);
        if (!in.valid() || kind_[word_index(pc)] != kCode) continue;
        int64_t value = at_entry[pc];
        const bool always = (in.rd() & 0x14) == 0x14;
        const bool branch = in.op == Op::b || in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr;
        if (branch && in.lk() && !in.link_next(pc)) value = kVaries;  // a call
        else if (in.op == Op::addi && in.rd() == 11 && in.ra() == 0) value = static_cast<uint16_t>(in.simm());
        else if (!branch && writes_gpr(in, 11)) value = kVaries;
        if (in.op == Op::b) {
            if (in.lk()) reach(pc + 4, value);
            else reach(in.branch_target(pc), value);
        } else if (in.op == Op::bc) {
            if (!in.lk()) reach(in.branch_target(pc), value);
            if (in.lk() || !always) reach(pc + 4, value);
        } else if (in.op == Op::bclr) {
            if (in.lk() || !always) reach(pc + 4, value);
        } else if (in.op == Op::bcctr) {
            for (const JumpTable& table : f.tables)
                if (table.at == pc)
                    for (const uint32_t to : table.targets) reach(to, value);
            if (in.lk() || !always) reach(pc + 4, value);
        } else if ((in.op == Op::tw || in.op == Op::td || in.op == Op::twi || in.op == Op::tdi) && in.rd() == 31) {
        } else {
            reach(pc + 4, value);
        }
    }
    for (SystemCall& call : f.system_calls)
        if (const auto it = at_entry.find(call.at); it != at_entry.end() && it->second != kVaries) call.number = static_cast<uint32_t>(it->second);
}

void Cfg::run() {
    for (rounds_ = 1;; ++rounds_) {
        functions_.clear();
        std::ranges::fill(kind_, kNone);
        std::vector<uint32_t> found;
        for (const auto& [start, origin] : starts_) functions_.emplace(start, explore(start, origin, found));
        bool changed = false;
        for (const uint32_t to : found)
            if (!starts_.contains(to)) {
                add_start(to, Origin::TailCall);
                changed = true;
            }
        if (!changed) {
            // The functions found so far that never return: another round if that changed (a switch's bound may
            // now be proven, and a table's size with it).
            std::set<uint32_t> no_return = find_no_return();
            changed = no_return != no_return_;
            no_return_ = std::move(no_return);
        }
        if (!changed || rounds_ == 64) break;
    }
    for (const auto& [start, f] : functions_)
        for (const uint32_t a : f.insns)
            if (const Insn in = insn(a); in.op == Op::b && !in.link_next(a))
                if (const uint32_t to = in.branch_target(a); in.lk() || to < f.start || to >= f.bound) ++call_sites_[to];
}

// Can the function return to its caller, if the ones in `returning` are the functions that can? From its start and
// its landing pads (an exception caught there may end in a return), along everything but what follows a call of a
// function not in `returning`. What isn't known (a jump through a register, the end of the function, a tail call out
// of the code) counts as a way back.
bool Cfg::may_return(const Function& f, const std::set<uint32_t>& returning) const {
    if (f.stub) return !exit_stubs_.contains(f.start);
    if (!f.bad.empty()) return true;
    const auto returns = [&](uint32_t callee) { return !functions_.contains(callee) || returning.contains(callee); };
    std::set<uint32_t> seen;
    std::vector<uint32_t> work{f.start};
    work.insert(work.end(), f.landing_pads.begin(), f.landing_pads.end());
    while (!work.empty()) {
        const uint32_t pc = work.back();
        work.pop_back();
        if (pc < f.start || pc >= f.bound) {  // a branch out of the function: a tail call, or the next function run into
            if (returns(pc)) return true;
            continue;
        }
        if (!seen.insert(pc).second) continue;
        const Insn in = insn(pc);
        if (!in.valid() || kind_[word_index(pc)] != kCode) return true;
        const bool always = (in.rd() & 0x14) == 0x14;
        switch (in.op) {
        case Op::b:
            if (in.lk()) {
                if (in.link_next(pc) || returns(in.branch_target(pc))) work.push_back(pc + 4);
            } else {
                work.push_back(in.branch_target(pc));
            }
            break;
        case Op::bc:
            if (in.lk()) {  // a conditional call: the way past it when not taken, and when the callee returns
                work.push_back(pc + 4);
            } else {
                work.push_back(in.branch_target(pc));
                if (!always) work.push_back(pc + 4);
            }
            break;
        case Op::bclr:
            if (!in.lk()) return true;  // a return (conditional or not)
            work.push_back(pc + 4);     // a call through LR
            break;
        case Op::bcctr:
            if (in.lk()) {
                work.push_back(pc + 4);  // a call through CTR
                break;
            }
            if (const auto table = std::ranges::find(f.tables, pc, &JumpTable::at); table != f.tables.end()) {
                work.insert(work.end(), table->targets.begin(), table->targets.end());
            } else {
                return true;  // a jump through CTR to who knows where
            }
            if (!always) work.push_back(pc + 4);
            break;
        case Op::tw: case Op::td: case Op::twi: case Op::tdi:
            if (in.rd() != 31) work.push_back(pc + 4);
            break;
        default: work.push_back(pc + 4);
        }
    }
    return false;
}

// The least set of functions that can return, grown until nothing more joins it: what is never in it never returns
// (and a group of functions that return only through each other never does either: they recurse forever).
std::set<uint32_t> Cfg::find_no_return() const {
    std::set<uint32_t> returning;
    for (bool grew = true; grew;) {
        grew = false;
        for (const auto& [start, f] : functions_)
            if (!returning.contains(start) && may_return(f, returning)) {
                returning.insert(start);
                grew = true;
            }
    }
    std::set<uint32_t> never;
    for (const auto& [start, f] : functions_)
        if (!returning.contains(start)) never.insert(start);
    return never;
}

void Cfg::account() {
    coverage_ = {};
    uint32_t span = 0;
    bool open = false, dead_before = false;  // the word before was counted dead
    const auto always_traps = [](const Insn& in) {
        return (in.op == Op::tw || in.op == Op::td || in.op == Op::twi || in.op == Op::tdi) && in.rd() == 31;
    };
    const auto close = [&](uint32_t at) {
        if (open) coverage_.unknown_spans.emplace_back(span, at);
        open = false;
    };
    for (const auto& code : code_) {
        dead_before = false;
        for (uint32_t a = code.lo; a < code.hi; a += 4) {
            const size_t index = code.index + (a - code.lo) / 4;
            const uint8_t kind = kind_[index];
            ++coverage_.words;
            const Insn in = decoded_[index];
            if (kind == kCode) ++coverage_.code;
            else if (kind == kTable) ++coverage_.tables;
            else if (in.word == 0 || in.word == kNop) ++coverage_.padding;
            else if (in.valid() && !open && a > code.lo && !starts_.contains(a) &&
                     (kind_[index - 1] == kCode ? always_traps(decoded_[index - 1]) : dead_before)) {
                ++coverage_.dead;
                dead_before = true;
                continue;
            } else {
                ++coverage_.unknown;
                if (!open) span = a;
                open = true;
                continue;
            }
            dead_before = false;
            close(a);
        }
        close(code.hi);
    }
}

// ---------------------------------------------------------------- the report

std::string Cfg::summary() const {
    std::string out;
    const auto line = [&](std::string text) { out += text + "\n"; };
    size_t by_origin[6] = {}, pads = 0, unwind = 0, tables = 0, proven = 0, entries = 0, apart = 0, calls = 0, indirect_calls = 0, runs_off = 0,
           runs_off_unknown = 0, sites = 0, numbered = 0, pads_beyond = 0;
    std::vector<uint32_t> bad, tails, open_ended;
    std::vector<std::pair<uint32_t, uint32_t>> unproven;
    std::map<uint32_t, size_t> numbers;
    for (const auto& [start, f] : functions_) {
        ++by_origin[static_cast<size_t>(f.origin)];
        unwind += f.unwind;
        pads += f.landing_pads.size();
        pads_beyond += f.pads_beyond.size();
        calls += f.calls.size();
        indirect_calls += f.indirect_calls.size();
        if (f.runs_off) {
            ++runs_off;
            runs_off_unknown += !f.unwind;
            if (!f.unwind) open_ended.push_back(f.end - 4);
        }
        for (const JumpTable& t : f.tables) {
            ++tables;
            proven += t.proven;
            entries += t.targets.size();
            apart += t.table != t.at + 4;
            if (!t.proven) unproven.emplace_back(t.at, static_cast<uint32_t>(t.targets.size()));
        }
        for (const SystemCall& c : f.system_calls) {
            ++sites;
            if (c.number) {
                ++numbered;
                ++numbers[*c.number];
            }
        }
        bad.insert(bad.end(), f.bad.begin(), f.bad.end());
        if (!f.stub) tails.insert(tails.end(), f.indirect_tails.begin(), f.indirect_tails.end());
    }
    const auto some = [&](const std::vector<uint32_t>& list) {
        std::string text;
        for (size_t i = 0; i < list.size() && i < 24; ++i) text += std::format(" {:#x}", list[i]);
        if (list.size() > 24) text += " ...";
        return text;
    };
    line(std::format("{} functions, found in {} rounds; {} have an unwinding entry", functions_.size(), rounds_, unwind));
    for (size_t o = 0; o < 6; ++o)
        if (by_origin[o]) line(std::format("  {:6} from {}", by_origin[o], origin_name(static_cast<Origin>(o))));
    line(std::format("the program's tables: {} descriptors, {} unwinding entries, {} import stubs; TOC {:#x}", descriptors_, unwind_.size(),
                     stubs_.size(), toc_));
    line(std::format("{} functions have an exception table; {} landing pads, {} of them past their function's bound", pads_.size(), pads + pads_beyond, pads_beyond));
    line(std::format("{} direct call sites' targets, {} indirect calls", calls, indirect_calls));
    line(std::format("{} switches with {} entries; the size of {} is the bound the code checks; {} have their table elsewhere than straight after the bctr",
                     tables, entries, proven, apart));
    if (!unproven.empty()) {
        std::string text;
        for (size_t i = 0; i < unproven.size() && i < 24; ++i) text += std::format(" {:#x} ({})", unproven[i].first, unproven[i].second);
        line(std::format("  sized by where their targets begin ({}):{}{}", unproven.size(), text, unproven.size() > 24 ? " ..." : ""));
    }
    line(std::format("{} indirect jumps that are not switches, outside the import stubs:{}", tails.size(), some(tails)));
    line(std::format("{} functions never return (every way through ends in a call of one that doesn't, sys_process_exit or sys_ppu_thread_exit to begin with, a trap or a loop):{}",
                     no_return_.size(), some(std::vector<uint32_t>(no_return_.begin(), no_return_.end()))));
    line(std::format("{} functions reach their end without a return or jump (a call that doesn't return, or the next function); {} of them have no unwinding entry to say where they end; their last instructions:{}",
                     runs_off, runs_off_unknown, some(open_ended)));
    line(std::format("{} system call sites; the number is known at {}: {} different calls", sites, numbered, numbers.size()));
    for (const auto& [number, count] : numbers) {
        const SystemCallName* name = system_call_name(number);
        line(std::format("  {:4} {:3} sites  {}{}", number, count, name ? name->name : "(no name)", name && !name->confirmed ? " (name unconfirmed)" : ""));
    }
    line(std::format("{} places where a function reaches a word that isn't an instruction, or leaves the code:{}", bad.size(), some(bad)));
    const Coverage& c = coverage_;
    line(std::format("{} words: {} code, {} jump-table entries, {} padding, {} dead after a trap, {} unknown in {} spans", c.words, c.code,
                     c.tables, c.padding, c.dead, c.unknown, c.unknown_spans.size()));
    for (size_t i = 0; i < c.unknown_spans.size() && i < 40; ++i)
        line(std::format("  unknown {:#x}-{:#x} ({} words)", c.unknown_spans[i].first, c.unknown_spans[i].second,
                         (c.unknown_spans[i].second - c.unknown_spans[i].first) / 4));
    if (c.unknown_spans.size() > 40) line("  ...");
    return out;
}

}  // namespace qilin
