/*
    Copyright 2019-2021 Hydr8gon

    This file is part of NooDS.

    NooDS is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    NooDS is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with NooDS. If not, see <https://www.gnu.org/licenses/>.
*/

#include "interpreter.h"

#include <cstring>

#include "interpreter_alu.h"
#include "interpreter_branch.h"
#include "interpreter_transfer.h"

// Precomputed ARM condition evaluations; index bits 7-4 are condition code, bits 3-0 are NZCV
const uint8_t Interpreter::condition[] =
{
    0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, // EQ
    1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0, // NE
    0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, // CS
    1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, // CC
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, // MI
    1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, // PL
    0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, // VS
    1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, // VC
    0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, // HI
    1, 1, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 1, 1, // LS
    1, 0, 1, 0, 1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 0, 1, // GE
    0, 1, 0, 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1, 0, // LT
    1, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, // GT
    0, 1, 0, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 1, 1, 1, // LE
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // AL
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2  // Reserved
};

Interpreter::Interpreter(Core *core, bool cpu): core(core), cpu(cpu)
{
    for (int i = 0; i < 16; i++)
        registers[i] = &registersUsr[i];

    // Prepare tasks to be used with the scheduler
    interruptTask = std::bind(&Interpreter::interrupt, this);
}

void Interpreter::init()
{
    // Prepare to boot the BIOS
    setCpsr(0x000000D3); // Supervisor, interrupts off
    registersUsr[15] = (cpu == 0) ? 0xFFFF0000 : 0x00000000;
    flushPipeline();

    // Reset the registers
    ime = 0;
    ie = irf = 0;
    postFlg = 0;
}

void Interpreter::directBoot()
{
    uint32_t entryAddr;

    // Prepare to directly boot an NDS ROM
    if (cpu == 0) // ARM9
    {
        entryAddr = core->memory.read<uint32_t>(0, 0x27FFE24);
        registersUsr[13] = 0x03002F7C;
        registersIrq[0]  = 0x03003F80;
        registersSvc[0]  = 0x03003FC0;
    }
    else // ARM7
    {
        entryAddr = core->memory.read<uint32_t>(0, 0x27FFE34);
        registersUsr[13] = 0x0380FD80;
        registersIrq[0]  = 0x0380FF80;
        registersSvc[0]  = 0x0380FFC0;
    }

    setCpsr(0x000000DF); // System, interrupts off
    registersUsr[12] = entryAddr;
    registersUsr[14] = entryAddr;
    registersUsr[15] = entryAddr;
    flushPipeline();
}

int Interpreter::runOpcode()
{
#ifdef NOODS_PROFILE
    Memory::ProfileCpuScope memoryProfileScope(core->memory, cpu);
#endif

    // Push the next opcode through the pipeline
    uint32_t opcode = pipeline[0];

#ifdef NOODS_PROFILE
    if (profileEnabled)
    {
        bool thumb = (cpsr & BIT(5)) != 0;
        uint32_t pc = *registers[15] - (thumb ? 2u : 4u);

        profile.instructions++;

        if (thumb)
        {
            profile.thumbInstructions++;
            uint32_t group = (opcode >> 12) & 0xF;
            if (group <= 0x4)
                profile.thumbClass[0]++;
            else if (group <= 0x9)
                profile.thumbClass[1]++;
            else if (group <= 0xB)
                profile.thumbClass[2]++;
            else if (group == 0xC)
                profile.thumbClass[3]++;
            else
                profile.thumbClass[4]++;
        }
        else
        {
            profile.armInstructions++;
            uint32_t group = (opcode >> 25) & 0x7;
            bool multiply = (opcode & 0x0FC000F0u) == 0x00000090u ||
                (opcode & 0x0F8000F0u) == 0x00800090u;
            bool extraTransfer = !multiply &&
                (opcode & 0x0E000090u) == 0x00000090u;
            if (extraTransfer)
                profile.armClass[1]++;
            else if (group <= 0x1)
                profile.armClass[0]++;
            else if (group <= 0x3)
                profile.armClass[1]++;
            else if (group == 0x4)
                profile.armClass[2]++;
            else if (group == 0x5)
                profile.armClass[3]++;
            else
                profile.armClass[4]++;
        }

        if ((profile.instructions & 63u) == 0)
        {
            uint32_t index = ((pc >> 1) ^ (pc >> 9) ^ (pc >> 17)) & 0xFF;
            InterpreterHotPc &entry = profile.hotPc[index];

            if (entry.pc == pc)
            {
                entry.samples++;
            }
            else if (entry.samples)
            {
                entry.samples--;
            }
            else
            {
                entry.pc = pc;
                entry.samples = 1;
            }

            // Keep a bounded execution-context snapshot only for the entry
            // that survived the lossy heavy-PC update. This never performs an
            // extra emulated-memory read, so MMIO side effects are impossible.
            if (entry.pc == pc)
            {
                entry.opcode = opcode;
                entry.nextOpcode = pipeline[1];
                entry.cpsr = cpsr;
                entry.nextEventCycles = core->getCyclesUntilNextEvent();
                entry.thumb = thumb;
                entry.memoryAddress = 0xFFFFFFFFu;
                entry.branchTarget = 0xFFFFFFFFu;
                entry.rn = entry.rd = entry.rm = 0xFFu;
                entry.rnValue = entry.rdValue = entry.rmValue = 0;

                if (!thumb)
                {
                    entry.rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
                    entry.rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);
                    entry.rm = static_cast<uint8_t>(opcode & 0xFu);
                    entry.rnValue = (entry.rn == 15) ? pc + 8u : *registers[entry.rn];
                    entry.rdValue = (entry.rd == 15) ? pc + 8u : *registers[entry.rd];
                    entry.rmValue = (entry.rm == 15) ? pc + 8u : *registers[entry.rm];

                    // Direct B/BL target. The sign-extended offset stays in
                    // the safe +/-32 MiB range before multiplication.
                    if (((opcode >> 25) & 0x7u) == 0x5u)
                    {
                        int32_t offset = static_cast<int32_t>(opcode & 0x00FFFFFFu);
                        if (offset & 0x00800000)
                            offset |= static_cast<int32_t>(0xFF000000u);
                        offset *= 4;
                        entry.branchTarget = pc + 8u + static_cast<uint32_t>(offset);
                    }

                    // Exact effective address for immediate-offset ARM
                    // LDR/STR. Register-offset forms are intentionally left
                    // unknown until their barrel-shifter context is decoded.
                    if ((opcode & 0x0C000000u) == 0x04000000u &&
                        !(opcode & BIT(25)))
                    {
                        uint32_t base = entry.rnValue;
                        uint32_t offset = opcode & 0xFFFu;
                        if (opcode & BIT(24)) // pre-indexed
                            base = (opcode & BIT(23)) ? base + offset : base - offset;
                        entry.memoryAddress = base;
                    }
                    else if ((opcode & 0x0E000090u) == 0x00000090u &&
                        (opcode & 0x0FC000F0u) != 0x00000090u &&
                        (opcode & 0x0F8000F0u) != 0x00800090u)
                    {
                        // Halfword/signed transfers encode either an 8-bit
                        // immediate split across two nibbles or a register
                        // offset. Computing the address reads only the saved
                        // register snapshot and never touches MMIO.
                        uint32_t base = entry.rnValue;
                        uint32_t offset = (opcode & BIT(22))
                            ? ((opcode >> 4) & 0xF0u) | (opcode & 0xFu)
                            : entry.rmValue;
                        if (opcode & BIT(24)) // pre-indexed
                            base = (opcode & BIT(23)) ? base + offset : base - offset;
                        entry.memoryAddress = base;
                    }
                    else if (((opcode >> 25) & 0x7u) == 0x4u)
                    {
                        // LDM/STM begins from Rn; detailed transfer bounds can
                        // be reconstructed from the logged register list.
                        entry.memoryAddress = entry.rnValue;
                    }
                }
            }
        }
    }
