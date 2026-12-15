#ifndef PS2_R5900_CODE_CACHE_H
#define PS2_R5900_CODE_CACHE_H

#include <cstddef>
#include <cstdint>
#include <utility>
#include "jit_code_arena.h"

class R5900CodeCache
{
    public:
        R5900CodeCache() = default;
        ~R5900CodeCache();

        R5900CodeCache(const R5900CodeCache&) = delete;
        R5900CodeCache &operator=(const R5900CodeCache&) = delete;

        bool init(size_t sizeBytes);
        void shutdown();
        void reset();

        uint32_t *reserveWords(size_t wordCount);
        void commitWords(size_t wordCount);
        void syncExecutable(uint32_t *start, uint32_t *end);

        uint8_t *base() const { return memory; }
        size_t capacity() const { return size; }
        size_t usedBytes() const { return arena.usedBytes(); }
        size_t freeBytes() const { return arena.freeBytes(); }
        size_t largestFreeBytes() const { return arena.largestFreeBytes(); }
        size_t virginBytes() const { return arena.virginBytes(); }
        uint64_t reusedBytesTotal() const { return arena.reusedBytesTotal(); }
        bool spanFor(const uint32_t *code, size_t words, JitCodeArena::Span &out) const;
        bool rebuild(std::vector<JitCodeArena::Span> live) { return arena.rebuild(std::move(live)); }
        bool ready() const { return memory != nullptr; }

    private:
        uint8_t *memory = nullptr;
        size_t size = 0;
        JitCodeArena arena;
};

#endif
