#ifndef NOODS_NATIVE_ALU_TRACE_H
#define NOODS_NATIVE_ALU_TRACE_H
#include "arm_alu.h"
#include "r5900_emitter.h"
#include "thumb_alu.h"

namespace NativeAluTrace
{
// One-cycle ALU operations with live NZCV and conditional execution.
// No memory, PC, mode switches, exceptions, or helper calls in a trace.
constexpr unsigned MAX_OPS = 32;
constexpr unsigned WORDS_PER_OP = 64;
constexpr unsigned reserveWords(unsigned count) { return count * WORDS_PER_OP + 48; }
constexpr unsigned MAX_WORDS = reserveWords(MAX_OPS);
struct Plan
{
    Ps2ArmAlu::Decoded ops[MAX_OPS];
    uint32_t encoded[MAX_OPS];
    unsigned count = 0;
    bool readsCarry = false, readsCpsr = false, writesFlags = false;
    uint16_t inputs = 0, writes = 0, used = 0;
};
inline bool append(Plan &p, uint32_t op)
{
    Ps2ArmAlu::Decoded d;
    if (p.count == MAX_OPS || !Ps2ArmAlu::decode(op, &d) ||
        d.condition >= 15 || d.registerShift || d.rd >= 15)
        return false;
    uint16_t reads = 0;
    if (d.operation != 13 && d.operation != 15)
    {
        if (d.rn >= 15) return false;
        reads |= 1u << d.rn;
    }
    if (!d.immediate)
    {
        if (d.rm >= 15) return false;
        reads |= 1u << d.rm;
    }
    const uint16_t writes = d.writesResult ? (1u << d.rd) : 0;
    // A skipped conditional instruction preserves its old destination.
    if (d.condition != 14) reads |= writes;
    const uint16_t used = p.used | reads | writes;
    p.readsCarry |= (d.operation >= 5 && d.operation <= 7) ||
        (!d.immediate && d.shiftType == 3 && !d.shiftAmount);
    p.readsCpsr |= d.condition != 14 || d.setFlags;
    p.writesFlags |= d.setFlags;
    p.inputs |= reads & ~p.writes;
    p.writes |= writes;
    p.used = used;
    p.encoded[p.count]=op;
    p.ops[p.count++] = d;
    return true;
}
inline bool appendThumb(Plan &p, uint16_t op, uint32_t pc)
{
    Ps2Thumb::Decoded d;
    return Ps2Thumb::decode(op, pc, &d) && d.kind == Ps2Thumb::ARM_ALU &&
        !d.terminal && append(p, d.armOpcode);
}
inline unsigned loadConstant(uint32_t *out, int r, uint32_t value)
{
    using namespace R5900;
    if (value <= 0x7FFFu || value >= 0xFFFF8000u)
    { out[0] = addiu(r, R_ZERO, static_cast<int16_t>(value)); return 1; }
    if (value <= 0xFFFFu)
    { out[0] = ori(r, R_ZERO, static_cast<uint16_t>(value)); return 1; }
    out[0] = lui(r, static_cast<uint16_t>(value >> 16));
    if (!(value & 0xFFFFu)) return 1;
    out[1] = ori(r, r, static_cast<uint16_t>(value)); return 2;
}
// Flag-preserving operations retain the compact original fast encodings.
inline unsigned emitPlain(const Ps2ArmAlu::Decoded &d, const int *regs, uint32_t *out)
{
    using namespace R5900;
    unsigned n = 0;
    const int dst=regs[d.rd], left=d.rn<15?regs[d.rn]:R_ZERO;
    int right=R_V0;
    if (d.immediate)
    {
        uint32_t v=d.immediateValue;
        if (d.operation==13 || d.operation==15)
        { n+=loadConstant(out+n,dst,d.operation==15?~v:v); return n; }
        if (d.operation==4 && (v<=0x7FFFu || v>=0xFFFF8000u))
        { out[n++]=addiu(dst,left,static_cast<int16_t>(v)); return n; }
        if (d.operation==2 && ((0u-v)<=0x7FFFu || (0u-v)>=0xFFFF8000u))
        { out[n++]=addiu(dst,left,static_cast<int16_t>(0u-v)); return n; }
        if (d.operation==14 && (~v)<=0xFFFFu)
        { out[n++]=andi(dst,left,static_cast<uint16_t>(~v)); return n; }
        if (v<=0xFFFFu)
        {
            if(d.operation==0){out[n++]=andi(dst,left,v);return n;}
            if(d.operation==1){out[n++]=xori(dst,left,v);return n;}
            if(d.operation==12){out[n++]=ori(dst,left,v);return n;}
        }
        n+=loadConstant(out+n,right,v);
    }
    else
    {
        const int rm=regs[d.rm]; const unsigned shift=d.shiftAmount;
        if (d.shiftType==0 && !shift) right=rm;
        else if (d.shiftType==0) out[n++]=sll(right,rm,shift);
        else if (d.shiftType==1) {
            if (shift) out[n++]=srl(right,rm,shift);
            else right=R_ZERO;
        }
        else if(d.shiftType==2) out[n++]=sra(right,rm,shift?shift:31);
        else if (!shift) {
            out[n++]=srl(right,rm,1);
            out[n++]=sll(R_V1,R_A1,31);
            out[n++]=or_(right,right,R_V1);
        }
        else {
            out[n++]=srl(right,rm,shift);
            out[n++]=sll(R_V1,rm,32-shift);
            out[n++]=or_(right,right,R_V1);
        }
    }
    switch(d.operation)
    {
        case 0: out[n++]=and_(dst,left,right);break;
        case 1: out[n++]=xor_(dst,left,right);break;
        case 2: out[n++]=subu(dst,left,right);break;
        case 3: out[n++]=subu(dst,right,left);break;
        case 4: out[n++]=addu(dst,left,right);break;
        case 5: out[n++]=addu(dst,left,right);out[n++]=addu(dst,dst,R_A1);break;
        case 6: out[n++]=subu(dst,left,right);out[n++]=addiu(dst,dst,-1);out[n++]=addu(dst,dst,R_A1);break;
        case 7: out[n++]=subu(dst,right,left);out[n++]=addiu(dst,dst,-1);out[n++]=addu(dst,dst,R_A1);break;
        case 12: out[n++]=or_(dst,left,right);break;
        case 13: if(dst!=right)out[n++]=or_(dst,right,R_ZERO);break;
        case 14: out[n++]=nor_(R_V1,right,R_ZERO);out[n++]=and_(dst,left,R_V1);break;
        case 15: out[n++]=nor_(dst,right,R_ZERO);break;
        default: return 0;
    }
    return n;
}

// A2 holds CPSR for the lifetime of the trace. A1, A3, V0, V1 and AT
// are volatile scratch. Compute the result before writing its guest
// destination, so source/destination aliases do not corrupt NZCV.
inline unsigned emitFlagged(const Ps2ArmAlu::Decoded &d, const int *regs, uint32_t *out)
{
    using namespace R5900;
    unsigned n = 0;
    const bool arithmetic = (d.operation >= 2 && d.operation <= 7) ||
        d.operation == 10 || d.operation == 11;
    const bool subtract = d.operation == 2 || d.operation == 3 ||
        d.operation == 6 || d.operation == 7 || d.operation == 10;
    const bool reverse = d.operation == 3 || d.operation == 7;
    const bool withCarry = d.operation >= 5 && d.operation <= 7;
    int left = d.rn < 15 ? regs[d.rn] : R_ZERO, right = R_V0;
    // Extract carry for ADC/SBC/RSC and RRX; logical shifts may preserve it.
    out[n++] = srl(R_A1,R_A2,29);
    out[n++] = andi(R_A1,R_A1,1);
    if (d.immediate)
    {
        n += loadConstant(out+n,right,d.immediateValue);
        if (!arithmetic)
        {
            if (d.immediateRotate) out[n++]=addiu(R_AT,R_ZERO,d.immediateValue>>31);
            else out[n++]=or_(R_AT,R_A1,R_ZERO);
        }
    }
    else
    {
        const int rm=regs[d.rm];
        const unsigned shift=d.shiftAmount;
        if (!arithmetic)
        {
            if (!d.shiftType && !shift) out[n++]=or_(R_AT,R_A1,R_ZERO);
            else
            {
                unsigned bit = d.shiftType == 0 ? 32-shift :
                    (d.shiftType == 3 && !shift ? 0 : (shift ? shift-1 : 31));
                out[n++]=srl(R_AT,rm,bit);
                out[n++]=andi(R_AT,R_AT,1);
            }
        }
        if (!d.shiftType && !shift) right=rm;
        else if (!d.shiftType) out[n++]=sll(right,rm,shift);
        else if (d.shiftType==1)
        {
            if (shift) out[n++]=srl(right,rm,shift);
            else right=R_ZERO;
        }
        else if (d.shiftType==2) out[n++]=sra(right,rm,shift?shift:31);
        else if (!shift)
        {
            out[n++]=srl(right,rm,1);
            out[n++]=sll(R_V1,R_A1,31);
            out[n++]=or_(right,right,R_V1);
        }
        else
        {
            out[n++]=srl(right,rm,shift);
            out[n++]=sll(R_V1,rm,32-shift);
            out[n++]=or_(right,right,R_V1);
        }
    }
    if (arithmetic)
    {
        if (reverse) { const int tmp=left; left=right; right=tmp; }
        if (subtract)
        {
            out[n++]=subu(R_A3,left,right);
            out[n++]=sltu(R_AT,left,right);
            if (withCarry)
            {
                out[n++]=xori(R_V1,R_A1,1);
                out[n++]=sltu(R_A1,R_A3,R_V1);
                out[n++]=subu(R_A3,R_A3,R_V1);
                out[n++]=or_(R_AT,R_AT,R_A1);
            }
            out[n++]=xori(R_AT,R_AT,1); // ARM carry = no borrow
        }
        else
        {
            out[n++]=addu(R_A3,left,right);
            out[n++]=sltu(R_AT,R_A3,left);
            if (withCarry)
            {
                out[n++]=addu(R_A3,R_A3,R_A1);
                out[n++]=sltu(R_V1,R_A3,R_A1);
                out[n++]=or_(R_AT,R_AT,R_V1);
            }
        }
        // Signed overflow from the ORIGINAL operands and the final result.
        out[n++]=xor_(R_V1,left,right);
        if (!subtract) out[n++]=nor_(R_V1,R_V1,R_ZERO);
        out[n++]=xor_(R_A1,left,R_A3);
        out[n++]=and_(R_V1,R_V1,R_A1);
        out[n++]=srl(R_V1,R_V1,31);
        out[n++]=sll(R_V1,R_V1,28);
        out[n++]=sll(R_A2,R_A2,4);
        out[n++]=srl(R_A2,R_A2,4);
        out[n++]=or_(R_A2,R_A2,R_V1);
    }
    else
    {
        switch (d.operation)
        {
            case 0: case 8: out[n++]=and_(R_A3,left,right);break;
            case 1: case 9: out[n++]=xor_(R_A3,left,right);break;
            case 12: out[n++]=or_(R_A3,left,right);break;
            case 13: out[n++]=or_(R_A3,right,R_ZERO);break;
            case 14: out[n++]=nor_(R_V1,right,R_ZERO);out[n++]=and_(R_A3,left,R_V1);break;
            case 15: out[n++]=nor_(R_A3,right,R_ZERO);break;
            default: return 0;
        }
        // Preserve V and all non-NZC CPSR bits.
        out[n++]=sll(R_A2,R_A2,3);
        out[n++]=srl(R_A2,R_A2,3);
    }
    out[n++]=sll(R_AT,R_AT,29);
    out[n++]=or_(R_A2,R_A2,R_AT);
    out[n++]=srl(R_A1,R_A3,31);
    out[n++]=sll(R_A1,R_A1,31);
    out[n++]=or_(R_A2,R_A2,R_A1);
    out[n++]=sltiu(R_A1,R_A3,1);
    out[n++]=sll(R_A1,R_A1,30);
    out[n++]=or_(R_A2,R_A2,R_A1);
    if (d.writesResult) out[n++]=or_(regs[d.rd],R_A3,R_ZERO);
    return n;
}

// Materialize the even condition in each ARM condition pair. The odd
// condition is its inverse. A failed condition still consumes one cycle.
inline unsigned emitCondition(unsigned cond, uint32_t *out)
{
    using namespace R5900;
    unsigned n=0;
    switch (cond>>1)
    {
        case 0: out[n++]=srl(R_A1,R_A2,30);break; // EQ
        case 1: out[n++]=srl(R_A1,R_A2,29);break; // CS
        case 2: out[n++]=srl(R_A1,R_A2,31);break; // MI
        case 3: out[n++]=srl(R_A1,R_A2,28);break; // VS
        case 4: // HI = C && !Z
            out[n++]=srl(R_A1,R_A2,29);
            out[n++]=srl(R_V1,R_A2,30);
            out[n++]=nor_(R_V1,R_V1,R_ZERO);
            out[n++]=and_(R_A1,R_A1,R_V1);
            break;
        case 5: case 6: // GE, GT
            out[n++]=srl(R_A1,R_A2,31);
            out[n++]=srl(R_V1,R_A2,28);
            out[n++]=xor_(R_A1,R_A1,R_V1);
            out[n++]=nor_(R_A1,R_A1,R_ZERO);
            if ((cond>>1)==6)
            {
                out[n++]=srl(R_V1,R_A2,30);
                out[n++]=nor_(R_V1,R_V1,R_ZERO);
                out[n++]=and_(R_A1,R_A1,R_V1);
            }
            break;
        default: return 0;
    }
    out[n++]=andi(R_A1,R_A1,1);
    return n;
}

// Allocate the ten volatile host GPRs without a stack frame. Small traces
// keep all guest registers resident. Larger traces spill only dirty values
// to the existing ArmAluState array; conditional destinations always import
// their old value. The allocation is compile-time, never a runtime lookup.
inline unsigned emit(const Plan &p, uint32_t pc, unsigned stride, uint32_t *out)
{
    using namespace R5900;
    if (!p.count || (stride != 2 && stride != 4)) return 0;
    const int physical[] = {R_T0,R_T1,R_T2,R_T3,R_T4,R_T5,R_T6,R_T7,R_T8,R_T9};
    int regs[15] = {};
    unsigned stamp[15] = {};
    uint16_t dirty=0;
    unsigned n=0, allocated=0;
    const bool spill=__builtin_popcount(static_cast<unsigned>(p.used))>10;
    if (!spill)
    {
        for (unsigned r=0;r<15;++r)
            if (p.used & (1u<<r))
            {
                regs[r]=physical[allocated++];
                if (p.inputs & (1u<<r)) out[n++]=lw(regs[r],r*4,R_A0);
            }
    }
    if (p.readsCpsr) out[n++]=lw(R_A2,64,R_A0);
    else if (p.readsCarry)
    {
        out[n++]=lw(R_A1,64,R_A0);
        out[n++]=srl(R_A1,R_A1,29);
        out[n++]=andi(R_A1,R_A1,1);
    }
    for (unsigned i=0;i<p.count;++i)
    {
        const auto &d=p.ops[i];
        if (spill)
        {
            uint16_t reads=0;
            if (d.operation!=13 && d.operation!=15) reads|=1u<<d.rn;
            if (!d.immediate) reads|=1u<<d.rm;
            const uint16_t writes=d.writesResult?(1u<<d.rd):0;
            if (d.condition!=14) reads|=writes;
            const uint16_t need=reads|writes;
            for (unsigned r=0;r<15;++r)
            {
                uint16_t bit=1u<<r;
                if (!(need&bit)) continue;
                if (!regs[r])
                {
                    int host=0;
                    if (allocated<10) host=physical[allocated++];
                    else
                    {
                        unsigned victim=15;
                        // Prefer clean values, then least recently used.
                        for (unsigned v=0;v<15;++v)
                        {
                            if (!regs[v] || (need&(1u<<v))) continue;
                            if (victim==15 ||
                                ((dirty&(1u<<victim)) && !(dirty&(1u<<v))) ||
                                (((dirty&(1u<<victim))!=0)==((dirty&(1u<<v))!=0) &&
                                    stamp[v]<stamp[victim]))
                                victim=v;
                        }
                        if (victim==15) return 0;
                        if (dirty&(1u<<victim))
                            out[n++]=sw(regs[victim],victim*4,R_A0);
                        dirty&=~(1u<<victim);
                        host=regs[victim]; regs[victim]=0;
                    }
                    regs[r]=host;
                    if (reads&bit) out[n++]=lw(host,r*4,R_A0);
                }
                stamp[r]=i+1;
            }
            dirty|=writes;
        }
        unsigned skip=0;
        if (d.condition != 14)
        {
            n += emitCondition(d.condition,out+n);
            skip=n++;
            out[n++]=nop();
        }
        if (d.setFlags) n+=emitFlagged(d,regs,out+n);
        else
        {
            // Carry can be changed by an earlier flag-setting instruction
            // or clobbered by the preceding predicate calculation.
            const bool carry = (d.operation>=5 && d.operation<=7) ||
                (!d.immediate && d.shiftType==3 && !d.shiftAmount);
            if (carry && p.readsCpsr)
            {
                out[n++]=srl(R_A1,R_A2,29);
                out[n++]=andi(R_A1,R_A1,1);
            }
            n+=emitPlain(d,regs,out+n);
        }
        if (d.condition != 14)
            out[skip]=(d.condition&1)?bne(R_A1,R_ZERO,n-skip-1):
                beq(R_A1,R_ZERO,n-skip-1);
    }
    const uint16_t flush=spill?dirty:p.writes;
    for(unsigned r=0;r<15;++r)
        if(flush & (1u<<r)) out[n++]=sw(regs[r],r*4,R_A0);
    if (p.writesFlags) out[n++]=sw(R_A2,64,R_A0);
    n+=loadConstant(out+n,R_V0,pc+p.count*stride);
    out[n++]=sw(R_V0,68,R_A0);
    out[n++]=addiu(R_V0,R_ZERO,p.count);
    out[n++]=sw(R_V0,84,R_A0);
    out[n++]=jr(R_RA);
    out[n++]=sw(R_V0,100,R_A0); // return delay slot: exact guest count
    return n;
}
}
#endif
