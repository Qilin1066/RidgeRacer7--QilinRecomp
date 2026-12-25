#include "qilin/rt/memory.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace qilin::rt {

namespace {

constexpr size_t kSpace = size_t{1} << 32;
// Reserved past the 4 GiB and never committed: an access that runs off the end of guest memory (a vector or a block of
// bytes from just below 4 GiB) faults there, rather than reaching whatever of the host's lies beyond it.
constexpr size_t kGuard = size_t{1} << 16;

#if defined(__linux__)
// Linux backs memory with 2 MiB pages where it is asked to and a whole, aligned one fits: a 512th of the page faults, and
// of the address translations the processor must keep. (512 4 KiB pages: what x86-64's and ARM64's page tables make one.)
constexpr size_t kHugePage = size_t{2} << 20;
#endif

size_t page_size() {
#if defined(_WIN32)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize;
#else
    return static_cast<size_t>(sysconf(_SC_PAGESIZE));
#endif
}

}  // namespace

AddressSpace::AddressSpace() {
#if defined(_WIN32)
    // (A guard on each side: lifted code adds a load's displacement to the host's address, so one through a null pointer with
    // a negative displacement lands just below the guest's memory.)
    auto* const p = static_cast<uint8_t*>(VirtualAlloc(nullptr, kSpace + 2 * kGuard, MEM_RESERVE, PAGE_NOACCESS));
    base_ = p ? p + kGuard : nullptr;
#elif defined(__linux__)
    // (On a 2 MiB boundary, so that the guest's own such boundaries are the host's: a little more reserved, and the ends
    // given back.)
    void* const p = mmap(nullptr, kSpace + 2 * kGuard + kHugePage, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return;
    const size_t before = (kHugePage - (reinterpret_cast<uintptr_t>(p) + kGuard) % kHugePage) % kHugePage;
    base_ = static_cast<uint8_t*>(p) + before + kGuard;
    if (before) munmap(p, before);
    munmap(base_ + kSpace + kGuard, kHugePage - before);
#else
    void* p = mmap(nullptr, kSpace + 2 * kGuard, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    base_ = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p) + kGuard;
#endif
}

AddressSpace::~AddressSpace() {
    if (!base_) return;
#if defined(_WIN32)
    VirtualFree(base_ - kGuard, 0, MEM_RELEASE);
#else
    munmap(base_ - kGuard, kSpace + 2 * kGuard);
#endif
}

bool AddressSpace::commit(uint32_t address, size_t size) {
    if (!base_ || size == 0 || size > kSpace - address) return false;
    const size_t page = page_size();
    const size_t from = address & ~(page - 1);
    const size_t to = (size_t{address} + size + page - 1) & ~(page - 1);
#if defined(_WIN32)
    return VirtualAlloc(base_ + from, to - from, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    if (mprotect(base_ + from, to - from, PROT_READ | PROT_WRITE) != 0) return false;
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    // (The large pieces only, the heaps' and the RSX's memory, which are zeroed or made resident whole as they are given,
    // so no more memory is used for it. A kernel without huge pages, or with them off, refuses or does nothing.)
    const size_t first = (from + kHugePage - 1) & ~(kHugePage - 1), last = to & ~(kHugePage - 1);
    if (first < last) madvise(base_ + first, last - first, MADV_HUGEPAGE);
#endif
    return true;
#endif
}

bool AddressSpace::populate(uint32_t address, size_t size) {
    if (!base_ || size == 0 || size > kSpace - address) return false;
    const size_t page = page_size();
    const size_t from = address & ~(page - 1);
    const size_t to = (size_t{address} + size + page - 1) & ~(page - 1);
#if defined(_WIN32)
    // (Every part committed and writable first: a touch of a reserved or protected page would fault.)
    for (size_t at = from; at < to;) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(base_ + at, &info, sizeof info) != sizeof info || info.State != MEM_COMMIT || info.Protect != PAGE_READWRITE) return false;
        at = static_cast<size_t>(static_cast<uint8_t*>(info.BaseAddress) - base_) + info.RegionSize;
    }
    // A write to each page, of what is there.
    for (size_t at = from; at < to; at += page) {
        volatile uint8_t* const p = base_ + at;
        *p = *p;
    }
    return true;
#elif defined(MADV_POPULATE_WRITE)
    // (Linux 5.14 and later: the pages faulted in for writing by one call, which refuses a part that isn't writable. An
    // older kernel refuses the advice itself: the pages are then left to be faulted in as they are first used.)
    return madvise(base_ + from, to - from, MADV_POPULATE_WRITE) == 0;
#else
    // (No way here to know every page is writable before touching it: left to be faulted in as they are first used.)
    static_cast<void>(from), static_cast<void>(to);
    return false;
#endif
}

}  // namespace qilin::rt
