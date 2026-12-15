#ifndef CPU_BACKEND_H
#define CPU_BACKEND_H

#include <cstdint>

#include "interpreter.h"

// Block backends use this sentinel when a hot PC has failed a permanent
// compile/state/differential gate. It is deliberately far outside any valid
// cycle requirement so Core can evict the filter entry immediately.
constexpr int ARM9_BLOCK_RUNNER_PERMANENT_REJECT = -0x40000000;
// Frame quota exhausted: keep the hot PC, but retry next frame.
constexpr int ARM9_BLOCK_RUNNER_FRAME_DEFER = -0x40000001;

// Architecture-neutral access layer for alternative CPU execution engines.
// It intentionally exposes only the active ARM register bank and calls back
// into Interpreter for CPSR/pipeline transitions, so backends do not duplicate
// ARM mode banking or interrupt semantics.
class CpuBackendAccess
{
    public:
        static bool isArm9(const Interpreter &cpu)
        {
            return cpu.cpu == 0;
        }

        static bool isThumb(const Interpreter &cpu)
        {
            return (cpu.cpsr & BIT(5)) != 0;
        }

        static uint32_t readCpsr(const Interpreter &cpu)
        {
            return cpu.cpsr;
        }

        static bool readSpsr(const Interpreter &cpu, uint32_t &value)
        {
            value = cpu.spsr ? *cpu.spsr : 0;
            return cpu.spsr != nullptr;
        }

        static void writeSpsr(Interpreter &cpu, uint32_t value)
        {
            if (cpu.spsr) *cpu.spsr = value;
        }

        static Core *getCore(const Interpreter &cpu) { return cpu.core; }

        static uint32_t readReg(const Interpreter &cpu, int index)
        {
            return *cpu.registers[index & 15];
        }

        static void writeReg(Interpreter &cpu, int index, uint32_t value)
        {
            *cpu.registers[index & 15] = value;
        }

        // Address of pipeline[0], i.e. the next instruction that runOpcode()
        // would execute at a scheduler boundary.
        static uint32_t nextInstructionAddress(const Interpreter &cpu)
        {
            uint32_t pc = cpu.registersUsr[15];
            return pc - ((cpu.cpsr & BIT(5)) ? 2u : 4u);
        }

        static uint32_t pipelineOpcode(const Interpreter &cpu, int slot)
        {
            return cpu.pipeline[slot & 1];
        }

        // A validated pair of ARM self-branches has no architectural
        // writes. Preserve instruction/class totals; there were no actual
        // interpreter fetches or hot-PC samples for the batched instructions.
        static void accountIdleBranches(Interpreter &cpu, uint32_t count)
        {
#ifdef NOODS_PROFILE
            if (cpu.profileEnabled)
            {
                cpu.profile.instructions += count;
                cpu.profile.armInstructions += count;
                cpu.profile.armClass[3] += count;
            }
#else
            (void)cpu; (void)count;
#endif
        }

        // Restore an ALU/branch differential-test snapshot exactly. This is
        // intentionally raw: callers must only use it when the tested block
        // cannot change CPU mode, banked registers, memory or exceptions.
        static void restoreStraightLineState(Interpreter &cpu,
            const uint32_t regs[16], uint32_t cpsr,
            uint32_t pipeline0, uint32_t pipeline1)
        {
            cpu.cpsr = cpsr;
            for (int i = 0; i < 16; i++)
                *cpu.registers[i] = regs[i];
            cpu.pipeline[0] = pipeline0;
            cpu.pipeline[1] = pipeline1;
        }

        // Commit a generated block without replaying Interpreter::runOpcode().
        // The current R5900 backend may update NZCV/T, but it must not change
        // the privileged CPU mode or banked-register selection.
        static bool commitBlockState(Interpreter &cpu, const uint32_t regs[16],
            uint16_t writeMask, uint32_t cpsr, uint32_t nextPc)
        {
            if (!regs || ((cpsr ^ cpu.cpsr) & 0x1Fu))
                return false;

            // Commit only architectural registers the generated block can
            // change. Conditional destinations are included in writeMask and
            // were initialized from live state before execution, so a failed
            // condition still preserves their original values exactly.
            for (uint32_t mask = writeMask & 0x7FFFu; mask; mask &= mask - 1u)
            {
                const unsigned i = __builtin_ctz(mask);
                *cpu.registers[i] = regs[i];
            }

            // BX may change T even when no ALU flags are written, so commit the
            // complete CPSR after the privileged-mode check above.
            cpu.cpsr = cpsr;
            cpu.registersUsr[15] = nextPc;
            cpu.flushPipeline();
            return true;
        }

