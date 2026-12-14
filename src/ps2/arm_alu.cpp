#include "../defines.h"
#include "arm_alu.h"
#include "arm9_dsp.h"
#include "arm9_memory_ops.h"
#include "arm9_branch.h"
#include "arm_pc_ops.h"
#include "arm_extra_mem.h"
#include "arm_system_ops.h"

#include <cstdio>

namespace
{
uint32_t arithmeticShiftRight(uint32_t value, uint32_t amount)
{
    if (amount >= 32)
        return (value & 0x80000000u) ? 0xFFFFFFFFu : 0;

    uint32_t result = value >> amount;
    if (value & 0x80000000u)
        result |= ~(0xFFFFFFFFu >> amount);
    return result;
}
}

bool Ps2ArmAlu::applyImmediateShift(uint32_t value, uint8_t type,
    uint8_t encodedAmount, uint32_t *result)
{
    if (!result)
        return false;

    switch (type)
    {
        case 0: // LSL #0 means no shift.
            *result = encodedAmount ? value << encodedAmount : value;
            return true;

        case 1: // LSR #0 encodes LSR #32.
            *result = encodedAmount ? value >> encodedAmount : 0;
            return true;

        case 2: // ASR #0 encodes ASR #32.
            *result = arithmeticShiftRight(value,
                encodedAmount ? encodedAmount : 32u);
            return true;

        case 3:
            // ROR #0 is RRX and depends on CPSR.C. The current no-flags block
            // ABI intentionally has no CPSR input, so leave it to interpreter.
            if (!encodedAmount)
                return false;
            *result = (value >> encodedAmount) |
                (value << (32u - encodedAmount));
            return true;
    }

    return false;
}

bool Ps2ArmAlu::applyRegisterShift(uint32_t value, uint8_t type,
    uint32_t registerAmount, uint32_t *result)
{
    if (!result)
        return false;

    uint32_t amount = registerAmount & 0xFFu;
    if (!amount)
    {
        *result = value;
        return true;
    }

    switch (type)
    {
        case 0: // LSL Rs
            *result = (amount < 32) ? value << amount : 0;
            return true;

        case 1: // LSR Rs
            *result = (amount < 32) ? value >> amount : 0;
            return true;

        case 2: // ASR Rs
            *result = arithmeticShiftRight(value, amount);
            return true;

        case 3: // ROR Rs
        {
            uint32_t rotate = amount & 31u;
            *result = rotate
                ? (value >> rotate) | (value << (32u - rotate))
                : value;
            return true;
        }
    }

    return false;
}

namespace
{
bool immediateShiftCarry(uint32_t value, uint8_t type, uint8_t amount,
    bool oldCarry, bool *carry)
{
    if (!carry)
        return false;
    switch (type)
    {
        case 0: // LSL #0 preserves carry.
            *carry = amount ? ((value >> (32u - amount)) & 1u) : oldCarry;
            return true;
        case 1: // LSR #0 encodes #32.
            *carry = amount ? ((value >> (amount - 1u)) & 1u)
                            : ((value >> 31) & 1u);
            return true;
        case 2: // ASR #0 encodes #32.
            *carry = amount ? ((value >> (amount - 1u)) & 1u)
                            : ((value >> 31) & 1u);
            return true;
        case 3:
            if (!amount)
                return false; // RRX remains outside the admitted subset.
            *carry = (value >> (amount - 1u)) & 1u;
            return true;
    }
    return false;
}

bool registerShiftCarry(uint32_t value, uint8_t type, uint32_t amountValue,
    bool oldCarry, bool *carry)
{
    if (!carry)
        return false;
    uint32_t amount = amountValue & 0xFFu;
    if (!amount)
    {
        *carry = oldCarry;
        return true;
    }

    switch (type)
    {
        case 0: // LSL Rs
            *carry = (amount < 32) ? ((value >> (32u - amount)) & 1u)
                : (amount == 32 ? (value & 1u) : false);
            return true;
        case 1: // LSR Rs
            *carry = (amount < 32) ? ((value >> (amount - 1u)) & 1u)
                : (amount == 32 ? ((value >> 31) & 1u) : false);
            return true;
        case 2: // ASR Rs
            *carry = (amount < 32) ? ((value >> (amount - 1u)) & 1u)
                : ((value >> 31) & 1u);
            return true;
        case 3: // ROR Rs
        {
            uint32_t rotate = amount & 31u;
            *carry = rotate ? ((value >> (rotate - 1u)) & 1u)
                            : ((value >> 31) & 1u);
            return true;
        }
    }
    return false;
}
}

bool Ps2ArmAlu::conditionPassed(uint8_t condition, uint32_t cpsr)
{
    bool n = (cpsr & BIT(31)) != 0;
    bool z = (cpsr & BIT(30)) != 0;
    bool c = (cpsr & BIT(29)) != 0;
    bool v = (cpsr & BIT(28)) != 0;

    switch (condition & 0xFu)
    {
        case 0x0: return z;
        case 0x1: return !z;
        case 0x2: return c;
        case 0x3: return !c;
        case 0x4: return n;
        case 0x5: return !n;
        case 0x6: return v;
        case 0x7: return !v;
        case 0x8: return c && !z;
        case 0x9: return !c || z;
        case 0xA: return n == v;
        case 0xB: return n != v;
        case 0xC: return !z && n == v;
        case 0xD: return z || n != v;
        case 0xE: return true;
        default:  return false;
    }
}

bool Ps2ArmAlu::decode(uint32_t opcode, Decoded *decoded)
{
    if (!decoded ||
        (opcode & 0x0C000000u) != 0)
        return false;

    *decoded = Decoded();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->immediate = (opcode & 0x02000000u) != 0;
    decoded->setFlags = (opcode & 0x00100000u) != 0;
    decoded->operation = static_cast<uint8_t>((opcode >> 21) & 0xF);
    decoded->rn = static_cast<uint8_t>((opcode >> 16) & 0xF);
    decoded->rd = static_cast<uint8_t>((opcode >> 12) & 0xF);
    decoded->rm = static_cast<uint8_t>(opcode & 0xF);
    decoded->writesResult = decoded->operation < 8 || decoded->operation > 11;

    // TST/TEQ/CMP/CMN have a fixed S=1, Rd=0 encoding and only update flags.
    // Rejecting the other encodings avoids admitting overlapping PSR/system
    // instructions as ordinary data processing operations.
    if (!decoded->writesResult && (!decoded->setFlags || decoded->rd != 0))
        return false;

    if (!decoded->immediate)
    {
        decoded->shiftType = static_cast<uint8_t>((opcode >> 5) & 0x3);
        if (opcode & BIT(4))
        {
            // Bit 7 distinguishes data-processing register shifts from the
            // multiply/extra-transfer encodings that share bits 4-7.
            if (opcode & BIT(7))
                return false;
            decoded->registerShift = true;
            decoded->rs = static_cast<uint8_t>((opcode >> 8) & 0xF);
        }
        else
        {
            decoded->shiftAmount = static_cast<uint8_t>((opcode >> 7) & 0x1F);
        }
    }

    if ((decoded->writesResult && decoded->rd == 15) ||
        (!decoded->immediate && decoded->rm == 15) ||
        (decoded->registerShift && decoded->rs == 15) ||
        (decoded->operation != 13 && decoded->operation != 15 &&
            decoded->rn == 15))
        return false;

    switch (decoded->operation)
    {
        case 0:  // AND
        case 1:  // EOR
        case 2:  // SUB
        case 3:  // RSB
        case 4:  // ADD
        case 5:  // ADC
        case 6:  // SBC
        case 7:  // RSC
        case 8:  // TST
        case 9:  // TEQ
        case 10: // CMP
        case 11: // CMN
        case 12: // ORR
        case 13: // MOV
        case 14: // BIC
        case 15: // MVN
            break;
        default:
            return false;
    }

    if (decoded->immediate)
    {
        uint32_t value = opcode & 0xFFu;
        uint32_t rotate = ((opcode >> 8) & 0xFu) * 2u;
        decoded->immediateRotate = static_cast<uint8_t>(rotate);
        if (rotate)
            value = (value >> rotate) | (value << (32u - rotate));
        decoded->immediateValue = value;
    }

    return true;
}

