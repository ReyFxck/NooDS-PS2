#ifndef NOODS_JIT_CODE_INDEX_H
#define NOODS_JIT_CODE_INDEX_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// Unsigned subtraction handles frame-counter wrap. Only metadata unused
// for at least a guest second is eligible for cold eviction.
inline bool jitMetadataCold(uint32_t now, uint32_t lastUse)
{
    return static_cast<uint32_t>(now - lastUse) >= 60u;
}

// Stable indices, not pointers into the vector of compiled blocks. Entries
// are retained until cache recycling; retiring a block requires no deletion.
class JitBlockDirectory
{
public:
    static constexpr size_t SLOTS = 4096;
    void clear() { std::memset(indices, 0, sizeof(indices)); overflow = false; }
    bool insert(uint32_t key, uint16_t indexPlusOne)
    {
        if (!indexPlusOne) { overflow = true; return false; }
        size_t pos = slot(key);
        for (size_t i = 0; i < SLOTS; ++i, pos = (pos + 1) & (SLOTS - 1))
        {
            if (!indices[pos] || keys[pos] == key)
            {
                keys[pos] = key;
                indices[pos] = indexPlusOne;
                return true;
            }
        }
        overflow = true;
        return false;
    }
    uint16_t find(uint32_t key) const
    {
        size_t pos = slot(key);
        for (size_t i = 0; i < SLOTS; ++i, pos = (pos + 1) & (SLOTS - 1))
        {
            if (!indices[pos]) return 0;
            if (keys[pos] == key) return indices[pos];
        }
        return 0;
    }
    bool overflowed() const { return overflow; }
private:
    static size_t slot(uint32_t key)
    {
        key ^= key >> 16;
        key *= 0x7feb352du;
        key ^= key >> 15;
        return key & (SLOTS - 1);
    }
    uint32_t keys[SLOTS] = {};
    uint16_t indices[SLOTS] = {};
    bool overflow = false;
};

