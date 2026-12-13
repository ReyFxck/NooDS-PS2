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

template<typename Read>
unsigned run(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, uint32_t &nextPc, uint32_t &cycles, uint32_t budget, Read read)
{
    if (!d.valid || budget < 2) return 0;
    const uint32_t address = d.add ? r[d.base] + d.offset : r[d.base] - d.offset;
    uint16_t half;
    if (!read(address & ~1u, &half)) return 0;
    r[d.result] = half;
    Ps2ArmAlu::execute(d.opcode, r, &cpsr);
    const bool taken = Ps2ArmAlu::conditionPassed(d.condition, cpsr);
    // LDRH and ANDS take one cycle each; BNE takes three when taken,
    // one otherwise. All inputs are invariant within this scheduler slot.
    uint32_t iterations = taken ? budget / 5u : (budget >= 3u ? 1u : 0u);
    // If the branch cannot fit, execute only LDRH/ANDS and resume at BNE.
    // After complete taken iterations we can also use a two-cycle tail.
    const bool prefix = taken ? (iterations < 64u && budget % 5u >= 2u)
                              : (iterations == 0u);
    if (iterations > 64) iterations = 64;
    nextPc = prefix ? pc + 8u : (taken ? pc : pc + 12u);
    cycles = iterations * (taken ? 5u : 3u) + (prefix ? 2u : 0u);
    return iterations * 3u + (prefix ? 2u : 0u);
}
}
#endif