#endif

    pipeline[0] = pipeline[1];

    // Execute an instruction
    if (cpsr & BIT(5)) // THUMB mode
    {
        // Fill the pipeline, incrementing the program counter
        pipeline[1] = core->memory.fetch<uint16_t>(cpu, *registers[15] += 2);

        // THUMB lookup table, based on the map found at http://imrannazar.com/ARM-Opcode-Map
        // Uses bits 15-8 of an opcode to find the appropriate instruction
        switch ((opcode & 0xFF00) >> 8)
        {
            case 0x00: case 0x01: case 0x02: case 0x03:
            case 0x04: case 0x05: case 0x06: case 0x07:
                return lslImmT(opcode); // LSL Rd,Rs,#i

            case 0x08: case 0x09: case 0x0A: case 0x0B:
            case 0x0C: case 0x0D: case 0x0E: case 0x0F:
                return lsrImmT(opcode); // LSR Rd,Rs,#i

            case 0x10: case 0x11: case 0x12: case 0x13:
            case 0x14: case 0x15: case 0x16: case 0x17:
                return asrImmT(opcode); // ASR Rd,Rs,#i

            case 0x18: case 0x19:
                return addRegT(opcode); // ADD Rd,Rs,Rn

            case 0x1A: case 0x1B:
                return subRegT(opcode); // SUB Rd,Rs,Rn

            case 0x1C: case 0x1D:
                return addImm3T(opcode); // ADD Rd,Rs,#i

            case 0x1E: case 0x1F:
                return subImm3T(opcode); // SUB Rd,Rs,#i

            case 0x20: case 0x21: case 0x22: case 0x23:
            case 0x24: case 0x25: case 0x26: case 0x27:
                return movImm8T(opcode); // MOV Rd,#i

            case 0x28: case 0x29: case 0x2A: case 0x2B:
            case 0x2C: case 0x2D: case 0x2E: case 0x2F:
                return cmpImm8T(opcode); // CMP Rd,#i

            case 0x30: case 0x31: case 0x32: case 0x33:
            case 0x34: case 0x35: case 0x36: case 0x37:
                return addImm8T(opcode); // ADD Rd,#i

            case 0x38: case 0x39: case 0x3A: case 0x3B:
            case 0x3C: case 0x3D: case 0x3E: case 0x3F:
                return subImm8T(opcode); // SUB Rd,#i

            case 0x40:
                switch ((opcode & 0x00C0) >> 6)
                {
                    case 0:  return andDpT(opcode); // AND Rd,Rs
                    case 1:  return eorDpT(opcode); // EOR Rd,Rs
                    case 2:  return lslDpT(opcode); // LSL Rd,Rs
                    default: return lsrDpT(opcode); // LSR Rd,Rs
                }

            case 0x41:
                switch ((opcode & 0x00C0) >> 6)
                {
                    case 0:  return asrDpT(opcode); // ASR Rd,Rs
                    case 1:  return adcDpT(opcode); // ADC Rd,Rs
                    case 2:  return sbcDpT(opcode); // SBC Rd,Rs
                    default: return rorDpT(opcode); // ROR Rd,Rs
                }

            case 0x42:
                switch ((opcode & 0x00C0) >> 6)
                {
                    case 0:  return tstDpT(opcode); // TST Rd,Rs
                    case 1:  return negDpT(opcode); // NEG Rd,Rs
                    case 2:  return cmpDpT(opcode); // CMP Rd,Rs
                    default: return cmnDpT(opcode); // CMN Rd,Rs
                }

            case 0x43:
                switch ((opcode & 0x00C0) >> 6)
                {
                    case 0:  return orrDpT(opcode); // ORR Rd,Rs
                    case 1:  return mulDpT(opcode); // MUL Rd,Rs
                    case 2:  return bicDpT(opcode); // BIC Rd,Rs
                    default: return mvnDpT(opcode); // MVN Rd,Rs
                }

            case 0x44:
                return addHT(opcode); // ADD Rd,Rs

            case 0x45:
                return cmpHT(opcode); // CMP Rd,Rs

            case 0x46:
                return movHT(opcode); // MOV Rd,Rs

            case 0x47:
                if (opcode & BIT(7))
                    return blxRegT(opcode); // BLX Rs
                else
                    return bxRegT(opcode); // BX Rs

            case 0x48: case 0x49: case 0x4A: case 0x4B:
            case 0x4C: case 0x4D: case 0x4E: case 0x4F:
                return ldrPcT(opcode); // LDR Rd,[PC,#i]

            case 0x50: case 0x51:
                return strRegT(opcode); // STR Rd,[Rb,Ro]

            case 0x52: case 0x53:
                return strhRegT(opcode); // STRH Rd,[Rb,Ro]

            case 0x54: case 0x55:
                return strbRegT(opcode); // STRB Rd,[Rb,Ro]

            case 0x56: case 0x57:
                return ldrsbRegT(opcode); // LDRSB Rd,[Rb,Ro]

            case 0x58: case 0x59:
                return ldrRegT(opcode); // LDR Rd,[Rb,Ro]

            case 0x5A: case 0x5B:
                return ldrhRegT(opcode); // LDRH Rd,[Rb,Ro]

            case 0x5C: case 0x5D:
                return ldrbRegT(opcode); // LDRB Rd,[Rb,Ro]

            case 0x5E: case 0x5F:
                return ldrshRegT(opcode); // LDRSH Rd,[Rb,Ro]

            case 0x60: case 0x61: case 0x62: case 0x63:
            case 0x64: case 0x65: case 0x66: case 0x67:
                return strImm5T(opcode); // STR Rd,[Rb,#i]

            case 0x68: case 0x69: case 0x6A: case 0x6B:
            case 0x6C: case 0x6D: case 0x6E: case 0x6F:
                return ldrImm5T(opcode); // LDR Rd,[Rb,#i]

            case 0x70: case 0x71: case 0x72: case 0x73:
            case 0x74: case 0x75: case 0x76: case 0x77:
                return strbImm5T(opcode); // STRB Rd,[Rb,#i]

            case 0x78: case 0x79: case 0x7A: case 0x7B:
            case 0x7C: case 0x7D: case 0x7E: case 0x7F:
                return ldrbImm5T(opcode); // LDRB Rd,[Rb,#i]

            case 0x80: case 0x81: case 0x82: case 0x83:
            case 0x84: case 0x85: case 0x86: case 0x87:
                return strhImm5T(opcode); // STRH Rd,[Rb,#i]

            case 0x88: case 0x89: case 0x8A: case 0x8B:
            case 0x8C: case 0x8D: case 0x8E: case 0x8F:
                return ldrhImm5T(opcode); // LDRH Rd,[Rb,#i]

            case 0x90: case 0x91: case 0x92: case 0x93:
            case 0x94: case 0x95: case 0x96: case 0x97:
                return strSpT(opcode); // STR Rd,[SP,#i]

            case 0x98: case 0x99: case 0x9A: case 0x9B:
            case 0x9C: case 0x9D: case 0x9E: case 0x9F:
                return ldrSpT(opcode); // LDR Rd,[SP,#i]

            case 0xA0: case 0xA1: case 0xA2: case 0xA3:
            case 0xA4: case 0xA5: case 0xA6: case 0xA7:
                return addPcT(opcode); // ADD Rd,PC,#i

            case 0xA8: case 0xA9: case 0xAA: case 0xAB:
            case 0xAC: case 0xAD: case 0xAE: case 0xAF:
                return addSpT(opcode); // ADD Rd,SP,#i

            case 0xB0:
                return addSpImmT(opcode); // ADD SP,#i

            case 0xB4:
                return pushT(opcode); // PUSH <Rlist>

            case 0xB5:
                return pushLrT(opcode); // PUSH <Rlist>,LR

            case 0xBC:
                return popT(opcode); // POP <Rlist>

            case 0xBD:
                return popPcT(opcode); // POP <Rlist>,PC

            case 0xC0: case 0xC1: case 0xC2: case 0xC3:
            case 0xC4: case 0xC5: case 0xC6: case 0xC7:
                return stmiaT(opcode); // STMIA Rb!,<Rlist>

            case 0xC8: case 0xC9: case 0xCA: case 0xCB:
            case 0xCC: case 0xCD: case 0xCE: case 0xCF:
                return ldmiaT(opcode); // LDMIA Rb!,<Rlist>

            case 0xD0:
                return beqT(opcode); // BEQ label

            case 0xD1:
                return bneT(opcode); // BNE label

            case 0xD2:
                return bcsT(opcode); // BCS label

            case 0xD3:
                return bccT(opcode); // BCC label

            case 0xD4:
                return bmiT(opcode); // BMI label

            case 0xD5:
                return bplT(opcode); // BPL label

            case 0xD6:
                return bvsT(opcode); // BVS label

            case 0xD7:
                return bvcT(opcode); // BVC label

            case 0xD8:
                return bhiT(opcode); // BHI label

            case 0xD9:
                return blsT(opcode); // BLS label

            case 0xDA:
                return bgeT(opcode); // BGE label

            case 0xDB:
                return bltT(opcode); // BLT label

            case 0xDC:
                return bgtT(opcode); // BGT label

            case 0xDD:
                return bleT(opcode); // BLE label

            case 0xDF:
                return swiT(); // SWI #i

            case 0xE0: case 0xE1: case 0xE2: case 0xE3:
            case 0xE4: case 0xE5: case 0xE6: case 0xE7:
                return bT(opcode); // B label

            case 0xE8: case 0xE9: case 0xEA: case 0xEB:
            case 0xEC: case 0xED: case 0xEE: case 0xEF:
                return blxOffT(opcode); // BLX label

            case 0xF0: case 0xF1: case 0xF2: case 0xF3:
            case 0xF4: case 0xF5: case 0xF6: case 0xF7:
                return blSetupT(opcode); // BL/BLX label

            case 0xF8: case 0xF9: case 0xFA: case 0xFB:
            case 0xFC: case 0xFD: case 0xFE: case 0xFF:
                return blOffT(opcode); // BL label

            default:
                LOG("Unknown ARM%d THUMB opcode: 0x%X\n", ((cpu == 0) ? 9 : 7), opcode);
                return 1;
        }
    }
    else // ARM mode
    {
        // Fill the pipeline, incrementing the program counter
        pipeline[1] = core->memory.fetch<uint32_t>(cpu, *registers[15] += 4);

        // Evaluate the current opcode's condition
        // AL is the overwhelmingly common condition. The table is still
        // authoritative for all conditional and reserved encodings.
        switch ((opcode >> 28) == 14u ? 1u :
            condition[((opcode >> 24) & 0xF0) | (cpsr >> 28)])
        {
            case 0: // False
                return 1;

            case 2: // Reserved
                if (int val = handleReserved(opcode))
                    return val;
        }

        // Immediate ALU, immediate transfers, multiple transfers and direct
        // branches do not use bits 7-4 to select an implementation. Decode
        // these using a compact 8-bit table rather than a 4096-entry table.
        // All execution helpers (including CPSR/SPSR and PC writes) are the
        // same as in the detailed decoder; reserved holes fall through.
        const unsigned highOpcode = (opcode >> 20) & 0xFFu;
        switch (highOpcode)
        {
            case 0x20:
                return _and(opcode, imm(opcode)); // AND Rd,Rn,#i

            case 0x21:
                return ands(opcode, immS(opcode)); // ANDS Rd,Rn,#i

            case 0x22:
                return eor(opcode, imm(opcode)); // EOR Rd,Rn,#i

            case 0x23:
                return eors(opcode, immS(opcode)); // EORS Rd,Rn,#i

            case 0x24:
                return sub(opcode, imm(opcode)); // SUB Rd,Rn,#i

            // Arithmetic flag-setting immediates compute carry from the
            // arithmetic result. In particular ADC/SBC/RSC must consume
            // *incoming* CPSR.C, not carry from rotating the immediate.

            case 0x25:
                return subs(opcode, imm(opcode)); // SUBS Rd,Rn,#i

            case 0x26:
                return rsb(opcode, imm(opcode)); // RSB Rd,Rn,#i

            case 0x27:
                return rsbs(opcode, imm(opcode)); // RSBS Rd,Rn,#i

            case 0x28:
                return add(opcode, imm(opcode)); // ADD Rd,Rn,#i

            case 0x29:
                return adds(opcode, imm(opcode)); // ADDS Rd,Rn,#i

            case 0x2A:
                return adc(opcode, imm(opcode)); // ADC Rd,Rn,#i

            case 0x2B:
                return adcs(opcode, imm(opcode)); // ADCS Rd,Rn,#i

            case 0x2C:
                return sbc(opcode, imm(opcode)); // SBC Rd,Rn,#i

            case 0x2D:
                return sbcs(opcode, imm(opcode)); // SBCS Rd,Rn,#i

            case 0x2E:
                return rsc(opcode, imm(opcode)); // RSC Rd,Rn,#i

            case 0x2F:
                return rscs(opcode, imm(opcode)); // RSCS Rd,Rn,#i

            case 0x31:
                return tst(opcode, immS(opcode)); // TST Rn,#i

            case 0x32:
                return msrIc(opcode); // MSR CPSR,#i

            case 0x33:
                return teq(opcode, immS(opcode)); // TEQ Rn,#i

            case 0x35:
                return cmp(opcode, imm(opcode)); // CMP Rn,#i

            case 0x36:
                return msrIs(opcode); // MSR SPSR,#i

            case 0x37:
                return cmn(opcode, imm(opcode)); // CMN Rn,#i

            case 0x38:
                return orr(opcode, imm(opcode)); // ORR Rd,Rn,#i

            case 0x39:
                return orrs(opcode, immS(opcode)); // ORRS Rd,Rn,#i

            case 0x3A:
                return mov(opcode, imm(opcode)); // MOV Rd,#i

            case 0x3B:
                return movs(opcode, immS(opcode)); // MOVS Rd,#i

            case 0x3C:
                return bic(opcode, imm(opcode)); // BIC Rd,Rn,#i

            case 0x3D:
                return bics(opcode, immS(opcode)); // BICS Rd,Rn,#i

            case 0x3E:
                return mvn(opcode, imm(opcode)); // MVN Rd,#i

            case 0x3F:
                return mvns(opcode, immS(opcode)); // MVNS Rd,#i

            case 0x40:
                return strPt(opcode, -ip(opcode)); // STR Rd,[Rn],-#i

            case 0x41:
                return ldrPt(opcode, -ip(opcode)); // LDR Rd,[Rn],-#i

            case 0x44:
                return strbPt(opcode, -ip(opcode)); // STRB Rd,[Rn],-#i

            case 0x45:
                return ldrbPt(opcode, -ip(opcode)); // LDRB Rd,[Rn],-#i

            case 0x48:
                return strPt(opcode, ip(opcode)); // STR Rd,[Rn],#i

            case 0x49:
                return ldrPt(opcode, ip(opcode)); // LDR Rd,[Rn],#i

            case 0x4C:
                return strbPt(opcode, ip(opcode)); // STRB Rd,[Rn],#i

            case 0x4D:
                return ldrbPt(opcode, ip(opcode)); // LDRB Rd,[Rn],#i

            case 0x50:
                return strOf(opcode, -ip(opcode)); // STR Rd,[Rn,-#i]

            case 0x51:
                return ldrOf(opcode, -ip(opcode)); // LDR Rd,[Rn,-#i]

            case 0x52:
                return strPr(opcode, -ip(opcode)); // STR Rd,[Rn,-#i]

            case 0x53:
                return ldrPr(opcode, -ip(opcode)); // LDR Rd,[Rn,-#i]

            case 0x54:
                return strbOf(opcode, -ip(opcode)); // STRB Rd,[Rn,-#i]

            case 0x55:
                return ldrbOf(opcode, -ip(opcode)); // LDRB Rd,[Rn,-#i]

            case 0x56:
                return strbPr(opcode, -ip(opcode)); // STRB Rd,[Rn,-#i]!

            case 0x57:
                return ldrbPr(opcode, -ip(opcode)); // LDRB Rd,[Rn,-#i]!

            case 0x58:
                return strOf(opcode, ip(opcode)); // STR Rd,[Rn,#i]

            case 0x59:
                return ldrOf(opcode, ip(opcode)); // LDR Rd,[Rn,#i]

            case 0x5A:
                return strPr(opcode, ip(opcode)); // STR Rd,[Rn,#i]

            case 0x5B:
                return ldrPr(opcode, ip(opcode)); // LDR Rd,[Rn,#i]

            case 0x5C:
                return strbOf(opcode, ip(opcode)); // STRB Rd,[Rn,#i]

            case 0x5D:
                return ldrbOf(opcode, ip(opcode)); // LDRB Rd,[Rn,#i]

            case 0x5E:
                return strbPr(opcode, ip(opcode)); // STRB Rd,[Rn,#i]!

            case 0x5F:
                return ldrbPr(opcode, ip(opcode)); // LDRB Rd,[Rn,#i]!

            case 0x80:
                return stmda(opcode); // STMDA Rn, <Rlist>

            case 0x81:
                return ldmda(opcode); // LDMDA Rn, <Rlist>

            case 0x82:
                return stmdaW(opcode); // STMDA Rn!, <Rlist>

            case 0x83:
                return ldmdaW(opcode); // LDMDA Rn!, <Rlist>

            case 0x84:
                return stmdaU(opcode); // STMDA Rn, <Rlist>^

            case 0x85:
                return ldmdaU(opcode); // LDMDA Rn, <Rlist>^

            case 0x86:
                return stmdaUW(opcode); // STMDA Rn!, <Rlist>^

            case 0x87:
                return ldmdaUW(opcode); // LDMDA Rn!, <Rlist>^

            case 0x88:
                return stmia(opcode); // STMIA Rn, <Rlist>

            case 0x89:
                return ldmia(opcode); // LDMIA Rn, <Rlist>

            case 0x8A:
                return stmiaW(opcode); // STMIA Rn!, <Rlist>

            case 0x8B:
                return ldmiaW(opcode); // LDMIA Rn!, <Rlist>

            case 0x8C:
                return stmiaU(opcode); // STMIA Rn, <Rlist>^

            case 0x8D:
                return ldmiaU(opcode); // LDMIA Rn, <Rlist>^

            case 0x8E:
                return stmiaUW(opcode); // STMIA Rn!, <Rlist>^

            case 0x8F:
                return ldmiaUW(opcode); // LDMIA Rn!, <Rlist>^

            case 0x90:
                return stmdb(opcode); // STMDB Rn, <Rlist>

            case 0x91:
                return ldmdb(opcode); // LDMDB Rn, <Rlist>

            case 0x92:
                return stmdbW(opcode); // STMDB Rn!, <Rlist>

            case 0x93:
                return ldmdbW(opcode); // LDMDB Rn!, <Rlist>

            case 0x94:
                return stmdbU(opcode); // STMDB Rn, <Rlist>^

            case 0x95:
                return ldmdbU(opcode); // LDMDB Rn, <Rlist>^

            case 0x96:
                return stmdbUW(opcode); // STMDB Rn!, <Rlist>^

            case 0x97:
                return ldmdbUW(opcode); // LDMDB Rn!, <Rlist>^

            case 0x98:
                return stmib(opcode); // STMIB Rn, <Rlist>

            case 0x99:
                return ldmib(opcode); // LDMIB Rn, <Rlist>

            case 0x9A:
                return stmibW(opcode); // STMIB Rn!, <Rlist>

            case 0x9B:
                return ldmibW(opcode); // LDMIB Rn!, <Rlist>

            case 0x9C:
                return stmibU(opcode); // STMIB Rn, <Rlist>^

            case 0x9D:
                return ldmibU(opcode); // LDMIB Rn, <Rlist>^

            case 0x9E:
                return stmibUW(opcode); // STMIB Rn!, <Rlist>^

            case 0x9F:
                return ldmibUW(opcode); // LDMIB Rn!, <Rlist>^

            case 0xA0: case 0xA1: case 0xA2: case 0xA3:
            case 0xA4: case 0xA5: case 0xA6: case 0xA7:
            case 0xA8: case 0xA9: case 0xAA: case 0xAB:
            case 0xAC: case 0xAD: case 0xAE: case 0xAF:
                if ((opcode & 0xF0000000) != 0xF0000000)
                    return b(opcode); // B label
                else
                    return blx(opcode); // BLX label

            case 0xB0: case 0xB1: case 0xB2: case 0xB3:
            case 0xB4: case 0xB5: case 0xB6: case 0xB7:
            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF:
                if ((opcode & 0xF0000000) != 0xF0000000)
                    return bl(opcode); // BL label
                else
                    return blx(opcode); // BLX label

            case 0xF0: case 0xF1: case 0xF2: case 0xF3:
            case 0xF4: case 0xF5: case 0xF6: case 0xF7:
            case 0xF8: case 0xF9: case 0xFA: case 0xFB:
            case 0xFC: case 0xFD: case 0xFE: case 0xFF:
                return swi(); // SWI #i

            default: break;
        }

        // ARM lookup table, based on the map found at http://imrannazar.com/ARM-Opcode-Map
        // Uses bits 27-20 and 7-4 of an opcode to find the appropriate instruction
        switch (((opcode & 0x0FF00000) >> 16) | ((opcode & 0x000000F0) >> 4))
        {
            case 0x000: case 0x008:
                return _and(opcode, lli(opcode)); // AND Rd,Rn,Rm,LSL #i

            case 0x001:
                return _and(opcode, llr(opcode)) + 1; // AND Rd,Rn,Rm,LSL Rs

            case 0x002: case 0x00A:
                return _and(opcode, lri(opcode)); // AND Rd,Rn,Rm,LSR #i

            case 0x003:
                return _and(opcode, lrr(opcode)) + 1; // AND Rd,Rn,Rm,LSR Rs

            case 0x004: case 0x00C:
                return _and(opcode, ari(opcode)); // AND Rd,Rn,Rm,ASR #i

            case 0x005:
                return _and(opcode, arr(opcode)) + 1; // AND Rd,Rn,Rm,ASR Rs

            case 0x006: case 0x00E:
                return _and(opcode, rri(opcode)); // AND Rd,Rn,Rm,ROR #i

            case 0x007:
                return _and(opcode, rrr(opcode)) + 1; // AND Rd,Rn,Rm,ROR Rs

            case 0x009:
                return mul(opcode); // MUL Rd,Rm,Rs

            case 0x00B: case 0x02B:
                return strhPt(opcode, -rp(opcode)); // STRH Rd,[Rn],-Rm

            case 0x00D: case 0x02D:
                return ldrdPt(opcode, -rp(opcode)); // LDRD Rd,[Rn],-Rm

            case 0x00F: case 0x02F:
                return strdPt(opcode, -rp(opcode)); // STRD Rd,[Rn],-Rm

            case 0x010: case 0x018:
                return ands(opcode, lliS(opcode)); // ANDS Rd,Rn,Rm,LSL #i

            case 0x011:
                return ands(opcode, llrS(opcode)) + 1; // ANDS Rd,Rn,Rm,LSL Rs

            case 0x012: case 0x01A:
                return ands(opcode, lriS(opcode)); // ANDS Rd,Rn,Rm,LSR #i

            case 0x013:
                return ands(opcode, lrrS(opcode)) + 1; // ANDS Rd,Rn,Rm,LSR Rs

            case 0x014: case 0x01C:
                return ands(opcode, ariS(opcode)); // ANDS Rd,Rn,Rm,ASR #i

            case 0x015:
                return ands(opcode, arrS(opcode)) + 1; // ANDS Rd,Rn,Rm,ASR Rs

            case 0x016: case 0x01E:
                return ands(opcode, rriS(opcode)); // ANDS Rd,Rn,Rm,ROR #i

            case 0x017:
                return ands(opcode, rrrS(opcode)) + 1; // ANDS Rd,Rn,Rm,ROR Rs

            case 0x019:
                return muls(opcode); // MULS Rd,Rm,Rs

            case 0x01B: case 0x03B:
                return ldrhPt(opcode, -rp(opcode)); // LDRH Rd,[Rn],-Rm

            case 0x01D: case 0x03D:
                return ldrsbPt(opcode, -rp(opcode)); // LDRSB Rd,[Rn],-Rm

            case 0x01F: case 0x03F:
                return ldrshPt(opcode, -rp(opcode)); // LDRSH Rd,[Rn],-Rm

            case 0x020: case 0x028:
                return eor(opcode, lli(opcode)); // EOR Rd,Rn,Rm,LSL #i

            case 0x021:
                return eor(opcode, llr(opcode)) + 1; // EOR Rd,Rn,Rm,LSL Rs

            case 0x022: case 0x02A:
                return eor(opcode, lri(opcode)); // EOR Rd,Rn,Rm,LSR #i

            case 0x023:
                return eor(opcode, lrr(opcode)) + 1; // EOR Rd,Rn,Rm,LSR Rs

            case 0x024: case 0x02C:
                return eor(opcode, ari(opcode)); // EOR Rd,Rn,Rm,ASR #i

            case 0x025:
                return eor(opcode, arr(opcode)) + 1; // EOR Rd,Rn,Rm,ASR Rs

            case 0x026: case 0x02E:
                return eor(opcode, rri(opcode)); // EOR Rd,Rn,Rm,ROR #i

            case 0x027:
                return eor(opcode, rrr(opcode)) + 1; // EOR Rd,Rn,Rm,ROR Rs

            case 0x029:
                return mla(opcode); // MLA Rd,Rm,Rs,Rn

            case 0x030: case 0x038:
                return eors(opcode, lliS(opcode)); // EORS Rd,Rn,Rm,LSL #i

            case 0x031:
                return eors(opcode, llrS(opcode)) + 1; // EORS Rd,Rn,Rm,LSL Rs

            case 0x032: case 0x03A:
                return eors(opcode, lriS(opcode)); // EORS Rd,Rn,Rm,LSR #i

            case 0x033:
                return eors(opcode, lrrS(opcode)) + 1; // EORS Rd,Rn,Rm,LSR Rs

            case 0x034: case 0x03C:
                return eors(opcode, ariS(opcode)); // EORS Rd,Rn,Rm,ASR #i

            case 0x035:
                return eors(opcode, arrS(opcode)) + 1; // EORS Rd,Rn,Rm,ASR Rs

            case 0x036: case 0x03E:
                return eors(opcode, rriS(opcode)); // EORS Rd,Rn,Rm,ROR #i

            case 0x037:
                return eors(opcode, rrrS(opcode)) + 1; // EORS Rd,Rn,Rm,ROR Rs

            case 0x039:
                return mlas(opcode); // MLAS Rd,Rm,Rs,Rn

            case 0x040: case 0x048:
                return sub(opcode, lli(opcode)); // SUB Rd,Rn,Rm,LSL #i

            case 0x041:
                return sub(opcode, llr(opcode)) + 1; // SUB Rd,Rn,Rm,LSL Rs

            case 0x042: case 0x04A:
                return sub(opcode, lri(opcode)); // SUB Rd,Rn,Rm,LSR #i

            case 0x043:
                return sub(opcode, lrr(opcode)) + 1; // SUB Rd,Rn,Rm,LSR Rs

            case 0x044: case 0x04C:
                return sub(opcode, ari(opcode)); // SUB Rd,Rn,Rm,ASR #i

            case 0x045:
                return sub(opcode, arr(opcode)) + 1; // SUB Rd,Rn,Rm,ASR Rs

            case 0x046: case 0x04E:
                return sub(opcode, rri(opcode)); // SUB Rd,Rn,Rm,ROR #i

            case 0x047:
                return sub(opcode, rrr(opcode)) + 1; // SUB Rd,Rn,Rm,ROR Rs

            case 0x04B: case 0x06B:
                return strhPt(opcode, -ipH(opcode)); // STRH Rd,[Rn],-#i

            case 0x04D: case 0x06D:
                return ldrdPt(opcode, -ipH(opcode)); // LDRD Rd,[Rn],-#i

            case 0x04F: case 0x06F:
                return strdPt(opcode, -ipH(opcode)); // STRD Rd,[Rn],-#i

            case 0x050: case 0x058:
                return subs(opcode, lli(opcode)); // SUBS Rd,Rn,Rm,LSL #i

            case 0x051:
                return subs(opcode, llr(opcode)) + 1; // SUBS Rd,Rn,Rm,LSL Rs

            case 0x052: case 0x05A:
                return subs(opcode, lri(opcode)); // SUBS Rd,Rn,Rm,LSR #i

            case 0x053:
                return subs(opcode, lrr(opcode)) + 1; // SUBS Rd,Rn,Rm,LSR Rs

            case 0x054: case 0x05C:
                return subs(opcode, ari(opcode)); // SUBS Rd,Rn,Rm,ASR #i

            case 0x055:
                return subs(opcode, arr(opcode)) + 1; // SUBS Rd,Rn,Rm,ASR Rs

            case 0x056: case 0x05E:
                return subs(opcode, rri(opcode)); // SUBS Rd,Rn,Rm,ROR #i

            case 0x057:
                return subs(opcode, rrr(opcode)) + 1; // SUBS Rd,Rn,Rm,ROR Rs

            case 0x05B: case 0x07B:
                return ldrhPt(opcode, -ipH(opcode)); // LDRH Rd,[Rn],-#i

            case 0x05D: case 0x07D:
                return ldrsbPt(opcode, -ipH(opcode)); // LDRSB Rd,[Rn],-#i

            case 0x05F: case 0x07F:
                return ldrshPt(opcode, -ipH(opcode)); // LDRSH Rd,[Rn],-#i

            case 0x060: case 0x068:
                return rsb(opcode, lli(opcode)); // RSB Rd,Rn,Rm,LSL #i

            case 0x061:
                return rsb(opcode, llr(opcode)) + 1; // RSB Rd,Rn,Rm,LSL Rs

            case 0x062: case 0x06A:
                return rsb(opcode, lri(opcode)); // RSB Rd,Rn,Rm,LSR #i

            case 0x063:
                return rsb(opcode, lrr(opcode)) + 1; // RSB Rd,Rn,Rm,LSR Rs

            case 0x064: case 0x06C:
                return rsb(opcode, ari(opcode)); // RSB Rd,Rn,Rm,ASR #i

            case 0x065:
                return rsb(opcode, arr(opcode)) + 1; // RSB Rd,Rn,Rm,ASR Rs

            case 0x066: case 0x06E:
                return rsb(opcode, rri(opcode)); // RSB Rd,Rn,Rm,ROR #i

            case 0x067:
                return rsb(opcode, rrr(opcode)) + 1; // RSB Rd,Rn,Rm,ROR Rs

            case 0x070: case 0x078:
                return rsbs(opcode, lli(opcode)); // RSBS Rd,Rn,Rm,LSL #i

            case 0x071:
                return rsbs(opcode, llr(opcode)) + 1; // RSBS Rd,Rn,Rm,LSL Rs

            case 0x072: case 0x07A:
                return rsbs(opcode, lri(opcode)); // RSBS Rd,Rn,Rm,LSR #i

            case 0x073:
                return rsbs(opcode, lrr(opcode)) + 1; // RSBS Rd,Rn,Rm,LSR Rs

            case 0x074: case 0x07C:
                return rsbs(opcode, ari(opcode)); // RSBS Rd,Rn,Rm,ASR #i

            case 0x075:
                return rsbs(opcode, arr(opcode)) + 1; // RSBS Rd,Rn,Rm,ASR Rs

            case 0x076: case 0x07E:
                return rsbs(opcode, rri(opcode)); // RSBS Rd,Rn,Rm,ROR #i

            case 0x077:
                return rsbs(opcode, rrr(opcode)) + 1; // RSBS Rd,Rn,Rm,ROR Rs

            case 0x080: case 0x088:
                return add(opcode, lli(opcode)); // ADD Rd,Rn,Rm,LSL #i

            case 0x081:
                return add(opcode, llr(opcode)) + 1; // ADD Rd,Rn,Rm,LSL Rs

            case 0x082: case 0x08A:
                return add(opcode, lri(opcode)); // ADD Rd,Rn,Rm,LSR #i

            case 0x083:
                return add(opcode, lrr(opcode)) + 1; // ADD Rd,Rn,Rm,LSR Rs

            case 0x084: case 0x08C:
                return add(opcode, ari(opcode)); // ADD Rd,Rn,Rm,ASR #i

            case 0x085:
                return add(opcode, arr(opcode)) + 1; // ADD Rd,Rn,Rm,ASR Rs

            case 0x086: case 0x08E:
                return add(opcode, rri(opcode)); // ADD Rd,Rn,Rm,ROR #i

            case 0x087:
                return add(opcode, rrr(opcode)) + 1; // ADD Rd,Rn,Rm,ROR Rs

            case 0x089:
                return umull(opcode); // UMULL RdLo,RdHi,Rm,Rs

            case 0x08B: case 0x0AB:
                return strhPt(opcode, rp(opcode)); // STRH Rd,[Rn],Rm

            case 0x08D: case 0x0AD:
                return ldrdPt(opcode, rp(opcode)); // LDRD Rd,[Rn],Rm

            case 0x08F: case 0x0AF:
                return strdPt(opcode, rp(opcode)); // STRD Rd,[Rn],Rm

            case 0x090: case 0x098:
                return adds(opcode, lli(opcode)); // ADDS Rd,Rn,Rm,LSL #i

            case 0x091:
                return adds(opcode, llr(opcode)) + 1; // ADDS Rd,Rn,Rm,LSL Rs

            case 0x092: case 0x09A:
                return adds(opcode, lri(opcode)); // ADDS Rd,Rn,Rm,LSR #i

            case 0x093:
                return adds(opcode, lrr(opcode)) + 1; // ADDS Rd,Rn,Rm,LSR Rs

            case 0x094: case 0x09C:
                return adds(opcode, ari(opcode)); // ADDS Rd,Rn,Rm,ASR #i

            case 0x095:
                return adds(opcode, arr(opcode)) + 1; // ADDS Rd,Rn,Rm,ASR Rs

            case 0x096: case 0x09E:
                return adds(opcode, rri(opcode)); // ADDS Rd,Rn,Rm,ROR #i

            case 0x097:
                return adds(opcode, rrr(opcode)) + 1; // ADDS Rd,Rn,Rm,ROR Rs

            case 0x099:
                return umulls(opcode); // UMULLS RdLo,RdHi,Rm,Rs

            case 0x09B: case 0x0BB:
                return ldrhPt(opcode, rp(opcode)); // LDRH Rd,[Rn],Rm

            case 0x09D: case 0x0BD:
                return ldrsbPt(opcode, rp(opcode)); // LDRSB Rd,[Rn],Rm

            case 0x09F: case 0x0BF:
                return ldrshPt(opcode, rp(opcode)); // LDRSH Rd,[Rn],Rm

            case 0x0A0: case 0x0A8:
                return adc(opcode, lli(opcode)); // ADC Rd,Rn,Rm,LSL #i

            case 0x0A1:
                return adc(opcode, llr(opcode)) + 1; // ADC Rd,Rn,Rm,LSL Rs

            case 0x0A2: case 0x0AA:
                return adc(opcode, lri(opcode)); // ADC Rd,Rn,Rm,LSR #i

            case 0x0A3:
                return adc(opcode, lrr(opcode)) + 1; // ADC Rd,Rn,Rm,LSR Rs

            case 0x0A4: case 0x0AC:
                return adc(opcode, ari(opcode)); // ADC Rd,Rn,Rm,ASR #i

            case 0x0A5:
                return adc(opcode, arr(opcode)) + 1; // ADC Rd,Rn,Rm,ASR Rs

            case 0x0A6: case 0x0AE:
                return adc(opcode, rri(opcode)); // ADC Rd,Rn,Rm,ROR #i

            case 0x0A7:
                return adc(opcode, rrr(opcode)) + 1; // ADC Rd,Rn,Rm,ROR Rs

            case 0x0A9:
                return umlal(opcode); // UMLAL RdLo,RdHi,Rm,Rs

            case 0x0B0: case 0x0B8:
                return adcs(opcode, lli(opcode)); // ADCS Rd,Rn,Rm,LSL #i

            case 0x0B1:
                return adcs(opcode, llr(opcode)) + 1; // ADCS Rd,Rn,Rm,LSL Rs

            case 0x0B2: case 0x0BA:
                return adcs(opcode, lri(opcode)); // ADCS Rd,Rn,Rm,LSR #i

            case 0x0B3:
                return adcs(opcode, lrr(opcode)) + 1; // ADCS Rd,Rn,Rm,LSR Rs

            case 0x0B4: case 0x0BC:
                return adcs(opcode, ari(opcode)); // ADCS Rd,Rn,Rm,ASR #i

            case 0x0B5:
                return adcs(opcode, arr(opcode)) + 1; // ADCS Rd,Rn,Rm,ASR Rs

            case 0x0B6: case 0x0BE:
                return adcs(opcode, rri(opcode)); // ADCS Rd,Rn,Rm,ROR #i

            case 0x0B7:
                return adcs(opcode, rrr(opcode)) + 1; // ADCS Rd,Rn,Rm,ROR Rs

            case 0x0B9:
                return umlals(opcode); // UMLALS RdLo,RdHi,Rm,Rs

            case 0x0C0: case 0x0C8:
                return sbc(opcode, lli(opcode)); // SBC Rd,Rn,Rm,LSL #i

            case 0x0C1:
                return sbc(opcode, llr(opcode)) + 1; // SBC Rd,Rn,Rm,LSL Rs

            case 0x0C2: case 0x0CA:
                return sbc(opcode, lri(opcode)); // SBC Rd,Rn,Rm,LSR #i

            case 0x0C3:
                return sbc(opcode, lrr(opcode)) + 1; // SBC Rd,Rn,Rm,LSR Rs

            case 0x0C4: case 0x0CC:
                return sbc(opcode, ari(opcode)); // SBC Rd,Rn,Rm,ASR #i

            case 0x0C5:
                return sbc(opcode, arr(opcode)) + 1; // SBC Rd,Rn,Rm,ASR Rs

            case 0x0C6: case 0x0CE:
                return sbc(opcode, rri(opcode)); // SBC Rd,Rn,Rm,ROR #i

            case 0x0C7:
                return sbc(opcode, rrr(opcode)) + 1; // SBC Rd,Rn,Rm,ROR Rs

            case 0x0C9:
                return smull(opcode); // SMULL RdLo,RdHi,Rm,Rs

            case 0x0CB: case 0x0EB:
                return strhPt(opcode, ipH(opcode)); // STRH Rd,[Rn],#i

            case 0x0CD: case 0x0ED:
                return ldrdPt(opcode, ipH(opcode)); // LDRD Rd,[Rn],#i

            case 0x0CF: case 0x0EF:
                return strdPt(opcode, ipH(opcode)); // STRD Rd,[Rn],#i

            case 0x0D0: case 0x0D8:
                return sbcs(opcode, lli(opcode)); // SBCS Rd,Rn,Rm,LSL #i

            case 0x0D1:
                return sbcs(opcode, llr(opcode)) + 1; // SBCS Rd,Rn,Rm,LSL Rs

            case 0x0D2: case 0x0DA:
                return sbcs(opcode, lri(opcode)); // SBCS Rd,Rn,Rm,LSR #i

            case 0x0D3:
                return sbcs(opcode, lrr(opcode)) + 1; // SBCS Rd,Rn,Rm,LSR Rs

            case 0x0D4: case 0x0DC:
                return sbcs(opcode, ari(opcode)); // SBCS Rd,Rn,Rm,ASR #i

            case 0x0D5:
                return sbcs(opcode, arr(opcode)) + 1; // SBCS Rd,Rn,Rm,ASR Rs

            case 0x0D6: case 0x0DE:
                return sbcs(opcode, rri(opcode)); // SBCS Rd,Rn,Rm,ROR #i

            case 0x0D7:
                return sbcs(opcode, rrr(opcode)) + 1; // SBCS Rd,Rn,Rm,ROR Rs

            case 0x0D9:
                return smulls(opcode); // SMULLS RdLo,RdHi,Rm,Rs

            case 0x0DB: case 0x0FB:
                return ldrhPt(opcode, ipH(opcode)); // LDRH Rd,[Rn],#i

            case 0x0DD: case 0x0FD:
                return ldrsbPt(opcode, ipH(opcode)); // LDRSB Rd,[Rn],#i

            case 0x0DF: case 0x0FF:
                return ldrshPt(opcode, ipH(opcode)); // LDRSH Rd,[Rn],#i

            case 0x0E0: case 0x0E8:
                return rsc(opcode, lli(opcode)); // RSC Rd,Rn,Rm,LSL #i

            case 0x0E1:
                return rsc(opcode, llr(opcode)) + 1; // RSC Rd,Rn,Rm,LSL Rs

            case 0x0E2: case 0x0EA:
                return rsc(opcode, lri(opcode)); // RSC Rd,Rn,Rm,LSR #i

            case 0x0E3:
                return rsc(opcode, lrr(opcode)) + 1; // RSC Rd,Rn,Rm,LSR Rs

            case 0x0E4: case 0x0EC:
                return rsc(opcode, ari(opcode)); // RSC Rd,Rn,Rm,ASR #i

            case 0x0E5:
                return rsc(opcode, arr(opcode)) + 1; // RSC Rd,Rn,Rm,ASR Rs

            case 0x0E6: case 0x0EE:
                return rsc(opcode, rri(opcode)); // RSC Rd,Rn,Rm,ROR #i

            case 0x0E7:
                return rsc(opcode, rrr(opcode)) + 1; // RSC Rd,Rn,Rm,ROR Rs

            case 0x0E9:
                return smlal(opcode); // SMLAL RdLo,RdHi,Rm,Rs

            case 0x0F0: case 0x0F8:
                return rscs(opcode, lli(opcode)); // RSCS Rd,Rn,Rm,LSL #i

            case 0x0F1:
                return rscs(opcode, llr(opcode)) + 1; // RSCS Rd,Rn,Rm,LSL Rs

            case 0x0F2: case 0x0FA:
                return rscs(opcode, lri(opcode)); // RSCS Rd,Rn,Rm,LSR #i

            case 0x0F3:
                return rscs(opcode, lrr(opcode)) + 1; // RSCS Rd,Rn,Rm,LSR Rs

            case 0x0F4: case 0x0FC:
                return rscs(opcode, ari(opcode)); // RSCS Rd,Rn,Rm,ASR #i

            case 0x0F5:
                return rscs(opcode, arr(opcode)) + 1; // RSCS Rd,Rn,Rm,ASR Rs

            case 0x0F6: case 0x0FE:
                return rscs(opcode, rri(opcode)); // RSCS Rd,Rn,Rm,ROR #i

            case 0x0F7:
                return rscs(opcode, rrr(opcode)) + 1; // RSCS Rd,Rn,Rm,ROR Rs

            case 0x0F9:
                return smlals(opcode); // SMLALS RdLo,RdHi,Rm,Rs

            case 0x100:
                return mrsRc(opcode); // MRS Rd,CPSR

            case 0x105:
                return qadd(opcode); // QADD Rd,Rm,Rn

            case 0x108:
                return smlabb(opcode); // SMLABB Rd,Rm,Rs,Rn

            case 0x109:
                return swp(opcode); // SWP Rd,Rm,[Rn]

            case 0x10A:
                return smlatb(opcode); // SMLATB Rd,Rm,Rs,Rn

            case 0x10B:
                return strhOf(opcode, -rp(opcode)); // STRH Rd,[Rn,-Rm]

            case 0x10C:
                return smlabt(opcode); // SMLABT Rd,Rm,Rs,Rn

            case 0x10D:
                return ldrdOf(opcode, -rp(opcode)); // LDRD Rd,[Rn,-Rm]

            case 0x10E:
                return smlatt(opcode); // SMLATT Rd,Rm,Rs,Rn

            case 0x10F:
                return strdOf(opcode, -rp(opcode)); // STRD Rd,[Rn,-Rm]

            case 0x110: case 0x118:
                return tst(opcode, lliS(opcode)); // TST Rn,Rm,LSL #i

            case 0x111:
                return tst(opcode, llrS(opcode)) + 1; // TST Rn,Rm,LSL Rs

            case 0x112: case 0x11A:
                return tst(opcode, lriS(opcode)); // TST Rn,Rm,LSR #i

            case 0x113:
                return tst(opcode, lrrS(opcode)) + 1; // TST Rn,Rm,LSR Rs

            case 0x114: case 0x11C:
                return tst(opcode, ariS(opcode)); // TST Rn,Rm,ASR #i

            case 0x115:
                return tst(opcode, arrS(opcode)) + 1; // TST Rn,Rm,ASR Rs

            case 0x116: case 0x11E:
                return tst(opcode, rriS(opcode)); // TST Rn,Rm,ROR #i

            case 0x117:
                return tst(opcode, rrrS(opcode)) + 1; // TST Rn,Rm,ROR Rs

            case 0x11B:
                return ldrhOf(opcode, -rp(opcode)); // LDRH Rd,[Rn,-Rm]

            case 0x11D:
                return ldrsbOf(opcode, -rp(opcode)); // LDRSB Rd,[Rn,-Rm]

            case 0x11F:
                return ldrshOf(opcode, -rp(opcode)); // LDRSH Rd,[Rn,-Rm]

            case 0x120:
                return msrRc(opcode); // MSR CPSR,Rm

            case 0x121:
                return bx(opcode); // BX Rn

            case 0x123:
                return blxReg(opcode); // BLX Rn

            case 0x125:
                return qsub(opcode); // QSUB Rd,Rm,Rn

            case 0x128:
                return smlawb(opcode); // SMLAWB Rd,Rm,Rs,Rn

            case 0x12A:
                return smulwb(opcode); // SMULWB Rd,Rm,Rs

            case 0x12B:
                return strhPr(opcode, -rp(opcode)); // STRH Rd,[Rn,-Rm]!

            case 0x12C:
                return smlawt(opcode); // SMLAWT Rd,Rm,Rs,Rn

            case 0x12D:
                return ldrdPr(opcode, -rp(opcode)); // LDRD Rd,[Rn,-Rm]!

            case 0x12E:
                return smulwt(opcode); // SMULWT Rd,Rm,Rs

            case 0x12F:
                return strdPr(opcode, -rp(opcode)); // STRD Rd,[Rn,-Rm]!

            case 0x130: case 0x138:
                return teq(opcode, lliS(opcode)); // TEQ Rn,Rm,LSL #i

            case 0x131:
                return teq(opcode, llrS(opcode)) + 1; // TEQ Rn,Rm,LSL Rs

            case 0x132: case 0x13A:
                return teq(opcode, lriS(opcode)); // TEQ Rn,Rm,LSR #i

            case 0x133:
                return teq(opcode, lrrS(opcode)) + 1; // TEQ Rn,Rm,LSR Rs

            case 0x134: case 0x13C:
                return teq(opcode, ariS(opcode)); // TEQ Rn,Rm,ASR #i

            case 0x135:
                return teq(opcode, arrS(opcode)) + 1; // TEQ Rn,Rm,ASR Rs

            case 0x136: case 0x13E:
                return teq(opcode, rriS(opcode)); // TEQ Rn,Rm,ROR #i

            case 0x137:
                return teq(opcode, rrrS(opcode)) + 1; // TEQ Rn,Rm,ROR Rs

            case 0x13B:
                return ldrhPr(opcode, -rp(opcode)); // LDRH Rd,[Rn,-Rm]!

            case 0x13D:
                return ldrsbPr(opcode, -rp(opcode)); // LDRSB Rd,[Rn,-Rm]!

            case 0x13F:
                return ldrshPr(opcode, -rp(opcode)); // LDRSH Rd,[Rn,-Rm]!

            case 0x140:
                return mrsRs(opcode); // MRS Rd,SPSR

            case 0x145:
                return qdadd(opcode); // QDADD Rd,Rm,Rn

            case 0x148:
                return smlalbb(opcode); // SMLALBB RdLo,RdHi,Rm,Rs

            case 0x149:
                return swpb(opcode); // SWPB Rd,Rm,[Rn]

            case 0x14A:
                return smlaltb(opcode); // SMLALTB RdLo,RdHi,Rm,Rs

            case 0x14B:
                return strhOf(opcode, -ipH(opcode)); // STRH Rd,[Rn,-#i]

            case 0x14C:
                return smlalbt(opcode); // SMLALBT RdLo,RdHi,Rm,Rs

            case 0x14D:
                return ldrdOf(opcode, -ipH(opcode)); // LDRD Rd,[Rn,-#i]

            case 0x14E:
                return smlaltt(opcode); // SMLALTT RdLo,RdHi,Rm,Rs

            case 0x14F:
                return strdOf(opcode, -ipH(opcode)); // STRD Rd,[Rn,-#i]

            case 0x150: case 0x158:
                return cmp(opcode, lli(opcode)); // CMP Rn,Rm,LSL #i

            case 0x151:
                return cmp(opcode, llr(opcode)) + 1; // CMP Rn,Rm,LSL Rs

            case 0x152: case 0x15A:
                return cmp(opcode, lri(opcode)); // CMP Rn,Rm,LSR #i

            case 0x153:
                return cmp(opcode, lrr(opcode)) + 1; // CMP Rn,Rm,LSR Rs

            case 0x154: case 0x15C:
                return cmp(opcode, ari(opcode)); // CMP Rn,Rm,ASR #i

            case 0x155:
                return cmp(opcode, arr(opcode)) + 1; // CMP Rn,Rm,ASR Rs

            case 0x156: case 0x15E:
                return cmp(opcode, rri(opcode)); // CMP Rn,Rm,ROR #i

            case 0x157:
                return cmp(opcode, rrr(opcode)) + 1; // CMP Rn,Rm,ROR Rs

            case 0x15B:
                return ldrhOf(opcode, -ipH(opcode)); // LDRH Rd,[Rn,-#i]

            case 0x15D:
                return ldrsbOf(opcode, -ipH(opcode)); // LDRSB Rd,[Rn,-#i]

            case 0x15F:
                return ldrshOf(opcode, -ipH(opcode)); // LDRSH Rd,[Rn,-#i]

            case 0x160:
                return msrRs(opcode); // MSR SPSR,Rm

            case 0x161:
                return clz(opcode); // CLZ Rd,Rm

            case 0x165:
                return qdsub(opcode); // QDSUB Rd,Rm,Rn

            case 0x168:
                return smulbb(opcode); // SMULBB Rd,Rm,Rs

            case 0x16A:
                return smultb(opcode); // SMULTB Rd,Rm,Rs

            case 0x16B:
                return strhPr(opcode, -ipH(opcode)); // STRH Rd,[Rn,-#i]!

            case 0x16C:
                return smulbt(opcode); // SMULBT Rd,Rm,Rs

            case 0x16D:
                return ldrdPr(opcode, -ipH(opcode)); // LDRD Rd,[Rn,-#i]!

            case 0x16E:
                return smultt(opcode); // SMULTT Rd,Rm,Rs

            case 0x16F:
                return strdPr(opcode, -ipH(opcode)); // STRD Rd,[Rn,-#i]!

            case 0x170: case 0x178:
                return cmn(opcode, lli(opcode)); // CMN Rn,Rm,LSL #i

            case 0x171:
                return cmn(opcode, llr(opcode)) + 1; // CMN Rn,Rm,LSL Rs

            case 0x172: case 0x17A:
                return cmn(opcode, lri(opcode)); // CMN Rn,Rm,LSR #i

            case 0x173:
                return cmn(opcode, lrr(opcode)) + 1; // CMN Rn,Rm,LSR Rs

            case 0x174: case 0x17C:
                return cmn(opcode, ari(opcode)); // CMN Rn,Rm,ASR #i

            case 0x175:
                return cmn(opcode, arr(opcode)) + 1; // CMN Rn,Rm,ASR Rs

            case 0x176: case 0x17E:
                return cmn(opcode, rri(opcode)); // CMN Rn,Rm,ROR #i

            case 0x177:
                return cmn(opcode, rrr(opcode)) + 1; // CMN Rn,Rm,ROR Rs

            case 0x17B:
                return ldrhPr(opcode, -ipH(opcode)); // LDRH Rd,[Rn,-#i]!

            case 0x17D:
                return ldrsbPr(opcode, -ipH(opcode)); // LDRSB Rd,[Rn,-#i]!

            case 0x17F:
                return ldrshPr(opcode, -ipH(opcode)); // LDRSH Rd,[Rn,-#i]!

            case 0x180: case 0x188:
                return orr(opcode, lli(opcode)); // ORR Rd,Rn,Rm,LSL #i

            case 0x181:
                return orr(opcode, llr(opcode)) + 1; // ORR Rd,Rn,Rm,LSL Rs

            case 0x182: case 0x18A:
                return orr(opcode, lri(opcode)); // ORR Rd,Rn,Rm,LSR #i

            case 0x183:
                return orr(opcode, lrr(opcode)) + 1; // ORR Rd,Rn,Rm,LSR Rs

            case 0x184: case 0x18C:
                return orr(opcode, ari(opcode)); // ORR Rd,Rn,Rm,ASR #i

            case 0x185:
                return orr(opcode, arr(opcode)) + 1; // ORR Rd,Rn,Rm,ASR Rs

            case 0x186: case 0x18E:
                return orr(opcode, rri(opcode)); // ORR Rd,Rn,Rm,ROR #i

            case 0x187:
                return orr(opcode, rrr(opcode)) + 1; // ORR Rd,Rn,Rm,ROR Rs

            case 0x18B:
                return strhOf(opcode, rp(opcode)); // STRH Rd,[Rn,Rm]

            case 0x18D:
                return ldrdOf(opcode, rp(opcode)); // STRD Rd,[Rn,Rm]

            case 0x18F:
                return strdOf(opcode, rp(opcode)); // STRD Rd,[Rn,Rm]

            case 0x190: case 0x198:
                return orrs(opcode, lliS(opcode)); // ORRS Rd,Rn,Rm,LSL #i

            case 0x191:
                return orrs(opcode, llrS(opcode)) + 1; // ORRS Rd,Rn,Rm,LSL Rs

            case 0x192: case 0x19A:
                return orrs(opcode, lriS(opcode)); // ORRS Rd,Rn,Rm,LSR #i

            case 0x193:
                return orrs(opcode, lrrS(opcode)) + 1; // ORRS Rd,Rn,Rm,LSR Rs

            case 0x194: case 0x19C:
                return orrs(opcode, ariS(opcode)); // ORRS Rd,Rn,Rm,ASR #i

            case 0x195:
                return orrs(opcode, arrS(opcode)) + 1; // ORRS Rd,Rn,Rm,ASR Rs

            case 0x196: case 0x19E:
                return orrs(opcode, rriS(opcode)); // ORRS Rd,Rn,Rm,ROR #i

            case 0x197:
                return orrs(opcode, rrrS(opcode)) + 1; // ORRS Rd,Rn,Rm,ROR Rs

            case 0x19B:
                return ldrhOf(opcode, rp(opcode)); // LDRH Rd,[Rn,Rm]

            case 0x19D:
                return ldrsbOf(opcode, rp(opcode)); // LDRSB Rd,[Rn,Rm]

            case 0x19F:
                return ldrshOf(opcode, rp(opcode)); // LDRSH Rd,[Rn,Rm]

            case 0x1A0: case 0x1A8:
                return mov(opcode, lli(opcode)); // MOV Rd,Rm,LSL #i

            case 0x1A1:
                return mov(opcode, llr(opcode)) + 1; // MOV Rd,Rm,LSL Rs

            case 0x1A2: case 0x1AA:
                return mov(opcode, lri(opcode)); // MOV Rd,Rm,LSR #i

            case 0x1A3:
                return mov(opcode, lrr(opcode)) + 1; // MOV Rd,Rm,LSR Rs

            case 0x1A4: case 0x1AC:
                return mov(opcode, ari(opcode)); // MOV Rd,Rm,ASR #i

            case 0x1A5:
                return mov(opcode, arr(opcode)) + 1; // MOV Rd,Rm,ASR Rs

            case 0x1A6: case 0x1AE:
                return mov(opcode, rri(opcode)); // MOV Rd,Rm,ROR #i

            case 0x1A7:
                return mov(opcode, rrr(opcode)) + 1; // MOV Rd,Rm,ROR Rs

            case 0x1AB:
                return strhPr(opcode, rp(opcode)); // STRH Rd,[Rn,Rm]!

            case 0x1AD:
                return ldrdPr(opcode, rp(opcode)); // STRD Rd,[Rn,Rm]!

            case 0x1AF:
                return strdPr(opcode, rp(opcode)); // STRD Rd,[Rn,Rm]!

            case 0x1B0: case 0x1B8:
                return movs(opcode, lliS(opcode)); // MOVS Rd,Rm,LSL #i

            case 0x1B1:
                return movs(opcode, llrS(opcode)) + 1; // MOVS Rd,Rm,LSL Rs

            case 0x1B2: case 0x1BA:
                return movs(opcode, lriS(opcode)); // MOVS Rd,Rm,LSR #i

            case 0x1B3:
                return movs(opcode, lrrS(opcode)) + 1; // MOVS Rd,Rm,LSR Rs

            case 0x1B4: case 0x1BC:
                return movs(opcode, ariS(opcode)); // MOVS Rd,Rm,ASR #i

            case 0x1B5:
                return movs(opcode, arrS(opcode)) + 1; // MOVS Rd,Rm,ASR Rs

            case 0x1B6: case 0x1BE:
                return movs(opcode, rriS(opcode)); // MOVS Rd,Rm,ROR #i

            case 0x1B7:
                return movs(opcode, rrrS(opcode)) + 1; // MOVS Rd,Rm,ROR Rs

            case 0x1BB:
                return ldrhPr(opcode, rp(opcode)); // LDRH Rd,[Rn,Rm]!

            case 0x1BD:
                return ldrsbPr(opcode, rp(opcode)); // LDRSB Rd,[Rn,Rm]!

            case 0x1BF:
                return ldrshPr(opcode, rp(opcode)); // LDRSH Rd,[Rn,Rm]!

            case 0x1C0: case 0x1C8:
                return bic(opcode, lli(opcode)); // BIC Rd,Rn,Rm,LSL #i

            case 0x1C1:
                return bic(opcode, llr(opcode)) + 1; // BIC Rd,Rn,Rm,LSL Rs

            case 0x1C2: case 0x1CA:
                return bic(opcode, lri(opcode)); // BIC Rd,Rn,Rm,LSR #i

            case 0x1C3:
                return bic(opcode, lrr(opcode)) + 1; // BIC Rd,Rn,Rm,LSR Rs

            case 0x1C4: case 0x1CC:
                return bic(opcode, ari(opcode)); // BIC Rd,Rn,Rm,ASR #i

            case 0x1C5:
                return bic(opcode, arr(opcode)) + 1; // BIC Rd,Rn,Rm,ASR Rs

            case 0x1C6: case 0x1CE:
                return bic(opcode, rri(opcode)); // BIC Rd,Rn,Rm,ROR #i

            case 0x1C7:
                return bic(opcode, rrr(opcode)) + 1; // BIC Rd,Rn,Rm,ROR Rs

            case 0x1CB:
                return strhOf(opcode, ipH(opcode)); // STRH Rd,[Rn,#i]

            case 0x1CD:
                return ldrdOf(opcode, ipH(opcode)); // STRD Rd,[Rn,#i]

            case 0x1CF:
                return strdOf(opcode, ipH(opcode)); // STRD Rd,[Rn,#i]

            case 0x1D0: case 0x1D8:
                return bics(opcode, lliS(opcode)); // BICS Rd,Rn,Rm,LSL #i

            case 0x1D1:
                return bics(opcode, llrS(opcode)) + 1; // BICS Rd,Rn,Rm,LSL Rs

            case 0x1D2: case 0x1DA:
                return bics(opcode, lriS(opcode)); // BICS Rd,Rn,Rm,LSR #i

            case 0x1D3:
                return bics(opcode, lrrS(opcode)) + 1; // BICS Rd,Rn,Rm,LSR Rs

            case 0x1D4: case 0x1DC:
                return bics(opcode, ariS(opcode)); // BICS Rd,Rn,Rm,ASR #i

            case 0x1D5:
                return bics(opcode, arrS(opcode)) + 1; // BICS Rd,Rn,Rm,ASR Rs

            case 0x1D6: case 0x1DE:
                return bics(opcode, rriS(opcode)); // BICS Rd,Rn,Rm,ROR #i

            case 0x1D7:
                return bics(opcode, rrrS(opcode)) + 1; // BICS Rd,Rn,Rm,ROR Rs

            case 0x1DB:
                return ldrhOf(opcode, ipH(opcode)); // LDRH Rd,[Rn,#i]

            case 0x1DD:
                return ldrsbOf(opcode, ipH(opcode)); // LDRSB Rd,[Rn,#i]

            case 0x1DF:
                return ldrshOf(opcode, ipH(opcode)); // LDRSH Rd,[Rn,#i]

            case 0x1E0: case 0x1E8:
                return mvn(opcode, lli(opcode)); // MVN Rd,Rm,LSL #i

            case 0x1E1:
                return mvn(opcode, llr(opcode)) + 1; // MVN Rd,Rm,LSL Rs

            case 0x1E2: case 0x1EA:
                return mvn(opcode, lri(opcode)); // MVN Rd,Rm,LSR #i

            case 0x1E3:
                return mvn(opcode, lrr(opcode)) + 1; // MVN Rd,Rm,LSR Rs

            case 0x1E4: case 0x1EC:
                return mvn(opcode, ari(opcode)); // MVN Rd,Rm,ASR #i

            case 0x1E5:
                return mvn(opcode, arr(opcode)) + 1; // MVN Rd,Rm,ASR Rs

            case 0x1E6: case 0x1EE:
                return mvn(opcode, rri(opcode)); // MVN Rd,Rm,ROR #i

            case 0x1E7:
                return mvn(opcode, rrr(opcode)) + 1; // MVN Rd,Rm,ROR Rs

            case 0x1EB:
                return strhPr(opcode, ipH(opcode)); // STRH Rd,[Rn,#i]!

            case 0x1ED:
                return ldrdPr(opcode, ipH(opcode)); // STRD Rd,[Rn,Rm]!

            case 0x1EF:
                return strdPr(opcode, ipH(opcode)); // STRD Rd,[Rn,Rm]!

            case 0x1F0: case 0x1F8:
                return mvns(opcode, lliS(opcode)); // MVNS Rd,Rm,LSL #i

            case 0x1F1:
                return mvns(opcode, llrS(opcode)) + 1; // MVNS Rd,Rm,LSL Rs

            case 0x1F2: case 0x1FA:
                return mvns(opcode, lriS(opcode)); // MVNS Rd,Rm,LSR #i

            case 0x1F3:
                return mvns(opcode, lrrS(opcode)) + 1; // MVNS Rd,Rm,LSR Rs

            case 0x1F4: case 0x1FC:
                return mvns(opcode, ariS(opcode)); // MVNS Rd,Rm,ASR #i

            case 0x1F5:
                return mvns(opcode, arrS(opcode)) + 1; // MVNS Rd,Rm,ASR Rs

            case 0x1F6: case 0x1FE:
                return mvns(opcode, rriS(opcode)); // MVNS Rd,Rm,ROR #i

            case 0x1F7:
                return mvns(opcode, rrrS(opcode)) + 1; // MVNS Rd,Rm,ROR Rs

            case 0x1FB:
                return ldrhPr(opcode, ipH(opcode)); // LDRH Rd,[Rn,#i]!

            case 0x1FD:
                return ldrsbPr(opcode, ipH(opcode)); // LDRSB Rd,[Rn,#i]!

            case 0x1FF:
                return ldrshPr(opcode, ipH(opcode)); // LDRSH Rd,[Rn,#i]!






















































            case 0x600: case 0x608:
                return strPt(opcode, -rpll(opcode)); // STR Rd,[Rn],-Rm,LSL #i

            case 0x602: case 0x60A:
                return strPt(opcode, -rplr(opcode)); // STR Rd,[Rn],-Rm,LSR #i

            case 0x604: case 0x60C:
                return strPt(opcode, -rpar(opcode)); // STR Rd,[Rn],-Rm,ASR #i

            case 0x606: case 0x60E:
                return strPt(opcode, -rprr(opcode)); // STR Rd,[Rn],-Rm,ROR #i

            case 0x610: case 0x618:
                return ldrPt(opcode, -rpll(opcode)); // LDR Rd,[Rn],-Rm,LSL #i

            case 0x612: case 0x61A:
                return ldrPt(opcode, -rplr(opcode)); // LDR Rd,[Rn],-Rm,LSR #i

            case 0x614: case 0x61C:
                return ldrPt(opcode, -rpar(opcode)); // LDR Rd,[Rn],-Rm,ASR #i

            case 0x616: case 0x61E:
                return ldrPt(opcode, -rprr(opcode)); // LDR Rd,[Rn],-Rm,ROR #i

            case 0x640: case 0x648:
                return strbPt(opcode, -rpll(opcode)); // STRB Rd,[Rn],-Rm,LSL #i

            case 0x642: case 0x64A:
                return strbPt(opcode, -rplr(opcode)); // STRB Rd,[Rn],-Rm,LSR #i

            case 0x644: case 0x64C:
                return strbPt(opcode, -rpar(opcode)); // STRB Rd,[Rn],-Rm,ASR #i

            case 0x646: case 0x64E:
                return strbPt(opcode, -rprr(opcode)); // STRB Rd,[Rn],-Rm,ROR #i

            case 0x650: case 0x658:
                return ldrbPt(opcode, -rpll(opcode)); // LDRB Rd,[Rn],-Rm,LSL #i

            case 0x652: case 0x65A:
                return ldrbPt(opcode, -rplr(opcode)); // LDRB Rd,[Rn],-Rm,LSR #i

            case 0x654: case 0x65C:
                return ldrbPt(opcode, -rpar(opcode)); // LDRB Rd,[Rn],-Rm,ASR #i

            case 0x656: case 0x65E:
                return ldrbPt(opcode, -rprr(opcode)); // LDRB Rd,[Rn],-Rm,ROR #i

            case 0x680: case 0x688:
                return strPt(opcode, rpll(opcode)); // STR Rd,[Rn],Rm,LSL #i

            case 0x682: case 0x68A:
                return strPt(opcode, rplr(opcode)); // STR Rd,[Rn],Rm,LSR #i

            case 0x684: case 0x68C:
                return strPt(opcode, rpar(opcode)); // STR Rd,[Rn],Rm,ASR #i

            case 0x686: case 0x68E:
                return strPt(opcode, rprr(opcode)); // STR Rd,[Rn],Rm,ROR #i

            case 0x690: case 0x698:
                return ldrPt(opcode, rpll(opcode)); // LDR Rd,[Rn],Rm,LSL #i

            case 0x692: case 0x69A:
                return ldrPt(opcode, rplr(opcode)); // LDR Rd,[Rn],Rm,LSR #i

            case 0x694: case 0x69C:
                return ldrPt(opcode, rpar(opcode)); // LDR Rd,[Rn],Rm,ASR #i

            case 0x696: case 0x69E:
                return ldrPt(opcode, rprr(opcode)); // LDR Rd,[Rn],Rm,ROR #i

            case 0x6C0: case 0x6C8:
                return strbPt(opcode, rpll(opcode)); // STRB Rd,[Rn],Rm,LSL #i

            case 0x6C2: case 0x6CA:
                return strbPt(opcode, rplr(opcode)); // STRB Rd,[Rn],Rm,LSR #i

            case 0x6C4: case 0x6CC:
                return strbPt(opcode, rpar(opcode)); // STRB Rd,[Rn],Rm,ASR #i

            case 0x6C6: case 0x6CE:
                return strbPt(opcode, rprr(opcode)); // STRB Rd,[Rn],Rm,ROR #i

            case 0x6D0: case 0x6D8:
                return ldrbPt(opcode, rpll(opcode)); // LDRB Rd,[Rn],Rm,LSL #i

            case 0x6D2: case 0x6DA:
                return ldrbPt(opcode, rplr(opcode)); // LDRB Rd,[Rn],Rm,LSR #i

            case 0x6D4: case 0x6DC:
                return ldrbPt(opcode, rpar(opcode)); // LDRB Rd,[Rn],Rm,ASR #i

            case 0x6D6: case 0x6DE:
                return ldrbPt(opcode, rprr(opcode)); // LDRB Rd,[Rn],Rm,ROR #i

            case 0x700: case 0x708:
                return strOf(opcode, -rpll(opcode)); // STR Rd,[Rn,-Rm,LSL #i]

            case 0x702: case 0x70A:
                return strOf(opcode, -rplr(opcode)); // STR Rd,[Rn,-Rm,LSR #i]

            case 0x704: case 0x70C:
                return strOf(opcode, -rpar(opcode)); // STR Rd,[Rn,-Rm,ASR #i]

            case 0x706: case 0x70E:
                return strOf(opcode, -rprr(opcode)); // STR Rd,[Rn,-Rm,ROR #i]

            case 0x710: case 0x718:
                return ldrOf(opcode, -rpll(opcode)); // LDR Rd,[Rn,-Rm,LSL #i]

            case 0x712: case 0x71A:
                return ldrOf(opcode, -rplr(opcode)); // LDR Rd,[Rn,-Rm,LSR #i]

            case 0x714: case 0x71C:
                return ldrOf(opcode, -rpar(opcode)); // LDR Rd,[Rn,-Rm,ASR #i]

            case 0x716: case 0x71E:
                return ldrOf(opcode, -rprr(opcode)); // LDR Rd,[Rn,-Rm,ROR #i]

            case 0x720: case 0x728:
                return strPr(opcode, -rpll(opcode)); // STR Rd,[Rn,-Rm,LSL #i]!

            case 0x722: case 0x72A:
                return strPr(opcode, -rplr(opcode)); // STR Rd,[Rn,-Rm,LSR #i]!

            case 0x724: case 0x72C:
                return strPr(opcode, -rpar(opcode)); // STR Rd,[Rn,-Rm,ASR #i]!

            case 0x726: case 0x72E:
                return strPr(opcode, -rprr(opcode)); // STR Rd,[Rn,-Rm,ROR #i]!

            case 0x730: case 0x738:
                return ldrPr(opcode, -rpll(opcode)); // LDR Rd,[Rn,-Rm,LSL #i]!

            case 0x732: case 0x73A:
                return ldrPr(opcode, -rplr(opcode)); // LDR Rd,[Rn,-Rm,LSR #i]!

            case 0x734: case 0x73C:
                return ldrPr(opcode, -rpar(opcode)); // LDR Rd,[Rn,-Rm,ASR #i]!

            case 0x736: case 0x73E:
                return ldrPr(opcode, -rprr(opcode)); // LDR Rd,[Rn,-Rm,ROR #i]!

            case 0x740: case 0x748:
                return strbOf(opcode, -rpll(opcode)); // STRB Rd,[Rn,-Rm,LSL #i]

            case 0x742: case 0x74A:
                return strbOf(opcode, -rplr(opcode)); // STRB Rd,[Rn,-Rm,LSR #i]

            case 0x744: case 0x74C:
                return strbOf(opcode, -rpar(opcode)); // STRB Rd,[Rn,-Rm,ASR #i]

            case 0x746: case 0x74E:
                return strbOf(opcode, -rprr(opcode)); // STRB Rd,[Rn,-Rm,ROR #i]

            case 0x750: case 0x758:
                return ldrbOf(opcode, -rpll(opcode)); // LDRB Rd,[Rn,-Rm,LSL #i]

            case 0x752: case 0x75A:
                return ldrbOf(opcode, -rplr(opcode)); // LDRB Rd,[Rn,-Rm,LSR #i]

            case 0x754: case 0x75C:
                return ldrbOf(opcode, -rpar(opcode)); // LDRB Rd,[Rn,-Rm,ASR #i]

            case 0x756: case 0x75E:
                return ldrbOf(opcode, -rprr(opcode)); // LDRB Rd,[Rn,-Rm,ROR #i]

            case 0x760: case 0x768:
                return strbPr(opcode, -rpll(opcode)); // STRB Rd,[Rn,-Rm,LSL #i]!

            case 0x762: case 0x76A:
                return strbPr(opcode, -rplr(opcode)); // STRB Rd,[Rn,-Rm,LSR #i]!

            case 0x764: case 0x76C:
                return strbPr(opcode, -rpar(opcode)); // STRB Rd,[Rn,-Rm,ASR #i]!

            case 0x766: case 0x76E:
                return strbPr(opcode, -rprr(opcode)); // STRB Rd,[Rn,-Rm,ROR #i]!

            case 0x770: case 0x778:
                return ldrbPr(opcode, -rpll(opcode)); // LDRB Rd,[Rn,-Rm,LSL #i]!

            case 0x772: case 0x77A:
                return ldrbPr(opcode, -rplr(opcode)); // LDRB Rd,[Rn,-Rm,LSR #i]!

            case 0x774: case 0x77C:
                return ldrbPr(opcode, -rpar(opcode)); // LDRB Rd,[Rn,-Rm,ASR #i]!

            case 0x776: case 0x77E:
                return ldrbPr(opcode, -rprr(opcode)); // LDRB Rd,[Rn,-Rm,ROR #i]!

            case 0x780: case 0x788:
                return strOf(opcode, rpll(opcode)); // STR Rd,[Rn,Rm,LSL #i]

            case 0x782: case 0x78A:
                return strOf(opcode, rplr(opcode)); // STR Rd,[Rn,Rm,LSR #i]

            case 0x784: case 0x78C:
                return strOf(opcode, rpar(opcode)); // STR Rd,[Rn,Rm,ASR #i]

            case 0x786: case 0x78E:
                return strOf(opcode, rprr(opcode)); // STR Rd,[Rn,Rm,ROR #i]

            case 0x790: case 0x798:
                return ldrOf(opcode, rpll(opcode)); // LDR Rd,[Rn,Rm,LSL #i]

            case 0x792: case 0x79A:
                return ldrOf(opcode, rplr(opcode)); // LDR Rd,[Rn,Rm,LSR #i]

            case 0x794: case 0x79C:
                return ldrOf(opcode, rpar(opcode)); // LDR Rd,[Rn,Rm,ASR #i]

            case 0x796: case 0x79E:
                return ldrOf(opcode, rprr(opcode)); // LDR Rd,[Rn,Rm,ROR #i]

            case 0x7A0: case 0x7A8:
                return strPr(opcode, rpll(opcode)); // STR Rd,[Rn,Rm,LSL #i]!

            case 0x7A2: case 0x7AA:
                return strPr(opcode, rplr(opcode)); // STR Rd,[Rn,Rm,LSR #i]!

            case 0x7A4: case 0x7AC:
                return strPr(opcode, rpar(opcode)); // STR Rd,[Rn,Rm,ASR #i]!

            case 0x7A6: case 0x7AE:
                return strPr(opcode, rprr(opcode)); // STR Rd,[Rn,Rm,ROR #i]!

            case 0x7B0: case 0x7B8:
                return ldrPr(opcode, rpll(opcode)); // LDR Rd,[Rn,Rm,LSL #i]!

            case 0x7B2: case 0x7BA:
                return ldrPr(opcode, rplr(opcode)); // LDR Rd,[Rn,Rm,LSR #i]!

            case 0x7B4: case 0x7BC:
                return ldrPr(opcode, rpar(opcode)); // LDR Rd,[Rn,Rm,ASR #i]!

            case 0x7B6: case 0x7BE:
                return ldrPr(opcode, rprr(opcode)); // LDR Rd,[Rn,Rm,ROR #i]!

            case 0x7C0: case 0x7C8:
                return strbOf(opcode, rpll(opcode)); // STRB Rd,[Rn,Rm,LSL #i]

            case 0x7C2: case 0x7CA:
                return strbOf(opcode, rplr(opcode)); // STRB Rd,[Rn,Rm,LSR #i]

            case 0x7C4: case 0x7CC:
                return strbOf(opcode, rpar(opcode)); // STRB Rd,[Rn,Rm,ASR #i]

            case 0x7C6: case 0x7CE:
                return strbOf(opcode, rprr(opcode)); // STRB Rd,[Rn,Rm,ROR #i]

            case 0x7D0: case 0x7D8:
                return ldrbOf(opcode, rpll(opcode)); // LDRB Rd,[Rn,Rm,LSL #i]

            case 0x7D2: case 0x7DA:
                return ldrbOf(opcode, rplr(opcode)); // LDRB Rd,[Rn,Rm,LSR #i]

            case 0x7D4: case 0x7DC:
                return ldrbOf(opcode, rpar(opcode)); // LDRB Rd,[Rn,Rm,ASR #i]

            case 0x7D6: case 0x7DE:
                return ldrbOf(opcode, rprr(opcode)); // LDRB Rd,[Rn,Rm,ROR #i]

            case 0x7E0: case 0x7E8:
                return strbPr(opcode, rpll(opcode)); // STRB Rd,[Rn,Rm,LSL #i]!

            case 0x7E2: case 0x7EA:
                return strbPr(opcode, rplr(opcode)); // STRB Rd,[Rn,Rm,LSR #i]!

            case 0x7E4: case 0x7EC:
                return strbPr(opcode, rpar(opcode)); // STRB Rd,[Rn,Rm,ASR #i]!

            case 0x7E6: case 0x7EE:
                return strbPr(opcode, rprr(opcode)); // STRB Rd,[Rn,Rm,ROR #i]!

            case 0x7F0: case 0x7F8:
                return ldrbPr(opcode, rpll(opcode)); // LDRB Rd,[Rn,Rm,LSL #i]!

            case 0x7F2: case 0x7FA:
                return ldrbPr(opcode, rplr(opcode)); // LDRB Rd,[Rn,Rm,LSR #i]!

            case 0x7F4: case 0x7FC:
                return ldrbPr(opcode, rpar(opcode)); // LDRB Rd,[Rn,Rm,ASR #i]!

            case 0x7F6: case 0x7FE:
                return ldrbPr(opcode, rprr(opcode)); // LDRB Rd,[Rn,Rm,ROR #i]!



































            case 0xE01: case 0xE03: case 0xE05: case 0xE07:
            case 0xE09: case 0xE0B: case 0xE0D: case 0xE0F:
            case 0xE21: case 0xE23: case 0xE25: case 0xE27:
            case 0xE29: case 0xE2B: case 0xE2D: case 0xE2F:
            case 0xE41: case 0xE43: case 0xE45: case 0xE47:
            case 0xE49: case 0xE4B: case 0xE4D: case 0xE4F:
            case 0xE61: case 0xE63: case 0xE65: case 0xE67:
            case 0xE69: case 0xE6B: case 0xE6D: case 0xE6F:
            case 0xE81: case 0xE83: case 0xE85: case 0xE87:
            case 0xE89: case 0xE8B: case 0xE8D: case 0xE8F:
            case 0xEA1: case 0xEA3: case 0xEA5: case 0xEA7:
            case 0xEA9: case 0xEAB: case 0xEAD: case 0xEAF:
            case 0xEC1: case 0xEC3: case 0xEC5: case 0xEC7:
            case 0xEC9: case 0xECB: case 0xECD: case 0xECF:
            case 0xEE1: case 0xEE3: case 0xEE5: case 0xEE7:
            case 0xEE9: case 0xEEB: case 0xEED: case 0xEEF:
                return mcr(opcode); // MCR Pn,<cpopc>,Rd,Cn,Cm,<cp>

            case 0xE11: case 0xE13: case 0xE15: case 0xE17:
            case 0xE19: case 0xE1B: case 0xE1D: case 0xE1F:
            case 0xE31: case 0xE33: case 0xE35: case 0xE37:
            case 0xE39: case 0xE3B: case 0xE3D: case 0xE3F:
            case 0xE51: case 0xE53: case 0xE55: case 0xE57:
            case 0xE59: case 0xE5B: case 0xE5D: case 0xE5F:
            case 0xE71: case 0xE73: case 0xE75: case 0xE77:
            case 0xE79: case 0xE7B: case 0xE7D: case 0xE7F:
            case 0xE91: case 0xE93: case 0xE95: case 0xE97:
            case 0xE99: case 0xE9B: case 0xE9D: case 0xE9F:
            case 0xEB1: case 0xEB3: case 0xEB5: case 0xEB7:
            case 0xEB9: case 0xEBB: case 0xEBD: case 0xEBF:
            case 0xED1: case 0xED3: case 0xED5: case 0xED7:
            case 0xED9: case 0xEDB: case 0xEDD: case 0xEDF:
            case 0xEF1: case 0xEF3: case 0xEF5: case 0xEF7:
            case 0xEF9: case 0xEFB: case 0xEFD: case 0xEFF:
                return mrc(opcode); // MRC Pn,<cpopc>,Rd,Cn,Cm,<cp>
            default:
                LOG("Unknown ARM%d ARM opcode: 0x%X\n", ((cpu == 0) ? 9 : 7), opcode);
                return 1;
        }
    }
}

