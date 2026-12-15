#ifndef NOODS_ARM7_IRQ_PREFIX_H
#define NOODS_ARM7_IRQ_PREFIX_H
#include <cstdint>

// SDK IRQ-mask sequences (ARM9 and ARM7). Execute only the ALU prefix; the MSR
// itself stays in the interpreter, which owns IRQ checks and bank switching.
namespace Arm7IrqPrefix
{
struct Decoded {
    bool valid = false, immediateOnly = false, setMask = false;
    uint8_t mrs = 0, bic = 0, rm = 0;
};
inline int entryIndex(uint32_t first, uint32_t second)
{
    if ((first & 0xFFFF0FFFu) == 0xE10F0000u &&
        ((second & 0xFFF00FFFu) == 0xE3C00080u ||
         (second & 0xFFF00FFFu) == 0xE3800080u)) return 0;
    if ((first & 0xFFF00FFFu) == 0xE3C00080u &&
        (second & 0xFFF00FF0u) == 0xE1800000u) return 1;
    return -1;
}
inline Decoded decode(const uint32_t *ops)
{
    Decoded d;
    if (entryIndex(ops[0], ops[1]) != 0) return d;
    d.mrs = (ops[0] >> 12) & 15;
    d.bic = (ops[1] >> 12) & 15;
    if (d.mrs >= 15 || d.bic >= 15 || ((ops[1] >> 16) & 15) != d.mrs)
        return d;
    // MRS; BIC/ORR #0x80; MSR CPSR_c. Never execute the MSR here.
    if ((ops[2] & 0xFFFFFFF0u) == 0xE121F000u && (ops[2] & 15) == d.bic)
    {
        d.immediateOnly = true;
        d.setMask = (ops[1] & 0xFFF00FFFu) == 0xE3800080u;
        d.valid = true;
        return d;
    }
    // MRS; BIC #0x80; ORR Rm; MSR CPSR_c (restore saved IRQ mask).
    if (entryIndex(ops[1], ops[2]) != 1 ||
        (ops[3] & 0xFFFFFFF0u) != 0xE121F000u) return d;
    d.rm = ops[2] & 15;
    d.valid = d.rm < 15 && ((ops[2] >> 16) & 15) == d.bic &&
        ((ops[2] >> 12) & 15) == d.bic && (ops[3] & 15) == d.bic;
    return d;
}
inline unsigned run(const Decoded &d, uint32_t *regs, uint32_t cpsr,
    unsigned entry, uint32_t budget, bool arm9 = false)
{
    // MRS takes two cycles on ARM9, one on ARM7. Suffix entry does
    // not pay for the already executed MRS.
    const unsigned extra = arm9 && entry == 0 ? 1u : 0u;
    if (!d.valid || entry > 1 || budget < 2u + extra || (d.immediateOnly && entry)) return 0;
    if (d.immediateOnly)
    {
        regs[d.mrs] = cpsr;
        regs[d.bic] = d.setMask ? (cpsr | 0x80u) : (cpsr & ~0x80u);
        return 2;
    }
    unsigned n = 0;
    if (entry == 0) { regs[d.mrs] = cpsr; ++n; }
    regs[d.bic] = regs[d.mrs] & ~0x80u;
    ++n;
    if (n + extra < budget) { regs[d.bic] |= regs[d.rm]; ++n; }
    return n;
}
}
#endif
