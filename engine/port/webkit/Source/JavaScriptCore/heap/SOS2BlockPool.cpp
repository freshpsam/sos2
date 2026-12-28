#include "config.h"
#include "SOS2BlockPool.h"

#include "MarkedBlock.h"
#include <bit>
#include <sys/mman.h>
#include <wtf/Lock.h>

namespace JSC {

// Blocks are cut from 1 MiB chunks, each an aligned mapping of its own.
// Mapped a block at a time, the heap took a system call a block: 5,600 as
// YouTube opened.
// A chunk whose blocks are all free is unmapped if another such is at hand:
// unmapping pauses the process's other threads. Without room for a chunk, a
// block is mapped alone.
static constexpr size_t chunkSize = 1024 * 1024;
static constexpr unsigned chunkBlocks = chunkSize / MarkedBlock::blockSize;
static_assert(chunkBlocks && chunkBlocks <= 64);
static constexpr uint64_t allFree = ~0ULL >> (64 - chunkBlocks);
static constexpr unsigned maximumChunks = 1024; // past any process's quota

struct Chunk {
    char* base;
    uint64_t free;
};
static Lock chunkLock;
static Chunk chunks[maximumChunks];
static unsigned chunkCount;

static void* map(size_t size)
{
    void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON | MAP_ALIGNED(std::countr_zero(size)), -1, 0);
    return memory == MAP_FAILED ? nullptr : memory;
}

void* tryAllocateSOS2Block(size_t alignment, size_t size)
{
    RELEASE_ASSERT(alignment == MarkedBlock::blockSize && size == MarkedBlock::blockSize);
    {
        Locker locker { chunkLock };
        for (unsigned i = 0; i < chunkCount; ++i) {
            auto& chunk = chunks[i];
            if (!chunk.free)
                continue;
            unsigned block = std::countr_zero(chunk.free);
            chunk.free &= chunk.free - 1;
            return chunk.base + block * MarkedBlock::blockSize;
        }
    }
    // Not under the lock: the thread waits for the kernel.
    if (void* memory = map(chunkSize)) {
        {
            Locker locker { chunkLock };
            if (chunkCount < maximumChunks) {
                chunks[chunkCount++] = { static_cast<char*>(memory), allFree & ~1ULL };
                return memory;
            }
        }
        munmap(memory, chunkSize);
    }
    return map(MarkedBlock::blockSize);
}

void freeSOS2Block(void* block)
{
    char* base = reinterpret_cast<char*>(reinterpret_cast<uintptr_t>(block) & ~(chunkSize - 1));
    void* unused = nullptr;
    bool cut = false;
    {
        Locker locker { chunkLock };
        for (unsigned i = 0; i < chunkCount; ++i) {
            auto& chunk = chunks[i];
            if (chunk.base != base)
                continue;
            cut = true;
            chunk.free |= 1ULL << ((static_cast<char*>(block) - base) / MarkedBlock::blockSize);
            if (chunk.free != allFree)
                break;
            for (unsigned j = 0; j < chunkCount; ++j) {
                if (j != i && chunks[j].free == allFree) {
                    unused = base;
                    chunks[i] = chunks[--chunkCount];
                    break;
                }
            }
            break;
        }
    }
    if (unused)
        munmap(unused, chunkSize);
    else if (!cut)
        munmap(block, MarkedBlock::blockSize);
}

} // namespace JSC