bool Ps2ArmAlu::decodeMultiply(uint32_t opcode, DecodedMultiply *decoded)
{
    // ARM short multiply encoding (MUL/MLA). Long multiplies use a separate
    // encoding and remain outside this first dynarec subset.
    if (!decoded || (opcode & 0x0FC000F0u) != 0x00000090u)
        return false;

    *decoded = DecodedMultiply();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->accumulate = (opcode & BIT(21)) != 0;
    decoded->setFlags = (opcode & BIT(20)) != 0;
    decoded->rd = static_cast<uint8_t>((opcode >> 16) & 0xFu);
    decoded->rn = static_cast<uint8_t>((opcode >> 12) & 0xFu);
    decoded->rs = static_cast<uint8_t>((opcode >> 8) & 0xFu);
    decoded->rm = static_cast<uint8_t>(opcode & 0xFu);

    if (decoded->condition == 0xFu || decoded->rd == 15 ||
        decoded->rs == 15 || decoded->rm == 15 ||
        (decoded->accumulate && decoded->rn == 15))
        return false;

    // MUL's unused Rn field is architecturally zero in the canonical encoding.
    if (!decoded->accumulate && decoded->rn != 0)
        return false;

    return true;
}

bool Ps2ArmAlu::decodeLongMultiply(uint32_t opcode,
    DecodedLongMultiply *decoded)
{
    if (!decoded || (opcode & 0x0F8000F0u) != 0x00800090u)
        return false;

    *decoded = DecodedLongMultiply();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->signedMultiply = (opcode & BIT(22)) != 0;
    decoded->accumulate = (opcode & BIT(21)) != 0;
    decoded->setFlags = (opcode & BIT(20)) != 0;
    decoded->rdHi = static_cast<uint8_t>((opcode >> 16) & 0xFu);
    decoded->rdLo = static_cast<uint8_t>((opcode >> 12) & 0xFu);
    decoded->rs = static_cast<uint8_t>((opcode >> 8) & 0xFu);
    decoded->rm = static_cast<uint8_t>(opcode & 0xFu);

    if (decoded->condition == 0xFu || decoded->rdHi == 15 ||
        decoded->rdLo == 15 || decoded->rs == 15 || decoded->rm == 15 ||
        decoded->rdHi == decoded->rdLo)
        return false;

    return true;
}

bool Ps2ArmAlu::decodePsrTransfer(uint32_t opcode,
    DecodedPsrTransfer *decoded)
{
    if (!decoded)
        return false;

    *decoded = DecodedPsrTransfer();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    if (decoded->condition == 0xFu)
        return false;

    // MRS Rd,CPSR. SPSR remains outside the generated-state ABI because
    // ArmAluState intentionally models only the current CPSR.
    if ((opcode & 0x0FFF0FFFu) == 0x010F0000u)
    {
        decoded->write = false;
        decoded->rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);
        return decoded->rd != 15;
    }

    // MSR CPSR_<fields>,Rm.
    if ((opcode & 0x0FF0FFF0u) == 0x0120F000u)
    {
        decoded->write = true;
        decoded->fieldMask = static_cast<uint8_t>((opcode >> 16) & 0xFu);
        decoded->rm = static_cast<uint8_t>(opcode & 0xFu);
        return decoded->fieldMask && decoded->rm != 15;
    }

    // MSR CPSR_<fields>,#imm. ARM immediates use the normal imm8 ROR(2*n)
    // encoding. SPSR (R bit) is excluded by the fixed mask.
    if ((opcode & 0x0FF0F000u) == 0x0320F000u)
    {
        decoded->write = true;
        decoded->immediate = true;
        decoded->fieldMask = static_cast<uint8_t>((opcode >> 16) & 0xFu);
        uint32_t value = opcode & 0xFFu;
        const uint32_t rotate = ((opcode >> 8) & 0xFu) * 2u;
        if (rotate)
            value = (value >> rotate) | (value << (32u - rotate));
        decoded->immediateValue = value;
        return decoded->fieldMask != 0;
    }

    return false;
}

bool Ps2ArmAlu::executePsrTransfer(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr)
{
    DecodedPsrTransfer decoded;
    if (!registers || !cpsr || !decodePsrTransfer(opcode, &decoded))
        return false;
    if (!conditionPassed(decoded.condition, *cpsr))
        return true;

    if (!decoded.write)
    {
        registers[decoded.rd] = *cpsr;
        return true;
    }

    const uint32_t value = decoded.immediate
        ? decoded.immediateValue : registers[decoded.rm];
    uint32_t next = *cpsr;

    if (decoded.fieldMask & 0x1u)
    {
        const uint32_t mask = ((next & 0x1Fu) == 0x10u)
            ? 0x000000E0u : 0x000000FFu;
        next = (next & ~mask) | (value & mask);
    }
    for (uint32_t byte = 1; byte < 4; byte++)
    {
        if (!(decoded.fieldMask & (1u << byte)))
            continue;
        const uint32_t mask = 0xFFu << (byte * 8u);
        next = (next & ~mask) | (value & mask);
    }

    *cpsr = next;
    return true;
}

bool Ps2ArmAlu::decodeBranch(uint32_t opcode, DecodedBranch *decoded)
{
    if (!decoded || (opcode & 0x0E000000u) != 0x0A000000u)
        return false;

    uint8_t condition = static_cast<uint8_t>(opcode >> 28);
    if (condition == 0xFu) // ARMv5 BLX immediate, not a normal B/BL condition.
        return false;

    int32_t offset = static_cast<int32_t>(opcode & 0x00FFFFFFu);
    if (offset & 0x00800000)
        offset |= static_cast<int32_t>(0xFF000000u);
    offset *= 4;

    decoded->condition = condition;
    decoded->link = (opcode & BIT(24)) != 0;
    decoded->offset = offset;
    return true;
}

bool Ps2ArmAlu::decodeBranchExchange(uint32_t opcode,
    DecodedBranchExchange *decoded)
{
    if (!decoded)
        return false;

    const uint32_t form = opcode & 0x0FFFFFF0u;
    if (form != 0x012FFF10u && form != 0x012FFF30u)
        return false;

    uint8_t condition = static_cast<uint8_t>(opcode >> 28);
    uint8_t rm = static_cast<uint8_t>(opcode & 0xFu);
    if (condition == 0xFu || rm == 15)
        return false;

    decoded->condition = condition;
    decoded->rm = rm;
    decoded->link = (form == 0x012FFF30u);
    return true;
}

