// sysPrxForUser's memory pools (sys_mempool_...): equal blocks handed out
// from a piece of memory the caller provides. Taking a block when none is
// free waits until one is given back.
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>

#include "kernel.hpp"

namespace rr7 {

namespace {

constexpr uint32_t kNoBlock = UINT32_MAX;

struct Pool {
    std::mutex mutex;
    std::condition_variable freed;
    uint32_t first = 0, block_size = 0, blocks = 0;
    uint32_t issued = 0, next_recycled = kNoBlock;
    bool closed = false;
    // Recycled block index to the next index. Untouched blocks need no host
    // metadata, and a recycled index can appear only once in the chain.
    std::unordered_map<uint32_t, uint32_t> recycled;
};
ObjectTable<Pool> g_pools(0x97000001u);

// sys_mempool_create(sys_mempool_t* id, void* chunk, chunk size, block size, alignment)
void sys_mempool_create(Cpu& c) {
    const uint32_t out = static_cast<uint32_t>(c.r[3]), chunk = static_cast<uint32_t>(c.r[4]);
    const uint64_t chunk_size = c.r[5], block_size = c.r[6], alignment = c.r[7];
    constexpr uint64_t address_space = uint64_t{1} << 32;
    if (!out || !chunk || uint64_t{out} + 4 > address_space) {
        c.r[3] = kEfault;
        return;
    }
    if (chunk_size > address_space - chunk || block_size == 0 || block_size > chunk_size ||
        alignment == 0 || alignment >= address_space || (alignment & (alignment - 1))) {
        c.r[3] = kEinval;
        return;
    }
    const uint64_t first = (chunk + alignment - 1) & ~(alignment - 1);
    const uint64_t stride = (block_size + alignment - 1) & ~(alignment - 1);
    const uint64_t end = chunk + chunk_size;
    if (first + block_size > end || stride >= address_space) {
        c.r[3] = kEinval;
        return;
    }
    try {
        auto pool = std::make_shared<Pool>();
        pool->first = static_cast<uint32_t>(first);
        pool->block_size = static_cast<uint32_t>(stride);
        pool->blocks = static_cast<uint32_t>(1 + (end - first - block_size) / stride);
        const auto id = g_pools.add(std::move(pool));
        if (!id) { c.r[3] = kEnomem; return; }
        store32(out, id);
    } catch (const std::bad_alloc&) {
        c.r[3] = kEnomem;
        return;
    }
    c.r[3] = kOk;
}

// sys_mempool_destroy(id)
void sys_mempool_destroy(Cpu& c) {
    const auto id = static_cast<uint32_t>(c.r[3]);
    if (const auto pool = g_pools.find(id)) {
        {
            const std::lock_guard lock(pool->mutex);
            pool->closed = true;
        }
        g_pools.remove(id);
        pool->freed.notify_all();
    }
    c.r[3] = kOk;
}

// sys_mempool_allocate_block(id): a block's address, waiting for one if need be.
// sys_mempool_try_allocate_block(id): or null at once.
void allocate_block(Cpu& c, bool waiting) {
    const auto pool = g_pools.find(static_cast<uint32_t>(c.r[3]));
    if (!pool) {
        c.r[3] = 0;
        return;
    }
    Blocking blocking;  // (the core token while it waits: taken back after the lock is let go)
    std::unique_lock lock(pool->mutex);
    const auto available = [&] { return pool->closed || pool->issued < pool->blocks || pool->next_recycled != kNoBlock; };
    if (!available()) {
        if (!waiting) {
            c.r[3] = 0;
            return;
        }
        blocking.release();
        pool->freed.wait(lock, available);
    }
    if (pool->closed) {
        c.r[3] = 0;
        return;
    }
    uint32_t index;
    if (pool->next_recycled != kNoBlock) {
        index = pool->next_recycled;
        const auto block = pool->recycled.find(index);
        pool->next_recycled = block->second;
        pool->recycled.erase(block);
    } else {
        index = pool->issued++;
    }
    c.r[3] = pool->first + index * pool->block_size;
}
void sys_mempool_allocate_block(Cpu& c) { allocate_block(c, true); }
void sys_mempool_try_allocate_block(Cpu& c) { allocate_block(c, false); }

// sys_mempool_free_block(id, block)
void sys_mempool_free_block(Cpu& c) {
    const auto pool = g_pools.find(static_cast<uint32_t>(c.r[3]));
    const uint32_t block = static_cast<uint32_t>(c.r[4]);
    if (!pool) {
        c.r[3] = kEsrch;
        return;
    }
    {
        const std::lock_guard lock(pool->mutex);
        if (pool->closed) {
            c.r[3] = kEsrch;
            return;
        }
        if (block < pool->first || (block - pool->first) % pool->block_size) {
            c.r[3] = kEinval;
            return;
        }
        const uint32_t index = (block - pool->first) / pool->block_size;
        if (index >= pool->issued || pool->recycled.contains(index)) {
            c.r[3] = kEinval;
            return;
        }
        try {
            pool->recycled.emplace(index, pool->next_recycled);
        } catch (const std::bad_alloc&) {
            c.r[3] = kEnomem;
            return;
        }
        pool->next_recycled = index;
    }
    pool->freed.notify_one();
    c.r[3] = kOk;
}

constexpr NativeImport kImports[] = {
    {"sysPrxForUser", "sys_mempool_create", sys_mempool_create},
    {"sysPrxForUser", "sys_mempool_destroy", sys_mempool_destroy},
    {"sysPrxForUser", "sys_mempool_allocate_block", sys_mempool_allocate_block},
    {"sysPrxForUser", "sys_mempool_try_allocate_block", sys_mempool_try_allocate_block},
    {"sysPrxForUser", "sys_mempool_free_block", sys_mempool_free_block},
};

}  // namespace

std::span<const NativeImport> mempool_imports() { return kImports; }

}  // namespace rr7
