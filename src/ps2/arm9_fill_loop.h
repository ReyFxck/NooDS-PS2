#ifndef NOODS_ARM9_FILL_LOOP_H
#define NOODS_ARM9_FILL_LOOP_H
#include <algorithm>
#include <cstdint>

// CMP Rn,Rm; STRCC Rd,[Rn],#4; BCC loop.
// The final failed comparison/store/branch stays in the interpreter.
// Only complete taken iterations are batched; a callback validates the
// entire destination and returns the actual number of words committed.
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
template<class Fill>
inline unsigned run(const Decoded &d, uint32_t *r, uint32_t &flags,
    uint32_t &cycles, uint32_t budget, Fill fill)
{
    cycles = 0;
    if (!d.valid || budget < 10) return 0;
    const uint32_t start = r[d.address], end = r[d.limit];
    if ((start >> 24) != 2 || (start & 3u) || start >= end) return 0;
    // Bound by a single direct RAM page, the scheduler and the last CMP.
    const uint32_t distance = end - start;
    unsigned count = std::min<unsigned>(budget / 5u, (4096u - (start & 4095u)) / 4u);
    count = std::min<unsigned>(count, (distance >> 2) + ((distance & 3u) != 0));
    if (count < 2) return 0;
    count = fill(start, r[d.value], count);
    if (!count) return 0;
    const uint32_t last = start + (count - 1u) * 4u;
    const uint32_t sub = last - end;
    flags = (flags & 0x0FFFFFFFu) | (sub & 0x80000000u) |
        (((last ^ end) & (last ^ sub) & 0x80000000u) >> 3);
    r[d.address] = start + count * 4u;
    cycles = count * 5u;
    return count * 3u;
}
}
#endif
