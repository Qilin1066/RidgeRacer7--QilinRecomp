// How lifted code is laid out in files (recomp/src/lift_files.hpp), and the work spread over threads
// (recomp/src/parallel.hpp).
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "lift_files.hpp"
#include "parallel.hpp"

namespace fs = std::filesystem;
using namespace qilin;

namespace {

int failures = 0;
#define CHECK(what) \
    do { \
        if (!(what)) { \
            std::println(stderr, "{}:{}: {}", __FILE__, __LINE__, #what); \
            ++failures; \
        } \
    } while (false)

// A made-up program: functions of many sizes, the same every run.
std::vector<LiftedSize> program(size_t count) {
    std::vector<LiftedSize> functions;
    uint32_t at = 0x10200, seed = 1;
    for (size_t i = 0; i < count; ++i) {
        seed = seed * 1664525u + 1013904223u;
        const uint32_t words = 4 + (seed >> 20) % 300;
        functions.push_back({at, size_t{words} * 90});
        at += words * 4;
    }
    return functions;
}

// Each file's name and the functions in it, which is all that decides its text here.
std::map<std::string, std::string> layout(const std::vector<LiftedSize>& functions, size_t most_functions, size_t most_bytes) {
    std::map<std::string, std::string> files;
    size_t next = 0;
    for (const LiftedFile& f : split_lifted(functions, most_functions, most_bytes)) {
        CHECK(f.first == next && f.last > f.first);  // in order, every function once
        next = f.last;
        size_t bytes = 0;
        std::string& text = files[lifted_file_name(f.range)];
        CHECK(text.empty());
        for (size_t i = f.first; i < f.last; ++i) {
            CHECK(functions[i].start >= f.range);
            bytes += functions[i].bytes + 1;
            text += std::to_string(functions[i].start) + ":" + std::to_string(functions[i].bytes) + "\n";
        }
        CHECK(f.last - f.first == 1 || (f.last - f.first <= most_functions && (!most_bytes || bytes <= most_bytes)));
    }
    CHECK(next == functions.size());
    return files;
}

size_t changed(const std::map<std::string, std::string>& before, const std::map<std::string, std::string>& after) {
    size_t n = 0;
    for (const auto& [name, text] : after) {
        const auto old = before.find(name);
        n += old == before.end() || old->second != text;
    }
    return n;
}

void test_split() {
    CHECK(split_lifted({}, 256, 1000).empty());
    const auto functions = program(4000);
    const auto before = layout(functions, 4096, 1 << 20);
    CHECK(before.size() > 20);
    CHECK(layout(functions, 4096, 0).size() == 1);
    layout(functions, 100, 0);
    layout(functions, 1, 0);

    // One function longer, one gone, one cut in two: only the files they are in change (or split), wherever they lie.
    for (const size_t at : {size_t{0}, size_t{1234}, size_t{3999}}) {
        auto longer = functions;
        longer[at].bytes += 500;
        CHECK(changed(before, layout(longer, 4096, 1 << 20)) <= 2);
        auto fewer = functions;
        fewer.erase(fewer.begin() + static_cast<std::ptrdiff_t>(at));
        CHECK(changed(before, layout(fewer, 4096, 1 << 20)) <= 2);
        auto more = functions;
        more[at].bytes /= 2;
        more.insert(more.begin() + static_cast<std::ptrdiff_t>(at) + 1, {more[at].start + 4, more[at].bytes});
        CHECK(changed(before, layout(more, 4096, 1 << 20)) <= 2);
    }
    // A function larger than a file has one to itself.
    auto large = functions;
    large[2000].bytes = 5 << 20;
    layout(large, 4096, 1 << 20);
    // The last addresses there are.
    CHECK(split_lifted(std::vector<LiftedSize>{{0xFFFFFFF8u, 9}, {0xFFFFFFFCu, 9}}, 1, 0).size() == 2);
}

// The SPU programs' files: every program in one, in order, and no other file changed by a program that grew.
void test_programs() {
    CHECK(split_programs({}).empty());
    const auto names = [](const std::vector<size_t>& bytes) {
        std::map<std::string, std::string> files;
        size_t next = 0;
        for (const LiftedFile& f : split_programs(bytes)) {
            CHECK(f.first == next && f.last > f.first);
            size_t together = 0;
            std::string text;
            for (size_t i = f.first; i < f.last; ++i) together += bytes[i], text += std::to_string(bytes[i]) + " ";
            CHECK(f.last - f.first == 1 || together <= (size_t{3} << 19));
            files[std::to_string(f.first)] = text;
            next = f.last;
        }
        CHECK(next == bytes.size());
        return files;
    };
    std::vector<size_t> bytes(35, 180000);
    bytes.insert(bytes.end(), 7, 1100000);
    const auto before = names(bytes);
    CHECK(before.size() == 12);
    bytes[9] += 5000;
    CHECK(changed(before, names(bytes)) == 1);
    bytes[20] = 2000000;  // (larger than a file: its neighbours are split from it)
    CHECK(names(bytes).at("20") == "2000000 ");
}

void test_declarations() {
    const std::string kGuestFn = "#ifndef QILIN_GUEST_FN\n#define QILIN_GUEST_FN\n#endif\n";
    CHECK(declarations_for("") == "");
    CHECK(declarations_for("void fn_00010200(Cpu& c) { fn_000BFAF0(c); fn_00010200(c); call(&fn_0001022C); }") ==
          kGuestFn + "QILIN_GUEST_FN void fn_00010200(Cpu& c);\nQILIN_GUEST_FN void fn_0001022C(Cpu& c);\nQILIN_GUEST_FN void fn_000BFAF0(Cpu& c);\n");
    // The parts a function is lifted in, other names, and what is cut off at the end.
    CHECK(declarations_for("fn_00010200_start(c); my_fn_00010200(c); fn_0001020(c); fn_0001020g(c); fn_000102") == "");
    CHECK(declarations_for("fn_00010200") == kGuestFn + "QILIN_GUEST_FN void fn_00010200(Cpu& c);\n");
}

// What a compiler makes of the literals spirv_definition writes: octal escapes, the closing zero of each array.
std::string bytes_of(const std::string& definition) {
    std::string bytes;
    size_t i = definition.find("= {");
    CHECK(i != std::string::npos);
    bool in = false;
    for (; i < definition.size(); ++i) {
        const char c = definition[i];
        if (!in) {
            if (c == '"') in = true;
            else if (c == ',' || c == '}') bytes += '\0';  // (the end of an array)
            if (c == '}') break;
            continue;
        }
        if (c == '"') {
            in = false;
        } else if (c == '\\') {
            unsigned value = 0, digits = 0;
            while (digits < 3 && definition[i + 1] >= '0' && definition[i + 1] <= '7') value = value * 8 + static_cast<unsigned>(definition[++i] - '0'), ++digits;
            CHECK(digits > 0 && value < 256);
            bytes += static_cast<char>(value);
        } else {
            bytes += c;
        }
    }
    return bytes;
}

void test_spirv() {
    std::vector<uint32_t> words = {0x07230203u, 0x00010300u};
    uint32_t seed = 7;
    for (int i = 0; i < 40000; ++i) {
        seed = seed * 1664525u + 1013904223u;
        words.push_back(i % 5 ? seed >> 8 : seed);  // (digits, quotes, backslashes and question marks among them)
    }
    words.push_back(0x00010038u);
    const std::string text = spirv_definition("kSpirv0", words);
    CHECK(text.starts_with("const union { struct { char p0["));
    CHECK(text.contains(" char p2["));
    CHECK(text.contains(" bytes; uint32_t words[40003]; } kSpirv0 = {{\n"));
    const std::string bytes = bytes_of(text);
    CHECK(bytes.size() == words.size() * 4);
    bool same = bytes.size() == words.size() * 4;
    for (size_t i = 0; same && i < words.size(); ++i) {
        const auto b = [&](size_t k) { return uint32_t{static_cast<unsigned char>(bytes[4 * i + k])} << (8 * k); };
        same = (b(0) | b(1) | b(2) | b(3)) == words[i];
    }
    CHECK(same);
    // No module: its last byte is no zero, or there is none to end an array at.
    CHECK(spirv_definition("x", std::vector<uint32_t>{0x07230203u, 0x01010101u}).empty());
    CHECK(spirv_definition("x", std::vector<uint32_t>(20000, 0x01010101u)).empty());
}

void test_files() {
    const fs::path folder = fs::temp_directory_path() / ("qilin-lift-files-" + std::to_string(std::hash<std::string>{}(fs::current_path().string())));
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder);
    const auto put = [&](const char* name) { std::ofstream(folder / name) << "x"; };
    CHECK(write_if_changed(folder / "lifted_00010000.cpp", "one") == true);
    CHECK(write_if_changed(folder / "lifted_00010000.cpp", "one") == false);
    CHECK(write_if_changed(folder / "lifted_00010000.cpp", "two") == true);
    CHECK(write_if_changed(folder / "lifted_00010000.cpp", "twenty") == true);
    CHECK(!write_if_changed(folder / "none" / "x.cpp", "one"));
    for (const char* name : {"lifted_000.cpp", "lifted_00020000.cpp", "spu_p07.cpp", "functions.hpp", "shaders.cpp", "table.cpp", "lifted_old.cpp",
                             "spu_table.cpp", "spu_pA.cpp", "lifted_.cpp", "lifted_00020000.cpp.txt"})
        put(name);
    CHECK(remove_stale_lift(folder, {"lifted_00010000.cpp"}) == size_t{4});
    std::set<std::string> left;
    for (const auto& entry : fs::directory_iterator(folder)) left.insert(entry.path().filename().string());
    CHECK((left == std::set<std::string>{"lifted_.cpp", "lifted_00010000.cpp", "lifted_00020000.cpp.txt", "lifted_old.cpp", "shaders.cpp", "spu_pA.cpp",
                                         "spu_table.cpp", "table.cpp"}));
    fs::remove_all(folder, ec);
}

void test_parallel() {
    for (const size_t threads : {size_t{0}, size_t{1}, size_t{8}}) {
        std::vector<std::atomic<int>> calls(1000);
        for_each_index(calls.size(), [&](size_t i) { ++calls[i]; }, threads);
        bool once = true;
        for (const auto& c : calls) once = once && c == 1;
        CHECK(once);
        // The failure of the lowest index, whichever came first.
        size_t said = 0;
        try {
            for_each_index(1000, [](size_t i) { if (i == 321 || i >= 700) throw i; }, threads);
        } catch (const size_t i) {
            said = i;
        }
        CHECK(said == 321);
    }
    for_each_index(0, [](size_t) { throw std::runtime_error("called for nothing"); });
}

}  // namespace

int main() {
    test_split();
    test_programs();
    test_declarations();
    test_spirv();
    test_files();
    test_parallel();
    if (failures) {
        std::println(stderr, "{} checks failed", failures);
        return 1;
    }
    std::println("lift_files: all checks passed");
    return 0;
}