// Exact byte intervals indexed by 64-byte regions of each guest or backing
// page. Stores to a data-only byte can reject in constant time; stores near
// code inspect only local intervals, not every compiled block on that page.
class JitCodePageIndex
{
public:
    void clear()
    {
        std::memset(heads, 0, sizeof(heads));
        std::memset(coverage, 0, sizeof(coverage));
        std::memset(pagePresence, 0, sizeof(pagePresence));
        entries.clear();
    }
    void add(uint32_t guestPage, uintptr_t physicalPage,
        uint16_t begin, uint16_t end, uint32_t block)
    {
        if (begin >= end || end > 4096) return;
        insert(guestPage, false, begin, end, block);
        if (physicalPage) insert(physicalPage, true, begin, end, block);
    }
    template<class Live>
    bool overlaps(uint32_t guestPage, uintptr_t physicalPage,
        uint16_t begin, uint16_t end, Live live, uint32_t *probes = nullptr) const
    {
        if (begin >= end || end > 4096) return false;
        return query(guestPage, false, begin, end, live, probes) ||
            (physicalPage && query(physicalPage, true, begin, end, live, probes));
    }
    // A block crossing regions (or reached through both aliases) may be
    // visited more than once. Retirement is intentionally idempotent.
    template<class Visit>
    void visit(uint32_t guestPage, uintptr_t physicalPage, uint16_t begin,
        uint16_t end, Visit visitor) const
    {
        if (begin >= end || end > 4096) return;
        visitKey(guestPage, false, begin, end, visitor);
        if (physicalPage) visitKey(physicalPage, true, begin, end, visitor);
    }
private:
    static constexpr size_t SLOTS = 4096;
    struct Entry
    {
        uintptr_t key;
        uint32_t block, next;
        uint16_t begin, end;
        bool physical;
    };
    uint32_t heads[SLOTS] = {};
    // One bit per byte in a 64-byte region. Bucket collisions can only
    // introduce false positives, never hide a real code write.
    uint64_t coverage[SLOTS] = {};
    // A conservative first-level page filter. Hash collisions only admit
    // extra checks, and retirement never clears bits until the index resets.
    static constexpr unsigned PAGE_SLOTS = 8192;
    uint32_t pagePresence[PAGE_SLOTS / 32] = {};
    static unsigned pageSlot(uintptr_t key, bool physical)
    {
        uint32_t x = static_cast<uint32_t>(physical ? key >> 12 : key);
        x ^= physical ? 0x9e3779b9u : 0u;
        return (x ^ (x >> 13) ^ (x >> 23)) & (PAGE_SLOTS - 1);
    }
    bool mayContainPage(uintptr_t key, bool physical) const
    {
        const unsigned bit = pageSlot(key, physical);
        return (pagePresence[bit >> 5] & (1u << (bit & 31))) != 0;
    }
    std::vector<Entry> entries;
    static uint64_t regionMask(uint16_t begin, uint16_t end)
    {
        return (~uint64_t(0) << (begin & 63u)) &
            (~uint64_t(0) >> (63u - ((end - 1u) & 63u)));
    }
    static uint16_t regionEnd(uint16_t begin, uint16_t end)
    {
        const uint16_t boundary = static_cast<uint16_t>((begin | 63u) + 1u);
        return end < boundary ? end : boundary;
    }
    static size_t slot(uintptr_t key, bool physical, uint16_t begin)
    {
        // Retain exact pointers (which need not be page aligned) for equality.
        uint32_t x = static_cast<uint32_t>(physical ? (key >> 12) : key);
        x ^= physical ? 0x9e3779b9u : 0u;
        x ^= (begin >> 6) * 0x85ebca6bu;
        x ^= x >> 16;
        x *= 0x7feb352du;
        x ^= x >> 15;
        return x & (SLOTS - 1);
    }
    void insert(uintptr_t key, bool physical, uint16_t begin, uint16_t end,
        uint32_t block)
    {
        const unsigned bit = pageSlot(key, physical);
        pagePresence[bit >> 5] |= 1u << (bit & 31);
        while (begin < end)
        {
            const uint16_t stop = regionEnd(begin, end);
            const size_t h = slot(key, physical, begin);
            coverage[h] |= regionMask(begin, stop);
            entries.push_back({key, block, heads[h], begin, stop, physical});
            heads[h] = static_cast<uint32_t>(entries.size());
            begin = stop;
        }
    }
    template<class Visit>
    void visitKey(uintptr_t key, bool physical, uint16_t begin,
        uint16_t end, Visit visitor) const
    {
        if (!mayContainPage(key, physical)) return;
        for (; begin < end;)
        {
            const uint16_t stop = regionEnd(begin, end);
            const size_t h = slot(key, physical, begin);
            if (coverage[h] & regionMask(begin, stop))
                for (uint32_t link = heads[h]; link;)
                {
                    const Entry &e = entries[link - 1];
                    if (e.key == key && e.physical == physical &&
                        begin < e.end && stop > e.begin)
                        visitor(e.block);
                    link = e.next;
                }
            begin = stop;
        }
    }
    template<class Live>
    bool query(uintptr_t key, bool physical, uint16_t begin, uint16_t end,
        Live live, uint32_t *probes) const
    {
        if (!mayContainPage(key, physical)) return false;
        for (; begin < end;)
        {
            const uint16_t stop = regionEnd(begin, end);
            const size_t h = slot(key, physical, begin);
            if (coverage[h] & regionMask(begin, stop))
                for (uint32_t link = heads[h]; link;)
                {
                    const Entry &e = entries[link - 1];
                    if (probes) ++*probes;
                    if (e.key == key && e.physical == physical &&
                        begin < e.end && stop > e.begin && live(e.block))
                        return true;
                    link = e.next;
                }
            begin = stop;
        }
        return false;
    }
};
#endif