void Interpreter::sendInterrupt(int bit)
{
#ifdef NOODS_PROFILE
    if (profileEnabled) profile.irqRequests++;
#endif
    // Set the interrupt's request bit
    irf |= BIT(bit);

    // Trigger an interrupt if the conditions are met, or unhalt the CPU even if interrupts are disabled
    // The ARM9 additionally needs IME to be set for it to unhalt, but the ARM7 doesn't care
    if (ie & irf)
    {
        if (ime && !(cpsr & BIT(7)))
            core->schedule(Task(&interruptTask, (cpu == 1 && !core->isGbaMode()) ? 2 : 1, TASK_PROFILE_IRQ));
        else if (ime || cpu == 1)
            halted &= ~BIT(0);
    }
}

void Interpreter::interrupt()
{
    // Perform an interrupt if the conditions still hold
    if (ime && (ie & irf) && !(cpsr & BIT(7)))
    {
#ifdef NOODS_PROFILE
        if (profileEnabled) profile.irqEntries++;
#endif
        // Switch to interrupt mode, save the return address, and jump to the interrupt handler
        setCpsr((cpsr & ~0x3F) | 0x92, true); // ARM, IRQ, interrupts off
        *registers[14] = *registers[15] + ((*spsr & BIT(5)) ? 2 : 0);
        *registers[15] = ((cpu == 0) ? core->cp15.getExceptionAddr() : 0x00000000) + 0x18;
        flushPipeline();

        // Unhalt the CPU
        halted &= ~BIT(0);
    }
#ifdef NOODS_PROFILE
    else if (profileEnabled) profile.irqStaleTasks++;
#endif
}