bool Ps2ArmAlu::decodeHalfwordTransfer(uint32_t opcode,
    DecodedHalfwordTransfer *decoded)
{
    // ARM extra load/store encoding. Admit unsigned halfword transfers plus
    // the load-only signed-byte/signed-halfword forms. Store encodings with
    // S=1 are doubleword/reserved forms and stay outside this dynarec subset.
    if (!decoded || (opcode & 0x0E000090u) != 0x00000090u)
        return false;

    uint8_t extraType = static_cast<uint8_t>((opcode >> 5) & 0x3u);
    if (!extraType)
        return false;

    bool load = (opcode & BIT(20)) != 0;
    if (extraType >= 2u && !load)
        return false;

    *decoded = DecodedHalfwordTransfer();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->load = load;
    decoded->signedLoad = extraType >= 2u;
    decoded->byteLoad = extraType == 2u;
    decoded->immediate = (opcode & BIT(22)) != 0;
    decoded->preIndex = (opcode & BIT(24)) != 0;
    decoded->addOffset = (opcode & BIT(23)) != 0;
    decoded->writeBack = (opcode & BIT(21)) != 0 || !decoded->preIndex;
    decoded->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
    decoded->rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);
    decoded->rm = static_cast<uint8_t>(opcode & 0xFu);

    // NV, PC operands and the unprivileged post-indexed form are deliberately
    // outside the shadow ABI. LDRH writeback with Rn == Rd is unpredictable.
    if (decoded->condition == 0xFu || decoded->rn == 15 ||
        decoded->rd == 15 || (!decoded->preIndex && (opcode & BIT(21))) ||
        (decoded->load && decoded->writeBack && decoded->rn == decoded->rd))
        return false;

    if (decoded->immediate)
    {
        decoded->immediateOffset = static_cast<uint8_t>(
            ((opcode >> 4) & 0xF0u) | (opcode & 0xFu));
    }
    else if ((opcode & 0x00000F00u) != 0 || decoded->rm == 15)
    {
        return false;
    }

    return true;
}

bool Ps2ArmAlu::executeHalfwordTransfer(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr, void *context,
    ReadHalfword read, WriteHalfword write)
{
    if (!registers)
        return false;

    DecodedHalfwordTransfer decoded;
    if (!decodeHalfwordTransfer(opcode, &decoded) || decoded.signedLoad ||
        (decoded.condition != 0xEu && !cpsr))
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t base = registers[decoded.rn];
    uint32_t offset = decoded.immediate
        ? decoded.immediateOffset : registers[decoded.rm];
    uint32_t adjusted = decoded.addOffset ? base + offset : base - offset;
    uint32_t address = decoded.preIndex ? adjusted : base;

    if (decoded.load)
    {
        uint16_t value = 0;
        if (!read || !read(context, address, &value))
            return false;
        registers[decoded.rd] = value;
    }
    else
    {
        if (!write || !write(context, address,
            static_cast<uint16_t>(registers[decoded.rd])))
            return false;
    }

    if (decoded.writeBack)
        registers[decoded.rn] = adjusted;
    return true;
}

bool Ps2ArmAlu::decodeSingleTransfer(uint32_t opcode,
    DecodedSingleTransfer *decoded)
{
    // ARM single data transfer. Start with aligned 32-bit LDR/STR only;
    // byte transfers, PC operands and unprivileged post-index forms remain in
    // the interpreter until their exact ARM9 semantics are gated separately.
    if (!decoded || (opcode & 0x0C000000u) != 0x04000000u ||
        (opcode & BIT(22)))
        return false;

    *decoded = DecodedSingleTransfer();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->load = (opcode & BIT(20)) != 0;
    decoded->registerOffset = (opcode & BIT(25)) != 0;
    decoded->preIndex = (opcode & BIT(24)) != 0;
    decoded->addOffset = (opcode & BIT(23)) != 0;
    decoded->writeBack = (opcode & BIT(21)) != 0 || !decoded->preIndex;
    decoded->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
    decoded->rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);

    if (decoded->condition == 0xFu || decoded->rn == 15 ||
        decoded->rd == 15 || (!decoded->preIndex && (opcode & BIT(21))) ||
        (decoded->writeBack && decoded->rn == decoded->rd))
        return false;

    if (!decoded->registerOffset)
    {
        decoded->immediateOffset =
            static_cast<uint16_t>(opcode & 0x0FFFu);
        return true;
    }

    // Register-offset single transfers use only an immediate shifter.
    if (opcode & BIT(4))
        return false;
    decoded->rm = static_cast<uint8_t>(opcode & 0xFu);
    decoded->shiftType = static_cast<uint8_t>((opcode >> 5) & 0x3u);
    decoded->shiftAmount = static_cast<uint8_t>((opcode >> 7) & 0x1Fu);
    if (decoded->rm == 15 ||
        (decoded->shiftType == 3 && decoded->shiftAmount == 0))
        return false; // RRX consumes CPSR.C.
    return true;
}

bool Ps2ArmAlu::executeSingleTransfer(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr, void *context,
    ReadWord read, WriteWord write)
{
    if (!registers)
        return false;

    DecodedSingleTransfer decoded;
    if (!decodeSingleTransfer(opcode, &decoded) ||
        (decoded.condition != 0xEu && !cpsr))
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t offset = decoded.immediateOffset;
    if (decoded.registerOffset &&
        !applyImmediateShift(registers[decoded.rm], decoded.shiftType,
            decoded.shiftAmount, &offset))
        return false;

    uint32_t base = registers[decoded.rn];
    uint32_t adjusted = decoded.addOffset ? base + offset : base - offset;
    uint32_t address = decoded.preIndex ? adjusted : base;

    if (decoded.load)
    {
        uint32_t value = 0;
        if (!read || !read(context, address, &value))
            return false;
        registers[decoded.rd] = value;
    }
    else
    {
        if (!write || !write(context, address, registers[decoded.rd]))
            return false;
    }

    if (decoded.writeBack)
        registers[decoded.rn] = adjusted;
    return true;
}

bool Ps2ArmAlu::decodeByteTransfer(uint32_t opcode,
    DecodedByteTransfer *decoded)
{
    if (!decoded || (opcode & 0x0C000000u) != 0x04000000u ||
        !(opcode & BIT(22)))
        return false;

    *decoded = DecodedByteTransfer();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->load = (opcode & BIT(20)) != 0;
    decoded->registerOffset = (opcode & BIT(25)) != 0;
    decoded->preIndex = (opcode & BIT(24)) != 0;
    decoded->addOffset = (opcode & BIT(23)) != 0;
    decoded->writeBack = (opcode & BIT(21)) != 0 || !decoded->preIndex;
    decoded->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
    decoded->rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);

    if (decoded->condition == 0xFu || decoded->rn == 15 ||
        decoded->rd == 15 || (!decoded->preIndex && (opcode & BIT(21))) ||
        (decoded->writeBack && decoded->rn == decoded->rd))
        return false;

    if (!decoded->registerOffset)
    {
        decoded->immediateOffset = static_cast<uint16_t>(opcode & 0x0FFFu);
        return true;
    }

    if (opcode & BIT(4))
        return false;
    decoded->rm = static_cast<uint8_t>(opcode & 0xFu);
    decoded->shiftType = static_cast<uint8_t>((opcode >> 5) & 0x3u);
    decoded->shiftAmount = static_cast<uint8_t>((opcode >> 7) & 0x1Fu);
    if (decoded->rm == 15 ||
        (decoded->shiftType == 3 && decoded->shiftAmount == 0))
        return false;
    return true;
}

