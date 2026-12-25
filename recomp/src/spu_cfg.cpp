#include "spu_cfg.hpp"

#include <algorithm>
#include <format>

#include "bytes.hpp"

namespace qilin {

using spu::Insn;
using spu::Op;

namespace {

enum : uint8_t { kNone, kCode, kTable };

// Alignment filler: nop (any register: the field is ignored), lnop, or zero.
bool padding(const Insn& in) { return in.word == 0 || in.op == Op::lnop || in.op == Op::nop; }

// Nothing runs on past it: a return, a jump, an interrupt return.
bool ends_flow(const Insn& in) { return in.op == Op::br || in.op == Op::bra || in.op == Op::bi || in.op == Op::iret; }

}  // namespace

const char* spu_origin_name(SpuOrigin o) {
    switch (o) {
    case SpuOrigin::Entry: return "the entry point";
    case SpuOrigin::Call: return "direct calls";
    case SpuOrigin::TailCall: return "tail calls";
    case SpuOrigin::Pointer: return "addresses loaded by ila";
    case SpuOrigin::DataPointer: return "addresses in data";
    case SpuOrigin::Gap: return "nothing: unreferenced code at a clean boundary";
    }
    return "";
}

void SpuCfg::add_start(uint32_t a, SpuOrigin o) {
    if (dropped_.contains(a)) return;
    const auto [it, added] = starts_.try_emplace(a, o);
    if (!added && o < it->second) it->second = o;
}

std::expected<SpuCfg, std::string> SpuCfg::build(const SpuImage& image, std::span<const uint8_t> file) {
    SpuCfg cfg;
    cfg.image_ = &image;
    const auto fail = [&](std::string_view what) { return std::unexpected(std::format("SPU program {}: {}", image.name, what)); };
    // The code: the executable section that isn't the 16-byte identifier before it.
    const SpuSection* text = nullptr;
    for (const SpuSection& s : image.sections) {
        if (s.type != kShtProgbits || !(s.flags & kShfExec) || s.name == ".SpuGUID" || s.size == 0) continue;
        if (text) return fail("more than one code section");
        text = &s;
    }
    if (!text) return fail("no code section");
    if (uint64_t{text->offset} + text->size > file.size()) return fail("its code isn't in the file");
    const auto bytes = file.subspan(text->offset, text->size);
    cfg.lo_ = text->address;
    cfg.hi_ = text->address + text->size;
    cfg.decoded_.resize(text->size / 4);
    for (size_t i = 0; i < cfg.decoded_.size(); ++i) cfg.decoded_[i] = spu::decode(read_be32(bytes.data() + 4 * i));
    cfg.kind_.assign(cfg.decoded_.size(), kNone);
    if (!cfg.in_code(image.entry)) return fail("its entry point isn't in its code");

    cfg.add_start(image.entry, SpuOrigin::Entry);
    for (uint32_t a = cfg.lo_; a < cfg.hi_; a += 4) {
        const Insn in = cfg.insn(a);
        if (in.op == Op::brsl && cfg.in_code(in.relative(a))) cfg.add_start(in.relative(a), SpuOrigin::Call);
        if (in.op == Op::brasl && cfg.in_code(in.absolute())) cfg.add_start(in.absolute(), SpuOrigin::Call);
        if (in.op == Op::ila && cfg.in_code(in.u18())) cfg.add_start(in.u18(), SpuOrigin::Pointer);
        if (in.op == Op::rdch || in.op == Op::rchcnt) ++cfg.read_[in.ra()];
        if (in.op == Op::wrch) ++cfg.written_[in.ra()];
    }
    for (const SpuSection& s : image.sections) {
        if (s.type != kShtProgbits || !(s.flags & kShfAlloc) || (s.flags & kShfExec)) continue;
        if (uint64_t{s.offset} + s.size > file.size()) return fail("its data isn't in the file");
        const auto data = file.subspan(s.offset, s.size);
        for (size_t i = 0; i + 4 <= data.size(); i += 4)
            if (const uint32_t word = read_be32(data.data() + i); cfg.in_code(word)) cfg.add_start(word, SpuOrigin::DataPointer);
        if (!spu_constant_section(image, s)) continue;
        Constants& constants = cfg.constants_.emplace_back();
        constants.address = s.address;
        for (size_t i = 0; i + 4 <= data.size(); i += 4) constants.words.push_back(read_be32(data.data() + i));
    }
    cfg.run();
    cfg.account();
    cfg.flow_registers();
    return cfg;
}

const SpuSync& SpuCfg::sync(uint32_t at, bool past) const {
    static const SpuSync every{SpuRegisters{}.set(), SpuRegisters{}.set(), SpuRegisters{}.set()};
    const auto it = syncs_.find({at, past});
    return it == syncs_.end() ? every : it->second;
}

std::optional<std::array<uint32_t, 4>> SpuCfg::constant(uint32_t address) const {
    address &= 0x3fff0u;
    for (const Constants& c : constants_)
        if (address >= c.address && uint64_t{address} + 16 <= uint64_t{c.address} + 4 * c.words.size()) {
            const size_t i = (address - c.address) / 4;
            return std::array<uint32_t, 4>{c.words[i], c.words[i + 1], c.words[i + 2], c.words[i + 3]};
        }
    return std::nullopt;
}

SpuUses spu_uses(const Insn& in) {
    using spu::Form;
    SpuUses u;
    const spu::Spec& s = spu::spec(in.op);
    const auto read = [&](unsigned r) { u.read.set(r); };
    const auto write = [&](unsigned r) { u.written.set(r); };
    const bool halts = (s.flags & spu::kStop) != 0, stores = (s.flags & spu::kStore) != 0;
    switch (s.form) {
    case Form::none: case Form::sync: case Form::nop: case Form::stop: case Form::hint_ra: case Form::hint_abs: case Form::hint_rel: case Form::rel: case Form::abs: break;
    case Form::rr:
        read(in.ra()), read(in.rb());
        switch (in.op) {
        case Op::addx: case Op::sfx: case Op::cgx: case Op::bgx: case Op::mpyhha: case Op::mpyhhau: case Op::dfma: case Op::dfms: case Op::dfnms: case Op::dfnma: read(in.rt()); break;
        default: break;
        }
        if (stores) read(in.rt());
        else if (!halts) write(in.rt());
        break;
    case Form::rr2:
        read(in.ra());
        if (in.op != Op::fscrwr) write(in.rt());  // (its rt is no target)
        break;
    case Form::rt1: write(in.rt()); break;
    case Form::ra1: read(in.ra()); break;
    case Form::rrr: read(in.ra()), read(in.rb()), read(in.rt()), write(in.rt4()); break;
    case Form::ri7: case Form::ri7_index: case Form::scale173: case Form::scale155: case Form::ri10: case Form::ri10_index:
        read(in.ra());
        if (stores) read(in.rt());
        else if (!halts) write(in.rt());
        break;
    case Form::ri16: case Form::rx16: case Form::ri18:
        if (in.op == Op::iohl) read(in.rt());
        write(in.rt());
        break;
    case Form::rt_rel: case Form::rt_abs:
        if (stores || ((s.flags & spu::kBranch) && !(s.flags & spu::kCall))) read(in.rt());
        else write(in.rt());
        break;
    case Form::spr_read: case Form::ch_read: write(in.rt()); break;
    case Form::spr_write: case Form::ch_write: read(in.rt()); break;
    case Form::branch_ra:
        if (in.op != Op::bi || in.ra() != 0) read(in.ra());
        break;
    case Form::branch_rt_ra:
        if (s.flags & spu::kCall) {
            read(in.ra()), write(in.rt());
        } else {
            read(in.rt());
            if (in.ra() != 0) read(in.ra());
        }
        break;
    }
    return u;
}

// Which registers go with every call and return (sync, above), so that a lifted function writes back and reads again only
// those. By two fixed points over the whole program: the registers each function may change (its own writes, its callees'),
// then, backwards along every path, those each needs from its caller and those its callers may read after it, which only
// grow. A register some path through a function changes and another doesn't is needed by it if it is read after it, so that
// the unchanged value is there too. A branch through a register may go to any function of the program (or to the SPURS
// kernel, which has its arguments and its answer in $3). The entry point, and a function nothing is known to call, are
// taken to be read whole.
void SpuCfg::flow_registers() {
    struct Node {
        uint32_t at = 0;
        SpuUses uses;
        enum class Way : uint8_t { none, call, indirect_call, leave, tail, indirect_tail } way = Way::none;  // (leave: a return)
        uint32_t target = 0;            // of a call or tail call
        std::vector<uint32_t> next;     // the nodes execution goes on to
        uint32_t past = 0;              // the function it runs on into past its end, if it does
        SpuRegisters live;              // before it
    };
    struct Flow {
        std::vector<Node> nodes;
        SpuRegisters changed, after;  // the registers it may change; those that may be read after it returns
        std::set<uint32_t> goes;      // the functions it calls or leaves to
        bool indirect = false;
    };
    using Way = Node::Way;
    SpuRegisters kernel;
    kernel.set(3);
    std::map<uint32_t, Flow> flows;
    std::set<uint32_t> called;
    bool any_indirect = false;
    for (const auto& [start, f] : functions_) {
        Flow& flow = flows[start];
        std::map<uint32_t, uint32_t> index;
        for (uint32_t a = f.start; a < f.end; a += 4)
            if (is_code(a)) index.emplace(a, static_cast<uint32_t>(flow.nodes.size())), flow.nodes.emplace_back().at = a;
        for (Node& n : flow.nodes) {
            const Insn in = at(n.at);
            n.uses = spu_uses(in);
            flow.changed |= n.uses.written;
            const uint32_t flags = spu::spec(in.op).flags;
            bool goes_on = in.word != 0;
            const auto to = [&](uint32_t target) {
                if (const auto it = index.find(target); it != index.end()) n.next.push_back(it->second);
                else if (functions_.contains(target)) n.way = Way::tail, n.target = target;
            };
            if (flags & spu::kCall) {
                if (flags & spu::kIndirect) n.way = Way::indirect_call;
                else if (const uint32_t target = in.op == Op::brsl ? in.relative(n.at) : in.absolute(); target != n.at + 4 && functions_.contains(target))
                    n.way = Way::call, n.target = target;
            } else if (flags & spu::kBranch) {
                goes_on = (flags & spu::kConditional) != 0;
                if (!(flags & spu::kIndirect)) {
                    to(in.op == Op::bra ? in.absolute() : in.relative(n.at));
                } else if (const auto table = std::ranges::find(f.tables, n.at, &SpuJumpTable::at); table != f.tables.end()) {
                    for (const uint32_t target : std::set<uint32_t>(table->targets.begin(), table->targets.end())) to(target);
                } else {
                    n.way = in.ra() == 0 ? Way::leave : Way::indirect_tail;
                }
            }
            if (goes_on) {
                if (const auto it = index.find(n.at + 4); it != index.end()) n.next.push_back(it->second);
                else if (functions_.contains(n.at + 4)) n.past = n.at + 4;
            }
            if (n.way == Way::call || n.way == Way::tail) flow.goes.insert(n.target), called.insert(n.target);
            if (n.past) flow.goes.insert(n.past), called.insert(n.past);
            if (n.way == Way::indirect_call || n.way == Way::indirect_tail) flow.indirect = any_indirect = true;
        }
    }
    SpuRegisters any_changed = kernel, any_needed = kernel, any_after;
    for (bool again = true; again;) {
        again = false;
        for (auto& [start, flow] : flows) {
            SpuRegisters changed = flow.changed;
            for (const uint32_t to : flow.goes) changed |= flows.at(to).changed;
            if (flow.indirect) changed |= any_changed;
            again |= changed != flow.changed;
            flow.changed = changed;
            any_changed |= changed;
        }
    }
    for (auto& [start, flow] : flows) {
        needed_[start];
        if (start == image_->entry || (!called.contains(start) && !any_indirect)) flow.after.set();
    }
    for (bool again = true; again;) {
        again = false;
        for (auto& [start, flow] : flows) {
            if (any_indirect) flow.after |= any_after;
            const SpuRegisters leaving = flow.after & flow.changed;
            for (bool changed = true; changed;) {
                changed = false;
                for (size_t k = flow.nodes.size(); k-- > 0;) {
                    Node& n = flow.nodes[k];
                    SpuRegisters out;
                    for (const uint32_t next : n.next) out |= flow.nodes[next].live;
                    const auto leave_to = [&](uint32_t to, bool past) {
                        Flow& g = flows.at(to);
                        SpuSync& sync = syncs_[{n.at, past}];
                        sync.needed = needed_[to] | (leaving & ~g.changed);
                        if ((flow.after & ~g.after).any()) g.after |= flow.after, again = true;
                        return sync.needed;
                    };
                    if (n.past) out |= leave_to(n.past, true);
                    SpuRegisters live;
                    switch (n.way) {
                    case Way::none: live = (out & ~n.uses.written) | n.uses.read; break;
                    case Way::call: {
                        Flow& g = flows.at(n.target);
                        syncs_[{n.at, false}] = {needed_[n.target], out, g.changed};
                        if ((out & ~g.after).any()) g.after |= out, again = true;
                        live = ((out & ~g.changed) | needed_[n.target]) & ~n.uses.written;
                        break;
                    }
                    case Way::indirect_call:
                        syncs_[{n.at, false}] = {any_needed | (out & any_changed), out, any_changed};
                        if ((out & ~any_after).any()) any_after |= out, again = true;
                        live = ((out | any_needed) & ~n.uses.written) | n.uses.read;
                        break;
                    case Way::leave: syncs_[{n.at, false}].needed = leaving, live = out | leaving | n.uses.read; break;
                    case Way::tail: live = out | leave_to(n.target, false) | n.uses.read; break;
                    case Way::indirect_tail:
                        syncs_[{n.at, false}].needed = any_needed | leaving;
                        if ((flow.after & ~any_after).any()) any_after |= flow.after, again = true;
                        live = out | any_needed | leaving | n.uses.read;
                        break;
                    }
                    if (live != n.live) n.live = live, changed = true;
                }
            }
            if (!flow.nodes.empty() && flow.nodes.front().live != needed_[start]) needed_[start] = flow.nodes.front().live, again = true;
            if (any_indirect && (needed_[start] & ~any_needed).any()) any_needed |= needed_[start], again = true;
        }
    }
}

// The switch whose `bi` is at `at`: after the bi and its padding, at the
// next 16-byte boundary, a run of addresses inside the function.
bool SpuCfg::read_table(uint32_t at, uint32_t start, uint32_t bound, SpuJumpTable& out) const {
    uint32_t table = at + 4;
    while (table < bound && table % 16 && padding(insn(table))) table += 4;
    if (table % 16) return false;
    out = SpuJumpTable{at, table, {}};
    for (uint32_t entry = table; entry < bound; entry += 4) {
        if (entry != table && starts_.contains(entry)) break;
        const uint32_t to = insn(entry).word;
        if (to % 4 || to < start || to >= bound || (to >= table && to <= entry)) break;
        out.targets.push_back(to);
    }
    return out.targets.size() >= 2;
}

SpuFunction SpuCfg::explore(uint32_t start, SpuOrigin origin, std::vector<uint32_t>& found) {
    SpuFunction f;
    f.start = f.end = start;
    f.origin = origin;
    f.bound = hi_;
    if (const auto next = starts_.upper_bound(start); next != starts_.end()) f.bound = next->first;
    std::vector<uint32_t> work{start};
    const auto leave = [&](uint32_t to) {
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
            uint8_t& kind = kind_[(pc - lo_) / 4];
            if (kind == kCode) break;
            const Insn in = decoded_[(pc - lo_) / 4];
            if (kind != kNone || !in.valid()) {  // a table's entry, or not an instruction
                f.bad.push_back(pc);
                break;
            }
            kind = kCode;
            ++f.words;
            f.end = std::max(f.end, pc + 4);
            const uint32_t flags = spu::spec(in.op).flags;
            if (in.op == Op::stop || in.op == Op::stopd) f.stops.push_back(pc);
            // `stop` with signal type 0 is where the start-up code ends, after `exit` (which doesn't
            // return): nothing runs on. Any other stop is a service the program resumes after.
            if (in.word == 0) break;
            if (!(flags & spu::kBranch)) continue;
            if (flags & spu::kCall) {
                if (flags & spu::kIndirect) f.indirect_calls.push_back(pc);
                else {
                    const uint32_t to = in.op == Op::brsl ? in.relative(pc) : in.absolute();
                    f.calls.insert(to);
                    if (!in_code(to)) f.bad.push_back(pc);
                }
                continue;
            }
            if (!(flags & spu::kIndirect)) {  // br, bra, and the conditional four
                leave(in.op == Op::bra ? in.absolute() : in.relative(pc));
                if (flags & spu::kConditional) continue;
                break;
            }
            if (flags & spu::kConditional) continue;  // biz and its kin: a conditional return, or a jump through a register
            if (in.op == Op::bi && in.ra() != 0) {
                SpuJumpTable table;
                if (read_table(pc, start, f.bound, table)) {
                    for (uint32_t entry = table.table; entry < table.table + 4 * table.targets.size(); entry += 4) {
                        uint8_t& k = kind_[(entry - lo_) / 4];
                        if (k == kCode) f.bad.push_back(entry);
                        else k = kTable;
                    }
                    for (const uint32_t to : table.targets) work.push_back(to);
                    f.tables.push_back(std::move(table));
                } else {
                    f.indirect_tails.push_back(pc);
                }
            }
            break;  // bi, iret
        }
    }
    std::ranges::sort(f.indirect_calls);
    std::ranges::sort(f.indirect_tails);
    std::ranges::sort(f.stops);
    std::ranges::sort(f.bad);
    return f;
}