void Interpreter::flushPipeline()
{
    // Adjust the program counter and refill the pipeline after a jump
    if (cpsr & BIT(5)) // THUMB mode
    {
        *registers[15] = (*registers[15] & ~1) + 2;
        pipeline[0] = core->memory.fetch<uint16_t>(cpu, *registers[15] - 2);
        pipeline[1] = core->memory.fetch<uint16_t>(cpu, *registers[15]);
    }
    else // ARM mode
    {
        *registers[15] = (*registers[15] & ~3) + 4;
        pipeline[0] = core->memory.fetch<uint32_t>(cpu, *registers[15] - 4);
        pipeline[1] = core->memory.fetch<uint32_t>(cpu, *registers[15]);
    }
}

bool Interpreter::refillPipelineDirect()
{
    // JIT commits land overwhelmingly in ordinary RAM/TCM. When both fetches
    // are backed by direct pages, refill the architectural two-entry pipeline
    // without paying for the generic Memory::read lookup/fallback machinery.
    // Gather everything before mutating PC/pipeline so a miss can fall back to
    // flushPipeline() with exactly the original state.
    if (cpsr & BIT(5))
    {
        uint32_t pc = *registers[15] & ~1u;
        uint32_t next = pc + 2u;
        uint8_t *page0 = core->memory.getDirectReadPageCached(cpu, pc);
        uint8_t *page1 = ((pc ^ next) & ~0xFFFu)
            ? core->memory.getDirectReadPageCached(cpu, next) : page0;
        if (!page0 || !page1)
            return false;

        uint16_t opcode0 = 0, opcode1 = 0;
        std::memcpy(&opcode0, page0 + (pc & 0xFFFu), sizeof(opcode0));
        std::memcpy(&opcode1, page1 + (next & 0xFFFu), sizeof(opcode1));
        *registers[15] = pc + 2u;
        pipeline[0] = opcode0;
        pipeline[1] = opcode1;
        return true;
    }

    uint32_t pc = *registers[15] & ~3u;
    uint32_t next = pc + 4u;
    uint8_t *page0 = core->memory.getDirectReadPageCached(cpu, pc);
    uint8_t *page1 = ((pc ^ next) & ~0xFFFu)
            ? core->memory.getDirectReadPageCached(cpu, next) : page0;
    if (!page0 || !page1)
        return false;

    uint32_t opcode0 = 0, opcode1 = 0;
    std::memcpy(&opcode0, page0 + (pc & 0xFFFu), sizeof(opcode0));
    std::memcpy(&opcode1, page1 + (next & 0xFFFu), sizeof(opcode1));
    *registers[15] = pc + 4u;
    pipeline[0] = opcode0;
    pipeline[1] = opcode1;
    return true;
}