bool Ps2ArmAlu::executeByteTransfer(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr, void *context,
    ReadByte read, WriteByte write)
{
    if (!registers)
        return false;

    DecodedByteTransfer decoded;
    if (!decodeByteTransfer(opcode, &decoded) ||
        (decoded.condition != 0xEu && !cpsr))
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t offset = decoded.immediateOffset;
    if (decoded.registerOffset &&
        !applyImmediateShift(registers[decoded.rm], decoded.shiftType,
            decoded.shiftAmount, &offset))
        return false;

    uint32_t base = registers[decoded.rn];
    uint32_t adjusted = decoded.addOffset ? base + offset : base - offset;
    uint32_t address = decoded.preIndex ? adjusted : base;

    if (decoded.load)
    {
        uint8_t value = 0;
        if (!read || !read(context, address, &value))
            return false;
        registers[decoded.rd] = value;
    }
    else
    {
        if (!write || !write(context, address,
            static_cast<uint8_t>(registers[decoded.rd])))
            return false;
    }

    if (decoded.writeBack)
        registers[decoded.rn] = adjusted;
    return true;
}

bool Ps2ArmAlu::decodeLiteralLoad(uint32_t opcode,
    DecodedLiteralLoad *decoded)
{
    if (!decoded || (opcode & 0x0C000000u) != 0x04000000u ||
        !(opcode & BIT(20)) || (opcode & BIT(22)) || (opcode & BIT(25)) ||
        !(opcode & BIT(24)) || (opcode & BIT(21)) ||
        ((opcode >> 16) & 0xFu) != 15u)
        return false;

    *decoded = DecodedLiteralLoad();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->addOffset = (opcode & BIT(23)) != 0;
    decoded->rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);
    decoded->immediateOffset = static_cast<uint16_t>(opcode & 0x0FFFu);
    return decoded->condition != 0xFu && decoded->rd != 15;
}

bool Ps2ArmAlu::executeLiteralLoad(uint32_t opcode, uint32_t pc,
    uint32_t registers[16], uint32_t *cpsr, void *context, ReadWord read)
{
    if (!registers)
        return false;

    DecodedLiteralLoad decoded;
    if (!decodeLiteralLoad(opcode, &decoded) ||
        (decoded.condition != 0xEu && !cpsr))
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t base = pc + 8u;
    uint32_t address = decoded.addOffset
        ? base + decoded.immediateOffset : base - decoded.immediateOffset;
    uint32_t value = 0;
    if (!read || !read(context, address, &value))
        return false;
    registers[decoded.rd] = value;
    return true;
}

bool Ps2ArmAlu::decodeSingleBlockTransfer(uint32_t opcode,
    DecodedSingleBlockTransfer *decoded)
{
    // First block-transfer subset: one ordinary register in increment-after
    // mode. This directly covers the common ARM copy-loop form while leaving
    // user-bank, PC-list and multi-register ordering edge cases to interpreter.
    if (!decoded || (opcode & 0x0E000000u) != 0x08000000u ||
        (opcode & BIT(24)) || !(opcode & BIT(23)) || (opcode & BIT(22)))
        return false;

    uint16_t list = static_cast<uint16_t>(opcode);
    if (!list || (list & (list - 1)) || (list & BIT(15)))
        return false;

    *decoded = DecodedSingleBlockTransfer();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->load = (opcode & BIT(20)) != 0;
    decoded->writeBack = (opcode & BIT(21)) != 0;
    decoded->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
    decoded->reg = static_cast<uint8_t>(__builtin_ctz(list));

    if (decoded->condition == 0xFu || decoded->rn == 15 ||
        (decoded->writeBack && decoded->rn == decoded->reg))
        return false;
    return true;
}

bool Ps2ArmAlu::decodeMultiBlockTransfer(uint32_t opcode,
    DecodedMultiBlockTransfer *decoded)
{
    if (!decoded || (opcode & 0x0E000000u) != 0x08000000u ||
        (opcode & BIT(22)))
        return false;

    bool preIndex = (opcode & BIT(24)) != 0;
    bool addOffset = (opcode & BIT(23)) != 0;

    uint16_t list = static_cast<uint16_t>(opcode);
    uint8_t count = static_cast<uint8_t>(__builtin_popcount(list));
    // PC remains outside the direct subset. With PC and Rn excluded below,
    // at most 14 general registers can participate; the generated journal has
    // room for all of them.
    if (!count || count > 14 || (list & BIT(15)) ||
        (count == 1 && !preIndex && addOffset))
        return false;

    *decoded = DecodedMultiBlockTransfer();
    decoded->condition = static_cast<uint8_t>(opcode >> 28);
    decoded->load = (opcode & BIT(20)) != 0;
    decoded->decrementBefore = preIndex && !addOffset;
    // Address of the lowest-numbered register, then ascending memory order.
    decoded->firstOffset = addOffset ? (preIndex ? 4 : 0)
        : -static_cast<int>(count * 4u) + (preIndex ? 0 : 4);
    decoded->writeBackDelta = addOffset ? count * 4 : -static_cast<int>(count * 4u);
    decoded->writeBack = (opcode & BIT(21)) != 0;
    decoded->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
    decoded->count = count;
    decoded->registerMask = list;

    if (decoded->condition == 0xFu || decoded->rn == 15 ||
        (list & static_cast<uint16_t>(1u << decoded->rn)))
        return false;
    return true;
}

bool Ps2ArmAlu::executeSingleBlockTransfer(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr, void *context,
    ReadWord read, WriteWord write)
{
    if (!registers)
        return false;

    DecodedSingleBlockTransfer decoded;
    if (!decodeSingleBlockTransfer(opcode, &decoded) ||
        (decoded.condition != 0xEu && !cpsr))
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t address = registers[decoded.rn];
    if (decoded.load)
    {
        uint32_t value = 0;
        if (!read || !read(context, address, &value))
            return false;
        registers[decoded.reg] = value;
    }
    else
    {
        if (!write || !write(context, address, registers[decoded.reg]))
            return false;
    }

    if (decoded.writeBack)
        registers[decoded.rn] = address + 4u;
    return true;
}

bool Ps2ArmAlu::executeMultiBlockTransfer(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr, void *context,
    ReadWord read, WriteWord write)
{
    if (!registers)
        return false;

    DecodedMultiBlockTransfer decoded;
    if (!decodeMultiBlockTransfer(opcode, &decoded) ||
        (decoded.condition != 0xEu && !cpsr))
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t base = registers[decoded.rn];
    uint32_t address = base + static_cast<int32_t>(decoded.firstOffset);
    uint16_t mask = decoded.registerMask;
    while (mask)
    {
        uint8_t reg = static_cast<uint8_t>(__builtin_ctz(mask));
        if (decoded.load)
        {
            uint32_t value = 0;
            if (!read || !read(context, address, &value))
                return false;
            registers[reg] = value;
        }
        else if (!write || !write(context, address, registers[reg]))
        {
            return false;
        }
        address += 4u;
        mask = static_cast<uint16_t>(mask & (mask - 1));
    }

    if (decoded.writeBack)
    {
        registers[decoded.rn] = base + static_cast<int32_t>(decoded.writeBackDelta);
    }
    return true;
}

bool Ps2ArmAlu::executeBranch(uint32_t opcode, uint32_t pc, uint32_t cpsr,
    uint32_t *nextPc, uint32_t registers[16])
{
    if (!nextPc)
        return false;

    DecodedBranch decoded;
    if (!decodeBranch(opcode, &decoded))
        return false;

    bool taken = conditionPassed(decoded.condition, cpsr);
    if (taken && decoded.link)
    {
        if (!registers)
            return false;
        // NooDS Interpreter::bl stores the architectural return address.
        registers[14] = pc + 4u;
    }

    *nextPc = taken
        ? pc + 8u + static_cast<uint32_t>(decoded.offset)
        : pc + 4u;
    return true;
}