// Explores every start until no branch out of a function finds a new one.
bool SpuCfg::explore_all() {
    bool any = false;
    for (;;) {
        functions_.clear();
        std::ranges::fill(kind_, uint8_t{kNone});
        std::vector<uint32_t> found;
        for (const auto& [start, origin] : starts_) functions_.emplace(start, explore(start, origin, found));
        bool changed = false;
        for (const uint32_t to : found)
            if (!starts_.contains(to) && !dropped_.contains(to)) {
                add_start(to, SpuOrigin::TailCall);
                changed = true;
            }
        if (!changed) return any;
        any = true;
    }
}

// Unreached code at a clean boundary: after an instruction nothing runs on past, and any padding.
bool SpuCfg::seed_gaps() {
    for (uint32_t a = lo_; a < hi_; a += 4) {
        const size_t i = (a - lo_) / 4;
        if (kind_[i] != kNone || padding(decoded_[i]) || !decoded_[i].valid() || starts_.contains(a) || dropped_.contains(a)) continue;
        if (a == lo_) continue;
        // The instruction before it, past any padding (the compiler pads inside functions too,
        // so padding alone proves nothing): it must be one nothing runs on past.
        size_t before = i - 1;
        while (before > 0 && padding(decoded_[before])) --before;
        if (kind_[before] == kTable || !ends_flow(decoded_[before])) continue;
        // One at a time, the lowest first: the code after it is most likely its own, and exploring
        // it says how far it goes.
        add_start(a, SpuOrigin::Gap);
        return true;
    }
    return false;
}

