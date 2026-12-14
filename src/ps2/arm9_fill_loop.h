#ifndef NOODS_ARM9_FILL_LOOP_H
#define NOODS_ARM9_FILL_LOOP_H
#include <algorithm>
#include <cstdint>

// CMP Rn,Rm; STRCC Rd,[Rn],#4; BCC loop.
// A scheduler slot may end at any instruction. Bulk complete iterations
// when possible, then resume exactly at CMP, STRCC or BCC. The write callback
// must validate the entire destination and return the committed word count.
namespace Arm9FillLoop
{
struct Decoded {
    bool valid = false;
    uint8_t address = 0, limit = 0, value = 0;
};
inline bool candidate(uint32_t first, uint32_t second)
{
    return (first & 0xFFF0FFF0u) == 0xE1500000u &&
        (second & 0xFFF00FFFu) == 0x34800004u;
}
inline int entryIndex(uint32_t first, uint32_t second)
{
    if (candidate(first,second)) return 0;
    if ((first & 0xFFF00FFFu) == 0x34800004u && second == 0x3AFFFFFCu) return 1;
    if (first == 0x3AFFFFFCu) return 2;
    return -1;
}
inline Decoded decode(const uint32_t *ops)
{
    Decoded d;
    if (!candidate(ops[0],ops[1]) || ops[2] != 0x3AFFFFFCu) return d;
    d.address = (ops[0] >> 16) & 15u;
    d.limit = ops[0] & 15u;
    d.value = (ops[1] >> 12) & 15u;
    d.valid = d.address < 15 && d.limit < 15 && d.value < 15 &&
        d.address != d.limit && d.address != d.value &&
        d.address == ((ops[1] >> 16) & 15u);
    return d;
}
inline void compare(uint32_t a, uint32_t b, uint32_t &flags)
{
    const uint32_t sub = a - b;
    flags = (flags & 0x0FFFFFFFu) | (sub & 0x80000000u) |
        (!sub ? 0x40000000u : 0u) | (a >= b ? 0x20000000u : 0u) |
        (((a ^ b) & (a ^ sub) & 0x80000000u) >> 3);
}
template<class Fill>
inline unsigned runFrom(const Decoded &d, uint32_t *r, uint32_t &flags,
    uint32_t pc, unsigned entry, uint32_t &nextPc, uint32_t &cycles,
    uint32_t budget, unsigned &words, Fill fill)
{
    cycles = words = 0;
    nextPc = pc + entry * 4u;
    if (!d.valid || entry > 2 || budget < 2) return 0;
    unsigned guest = 0;
    // Resolve the partial iteration first. Only CMP may generate flags; a
    // resumed conditional store must use the live flags, not recompute them.
    while (cycles < budget && guest < 3072)
    {
        const uint32_t start = r[d.address], end = r[d.limit];
        if (entry == 0 && budget - cycles >= 5u && (start >> 24) == 2 &&
            !(start & 3u) && start < end)
        {
            const uint32_t distance = end - start;
            unsigned count = std::min<unsigned>((budget - cycles) / 5u,
                (4096u - (start & 4095u)) / 4u);
            count = std::min<unsigned>(count, (distance >> 2) + ((distance & 3u) != 0));
            count = std::min<unsigned>(count, (3072u - guest) / 3u);
            if (count)
            {
                const unsigned done = fill(start, r[d.value], count);
                if (!done) break;
                compare(start + (done - 1u) * 4u, end, flags);
                r[d.address] += done * 4u;
                words += done; cycles += done * 5u; guest += done * 3u;
                nextPc = pc;
                // At a page boundary leave the next mapping to a fresh call.
                if (done != count || ((r[d.address] ^ start) & ~4095u)) break;
                continue;
            }
        }
        if (entry == 0)
        {
            compare(start, end, flags);
            ++cycles; ++guest; entry = 1; nextPc = pc + 4u;
        }
        else if (entry == 1)
        {
            if (!(flags & 0x20000000u))
            {
                if ((start >> 24) != 2 || (start & 3u) ||
                    fill(start, r[d.value], 1) != 1) break;
                r[d.address] += 4u;
                ++words;
            }
            ++cycles; ++guest; entry = 2; nextPc = pc + 8u;
        }
        else
        {
            const bool taken = !(flags & 0x20000000u);
            const unsigned cost = taken ? 3u : 1u;
            if (budget - cycles < cost) break;
            cycles += cost; ++guest;
            nextPc = taken ? pc : pc + 12u;
            if (!taken) break;
            entry = 0;
        }
    }
    return guest;
}
}
#endif
