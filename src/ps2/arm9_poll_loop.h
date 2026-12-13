#ifndef NOODS_ARM9_POLL_LOOP_H
#define NOODS_ARM9_POLL_LOOP_H
#include "arm_alu.h"

namespace Arm9PollLoop
{
struct Decoded
{
    bool valid = false;
    uint8_t base = 0, result = 0, mask = 0;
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
        alu.condition != 14 || alu.operation != 0 || !alu.setFlags ||
        alu.immediate || alu.registerShift || alu.shiftType || alu.shiftAmount ||
        alu.rn != load.rd || alu.rd != load.rd || alu.rm == load.rd ||
        alu.rm >= 15 || branch.condition != 1 || branch.link ||
        pc + 16u + static_cast<uint32_t>(branch.offset) != pc)
        return d;
    d.valid = true; d.base = load.rn; d.result = load.rd; d.mask = alu.rm;
    d.offset = load.immediateOffset; d.add = load.addOffset;
    return d;
}

template<typename Read>
unsigned run(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, uint32_t &nextPc, uint32_t &cycles, uint32_t budget, Read read)
{
    if (!d.valid || budget < 3) return 0;
    const uint32_t address = d.add ? r[d.base] + d.offset : r[d.base] - d.offset;
    uint16_t half;
    if (!read(address & ~1u, &half)) return 0;
    const uint32_t value = half & r[d.mask];
    // LDRH and ANDS take one cycle each; BNE takes three when taken,
    // one otherwise. All inputs are invariant within this scheduler slot.
    uint32_t iterations = value ? budget / 5u : 1u;
    if (!iterations) return 0;
    if (iterations > 64) iterations = 64;
    r[d.result] = value;
    // LSL #0 preserves carry, and logical operations preserve overflow.
    cpsr = (cpsr & ~0xC0000000u) | (value ? 0u : 0x40000000u);
    nextPc = value ? pc : pc + 12u;
    cycles = value ? iterations * 5u : 3u;
    return iterations * 3u;
}
}
#endif
