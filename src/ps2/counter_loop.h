#ifndef NOODS_COUNTER_LOOP_H
#define NOODS_COUNTER_LOOP_H
#include "arm_alu.h"
#include "thumb_alu.h"
#include <algorithm>

namespace CounterLoop
{
struct Decoded
{
    bool valid = false, counted = false, add = false;
    uint8_t reg = 0, condition = 0, stride = 4, rn = 0, rm = 0;
    bool immediate = false;
    uint32_t opcode = 0;
};

inline Decoded decodeAlu(uint32_t opcode, uint8_t condition, unsigned stride)
{
    Decoded result;
    Ps2ArmAlu::Decoded d;
    if (!Ps2ArmAlu::decode(opcode, &d) || d.condition != 14 ||
        !d.setFlags || d.rn >= 15 || d.registerShift ||
        (!d.immediate && d.rm >= 15)) return result;
    // Invariant comparisons may only consume stable register inputs.
    // RRX would feed the prior carry back into the comparison.
    if (!d.immediate && d.shiftType == 3 && !d.shiftAmount) return result;
    if (!d.writesResult && d.operation >= 8 && d.operation <= 11)
        result.valid = true;
    else if (d.immediate && d.immediateValue == 1 && d.rd == d.rn &&
        (d.operation == 2 || d.operation == 4) && condition == 1)
    {
        result.valid = result.counted = true;
        result.add = d.operation == 4;
        result.reg = d.rd;
    }
    result.opcode = opcode;
    result.rn=d.rn; result.rm=d.rm; result.immediate=d.immediate;
    result.condition = condition;
    result.stride = stride;
    return result;
}

inline Decoded decode(const uint32_t *ops, unsigned count, uint32_t pc)
{
    Ps2ArmAlu::DecodedBranch b;
    if (count != 2 || !Ps2ArmAlu::decodeBranch(ops[1], &b) ||
        b.link || b.condition >= 14 || pc + 12u + uint32_t(b.offset) != pc)
        return {};
    return decodeAlu(ops[0], b.condition, 4);
}
inline Decoded decode(const uint16_t *ops, unsigned count, uint32_t pc)
{
    Ps2Thumb::Decoded a,b;
    if (count != 2 || !Ps2Thumb::decode(ops[0],pc,&a) ||
        !Ps2Thumb::decode(ops[1],pc+2,&b) || a.kind != Ps2Thumb::ARM_ALU ||
        b.kind != Ps2Thumb::CONDITIONAL_BRANCH || b.target != pc)
        return {};
    return decodeAlu(a.armOpcode,b.condition,2);
}

inline unsigned run(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, uint32_t &nextPc, uint32_t &cycles, uint32_t budget)
{
    if (!d.valid || !budget) return 0;
    unsigned taken = 0;
    bool exit = false, prefix = false;
    if (d.counted)
    {
        const uint32_t initial = r[d.reg];
        const uint64_t distance = d.add ? (uint64_t(1)<<32)-initial :
            (initial ? uint64_t(initial) : (uint64_t(1)<<32));
        taken = unsigned(std::min<uint64_t>(distance-1,std::min<uint32_t>(budget/4u,256u)));
        const unsigned remaining = budget-taken*4;
        exit = uint64_t(taken)+1 == distance && remaining >= 2 && taken < 256;
        prefix = !exit && remaining >= 1 && taken < 256;
        // Reconstruct the last arithmetic operation to get all four flags,
        // even when the counted loop crosses signed/unsigned wraparound.
        const unsigned iterations = taken + (exit || prefix);
        const uint32_t previous=d.add ? initial+iterations-1u : initial-iterations+1u;
        const uint32_t result=r[d.reg]=d.add ? previous+1u : previous-1u;
        const bool carry=d.add ? previous==0xFFFFFFFFu : previous!=0u;
        const bool overflow=d.add ? previous==0x7FFFFFFFu : previous==0x80000000u;
        cpsr=(cpsr&0x0FFFFFFFu)|(result&0x80000000u)|
            (!result?0x40000000u:0u)|(carry?0x20000000u:0u)|
            (overflow?0x10000000u:0u);
    }
    else
    {
        Ps2ArmAlu::execute(d.opcode,r,&cpsr);
        if (Ps2ArmAlu::conditionPassed(d.condition,cpsr))
        {
            taken = std::min<uint32_t>(budget/4u,256u);
            prefix = taken < 256 && budget-taken*4 >= 1;
        }
        else { exit = budget >= 2; prefix = !exit; }
    }
    cycles = taken*4 + (exit ? 2 : prefix ? 1 : 0);
    nextPc = pc + (exit ? 2*d.stride : prefix ? d.stride : 0);
    return taken*2 + (exit ? 2 : prefix ? 1 : 0);
}
// A stopped branch uses the live flags, not a replay of the preceding ALU.
inline unsigned runFrom(const Decoded &d, uint32_t *r, uint32_t &cpsr,
    uint32_t pc, unsigned entry, uint32_t &nextPc, uint32_t &cycles, uint32_t budget)
{
    if (!entry) return run(d,r,cpsr,pc,nextPc,cycles,budget);
    if (!d.valid || entry != 1 || !budget) return 0;
    const bool taken = Ps2ArmAlu::conditionPassed(d.condition,cpsr);
    const unsigned cost = taken ? 3u : 1u;
    if (budget < cost) return 0;
    cycles = cost;
    nextPc = taken ? pc : pc + 2*d.stride;
    if (!taken || budget == cost) return 1;
    uint32_t extra=0, next=pc;
    const unsigned n=run(d,r,cpsr,pc,next,extra,budget-cost);
    if (n) { cycles+=extra; nextPc=next; }
    return 1+n;
}

inline bool isBackBranch(uint32_t op, bool thumb)
{
    if (thumb) return (op & 0xF0FFu) == 0xD0FDu && ((op >> 8)&15u) < 14u;
    return (op & 0x0FFFFFFFu) == 0x0AFFFFFDu && (op >> 28) < 14u;
}

}
#endif