bool Ps2ArmAlu::executeBranchExchange(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr, uint32_t *nextPc, uint32_t pc)
{
    if (!registers || !cpsr || !nextPc)
        return false;

    DecodedBranchExchange decoded;
    if (!decodeBranchExchange(opcode, &decoded))
        return false;
    if (!conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t target = registers[decoded.rm];
    if (decoded.link)
        registers[14] = pc + 4u;

    if (target & 1u)
        *cpsr |= BIT(5);
    else
        *cpsr &= ~BIT(5);
    *nextPc = target & ~1u;
    return true;
}

bool Ps2ArmAlu::executeMultiply(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr)
{
    if (!registers)
        return false;

    DecodedMultiply decoded;
    if (!decodeMultiply(opcode, &decoded))
        return false;
    if ((decoded.condition != 0xEu || decoded.setFlags) && !cpsr)
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint32_t result = static_cast<uint32_t>(
        static_cast<uint64_t>(registers[decoded.rm]) *
        static_cast<uint64_t>(registers[decoded.rs]));
    if (decoded.accumulate)
        result += registers[decoded.rn];

    registers[decoded.rd] = result;
    if (decoded.setFlags)
    {
        uint32_t flags = result & BIT(31);
        if (!result)
            flags |= BIT(30);
        // Match NooDS ARM9 MULS/MLAS: update N/Z, preserve C/V and mode bits.
        *cpsr = (*cpsr & 0x3FFFFFFFu) | flags;
    }
    return true;
}

bool Ps2ArmAlu::executeLongMultiply(uint32_t opcode,
    uint32_t registers[16], uint32_t *cpsr)
{
    if (!registers)
        return false;

    DecodedLongMultiply decoded;
    if (!decodeLongMultiply(opcode, &decoded))
        return false;
    if ((decoded.condition != 0xEu || decoded.setFlags) && !cpsr)
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    uint64_t product = 0;
    if (decoded.signedMultiply)
    {
        int64_t signedProduct =
            static_cast<int64_t>(static_cast<int32_t>(registers[decoded.rm])) *
            static_cast<int64_t>(static_cast<int32_t>(registers[decoded.rs]));
        product = static_cast<uint64_t>(signedProduct);
    }
    else
    {
        product = static_cast<uint64_t>(registers[decoded.rm]) *
            static_cast<uint64_t>(registers[decoded.rs]);
    }

    if (decoded.accumulate)
    {
        uint64_t accumulator =
            (static_cast<uint64_t>(registers[decoded.rdHi]) << 32) |
            registers[decoded.rdLo];
        product += accumulator;
    }

    registers[decoded.rdLo] = static_cast<uint32_t>(product);
    registers[decoded.rdHi] = static_cast<uint32_t>(product >> 32);

    if (decoded.setFlags)
    {
        uint32_t high = registers[decoded.rdHi];
        uint32_t flags = high & BIT(31);
        // Match the current NooDS interpreter exactly: Z is derived from
        // RdHi only for long multiply S variants.
        if (!high)
            flags |= BIT(30);
        *cpsr = (*cpsr & 0x3FFFFFFFu) | flags;
    }
    return true;
}

bool Ps2ArmAlu::execute(uint32_t opcode, uint32_t registers[16], uint32_t *cpsr)
{
    if (!registers)
        return false;

    Decoded decoded;
    if (!decode(opcode, &decoded))
        return false;
    const bool carryInputOperation =
        decoded.operation == 5 || decoded.operation == 6 ||
        decoded.operation == 7;
    const bool rrx = !decoded.immediate && !decoded.registerShift &&
        decoded.shiftType == 3 && decoded.shiftAmount == 0;
    if ((decoded.condition != 0xEu || decoded.setFlags ||
        carryInputOperation || rrx) && !cpsr)
        return false;
    if (cpsr && !conditionPassed(decoded.condition, *cpsr))
        return true;

    const bool arithmeticCarryIn =
        cpsr ? ((*cpsr & BIT(29)) != 0) : false;
    bool shifterCarry = arithmeticCarryIn;
    uint32_t operand2 = decoded.immediateValue;
    if (decoded.immediate)
    {
        if (decoded.immediateRotate)
            shifterCarry = (operand2 & BIT(31)) != 0;
    }
    else
    {
        uint32_t source = registers[decoded.rm];
        if (rrx)
        {
            operand2 = (source >> 1) |
                (arithmeticCarryIn ? 0x80000000u : 0u);
            shifterCarry = (source & 1u) != 0;
        }
        else
        {
            bool shifted = decoded.registerShift
                ? applyRegisterShift(source, decoded.shiftType,
                    registers[decoded.rs], &operand2)
                : applyImmediateShift(source, decoded.shiftType,
                    decoded.shiftAmount, &operand2);
            bool carryOk = decoded.registerShift
                ? registerShiftCarry(source, decoded.shiftType,
                    registers[decoded.rs], shifterCarry, &shifterCarry)
                : immediateShiftCarry(source, decoded.shiftType,
                    decoded.shiftAmount, shifterCarry, &shifterCarry);
            if (!shifted || !carryOk)
                return false;
        }
    }

    uint32_t operand1 = registers[decoded.rn];
    uint32_t result = 0;
    switch (decoded.operation)
    {
        case 0:  result = operand1 & operand2; break;
        case 1:  result = operand1 ^ operand2; break;
        case 2:  result = operand1 - operand2; break;
        case 3:  result = operand2 - operand1; break;
        case 4:  result = operand1 + operand2; break;
        case 5:  result = operand1 + operand2 +
            static_cast<uint32_t>(arithmeticCarryIn); break;
        case 6:  result = operand1 - operand2 -
            static_cast<uint32_t>(!arithmeticCarryIn); break;
        case 7:  result = operand2 - operand1 -
            static_cast<uint32_t>(!arithmeticCarryIn); break;
        case 8:  result = operand1 & operand2; break;
        case 9:  result = operand1 ^ operand2; break;
        case 10: result = operand1 - operand2; break;
        case 11: result = operand1 + operand2; break;
        case 12: result = operand1 | operand2; break;
        case 13: result = operand2; break;
        case 14: result = operand1 & ~operand2; break;
        case 15: result = ~operand2; break;
        default: return false;
    }

    if (decoded.writesResult)
        registers[decoded.rd] = result;

    if (decoded.setFlags)
    {
        uint32_t flags = result & BIT(31);
        if (!result) flags |= BIT(30);

        uint32_t left = operand1;
        if (decoded.operation == 2 || decoded.operation == 10) // SUB/CMP
        {
            if (left >= operand2) flags |= BIT(29);
            if (((left ^ operand2) & (left ^ result)) & BIT(31))
                flags |= BIT(28);
        }
        else if (decoded.operation == 3) // RSB
        {
            if (operand2 >= left) flags |= BIT(29);
            if (((operand2 ^ left) & (operand2 ^ result)) & BIT(31))
                flags |= BIT(28);
        }
        else if (decoded.operation == 5) // ADC
        {
            const uint64_t wide = static_cast<uint64_t>(left) +
                operand2 + static_cast<uint32_t>(arithmeticCarryIn);
            if (wide > 0xFFFFFFFFull)
                flags |= BIT(29);
            const int64_t signedWide =
                static_cast<int64_t>(static_cast<int32_t>(left)) +
                static_cast<int64_t>(static_cast<int32_t>(operand2)) +
                static_cast<int64_t>(arithmeticCarryIn);
            if (signedWide > 2147483647ll ||
                signedWide < -2147483648ll)
                flags |= BIT(28);
        }
        else if (decoded.operation == 6) // SBC
        {
            const uint64_t borrow =
                arithmeticCarryIn ? 0ull : 1ull;
            const uint64_t rhs = static_cast<uint64_t>(operand2) + borrow;
            if (static_cast<uint64_t>(left) >= rhs)
                flags |= BIT(29);
            const int64_t signedWide =
                static_cast<int64_t>(static_cast<int32_t>(left)) -
                static_cast<int64_t>(static_cast<int32_t>(operand2)) -
                static_cast<int64_t>(borrow);
            if (signedWide > 2147483647ll ||
                signedWide < -2147483648ll)
                flags |= BIT(28);
        }
        else if (decoded.operation == 7) // RSC
        {
            const uint64_t borrow =
                arithmeticCarryIn ? 0ull : 1ull;
            const uint64_t rhs = static_cast<uint64_t>(left) + borrow;
            if (static_cast<uint64_t>(operand2) >= rhs)
                flags |= BIT(29);
            const int64_t signedWide =
                static_cast<int64_t>(static_cast<int32_t>(operand2)) -
                static_cast<int64_t>(static_cast<int32_t>(left)) -
                static_cast<int64_t>(borrow);
            if (signedWide > 2147483647ll ||
                signedWide < -2147483648ll)
                flags |= BIT(28);
        }
        else if (decoded.operation == 4 || decoded.operation == 11) // ADD/CMN
        {
            if (static_cast<uint64_t>(left) + operand2 > 0xFFFFFFFFu)
                flags |= BIT(29);
            if ((~(left ^ operand2) & (left ^ result)) & BIT(31))
                flags |= BIT(28);
        }
        else // Logical operations take C from the shifter and preserve V.
        {
            if (shifterCarry) flags |= BIT(29);
            flags |= *cpsr & BIT(28);
        }
        *cpsr = (*cpsr & 0x0FFFFFFFu) | flags;
    }
    return true;
}

void Ps2ArmAlu::inspect(uint32_t opcode, uint32_t pc, InstructionInfo *info)
{
    if (!info)
        return;

    *info = InstructionInfo();
    info->condition = static_cast<uint8_t>(opcode >> 28);
    info->readsFlags = info->condition != 0xEu;

    auto sys = ArmSystemOps::decode(opcode);
    if (sys.kind)
    {
        info->kind = KIND_SYSTEM;
        info->readMask = sys.reads;
        info->writeMask = sys.writes;
        return;
    }
    auto extra = ArmExtraMem::decode(opcode);
    if (extra.kind)
    {
        info->kind = extra.kind == ArmExtraMem::BLOCK ? KIND_MULTI_MEMORY : KIND_MEMORY;
        info->readMask = extra.reads;
        info->writeMask = extra.writes;
        info->readsFlags = true;
        info->terminatesBlock = extra.terminal;
        return;
    }
    auto pcOp = ArmPcOps::decode(opcode);
    if (pcOp.kind)
    {
        info->kind = pcOp.terminal ? KIND_BRANCH_EXCHANGE : KIND_DATA;
        info->readMask = pcOp.reads;
        info->writeMask = pcOp.writes;
        info->terminatesBlock = pcOp.terminal;
        if (pcOp.kind == ArmPcOps::ALU_PC)
        {
            info->writesFlags = (opcode & BIT(20)) != 0;
            info->readsFlags = true;
        }
        return;
    }
    if (Arm9Branch::isBlxImmediate(opcode))
    {
        info->kind = KIND_BRANCH;
        info->branchTarget = Arm9Branch::blxTarget(opcode, pc);
        info->writeMask = 1u << 14;
        info->readsFlags = false;
        info->terminatesBlock = true;
        return;
    }
    auto memOp = Arm9MemoryOps::decode(opcode);
    if (memOp.kind != Arm9MemoryOps::NONE)
    {
        info->kind = KIND_MEMORY;
        info->readMask = memOp.reads;
        info->writeMask = memOp.writes;
        return;
    }
    auto dsp = Arm9Dsp::decode(opcode);
    if (dsp.kind != Arm9Dsp::NONE)
    {
        info->kind = dsp.kind >= Arm9Dsp::SMLA ? KIND_MULTIPLY : KIND_DATA;
        info->readMask = dsp.reads;
        info->writeMask = dsp.writes;
        info->readsFlags |= dsp.writesQ;
        info->writesFlags = dsp.writesQ;
        return;
    }
    if ((opcode & 0x0FFFFFF0u) == 0x012FFF10u ||
        (opcode & 0x0FFFFFF0u) == 0x012FFF30u)
    {
        info->kind = KIND_BRANCH_EXCHANGE;
        info->rm = static_cast<uint8_t>(opcode & 0xFu);
        info->readMask = static_cast<uint16_t>(1u << info->rm);
        if ((opcode & 0x0FFFFFF0u) == 0x012FFF30u)
            info->writeMask = static_cast<uint16_t>(1u << 14);
        info->terminatesBlock = true;
        return;
    }

    uint32_t group = (opcode >> 25) & 0x7u;
    if (group == 0x5u)
    {
        info->kind = KIND_BRANCH;
        int32_t offset = static_cast<int32_t>(opcode & 0x00FFFFFFu);
        if (offset & 0x00800000)
            offset |= static_cast<int32_t>(0xFF000000u);
        offset *= 4;
        info->branchTarget = pc + 8u + static_cast<uint32_t>(offset);
        info->backEdge = info->branchTarget <= pc;
        info->terminatesBlock = true;
        if (opcode & BIT(24))
            info->writeMask = static_cast<uint16_t>(1u << 14);
        return;
    }

    if (group == 0x4u)
    {
        info->kind = KIND_MULTI_MEMORY;
        info->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
        info->readMask = static_cast<uint16_t>(1u << info->rn);
        uint16_t registers = static_cast<uint16_t>(opcode);
        if (opcode & BIT(20))
            info->writeMask = registers;
        else
            info->readMask |= registers;
        if (opcode & BIT(21))
            info->writeMask |= static_cast<uint16_t>(1u << info->rn);
        if ((opcode & BIT(20)) && (registers & BIT(15)))
            info->terminatesBlock = true;
        return;
    }

    bool longMultiply = (opcode & 0x0F8000F0u) == 0x00800090u;
    if ((opcode & 0x0FC000F0u) == 0x00000090u || longMultiply)
    {
        info->kind = KIND_MULTIPLY;
        info->rd = static_cast<uint8_t>((opcode >> (longMultiply ? 12 : 16)) & 0xFu);
        info->rn = static_cast<uint8_t>((opcode >> (longMultiply ? 16 : 12)) & 0xFu);
        info->rs = static_cast<uint8_t>((opcode >> 8) & 0xFu);
        info->rm = static_cast<uint8_t>(opcode & 0xFu);
        info->readMask = static_cast<uint16_t>((1u << info->rm) | (1u << info->rs));
        if (opcode & BIT(21))
        {
            info->readMask |= static_cast<uint16_t>(1u << info->rn);
            if (longMultiply)
                info->readMask |= static_cast<uint16_t>(1u << info->rd);
        }
        info->writeMask = static_cast<uint16_t>(1u << info->rd);
        if (longMultiply)
            info->writeMask |= static_cast<uint16_t>(1u << info->rn);
        info->writesFlags = (opcode & BIT(20)) != 0;
        return;
    }

    if ((opcode & 0x0C000000u) == 0x04000000u ||
        (opcode & 0x0E000090u) == 0x00000090u)
    {
        info->kind = KIND_MEMORY;
        info->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
        info->rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);
        info->readMask = static_cast<uint16_t>(1u << info->rn);
        if (opcode & BIT(20))
            info->writeMask = static_cast<uint16_t>(1u << info->rd);
        else
            info->readMask |= static_cast<uint16_t>(1u << info->rd);
        bool extraTransfer = (opcode & 0x0E000090u) == 0x00000090u;
        bool registerOffset = extraTransfer
            ? !(opcode & BIT(22)) : (opcode & BIT(25));
        if (registerOffset)
        {
            info->rm = static_cast<uint8_t>(opcode & 0xFu);
            info->readMask |= static_cast<uint16_t>(1u << info->rm);
        }
        if ((opcode & BIT(21)) || !(opcode & BIT(24)))
            info->writeMask |= static_cast<uint16_t>(1u << info->rn);
        if ((opcode & BIT(20)) && info->rd == 15)
            info->terminatesBlock = true;
        return;
    }

    DecodedPsrTransfer psr;
    if (decodePsrTransfer(opcode, &psr))
    {
        info->kind = KIND_SYSTEM;
        info->condition = psr.condition;
        info->readsFlags = true;
        if (psr.write)
        {
            if (!psr.immediate)
            {
                info->rm = psr.rm;
                info->readMask = static_cast<uint16_t>(1u << psr.rm);
            }
            else
            {
                info->immediate = true;
                info->immediateValue = psr.immediateValue;
            }
            info->writesFlags = true;
            info->terminatesBlock = (psr.fieldMask&1u)!=0;
        }
        else
        {
            info->rd = psr.rd;
            info->writeMask = static_cast<uint16_t>(1u << psr.rd);
        }
        return;
    }

    if ((opcode & 0x0C000000u) == 0)
    {
        info->kind = KIND_DATA;
        info->immediate = (opcode & BIT(25)) != 0;
        info->operation = static_cast<uint8_t>((opcode >> 21) & 0xFu);
        info->rn = static_cast<uint8_t>((opcode >> 16) & 0xFu);
        info->rd = static_cast<uint8_t>((opcode >> 12) & 0xFu);
        info->rm = static_cast<uint8_t>(opcode & 0xFu);
        info->writesFlags = (opcode & BIT(20)) != 0;
        if (info->operation == 5 || info->operation == 6 ||
            info->operation == 7)
            info->readsFlags = true;

        bool usesRn = info->operation != 13 && info->operation != 15;
        bool writesRd = info->operation < 8 || info->operation > 11;
        if (usesRn)
            info->readMask |= static_cast<uint16_t>(1u << info->rn);
        if (writesRd)
        {
            info->writeMask |= static_cast<uint16_t>(1u << info->rd);
            if (info->rd == 15)
                info->terminatesBlock = true;
        }

        if (info->immediate)
        {
            uint32_t value = opcode & 0xFFu;
            uint32_t rotate = ((opcode >> 8) & 0xFu) * 2u;
            if (rotate)
                value = (value >> rotate) | (value << (32u - rotate));
            info->immediateValue = value;
        }
        else
        {
            info->readMask |= static_cast<uint16_t>(1u << info->rm);
            info->shiftType = static_cast<uint8_t>((opcode >> 5) & 0x3u);
            info->registerShift = (opcode & BIT(4)) != 0;
            if (info->registerShift)
            {
                info->rs = static_cast<uint8_t>((opcode >> 8) & 0xFu);
                info->readMask |= static_cast<uint16_t>(1u << info->rs);
            }
            else
            {
                info->shiftAmount = static_cast<uint8_t>((opcode >> 7) & 0x1Fu);
                if (info->shiftType == 3 && !info->shiftAmount)
                    info->readsFlags = true; // RRX consumes CPSR.C.
            }
        }
        return;
    }

    info->kind = (group >= 0x6u) ? KIND_SYSTEM : KIND_UNKNOWN;
}

