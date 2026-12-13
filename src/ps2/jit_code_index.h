#ifndef NOODS_JIT_CODE_INDEX_H
#define NOODS_JIT_CODE_INDEX_H

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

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

// Exact byte intervals per guest page and physical backing-page pointer.
// Aliases share the physical key. Unrelated pages cannot make the entire
// code cache a candidate, even once thousands of blocks have been emitted.
class JitCodePageIndex
{
public:
    void clear()
    {
        std::memset(heads, 0, sizeof(heads));
        std::memset(coverage, 0, sizeof(coverage));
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
    // Visit every overlapping entry, not just the first one. The visitor
    // can retire metadata immediately; physical+guest duplicates are safe.
    template<class Visit>
    void visit(uint32_t guestPage, uintptr_t physicalPage, uint16_t begin,
        uint16_t end, Visit visitor) const
    {
        if (begin >= end || end > 4096) return;
        visitKey(guestPage,false,begin,end,visitor);
        if (physicalPage) visitKey(physicalPage,true,begin,end,visitor);
    }
private:
    static constexpr size_t SLOTS = 2048;
    struct Entry
    {
        uintptr_t key;
        uint32_t block;
        uint32_t next;
        uint16_t begin, end;
        bool physical;
    };
    uint32_t heads[SLOTS] = {};
    // Each bit covers 64 bytes. This is an over-approximation of all
    // entries in a hash bucket, including retired blocks and collisions.
    // A negative test is exact; positives still use full alias + byte checks.
    uint64_t coverage[SLOTS] = {};
    static uint64_t regionMask(uint16_t begin, uint16_t end)
    {
        return (~uint64_t(0) << (begin >> 6)) &
            (~uint64_t(0) >> (63u - ((end - 1u) >> 6)));
    }
    std::vector<Entry> entries;
    static size_t slot(uintptr_t key, bool physical)
    {
        // Physical keys are full pointers, not rounded addresses. Some
        // backing arrays are only 16-byte aligned. Mix page numbering for
        // the hash while retaining the exact pointer for equality.
        uint32_t x = static_cast<uint32_t>(physical ? (key >> 12) : key);
        x ^= physical ? 0x9e3779b9u : 0u;
        x ^= x >> 16;
        x *= 0x7feb352du;
        x ^= x >> 15;
        return x & (SLOTS - 1);
    }
    void insert(uintptr_t key, bool physical, uint16_t begin, uint16_t end,
        uint32_t block)
    {
        size_t h = slot(key, physical);
        coverage[h] |= regionMask(begin, end);
        entries.push_back({key, block, heads[h], begin, end, physical});
        heads[h] = static_cast<uint32_t>(entries.size());
    }
    template<class Visit>
    void visitKey(uintptr_t key, bool physical, uint16_t begin,
        uint16_t end, Visit visitor) const
    {
        const size_t h = slot(key, physical);
        if (!(coverage[h] & regionMask(begin, end))) return;
        for (uint32_t link=heads[h];link;)
        {
            const Entry &e=entries[link-1];
            if(e.key==key && e.physical==physical && begin<e.end && end>e.begin)
                visitor(e.block);
            link=e.next;
        }
    }
    template<class Live>
    bool query(uintptr_t key, bool physical, uint16_t begin, uint16_t end,
        Live live, uint32_t *probes) const
    {
        const size_t h = slot(key, physical);
        if (!(coverage[h] & regionMask(begin, end))) return false;
        for (uint32_t link = heads[h]; link; )
        {
            const Entry &e = entries[link - 1];
            if (probes) ++*probes;
            if (e.key == key && e.physical == physical &&
                begin < e.end && end > e.begin && live(e.block))
                return true;
            link = e.next;
        }
        return false;
    }
};
#endif
