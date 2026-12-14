#ifndef NOODS_ARM7_IRQ_PREFIX_H
#define NOODS_ARM7_IRQ_PREFIX_H
#include <cstdint>

// SDK IRQ-mask sequence. Execute only the ordinary ALU prefix; the MSR
// itself stays in the interpreter, which owns IRQ checks and bank switching.
namespace Arm7IrqPrefix
{
struct Decoded {
    bool valid = false;
    uint8_t mrs = 0, bic = 0, rm = 0;
};
inline int entryIndex(uint32_t first, uint32_t second)
{
    if ((first & 0xFFFF0FFFu) == 0xE10F0000u &&
        (second & 0xFFF00FFFu) == 0xE3C00080u) return 0;
    if ((first & 0xFFF00FFFu) == 0xE3C00080u &&
        (second & 0xFFF00FF0u) == 0xE1800000u) return 1;
    return -1;
}
inline Decoded decode(const uint32_t *ops)
{
    Decoded d;
    if (entryIndex(ops[0], ops[1]) != 0 ||
        entryIndex(ops[1], ops[2]) != 1 ||
        (ops[3] & 0xFFFFFFF0u) != 0xE121F000u) return d;
    d.mrs = (ops[0] >> 12) & 15;
    d.bic = (ops[1] >> 12) & 15;
    d.rm = ops[2] & 15;
    d.valid = d.mrs < 15 && d.bic < 15 && d.rm < 15 &&
        ((ops[1] >> 16) & 15) == d.mrs &&
        ((ops[2] >> 16) & 15) == d.bic &&
        ((ops[2] >> 12) & 15) == d.bic && (ops[3] & 15) == d.bic;
    return d;
}
inline unsigned run(const Decoded &d, uint32_t *regs, uint32_t cpsr,
    unsigned entry, uint32_t budget)
{
    if (!d.valid || entry > 1 || budget < 2) return 0;
    unsigned n = 0;
    if (entry == 0) { regs[d.mrs] = cpsr; ++n; }
    regs[d.bic] = regs[d.mrs] & ~0x80u;
    ++n;
    if (n < budget) { regs[d.bic] |= regs[d.rm]; ++n; }
    return n;
}
}
#endif