Ps2ArmAlu::RejectReason Ps2ArmAlu::rejectionReason(uint32_t opcode)
{
    if (ArmSystemOps::decode(opcode).kind) return REJECT_NONE;
    if (ArmExtraMem::decode(opcode).kind) return REJECT_NONE;
    if (ArmPcOps::decode(opcode).kind) return REJECT_NONE;
    if (Arm9Branch::isBlxImmediate(opcode)) return REJECT_NONE;
    if (Arm9MemoryOps::decode(opcode).kind != Arm9MemoryOps::NONE) return REJECT_NONE;
    if (Arm9Dsp::decode(opcode).kind != Arm9Dsp::NONE) return REJECT_NONE;
    Decoded decoded;
    if (decode(opcode, &decoded))
        return REJECT_NONE;
    DecodedMultiply multiply;
    if (decodeMultiply(opcode, &multiply))
        return REJECT_NONE;
    DecodedLongMultiply longMultiply;
    if (decodeLongMultiply(opcode, &longMultiply))
        return REJECT_NONE;
    DecodedPsrTransfer psr;
    if (decodePsrTransfer(opcode, &psr))
        return REJECT_NONE;
    DecodedBranch branch;
    if (decodeBranch(opcode, &branch))
        return REJECT_NONE;
    DecodedBranchExchange branchExchange;
    if (decodeBranchExchange(opcode, &branchExchange))
        return REJECT_NONE;
    DecodedHalfwordTransfer transfer;
    if (decodeHalfwordTransfer(opcode, &transfer))
        return REJECT_NONE;
    DecodedSingleTransfer singleTransfer;
    if (decodeSingleTransfer(opcode, &singleTransfer))
        return REJECT_NONE;
    DecodedByteTransfer byteTransfer;
    if (decodeByteTransfer(opcode, &byteTransfer))
        return REJECT_NONE;
    DecodedLiteralLoad literalLoad;
    if (decodeLiteralLoad(opcode, &literalLoad))
        return REJECT_NONE;
    DecodedSingleBlockTransfer blockTransfer;
    if (decodeSingleBlockTransfer(opcode, &blockTransfer))
        return REJECT_NONE;
    DecodedMultiBlockTransfer multiBlockTransfer;
    if (decodeMultiBlockTransfer(opcode, &multiBlockTransfer))
        return REJECT_NONE;

    InstructionInfo info;
    inspect(opcode, 0, &info);
    switch (info.kind)
    {
        case KIND_MEMORY:
        case KIND_MULTI_MEMORY:
            return REJECT_MEMORY;
        case KIND_BRANCH:
        case KIND_BRANCH_EXCHANGE:
            return REJECT_BRANCH;
        case KIND_MULTIPLY:
            return REJECT_UNSUPPORTED_OPCODE;
        case KIND_SYSTEM:
            return REJECT_SYSTEM;
        case KIND_DATA:
            if (info.writesFlags || info.readsFlags)
                return REJECT_FLAGS;
            if ((info.readMask | info.writeMask) & BIT(15))
                return REJECT_PC;
            if (!info.immediate && info.registerShift && (opcode & BIT(7)))
                return REJECT_SHIFT;
            return REJECT_UNSUPPORTED_OPCODE;
        default:
            return REJECT_OTHER;
    }
}

