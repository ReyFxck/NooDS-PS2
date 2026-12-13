#ifndef NOODS_ARM9_DSP_H
#define NOODS_ARM9_DSP_H
#include "arm_alu.h"
#include <cstdint>

namespace Arm9Dsp
{
enum Kind : uint8_t { NONE, CLZ, QADD, QSUB, QDADD, QDSUB, SMLA, SMLAW, SMLAL, SMUL, SMULW };
struct Decoded
{
    Kind kind = NONE;
    uint8_t condition = 0, rd = 0, rn = 0, rm = 0, rs = 0;
    bool x = false, y = false, writesQ = false;
    uint16_t reads = 0, writes = 0;
    uint8_t cycles = 1;
};
inline Decoded decode(uint32_t op)
{
    Decoded d;
    d.condition = op >> 28;
    if (d.condition == 15) return d;
    d.rm = op & 15;
    if ((op & 0x0FFF0FF0u) == 0x016F0F10u)
    {
        d.kind = CLZ; d.rd = (op >> 12) & 15;
        d.reads = 1u << d.rm; d.writes = 1u << d.rd;
    }
    else if ((op & 0x0F900FF0u) == 0x01000050u)
    {
        d.kind = static_cast<Kind>(QADD + ((op >> 21) & 3));
        d.rd = (op >> 12)&15; d.rn = (op >> 16)&15;
        d.reads = (1u << d.rm) | (1u << d.rn);
        d.writes = 1u << d.rd; d.writesQ = true;
    }
    else if ((op & 0x0F900090u) == 0x01000080u)
    {
        d.rd = (op >> 16)&15; d.rn = (op >> 12)&15; d.rs = (op >> 8)&15;
        d.x = op & 0x20; d.y = op & 0x40;
        unsigned family = (op >> 21)&3;
        d.kind = family == 0 ? SMLA : family == 1 ? (d.x ? SMULW : SMLAW)
            : family == 2 ? SMLAL : SMUL;
        d.reads = (1u << d.rm) | (1u << d.rs);
        d.writes = 1u << d.rd;
        if (d.kind == SMLA || d.kind == SMLAW)
        {
            d.reads |= 1u << d.rn; d.writesQ = true;
        }
        else if (d.kind == SMLAL)
        {
            if (d.rd == d.rn) return Decoded();
            d.reads |= (1u << d.rd) | (1u << d.rn);
            d.writes |= 1u << d.rn; d.cycles = 2;
        }
        else if (d.rn != 0) return Decoded();
    }
    if ((d.reads | d.writes) & 0x8000u) return Decoded();
    return d;
}

inline int64_t saturate(int64_t value, uint32_t &cpsr)
{
    if (value > INT32_MAX) { cpsr |= 1u << 27; return INT32_MAX; }
    if (value < INT32_MIN) { cpsr |= 1u << 27; return INT32_MIN; }
    return value;
}

inline unsigned execute(const Decoded &d, uint32_t *r, uint32_t &cpsr)
{
    if (d.kind == NONE) return 0;
    if (!Ps2ArmAlu::conditionPassed(d.condition, cpsr)) return 1;
    if (d.kind == CLZ)
        r[d.rd] = r[d.rm] ? __builtin_clz(r[d.rm]) : 32;
    else if (d.kind >= QADD && d.kind <= QDSUB)
    {
        int64_t a = static_cast<int32_t>(r[d.rm]), b = static_cast<int32_t>(r[d.rn]);
        if (d.kind == QDADD || d.kind == QDSUB) b = saturate(b*2, cpsr);
        r[d.rd] = static_cast<uint32_t>(saturate(
            d.kind == QSUB || d.kind == QDSUB ? a-b : a+b, cpsr));
    }
    else
    {
        int64_t a = static_cast<int16_t>(r[d.rm] >> (d.x ? 16 : 0));
        int64_t b = static_cast<int16_t>(r[d.rs] >> (d.y ? 16 : 0));
        int64_t product = a*b;
        if (d.kind == SMULW || d.kind == SMLAW)
            product = (static_cast<int64_t>(static_cast<int32_t>(r[d.rm]))*b) >> 16;
        if (d.kind == SMLAL)
        {
            uint64_t sum = (static_cast<uint64_t>(r[d.rd]) << 32) | r[d.rn];
            sum += static_cast<uint64_t>(product);
            r[d.rd] = static_cast<uint32_t>(sum >> 32);
            r[d.rn] = static_cast<uint32_t>(sum);
        }
        else
        {
            if (d.kind == SMLA || d.kind == SMLAW)
            {
                product += static_cast<int32_t>(r[d.rn]);
                if (product > INT32_MAX || product < INT32_MIN) cpsr |= 1u << 27;
            }
            r[d.rd] = static_cast<uint32_t>(product);
        }
    }
    return d.cycles;
}
}
#endif
