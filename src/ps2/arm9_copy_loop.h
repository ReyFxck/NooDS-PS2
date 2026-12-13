#ifndef NOODS_ARM9_COPY_LOOP_H
#define NOODS_ARM9_COPY_LOOP_H
#include "arm_alu.h"

// A generic four-instruction ARM copy loop, independent of guest addresses
// or game names. Every completed iteration performs the real load, store,
// register writebacks, flags and branch timing. Callbacks restrict accesses
// to direct memory and allow the live executor to retain its rollback journal.
namespace Arm9CopyLoop
{
struct Decoded
{
    uint8_t compareLeft = 0, compareRight = 0;
    uint8_t source = 0, destination = 0, value = 0, condition = 0;
    bool valid = false;
};

inline Decoded decode(const uint32_t *ops, unsigned count, uint32_t pc)
{
    Decoded d;
    if (count != 4 || (ops[0] & 0xFFF0FFF0u) != 0xE1500000u)
        return d; // CMP Rn,Rm, without shift
    Ps2ArmAlu::DecodedSingleBlockTransfer load, store;
    Ps2ArmAlu::DecodedBranch branch;
    if (!Ps2ArmAlu::decodeSingleBlockTransfer(ops[1], &load) ||
        !Ps2ArmAlu::decodeSingleBlockTransfer(ops[2], &store) ||
        !Ps2ArmAlu::decodeBranch(ops[3], &branch) ||
        !load.load || store.load || !load.writeBack || !store.writeBack ||
        load.reg != store.reg || load.rn == store.rn ||
        load.reg == load.rn || load.reg == store.rn ||
        branch.link || load.condition >= 14 ||
        load.condition != store.condition || load.condition != branch.condition ||
        pc + 20u + static_cast<uint32_t>(branch.offset) != pc)
        return d;
    d.compareLeft = (ops[0] >> 16) & 15;
    d.compareRight = ops[0] & 15;
    if (d.compareLeft == 15 || d.compareRight == 15) return d;
    d.source = load.rn; d.destination = store.rn; d.value = load.reg;
    d.condition = load.condition; d.valid = true;
    return d;
}

inline uint32_t compare(uint32_t a, uint32_t b, uint32_t cpsr)
{
    uint32_t r = a - b;
    return (cpsr & 0x0FFFFFFFu) | (r & 0x80000000u) |
        (r == 0 ? 0x40000000u : 0u) |
        (a >= b ? 0x20000000u : 0u) |
        (((a ^ b) & (a ^ r)) >> 3 & 0x10000000u);
}

template<class Read, class Write, class Stop>
unsigned run(const Decoded &d, uint32_t *r, uint32_t &cpsr, uint32_t pc,
    uint32_t &nextPc, uint32_t &cycles, unsigned budget, unsigned maxStores,
    Read read, Write write, Stop stop, bool allowPrefix = false)
{
    unsigned instructions = 0;
    for (;;)
    {
        const uint32_t flags = compare(r[d.compareLeft], r[d.compareRight], cpsr);
        bool taken = Ps2ArmAlu::conditionPassed(d.condition, flags);
        const unsigned cost = taken ? 8u : 4u;
        if (cycles > budget) break;
        const unsigned remaining = budget - cycles;
        if (cost > remaining)
        {
            // A scheduler slot may end between CMP, LDM, STM and B.
            // Execute only a real instruction prefix, then refill at its
            // precise PC. Keep the full-iteration mode for the live gate.
            if (!allowPrefix || remaining < 2) break;
            unsigned prefix = 1;
            unsigned prefixCycles = 1;
            if (!taken)
            {
                prefix = remaining; // each condition-failed op costs 1
                prefixCycles = remaining;
            }
            else if (remaining >= 3)
            {
                uint32_t value;
                if (!read(r[d.source], &value)) break;
                // Complete the load even if a store cannot fit or qualify.
                // The interpreter can resume at STM with the loaded value.
                r[d.value] = value;
                r[d.source] += 4;
                prefix = 2;
                prefixCycles = 3;
                if (remaining >= 5 && maxStores && !stop(r[d.destination]) &&
                    write(r[d.destination], value))
                {
                    r[d.destination] += 4;
                    prefix = 3;
                    prefixCycles = 5;
                }
            }
            cpsr = flags;
            cycles += prefixCycles;
            instructions += prefix;
            nextPc = pc + prefix * 4;
            break;
        }
        if (taken)
        {
            if (!maxStores || stop(r[d.destination])) break;
            uint32_t value;
            if (!read(r[d.source], &value) || !write(r[d.destination], value))
                break; // current iteration did not change architectural state
            r[d.value] = value;
            r[d.source] += 4;
            r[d.destination] += 4;
            --maxStores;
        }
        cpsr = flags;
        cycles += cost;
        instructions += 4;
        nextPc = taken ? pc : pc + 16u;
        if (!taken) break;
    }
    return instructions;
}
}
#endif
