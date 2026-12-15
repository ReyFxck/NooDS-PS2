#include <cstdlib>
#include <malloc.h>
#ifndef NOODS_PS2_PORTABLE_TEST
#include <kernel.h>
#endif

#include "r5900_code_cache.h"

R5900CodeCache::~R5900CodeCache()
{
    shutdown();
}

bool R5900CodeCache::init(size_t sizeBytes)
{
    shutdown();

    // EE cache lines are 64 bytes. Keep the code cache aligned so generated
    // blocks can be synchronized without touching unrelated allocations.
    sizeBytes = (sizeBytes + 63) & ~size_t(63);
    memory = static_cast<uint8_t*>(memalign(64, sizeBytes));
    if (!memory)
        return false;

    size = sizeBytes;
    arena.reset(size);
    return true;
}

void R5900CodeCache::shutdown()
{
    if (memory)
        free(memory);

    memory = nullptr;
    size = 0;
    arena.reset(0);
}

void R5900CodeCache::reset()
{
    arena.reset(size);
}

uint32_t *R5900CodeCache::reserveWords(size_t wordCount)
{
    if (!memory || wordCount > size / sizeof(uint32_t)) return nullptr;
    const size_t offset = arena.reserve(wordCount * sizeof(uint32_t));
    return offset == JitCodeArena::invalid ? nullptr :
        reinterpret_cast<uint32_t*>(memory + offset);
}

void R5900CodeCache::commitWords(size_t wordCount)
{
    // A reservation is an emitter upper bound; a bad commit must never
    // silently publish overlapping executable code, even in release.
    if (wordCount > size / sizeof(uint32_t) ||
        !arena.commit(wordCount * sizeof(uint32_t))) std::abort();
}

bool R5900CodeCache::spanFor(const uint32_t *code, size_t words,
    JitCodeArena::Span &out) const
{
    if (!memory || !code || !words || words > size / sizeof(uint32_t)) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(code);
    const uintptr_t base = reinterpret_cast<uintptr_t>(memory);
    const size_t bytes = words * sizeof(uint32_t);
    if (start < base || start - base > size - bytes || ((start-base)&3u)) return false;
    const size_t offset = static_cast<size_t>(start-base);
    out = {offset, offset+bytes};
    return true;
}

void R5900CodeCache::syncExecutable(uint32_t *start, uint32_t *end)
{
    if (!start || !end || end <= start)
        return;

    // Generated instructions are first written through the EE data cache.
    // Write them back, then invalidate the instruction cache before execution.
#ifndef NOODS_PS2_PORTABLE_TEST
    SyncDCache(start, end);
    FlushCache(INVALIDATE_ICACHE);
#endif
}
