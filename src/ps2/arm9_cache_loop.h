#ifndef NOODS_ARM9_CACHE_LOOP_H
#define NOODS_ARM9_CACHE_LOOP_H
#include <cstdint>

// The core models cache maintenance as a no-op. Batch the common
// cache-line walk (MCR / ADD #32 / CMP / BLT), without changing the
// architectural register/flags or crossing an external event deadline.
namespace Arm9CacheLoop
{
struct Decoded
{
    bool valid = false;
    uint8_t counter = 0, limit = 0;
};
inline bool isCandidate(uint32_t op)
{
    op &= 0xFFFF0FFFu;
    // Cache invalidate/clean by MVA or index; never include WFI.
    return op == 0xEE070F35u || op == 0xEE070F3Eu ||
        op == 0xEE070F3Au || op == 0xEE070F3Du || op == 0xEE070F36u;
}
// Recognize entry/suffix candidates without using guest registers.
inline int entryIndex(uint32_t op, uint32_t next)
{
    if (op == 0xBAFFFFFBu) return 3;
    if ((op & 0xFFF0FFF0u) == 0xE1500000u && next == 0xBAFFFFFBu) return 2;
    if ((op & 0xFFF00FFFu) == 0xE2800020u &&
        (next & 0xFFF0FFF0u) == 0xE1500000u) return 1;
    return isCandidate(op) ? 0 : -1;
}
inline unsigned minimumEntryCycles(unsigned entry, uint32_t cpsr)
{
    return entry == 3 && (((cpsr >> 31) ^ (cpsr >> 28)) & 1u) ? 3u : 1u;
}
inline Decoded decode(const uint32_t ops[4])
{
    Decoded d;
    // Only explicitly whitelisted cache-maintenance operations.
    if (!isCandidate(ops[0]) ||
        (ops[1] & 0xFFF00FFFu) != 0xE2800020u ||
        (ops[2] & 0xFFF0FFF0u) != 0xE1500000u ||
        ops[3] != 0xBAFFFFFBu) return d;
    d.counter = (ops[0] >> 12) & 15u;
    d.limit = ops[2] & 15u;
    if (d.counter == 15 || d.limit == 15 || d.counter == d.limit ||
        ((ops[1] >> 16) & 15u) != d.counter ||
        ((ops[1] >> 12) & 15u) != d.counter ||
        ((ops[2] >> 16) & 15u) != d.counter) return {};
    d.valid = true;
    return d;
}
inline void compare(uint32_t value, uint32_t limit, uint32_t &cpsr)
{
    const uint32_t sub = value - limit;
    cpsr = (cpsr & 0x0FFFFFFFu) | (sub & 0x80000000u) |
        (!sub ? 0x40000000u : 0u) | (value >= limit ? 0x20000000u : 0u) |
        (((value ^ limit) & (value ^ sub) & 0x80000000u) >> 3);
}
inline unsigned run(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, uint32_t &nextPc, uint32_t &cycles, uint32_t budget)
{
    if (!d.valid || !budget) return 0;
    cycles = 0;
    unsigned guest = 0;
    const uint32_t limit = r[d.limit];
    // For BLT, offsetting by INT32_MIN gives unsigned signed-order keys.
    // Until the next signed wrap, every step increases that key by 32.
    // The number of consecutive taken branches is therefore an exact
    // bounded arithmetic distance; no per-iteration host loop is needed.
    const uint32_t first = r[d.counter] + 32u;
    const uint32_t firstKey = first ^ 0x80000000u;
    const uint32_t limitKey = limit ^ 0x80000000u;
    if (budget >= 6 && firstKey < limitKey)
    {
        const uint32_t distance = limitKey - firstKey;
        const unsigned untilFalse = (distance >> 5) + ((distance & 31u) != 0);
        unsigned count = budget / 6u;
        if (count > 256) count = 256;
        if (count > untilFalse) count = untilFalse;
        // All counted comparisons are strictly below the signed limit;
        // the next addition may wrap, but the counted additions cannot.
        r[d.counter] += count * 32u;
        compare(r[d.counter], limit, cpsr);
        cycles = count * 6u;
        guest = count * 4u;
        nextPc = pc;
        if (count == 256 || cycles == budget) return guest;
        // At a signed wrap the next comparison may be taken again.
        // Re-evaluate the actual wrapped value in the suffix below.
    }
    // Exact MCR, ADD and CMP prefixes, including the one-cycle tail.
    if (cycles < budget)
    {
        ++cycles; ++guest; nextPc = pc + 4u;
        if (cycles == budget) return guest;
        r[d.counter] += 32u;
        ++cycles; ++guest; nextPc = pc + 8u;
        if (cycles == budget) return guest;
        compare(r[d.counter], limit, cpsr);
        ++cycles; ++guest; nextPc = pc + 12u;
        const bool taken = ((cpsr >> 31) ^ (cpsr >> 28)) & 1u;
        const unsigned branchCycles = taken ? 3u : 1u;
        if (budget - cycles >= branchCycles)
        {
            cycles += branchCycles; ++guest;
            nextPc = taken ? pc : pc + 16u;
        }
    }
    return guest;
}
// Execute only the pending suffix of a verified cache-line walk. Do not
// replay the ADD or CMP if the previous event already executed it.
inline unsigned runFrom(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, unsigned entry, uint32_t &nextPc, uint32_t &cycles, uint32_t budget)
{
    if (!entry) return run(d,r,cpsr,pc,nextPc,cycles,budget);
    if (!d.valid || entry > 3 || !budget) return 0;
    cycles = 0;
    unsigned guest = 0;
    nextPc = pc + entry * 4u;
    if (entry == 1)
    {
        r[d.counter] += 32u;
        ++cycles; ++guest; nextPc += 4u; ++entry;
    }
    if (entry == 2 && cycles < budget)
    {
        compare(r[d.counter], r[d.limit], cpsr);
        ++cycles; ++guest; nextPc += 4u; ++entry;
    }
    if (entry != 3) return guest;
    const bool taken = ((cpsr >> 31) ^ (cpsr >> 28)) & 1u;
    const unsigned branchCost = taken ? 3u : 1u;
    if (budget - cycles < branchCost) return guest;
    ++guest; cycles += branchCost; nextPc = taken ? pc : pc + 16u;
    if (taken && budget - cycles >= 1u)
    {
        uint32_t extra = 0, next = pc;
        const unsigned n = run(d,r,cpsr,pc,next,extra,budget-cycles);
        if (n) { guest += n; cycles += extra; nextPc = next; }
    }
    return guest;
}

}
#endif