void Interpreter::setCpsr(uint32_t value, bool save)
{
    // Swap banked registers if the CPU mode changed
    if ((value & 0x1F) != (cpsr & 0x1F))
    {
#ifdef NOODS_PROFILE
        if (profileEnabled && ((value & 0x1F) == 0x12 || (cpsr & 0x1F) == 0x12))
            profile.irqModeChanges++;
#endif
        switch (value & 0x1F)
        {
            case 0x10: // User
            case 0x1F: // System
                if (registers[8] != &registersUsr[8])
                {
                    registers[8]  = &registersUsr[8];
                    registers[9]  = &registersUsr[9];
                    registers[10] = &registersUsr[10];
                    registers[11] = &registersUsr[11];
                    registers[12] = &registersUsr[12];
                }
                registers[13] = &registersUsr[13];
                registers[14] = &registersUsr[14];
                spsr = nullptr;
                break;

            case 0x11: // FIQ
                registers[8]  = &registersFiq[0];
                registers[9]  = &registersFiq[1];
                registers[10] = &registersFiq[2];
                registers[11] = &registersFiq[3];
                registers[12] = &registersFiq[4];
                registers[13] = &registersFiq[5];
                registers[14] = &registersFiq[6];
                spsr = &spsrFiq;
                break;

            case 0x12: // IRQ
                if (registers[8] != &registersUsr[8])
                {
                    registers[8]  = &registersUsr[8];
                    registers[9]  = &registersUsr[9];
                    registers[10] = &registersUsr[10];
                    registers[11] = &registersUsr[11];
                    registers[12] = &registersUsr[12];
                }
                registers[13] = &registersIrq[0];
                registers[14] = &registersIrq[1];
                spsr = &spsrIrq;
                break;

            case 0x13: // Supervisor
                if (registers[8] != &registersUsr[8])
                {
                    registers[8]  = &registersUsr[8];
                    registers[9]  = &registersUsr[9];
                    registers[10] = &registersUsr[10];
                    registers[11] = &registersUsr[11];
                    registers[12] = &registersUsr[12];
                }
                registers[13] = &registersSvc[0];
                registers[14] = &registersSvc[1];
                spsr = &spsrSvc;
                break;

            case 0x17: // Abort
                if (registers[8] != &registersUsr[8])
                {
                    registers[8]  = &registersUsr[8];
                    registers[9]  = &registersUsr[9];
                    registers[10] = &registersUsr[10];
                    registers[11] = &registersUsr[11];
                    registers[12] = &registersUsr[12];
                }
                registers[13] = &registersAbt[0];
                registers[14] = &registersAbt[1];
                spsr = &spsrAbt;
                break;

            case 0x1B: // Undefined
                if (registers[8] != &registersUsr[8])
                {
                    registers[8]  = &registersUsr[8];
                    registers[9]  = &registersUsr[9];
                    registers[10] = &registersUsr[10];
                    registers[11] = &registersUsr[11];
                    registers[12] = &registersUsr[12];
                }
                registers[13] = &registersUnd[0];
                registers[14] = &registersUnd[1];
                spsr = &spsrUnd;
                break;

            default:
                LOG("Unknown ARM%d CPU mode: 0x%X\n", ((cpu == 0) ? 9 : 7), value & 0x1F);
                break;
        }
    }

    // Set the CPSR, saving the old value if requested
    if (save && spsr) *spsr = cpsr;
    cpsr = value;

    // Trigger an interrupt if the conditions are met
    if (ime && (ie & irf) && !(cpsr & BIT(7)))
        core->schedule(Task(&interruptTask, (cpu == 1 && !core->isGbaMode()) ? 2 : 1, TASK_PROFILE_IRQ));
}