// A start on weak evidence whose function reaches a word that isn't an instruction was not a function.
bool SpuCfg::validate() {
    bool any = false;
    for (const auto& [start, f] : functions_)
        if (!f.bad.empty() && !spu_strong(f.origin)) {
            starts_.erase(start);
            dropped_.insert(start);
            rejected_.push_back(start);
            any = true;
        }
    return any;
}

void SpuCfg::run() {
    for (;;) {
        explore_all();
        if (validate()) {
            // What was found from the functions as they then stood is found again.
            std::erase_if(starts_, [](const auto& s) { return s.second == SpuOrigin::TailCall || s.second == SpuOrigin::Gap; });
            continue;
        }
        if (!seed_gaps()) break;
    }
    std::ranges::sort(rejected_);
}

void SpuCfg::account() {
    coverage_ = {};
    bool open = false;
    uint32_t span = 0;
    for (uint32_t a = lo_; a < hi_; a += 4) {
        const size_t i = (a - lo_) / 4;
        ++coverage_.words;
        bool unknown = false;
        if (kind_[i] == kCode) ++coverage_.code;
        else if (kind_[i] == kTable) ++coverage_.tables;
        else if (padding(decoded_[i])) ++coverage_.padding;
        else unknown = true;
        if (unknown) {
            ++coverage_.unknown;
            if (!open) span = a;
            open = true;
        } else if (open) {
            coverage_.unknown_spans.emplace_back(span, a);
            open = false;
        }
    }
    if (open) coverage_.unknown_spans.emplace_back(span, hi_);
}

