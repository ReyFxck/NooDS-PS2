#ifndef NOODS_ARM_PC_OPS_H
#define NOODS_ARM_PC_OPS_H
#include "arm_alu.h"

// PC operands use the instruction's architectural address, not the live
// pipeline register. Terminal writes use nextPc rather than a guest R15 slot.
namespace ArmPcOps
{
enum Kind : uint8_t { NONE, ADR, MOV_FROM_PC, MOV_TO_PC, LDR_PC, LDM_PC, ALU_PC };
struct Decoded
{
    Kind kind = NONE;
    uint8_t cond = 0, rd = 0, rn = 0, rm = 0, count = 0;
    uint16_t reads = 0, writes = 0, list = 0;
    uint32_t offset = 0;
    bool add = false, pre = false, wb = false, terminal = false;
    unsigned cycles = 1;
    uint32_t normalized = 0;
    uint8_t scratch = 0, shiftType = 0, shiftAmount = 0;
    bool regOffset = false, regShift = false;
};
inline Decoded decode(uint32_t op)
{
    Decoded d;
    d.cond = op >> 28; d.rd = (op >> 12) & 15;
    d.rn = (op >> 16) & 15; d.rm = op & 15;
    if (d.cond == 15) return Decoded();
    if ((op & 0x0F1F0000u) == 0x020F0000u && d.rd != 15 &&
        (((op >> 21) & 7) == 2 || ((op >> 21) & 7) == 4))
    {
        d.kind = ADR; d.add = (op & (1u << 23)) != 0;
        unsigned rot = ((op >> 8) & 15) * 2;
        d.offset = op & 255;
        if (rot) d.offset = (d.offset >> rot) | (d.offset << (32-rot));
        d.writes = 1u << d.rd;
    }
    else if ((op & 0x0FFF0FF0u) == 0x01A00000u &&
        ((d.rm == 15) != (d.rd == 15)))
    {
        if (d.rm == 15) { d.kind = MOV_FROM_PC; d.writes = 1u << d.rd; }
        else { d.kind = MOV_TO_PC; d.reads = 1u << d.rm; d.terminal = true; d.cycles = 3; }
    }
    else if ((op & 0x0C50F000u) == 0x0410F000u)
    {
        d.pre = op & (1u << 24); d.add = op & (1u << 23);
        d.wb = !d.pre || (op & (1u << 21));
        if ((!d.pre && (op & (1u << 21))) || (d.rn == 15 && d.wb)) return Decoded();
        d.kind = LDR_PC; d.offset = op & 4095;
        d.regOffset = op & (1u << 25);
        d.reads = d.rn == 15 ? 0 : (1u << d.rn);
        if (d.regOffset)
        {
            if ((op & 16) || d.rm == 15) return Decoded();
            d.shiftType = (op >> 5) & 3;
            d.shiftAmount = (op >> 7) & 31;
            d.reads |= 1u << d.rm;
        }
        d.writes = d.wb ? (1u << d.rn) : 0;
        d.terminal = true; d.cycles = 5;
    }
    else if ((op & 0x0E508000u) == 0x08108000u)
    {
        d.list = op & 0xFFFF; d.wb = op & (1u << 21);
        if (d.rn == 15 || (d.wb && (d.list & (1u << d.rn)))) return Decoded();
        d.kind = LDM_PC; d.pre = op & (1u << 24); d.add = op & (1u << 23);
        d.reads = 1u << d.rn; d.writes = (d.list & 0x7FFF) | (d.wb ? d.reads : 0);
        for (uint16_t m = d.list; m; m &= m-1) ++d.count;
        d.terminal = true; d.cycles = d.count + 4;
    }
    else if (!(op & 0x0C000000u))
    {
        // Normalize a genuine data-processing instruction using one unused
        // low register as the architectural PC operand/result. Exclude
        // exception returns (S+Rd=PC) and unpredictable PC shift counts.
        unsigned operation = (op >> 21) & 15;
        bool imm = op & (1u << 25), flags = op & (1u << 20);
        bool result = operation < 8 || operation > 11;
        bool usesRn = operation != 13 && operation != 15;
        bool shiftReg = !imm && (op & 16);
        unsigned rs = (op >> 8) & 15;
        bool rdPc = result && d.rd == 15;
        bool rnPc = usesRn && d.rn == 15;
        bool rmPc = !imm && d.rm == 15;
        if (!(rdPc || rnPc || rmPc) || (rdPc && flags) ||
            (shiftReg && (rs == 15 || (op & 128)))) return Decoded();
        if (usesRn && !rnPc) d.reads |= 1u << d.rn;
        if (!imm && !rmPc) d.reads |= 1u << d.rm;
        if (shiftReg) d.reads |= 1u << rs;
        if (result && !rdPc) d.writes = 1u << d.rd;
        for (d.scratch = 0; (d.reads | d.writes) & (1u << d.scratch); ++d.scratch) {}
        d.normalized = op;
        if (rdPc) d.normalized = (d.normalized & ~0xF000u) | (d.scratch << 12);
        if (rnPc) d.normalized = (d.normalized & ~0xF0000u) | (d.scratch << 16);
        if (rmPc) d.normalized = (d.normalized & ~15u) | d.scratch;
        Ps2ArmAlu::Decoded alu;
        if (!Ps2ArmAlu::decode(d.normalized, &alu)) return Decoded();
        d.kind = ALU_PC; d.terminal = rdPc; d.regShift = shiftReg;
        d.cycles = 1 + (shiftReg ? 1 : 0) + (rdPc ? 2 : 0);
    }
    return d;
}
template<class Read>
unsigned execute(const Decoded &d, uint32_t pc, uint32_t *r, uint32_t &cpsr,
    uint32_t &nextPc, bool arm7, Read read)
{
    if (!d.kind) return 0;
    if (!Ps2ArmAlu::conditionPassed(d.cond, cpsr)) return 1;
    if (d.kind == ADR) r[d.rd] = d.add ? pc + 8 + d.offset : pc + 8 - d.offset;
    else if (d.kind == MOV_FROM_PC) r[d.rd] = pc + 8;
    else if (d.kind == MOV_TO_PC) nextPc = r[d.rm] & ~3u;
    else if (d.kind == ALU_PC)
    {
        uint32_t local[16] = {};
        for (unsigned i = 0; i < 15; ++i)
            if (d.reads & (1u << i)) local[i] = r[i];
        local[d.scratch] = pc + (d.regShift ? 12u : 8u);
        if (!Ps2ArmAlu::execute(d.normalized, local, &cpsr)) return 0;
        if (d.terminal) nextPc = local[d.scratch] & ~3u;
        else if (d.writes) r[d.rd] = local[d.rd];
    }
    else
    {
        uint32_t target = 0;
        const uint32_t base = d.rn == 15 ? pc + 8 : r[d.rn];
        if (d.kind == LDR_PC)
        {
            uint32_t offset = d.offset;
            if (d.regOffset)
            {
                if (d.shiftType == 3 && !d.shiftAmount)
                    offset = (r[d.rm] >> 1) | ((cpsr & 0x20000000u) << 2);
                else if (!Ps2ArmAlu::applyImmediateShift(r[d.rm], d.shiftType,
                    d.shiftAmount, &offset)) return 0;
            }
            uint32_t adjusted = d.add ? base + offset : base - offset;
            uint32_t address = d.pre ? adjusted : base;
            if (!read(address & ~3u, &target)) return 0;
            unsigned rotate = (address & 3u) * 8u;
            if (rotate) target = (target >> rotate) | (target << (32u-rotate));
            if (d.wb) r[d.rn] = adjusted;
        }
        else
        {
            uint32_t bytes = d.count * 4u;
            uint32_t address = d.add ? base + (d.pre ? 4 : 0)
                : base - bytes + (d.pre ? 0 : 4);
            // Gather all values first: an unmapped word leaves every guest
            // register unchanged and the interpreter handles the whole op.
            uint32_t loaded[16];
            for (unsigned i = 0; i < 16; ++i)
                if (d.list & (1u << i))
                {
                    if (!read(address & ~3u, &loaded[i])) return 0;
                    address += 4;
                }
            for (unsigned i = 0; i < 15; ++i)
                if (d.list & (1u << i)) r[i] = loaded[i];
            if (d.wb) r[d.rn] = d.add ? base + bytes : base - bytes;
            target = loaded[15];
        }
        if (!arm7 && (target & 1u)) cpsr |= 32u;
        nextPc = target & ((cpsr & 32u) ? ~1u : ~3u);
    }
    return d.cycles;
}
}
#endif