int Interpreter::handleReserved(uint32_t opcode)
{
    // The ARM9-exclusive BLX instruction uses the reserved condition code, so let it run
    if ((opcode & 0x0E000000) == 0x0A000000)
        return 0;

    // If a DLDI function was jumped to, HLE it and return
    if (core->dldi.isFunction(*registers[15] - 8))
    {
        switch (opcode)
        {
            case DLDI_START:  *registers[0] = core->dldi.startup();                                                 break;
            case DLDI_INSERT: *registers[0] = core->dldi.isInserted();                                              break;
            case DLDI_READ:   *registers[0] = core->dldi.readSectors(*registers[0], *registers[1], *registers[2]);  break;
            case DLDI_WRITE:  *registers[0] = core->dldi.writeSectors(*registers[0], *registers[1], *registers[2]); break;
            case DLDI_CLEAR:  *registers[0] = core->dldi.clearStatus();                                             break;
            case DLDI_STOP:   *registers[0] = core->dldi.shutdown();                                                break;
        }
        return bx(14);
    }

    LOG("Unknown ARM%d ARM opcode: 0x%X\n", ((cpu == 0) ? 9 : 7), opcode);
    return 1;
}

void Interpreter::writeIme(uint8_t value)
{
    // Write to the IME register
    ime = value & 0x01;

    // Trigger an interrupt if the conditions are met
    if (ime && (ie & irf) && !(cpsr & BIT(7)))
        core->schedule(Task(&interruptTask, (cpu == 1 && !core->isGbaMode()) ? 2 : 1, TASK_PROFILE_IRQ));
}

void Interpreter::writeIe(uint32_t mask, uint32_t value)
{
    // Write to the IE register
    mask &= ((cpu == 0) ? 0x003F3F7F : (core->isGbaMode() ? 0x3FFF : 0x01FF3FFF));
    ie = (ie & ~mask) | (value & mask);

    // Trigger an interrupt if the conditions are met
    if (ime && (ie & irf) && !(cpsr & BIT(7)))
        core->schedule(Task(&interruptTask, (cpu == 1 && !core->isGbaMode()) ? 2 : 1, TASK_PROFILE_IRQ));
}

void Interpreter::writeIrf(uint32_t mask, uint32_t value)
{
    // Write to the IF register
    // Setting a bit actually clears it to acknowledge an interrupt
    irf &= ~(value & mask);
}

void Interpreter::writePostFlg(uint8_t value)
{
    // Write to the POSTFLG register
    // The first bit can be set, but never cleared
    // For some reason, the second bit is writable on the ARM9
    postFlg |= value & 0x01;
    if (cpu == 0) postFlg = (postFlg & ~0x02) | (value & 0x02);
}