        static bool commitBlockState(Interpreter &cpu, const uint32_t regs[16],
            uint32_t cpsr, uint32_t nextPc)
        {
            return commitBlockState(cpu, regs, 0x7FFFu, cpsr, nextPc);
        }

    private:
        // The short native paths commonly commit no registers, one, or two.
        // Validate the complete write set before modifying architectural
        // state, so a malformed suffix cannot leave a partial commit.
        static bool commitSparseRegisters(Interpreter &cpu,
            const uint32_t regs[16], const uint8_t *indices, uint8_t count)
        {
            switch (count)
            {
                case 0: return true;
                case 1:
                {
                    const unsigned a = indices[0];
                    if (a >= 15) return false;
                    *cpu.registers[a] = regs[a];
                    return true;
                }
                case 2:
                {
                    const unsigned a = indices[0], b = indices[1];
                    if (a >= 15 || b >= 15) return false;
                    *cpu.registers[a] = regs[a];
                    *cpu.registers[b] = regs[b];
                    return true;
                }
                default:
                    for (unsigned i = 0; i < count; ++i)
                        if (indices[i] >= 15) return false;
                    for (unsigned i = 0; i < count; ++i)
                    {
                        const unsigned r = indices[i];
                        *cpu.registers[r] = regs[r];
                    }
                    return true;
            }
        }

    public:
        // Fast path for JIT blocks whose architectural write set was already
        // decoded at compile time. Avoid scanning all 15 ARM GPRs on every
        // short hot-block commit.
        static bool commitBlockStateSparse(Interpreter &cpu,
            const uint32_t regs[16], const uint8_t *writeRegs,
            uint8_t writeRegCount, uint32_t cpsr, uint32_t nextPc)
        {
            if (!regs || (writeRegCount && !writeRegs) ||
                ((cpsr ^ cpu.cpsr) & 0x1Fu))
                return false;

            if (!commitSparseRegisters(cpu, regs, writeRegs, writeRegCount))
                return false;

            cpu.cpsr = cpsr;
            cpu.registersUsr[15] = nextPc;
            if (!cpu.refillPipelineDirect())
                cpu.flushPipeline();
            return true;
        }

        // Verified ARM/Thumb entry opcodes can replace a pipeline refill.
        // Callers must validate the bytes and exclude overlapping stores.
        static bool commitBlockStateSparseKnownPipeline(Interpreter &cpu,
            const uint32_t regs[16], const uint8_t *writeRegs,
            uint8_t writeRegCount, uint32_t cpsr, uint32_t nextPc,
            uint32_t opcode0, uint32_t opcode1)
        {
            if (!regs || (writeRegCount && !writeRegs) ||
                ((cpsr ^ cpu.cpsr) & 0x1Fu))
                return false;

            if (!commitSparseRegisters(cpu, regs, writeRegs, writeRegCount))
                return false;

            const bool thumb = (cpsr & BIT(5)) != 0;
            const uint32_t width = thumb ? 2u : 4u;
            const uint32_t pc = nextPc & ~(width - 1u);
            cpu.cpsr = cpsr;
            cpu.registersUsr[15] = pc + width;
            cpu.pipeline[0] = thumb ? (opcode0 & 0xFFFFu) : opcode0;
            cpu.pipeline[1] = thumb ? (opcode1 & 0xFFFFu) : opcode1;
            return true;
        }

        static void writeCpsr(Interpreter &cpu, uint32_t value, bool save = false)
        {
            cpu.setCpsr(value, save);
        }

        static void branchTo(Interpreter &cpu, uint32_t address, bool thumb)
        {
            uint32_t cpsr = cpu.cpsr;
            if (thumb) cpsr |= BIT(5);
            else       cpsr &= ~BIT(5);

            cpu.setCpsr(cpsr);
            cpu.registersUsr[15] = address;
            cpu.flushPipeline();
        }

        static void refillPipeline(Interpreter &cpu)
        {
            cpu.flushPipeline();
        }
};

#endif