const char *Ps2ArmAlu::rejectionReasonName(RejectReason reason)
{
    static const char *names[REJECT_REASON_COUNT] =
    {
        "supported", "unsupported-opcode", "condition", "flags", "shift",
        "memory", "branch", "pc", "system", "other"
    };
    return (reason < REJECT_REASON_COUNT) ? names[reason] : "other";
}

void Ps2ArmAlu::format(uint32_t opcode, uint32_t pc, char *buffer, uint32_t size)
{
    if (!buffer || !size)
        return;

    if (Arm9Branch::isBlxImmediate(opcode))
    {
        std::snprintf(buffer, size, "BLX 0x%08lX",
            static_cast<unsigned long>(Arm9Branch::blxTarget(opcode, pc)));
        return;
    }
    auto memOp = Arm9MemoryOps::decode(opcode);
    if (memOp.kind != Arm9MemoryOps::NONE)
    {
        static const char *names[] = {"", "LDRD", "STRD", "SWP", "SWPB"};
        std::snprintf(buffer, size, "%s r%u,[r%u]", names[memOp.kind], memOp.rd, memOp.rn);
        return;
    }
    auto dsp = Arm9Dsp::decode(opcode);
    if (dsp.kind != Arm9Dsp::NONE)
    {
        static const char *names[] = {"", "CLZ", "QADD", "QSUB", "QDADD", "QDSUB",
            "SMLAxy", "SMLAWy", "SMLALxy", "SMULxy", "SMULWy"};
        std::snprintf(buffer, size, "%s r%u,r%u", names[dsp.kind], dsp.rd, dsp.rm);
        return;
    }
    InstructionInfo info;
    inspect(opcode, pc, &info);
    static const char *conditions[16] =
        { "EQ", "NE", "CS", "CC", "MI", "PL", "VS", "VC",
          "HI", "LS", "GE", "LT", "GT", "LE", "AL", "NV" };
    static const char *operations[16] =
        { "AND", "EOR", "SUB", "RSB", "ADD", "ADC", "SBC", "RSC",
          "TST", "TEQ", "CMP", "CMN", "ORR", "MOV", "BIC", "MVN" };
    static const char *shifts[4] = { "LSL", "LSR", "ASR", "ROR" };
    const char *condition = conditions[info.condition & 0xFu];

    if (info.kind == KIND_SYSTEM)
    {
        DecodedPsrTransfer psr;
        if (decodePsrTransfer(opcode, &psr))
        {
            if (psr.write && psr.immediate)
                std::snprintf(buffer, size, "MSR.%s CPSR_%X,#0x%lX",
                    condition, psr.fieldMask,
                    static_cast<unsigned long>(psr.immediateValue));
            else if (psr.write)
                std::snprintf(buffer, size, "MSR.%s CPSR_%X,r%u",
                    condition, psr.fieldMask, psr.rm);
            else
                std::snprintf(buffer, size, "MRS.%s r%u,CPSR",
                    condition, psr.rd);
            return;
        }
    }
    if (info.kind == KIND_BRANCH)
    {
        std::snprintf(buffer, size, "%s.%s 0x%08lX",
            (opcode & BIT(24)) ? "BL" : "B", condition,
            static_cast<unsigned long>(info.branchTarget));
        return;
    }
    if (info.kind == KIND_BRANCH_EXCHANGE)
    {
        std::snprintf(buffer, size, "%s.%s r%u",
            ((opcode & 0x0FFFFFF0u) == 0x012FFF30u) ? "BLX" : "BX",
            condition, info.rm);
        return;
    }
    if (info.kind == KIND_MULTI_MEMORY)
    {
        const bool pre = (opcode & BIT(24)) != 0;
        const bool up = (opcode & BIT(23)) != 0;
        const char *mode = !pre ? (up ? "IA" : "DA") : (up ? "IB" : "DB");

        char registers[64] = {};
        uint32_t used = 0;
        uint16_t mask = static_cast<uint16_t>(opcode);
        for (int reg = 0; reg < 16 && used + 5 < sizeof(registers); reg++)
        {
            if (!(mask & BIT(reg)))
                continue;
            int wrote = std::snprintf(registers + used, sizeof(registers) - used,
                "%sr%d", used ? "," : "", reg);
            if (wrote <= 0)
                break;
            used += static_cast<uint32_t>(wrote);
        }

        std::snprintf(buffer, size, "%s%s.%s r%u%s,{%s}%s",
            (opcode & BIT(20)) ? "LDM" : "STM", mode, condition, info.rn,
            (opcode & BIT(21)) ? "!" : "", registers,
            (opcode & BIT(22)) ? "^" : "");
        return;
    }
    if (info.kind == KIND_MEMORY)
    {
        bool extraTransfer = (opcode & 0x0E000090u) == 0x00000090u;
        const char *mnemonic = (opcode & BIT(20)) ? "LDR" : "STR";
        if (!extraTransfer && (opcode & BIT(22)))
            mnemonic = (opcode & BIT(20)) ? "LDRB" : "STRB";
        if (extraTransfer)
        {
            uint8_t type = static_cast<uint8_t>((opcode >> 5) & 0x3u);
            if (type == 1) mnemonic = (opcode & BIT(20)) ? "LDRH" : "STRH";
            else if (type == 2) mnemonic = "LDRSB";
            else if (type == 3) mnemonic = "LDRSH";
        }

        if (info.rm != 0xFFu)
            std::snprintf(buffer, size, "%s.%s r%u,[r%u,%sr%u]",
                mnemonic, condition, info.rd, info.rn,
                (opcode & BIT(23)) ? "+" : "-", info.rm);
        else
            std::snprintf(buffer, size, "%s.%s r%u,[r%u]",
                mnemonic, condition, info.rd, info.rn);
        return;
    }
    if (info.kind == KIND_MULTIPLY)
    {
        bool longMultiply = (opcode & 0x0F8000F0u) == 0x00800090u;
        if (longMultiply)
        {
            const char *mnemonic;
            if (opcode & BIT(22))
                mnemonic = (opcode & BIT(21)) ? "SMLAL" : "SMULL";
            else
                mnemonic = (opcode & BIT(21)) ? "UMLAL" : "UMULL";
            std::snprintf(buffer, size, "%s.%s r%u,r%u,r%u,r%u",
                mnemonic, condition, info.rd, info.rn, info.rm, info.rs);
        }
        else
        {
            std::snprintf(buffer, size, "%s.%s r%u,r%u,r%u",
                (opcode & BIT(21)) ? "MLA" : "MUL", condition,
                info.rd, info.rm, info.rs);
        }
        return;
    }
    if (info.kind != KIND_DATA)
    {
        std::snprintf(buffer, size, "UNKNOWN.%s 0x%08lX", condition,
            static_cast<unsigned long>(opcode));
        return;
    }

    char operand[48] = {};
    if (info.immediate)
    {
        std::snprintf(operand, sizeof(operand), "#0x%lX",
            static_cast<unsigned long>(info.immediateValue));
    }
    else if (info.registerShift)
    {
        std::snprintf(operand, sizeof(operand), "r%u,%s r%u",
            info.rm, shifts[info.shiftType], info.rs);
    }
    else if (info.shiftAmount || info.shiftType)
    {
        uint32_t amount = info.shiftAmount;
        if (!amount && (info.shiftType == 1 || info.shiftType == 2))
            amount = 32;
        if (!amount && info.shiftType == 3)
            std::snprintf(operand, sizeof(operand), "r%u,RRX", info.rm);
        else
            std::snprintf(operand, sizeof(operand), "r%u,%s #%lu",
                info.rm, shifts[info.shiftType], static_cast<unsigned long>(amount));
    }
    else
    {
        std::snprintf(operand, sizeof(operand), "r%u", info.rm);
    }

    const char *mnemonic = operations[info.operation & 0xFu];
    if (info.operation >= 8 && info.operation <= 11)
        std::snprintf(buffer, size, "%s.%s r%u,%s", mnemonic, condition,
            info.rn, operand);
    else if (info.operation == 13 || info.operation == 15)
        std::snprintf(buffer, size, "%s%s.%s r%u,%s", mnemonic,
            info.writesFlags ? "S" : "", condition, info.rd, operand);
    else
        std::snprintf(buffer, size, "%s%s.%s r%u,r%u,%s", mnemonic,
            info.writesFlags ? "S" : "", condition, info.rd, info.rn, operand);
}
