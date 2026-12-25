// The loops of the game's SPU programs that have a host version (runtime/include/qilin/rt/spu_loops.hpp, which says
// what one may do and why its results are the lifted code's bit for bit).
//
// A function is known by a hash of its code, a loop by where its head is in it. The lifter puts a call at the head, with
// the registers the loop goes round with (the kernel moves them on by as many iterations as it did) and those it reads.
// All were the time of the sound core's effects (bnusCoreSpu: its reverb's transform and spectra, resampler, volume
// ramps and mixer), 70% of what that program ran.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace qilin {

struct SpuLoop {
    uint64_t function;              // FNV-1a over the function's code words, a word at a time (spu_code_hash)
    uint32_t words;                 // how many
    uint32_t head;                  // the loop's first instruction, in bytes from the function's start
    const char* kernel;             // in qilin::rt::spu::loops
    std::vector<unsigned> carried;  // given by reference, and
    std::vector<unsigned> read;     // by value, after them
};

inline uint64_t spu_code_hash(std::span<const uint32_t> words) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (const uint32_t w : words) h = (h ^ w) * 0x100000001B3ull;
    return h;
}

inline const std::vector<SpuLoop>& spu_loops() {
    constexpr uint64_t kMix = 0xDE700F5909924824ull, kResample = 0x6F1F1D4329D457BFull, kReverb = 0x1D91D178C4D717AAull, kRamp = 0xFD50C0901BD0A551ull, kTransform = 0x3DF07EAFB4BFBA58ull;
    constexpr uint32_t kMixWords = 27, kResampleWords = 139, kReverbWords = 906, kRampWords = 137, kTransformWords = 1704;
    static const std::vector<SpuLoop> loops = {
        {kMix, kMixWords, 0x28, "mix", {6, 7, 8}, {10}},
        {kResample, kResampleWords, 0x68, "resample", {12, 9, 10}, {13, 15, 14}},
        {kReverb, kReverbWords, 0x560, "accumulate_parts", {8, 9, 7, 10}, {82, 12, 11}},
        {kReverb, kReverbWords, 0x838, "accumulate", {8, 5, 9}, {82, 6}},
        {kReverb, kReverbWords, 0x890, "multiply_spectra", {10, 11, 12, 13}, {15, 14, 19, 18}},
        {kRamp, kRampWords, 0xD8, "ramp", {5, 6, 9, 8, 7}, {12, 11, 14}},
        // The transform: its first pass; a pass's first group, those between and the last; the last pass, for one direction
        // scaled; and the pass of two an odd power of two needs, likewise.
        {kTransform, kTransformWords, 0xEA0, "fft_first", {20, 21, 23, 24}, {88, 39, 30, 31, 29, 32, 27, 38}},
        {kTransform, kTransformWords, 0x1078, "fft_group", {25, 93, 90, 91, 89, 23, 18, 19, 20}, {26, 17, 22, 33, 28, 17, 22}},
        {kTransform, kTransformWords, 0x179C, "fft_groups", {17, 50, 93, 90, 91, 89}, {88, 39, 84, 48, 32, 26, 51, 41, 37, 38}},
        {kTransform, kTransformWords, 0x1818, "fft_group", {28, 93, 90, 91, 89, 22, 18, 19, 20}, {26, 36, 35, 34, 33, 24, 23}},
        {kTransform, kTransformWords, 0x1588, "fft_group_scaled", {20, 93, 90, 91, 89, 82, 87, 86, 85}, {19, 81, 80, 88, 83, 81, 80, 18}},
        {kTransform, kTransformWords, 0x1978, "fft_group", {19, 93, 90, 91, 89, 82, 87, 86, 85}, {18, 81, 80, 88, 83, 81, 80}},
        {kTransform, kTransformWords, 0x1410, "fft_two_scaled", {14, 80, 81, 83, 82}, {16, 13}},
        {kTransform, kTransformWords, 0x16F0, "fft_two", {13, 80, 81, 83, 82}, {14}},
    };
    return loops;
}

}  // namespace qilin
