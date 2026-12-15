#ifndef NOODS_ARM9_POLL_LOOP_H
#define NOODS_ARM9_POLL_LOOP_H
#include "arm_alu.h"

namespace Arm9PollLoop
{
struct Decoded
{
    bool valid = false;
    uint8_t base = 0, result = 0, condition = 0;
    uint32_t opcode = 0;
    uint16_t offset = 0;
    bool add = true;
};

inline Decoded decode(const uint32_t *ops, unsigned count, uint32_t pc)
{
    Decoded d;
    if (!ops || count != 3) return d;
    Ps2ArmAlu::DecodedHalfwordTransfer load;
    Ps2ArmAlu::Decoded alu;
    Ps2ArmAlu::DecodedBranch branch;
    if (!Ps2ArmAlu::decodeHalfwordTransfer(ops[0], &load) ||
        !Ps2ArmAlu::decode(ops[1], &alu) ||
        !Ps2ArmAlu::decodeBranch(ops[2], &branch) ||
        !load.load || load.signedLoad || !load.immediate ||
        !load.preIndex || load.writeBack || load.condition != 14 ||
        load.rn == load.rd || load.rn >= 15 || load.rd >= 15 ||
        alu.condition != 14 || !alu.setFlags ||
        (alu.operation != 0 && (alu.operation < 8 || alu.operation > 11)) ||
        alu.registerShift || alu.rn != load.rd ||
        (alu.writesResult && alu.rd != load.rd) ||
        (!alu.immediate && (alu.rm == load.rd || alu.rm >= 15 ||
            (alu.shiftType == 3 && !alu.shiftAmount))) ||
        branch.condition >= 14 || branch.link ||
        pc + 16u + static_cast<uint32_t>(branch.offset) != pc)
        return d;
    d.valid = true; d.base = load.rn; d.result = load.rd; d.opcode = ops[1];
    d.offset = load.immediateOffset; d.add = load.addOffset;
    d.condition = branch.condition;
    return d;
}

// Fast decode of the common LDRH immediate / ANDS register / BNE
// shape. No PC-relative access, shifting, writeback or mutable inputs.
inline Decoded decodeSimpleAnd(uint32_t load, uint32_t alu, uint32_t branch)
{
    Decoded d;
    if ((load & 0xFF7000F0u) != 0xE15000B0u ||
        (alu & 0xFFF00FF0u) != 0xE0100000u || branch != 0x1AFFFFFCu)
        return d;
    d.base = (load >> 16) & 15;
    d.result = (load >> 12) & 15;
    const unsigned rm = alu & 15;
    if (d.base == 15 || d.result == 15 || rm == 15 ||
        d.base == d.result || rm == d.result ||
        ((alu >> 16) & 15) != d.result || ((alu >> 12) & 15) != d.result)
        return {};
    d.valid = true; d.opcode = alu; d.condition = 1;
    d.offset = ((load >> 4) & 0xF0u) | (load & 15u);
    d.add = (load & 0x00800000u) != 0;
    return d;
}

// The same validated ANDS shortcut applies when the scheduler resumes at
// the middle of a polling loop. Avoid decoding the ARM instruction again.
inline void applyTest(const Decoded &d, uint32_t *r, uint32_t &cpsr)
{
    if ((d.opcode & 0xFFF00FF0u) == 0xE0100000u)
    {
        const uint32_t result = r[d.result] & r[d.opcode & 15u];
        r[d.result] = result;
        cpsr = (cpsr & 0x3FFFFFFFu) | (result & 0x80000000u) |
            (!result ? 0x40000000u : 0u);
    }
    else Ps2ArmAlu::execute(d.opcode,r,&cpsr);
}

inline bool branchTaken(const Decoded &d, uint32_t cpsr)
{
    if (d.condition == 1) return !(cpsr & 0x40000000u);
    if (d.condition == 0) return (cpsr & 0x40000000u) != 0;
    return Ps2ArmAlu::conditionPassed(d.condition,cpsr);
}

template<bool Arm7 = false, typename Read>
unsigned run(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, uint32_t &nextPc, uint32_t &cycles, uint32_t budget, Read read)
{
    constexpr unsigned loadCost = Arm7 ? 3u : 1u;
    constexpr unsigned testCost = loadCost + 1u;
    constexpr unsigned loopCost = testCost + 3u;
    if (!d.valid || budget < loadCost) return 0;
    const uint32_t address = d.add ? r[d.base] + d.offset : r[d.base] - d.offset;
    uint16_t half;
    if (!read(address & ~1u, &half)) return 0;
    const uint32_t raw = Arm7 && (address & 1u)
        ? (uint32_t(half) << 24) | (half >> 8) : half;
    r[d.result] = raw;
    if (budget < testCost)
    {
        nextPc = pc + 4u;
        cycles = loadCost;
        return 1;
    }
    applyTest(d,r,cpsr);
    const bool taken = branchTaken(d,cpsr);
    // Every repeated RAM read is invariant within this scheduling slot.
    // Bound the work and retain even a load-only trailing prefix.
    unsigned iterations = taken ? budget / loopCost :
        (budget >= testCost + 1u ? 1u : 0u);
    if (iterations > 256u) iterations = 256u;
    cycles = iterations * (taken ? loopCost : testCost + 1u);
    unsigned guest = iterations * 3u;
    nextPc = taken ? pc : pc + 12u;
    if (!taken && iterations) return guest;
    if (iterations == 256u) return guest;
    if (budget - cycles >= testCost)
    {
        cycles += testCost; guest += 2; nextPc = pc + 8u;
    }
    else if (budget - cycles >= loadCost)
    {
        r[d.result] = raw; // flags still belong to the previous iteration
        cycles += loadCost; ++guest; nextPc = pc + 4u;
    }
    return guest;
}
// Resume a validated loop at ANDS or Bcc, as happens when a previous
// scheduler slot consumed the load/test prefix. The pending flags/value
// are architectural state, not a new RAM read. Only after a taken branch
// may the ordinary loop helper read RAM again.
template<bool Arm7 = false, typename Read>
unsigned runFrom(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, unsigned entry, uint32_t &nextPc, uint32_t &cycles,
    uint32_t budget, Read read)
{
    if (!entry) return run<Arm7>(d,r,cpsr,pc,nextPc,cycles,budget,read);
    if (!d.valid || entry > 2 || !budget) return 0;
    unsigned guest = 0;
    cycles = 0;
    nextPc = pc + entry * 4u;
    if (entry == 1)
    {
        applyTest(d,r,cpsr);
        ++guest; ++cycles; nextPc = pc + 8u;
    }
    const bool taken = branchTaken(d,cpsr);
    const unsigned branchCost = taken ? 3u : 1u;
    if (budget - cycles < branchCost) return guest;
    ++guest; cycles += branchCost; nextPc = taken ? pc : pc + 12u;
    if (taken && budget - cycles >= (Arm7 ? 3u : 1u))
    {
        uint32_t extra = 0, next = pc;
        const unsigned n = run<Arm7>(d,r,cpsr,pc,next,extra,budget-cycles,read);
        if (n) { guest += n; cycles += extra; nextPc = next; }
    }
    return guest;
}

}
#endif
