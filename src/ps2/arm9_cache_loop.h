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
inline unsigned run(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, uint32_t &nextPc, uint32_t &cycles, uint32_t budget)
{
    if (!d.valid || budget < 3) return 0;
    unsigned guest = 0;
    cycles = 0;
    const uint32_t limit = r[d.limit];
    for (unsigned i = 0; i < 256 && budget - cycles >= 3; ++i)
    {
        const uint32_t value = (r[d.counter] += 32u);
        const uint32_t sub = value - limit;
        const uint32_t overflow = ((value ^ limit) & (value ^ sub) & 0x80000000u) >> 3;
        cpsr = (cpsr & 0x0FFFFFFFu) | (sub & 0x80000000u) |
            (!sub ? 0x40000000u : 0u) | (value >= limit ? 0x20000000u : 0u) | overflow;
        const bool taken = ((value ^ 0x80000000u) < (limit ^ 0x80000000u));
        cycles += 3; guest += 3; nextPc = pc + 12;
        const unsigned branchCycles = taken ? 3u : 1u;
        if (budget - cycles < branchCycles) break;
        cycles += branchCycles; ++guest;
        nextPc = taken ? pc : pc + 16;
        if (!taken) break;
    }
    return guest;
}
}
#endif