std::string spu_cfg_summary(const std::vector<SpuCfg>& programs) {
    std::string out;
    const auto line = [&](std::string text) { out += text + "\n"; };
    std::string first_bad;
    size_t by_origin[6] = {}, functions = 0, calls = 0, indirect_calls = 0, indirect_tails = 0, tables = 0, entries = 0, stops = 0, bad = 0,
           runs_off = 0, rejected = 0;
    SpuCoverage all;
    std::map<unsigned, unsigned> read, written;
    for (const SpuCfg& p : programs) {
        size_t own[6] = {}, own_bad = 0, own_tails = 0;
        for (const auto& [start, f] : p.functions()) {
            ++own[static_cast<size_t>(f.origin)];
            calls += f.calls.size();
            indirect_calls += f.indirect_calls.size();
            own_tails += f.indirect_tails.size();
            tables += f.tables.size();
            for (const SpuJumpTable& t : f.tables) entries += t.targets.size();
            stops += f.stops.size();
            own_bad += f.bad.size();
            if (!f.bad.empty() && first_bad.size() < 400) first_bad += std::format(" {}:{:#x} (function {:#x}, found by {})", p.image().name, f.bad[0], start, spu_origin_name(f.origin));
            runs_off += f.runs_off;
        }
        for (size_t o = 0; o < 6; ++o) by_origin[o] += own[o];
        functions += p.functions().size();
        indirect_tails += own_tails;
        bad += own_bad;
        rejected += p.rejected().size();
        const SpuCoverage& c = p.coverage();
        all.words += c.words;
        all.code += c.code;
        all.tables += c.tables;
        all.padding += c.padding;
        all.unknown += c.unknown;
        for (const auto& [channel, n] : p.channels_read()) read[channel] += n;
        for (const auto& [channel, n] : p.channels_written()) written[channel] += n;
        std::string notes;
        if (c.unknown) {
            notes += std::format("  {} unknown:", c.unknown);
            for (size_t i = 0; i < c.unknown_spans.size() && i < 6; ++i) notes += std::format(" {:#x}-{:#x}", c.unknown_spans[i].first, c.unknown_spans[i].second);
        }
        if (own_bad) notes += std::format("  {} bad", own_bad);
        if (own_tails) notes += std::format("  {} indirect jumps", own_tails);
        line(std::format("{:32} {:4} functions ({:3} called, {:3} unreferenced)  {:6} code {:5} padding{}", p.image().name, p.functions().size(),
                         own[0] + own[1] + own[2], own[5], c.code, c.padding, notes));
    }
    line(std::format("{} SPU programs, {} functions", programs.size(), functions));
    for (size_t o = 0; o < 6; ++o)
        if (by_origin[o]) line(std::format("  {:6} from {}", by_origin[o], spu_origin_name(static_cast<SpuOrigin>(o))));
    line(std::format("{} starts on weak evidence were not functions and were dropped", rejected));
    line(std::format("{} direct call sites' targets, {} indirect calls, {} switches with {} entries, {} indirect jumps that are neither a return nor a switch",
                     calls, indirect_calls, tables, entries, indirect_tails));
    line(std::format("{} stop instructions reached; {} functions reach their end without a return or jump", stops, runs_off));
    std::string channels = "channels read:";
    for (const auto& [channel, n] : read) channels += std::format(" {}x{}", channel, n);
    line(channels);
    channels = "channels written:";
    for (const auto& [channel, n] : written) channels += std::format(" {}x{}", channel, n);
    line(channels);
    line(std::format("{} places where a function reaches a word that isn't an instruction, or leaves the code:{}", bad, first_bad));
    line(std::format("{} words: {} code, {} jump-table entries, {} padding, {} unknown", all.words, all.code, all.tables, all.padding, all.unknown));
    return out;
}

}  // namespace qilin
