#ifndef NOODS_NATIVE_ALU_TRACE_H
#define NOODS_NATIVE_ALU_TRACE_H
#include <cstddef>
#include "arm_alu.h"
#include "arm_system_ops.h"
#include "r5900_emitter.h"
#include "thumb_alu.h"

namespace NativeAluTrace
{
// ALU and side-effect-free system operations with live NZCV and conditional execution.
// No memory, PC, mode switches, exceptions, or helper calls in a trace.
constexpr unsigned MAX_OPS = 32;
constexpr unsigned WORDS_PER_OP = 96;
constexpr unsigned reserveWords(unsigned count) { return count * WORDS_PER_OP + 48; }
constexpr unsigned MAX_WORDS = reserveWords(MAX_OPS);
// One budgeted leaf covers every prefix of a trace. Each exit adds at most
// fifteen register stores, a few state stores and a four-word guard.
constexpr unsigned reservePrefixWords(unsigned count) { return count * (WORDS_PER_OP + 32) + 48; }
constexpr unsigned MAX_PREFIX_WORDS = reservePrefixWords(MAX_OPS);
// Do not compile a speculative leaf on its first encounter. The counter
// belongs to the exact immutable variant identity and saturates, so a
// hot site deferred by the quota is immediately eligible next frame.
inline bool warmVariant(uint8_t &requests, bool budgeted)
{
    const unsigned threshold = budgeted ? 2u : 4u;
    if (requests < threshold) ++requests;
    return requests >= threshold;
}
// Leave room for normal blocks rather than forcing a whole-cache recycle
// solely to admit an optional leaf. Use the emitter's worst-case reservation.
inline bool variantFitsCache(size_t used, size_t capacity, unsigned words)
{
    const size_t highWater=capacity-capacity/8u;
    return used<=highWater && words<=(highWater-used)/sizeof(uint32_t);
}
enum Kind : uint8_t { ALU, PSR, SAVED_PSR, CACHE_NOP };
struct Plan
{
    Ps2ArmAlu::Decoded ops[MAX_OPS];
    Ps2ArmAlu::DecodedPsrTransfer psr[MAX_OPS];
    Kind kinds[MAX_OPS];
    uint32_t encoded[MAX_OPS];
    uint16_t readMasks[MAX_OPS], writeMasks[MAX_OPS];
    unsigned count = 0;
    uint32_t extraCycles = 0, conditionalExtraCycles = 0;
    bool readsCarry = false, readsCpsr = false, writesFlags = false, usesSpsr = false;
    uint16_t inputs = 0, writes = 0, used = 0;
};
inline unsigned maxCycles(uint32_t mask, unsigned count)
{
    return count + __builtin_popcount(mask & (count >= 32 ? 0xFFFFFFFFu : ((1u << count)-1)));
}
inline unsigned fitPrefix(uint32_t mask, unsigned count, unsigned budget)
{
    while (count && maxCycles(mask,count)>budget) --count;
    return count;
}
inline bool append(Plan &p, uint32_t op, bool arm7=false, bool thumb=false)
{
    if (p.count == MAX_OPS || op>>28 == 15) return false;
    Ps2ArmAlu::Decoded d={};
    Ps2ArmAlu::DecodedPsrTransfer psr;
    Kind kind=ALU;
    uint16_t reads=0, writes=0;
    bool extra=false, readsCarry=false, readsCpsr=false, writesFlags=false;
    if (!thumb && Ps2ArmAlu::decodePsrTransfer(op,&psr))
    {
        // Keep mode/IRQ/T changes in the transactional system path.
        if (psr.write && (psr.fieldMask&1)) return false;
        kind=PSR; d.condition=psr.condition;
        if (!psr.write) { writes=1u<<psr.rd; extra=!arm7; }
        else if (!psr.immediate) reads=1u<<psr.rm;
        readsCpsr=true; writesFlags=psr.write;
    }
    else if (!thumb && ArmSystemOps::decode(op,arm7).kind==ArmSystemOps::CACHE_NOOP)
    {
        kind=CACHE_NOP; d.condition=14; // no state change, one cycle even if skipped
    }
    else if (!thumb && (ArmSystemOps::decode(op,arm7).kind==ArmSystemOps::MRS_SPSR ||
        ArmSystemOps::decode(op,arm7).kind==ArmSystemOps::MSR_SPSR))
    {
        const auto sys=ArmSystemOps::decode(op,arm7);
        kind=SAVED_PSR; d.condition=sys.cond;
        psr.condition=sys.cond; psr.write=sys.kind==ArmSystemOps::MSR_SPSR;
        psr.rd=sys.rd; psr.rm=sys.rm; psr.fieldMask=sys.fields;
        psr.immediate=sys.immediate; psr.immediateValue=sys.value;
        reads=sys.reads; writes=sys.writes;
        extra=!arm7 && !psr.write;
        p.usesSpsr=true;
    }
    else
    {
        if (!Ps2ArmAlu::decode(op,&d) || d.rd>=15) return false;
        if (d.operation!=13 && d.operation!=15)
        {
            if (d.rn>=15) return false;
            reads|=1u<<d.rn;
        }
        if (!d.immediate)
        {
            if (d.rm>=15) return false;
            reads|=1u<<d.rm;
            if (d.registerShift)
            {
                if (d.rs>=15) return false;
                reads|=1u<<d.rs; extra=!thumb;
            }
        }
        writes=d.writesResult?(1u<<d.rd):0;
        readsCarry=(d.operation>=5 && d.operation<=7) ||
            (!d.immediate && !d.registerShift && d.shiftType==3 && !d.shiftAmount);
        readsCpsr=d.setFlags; writesFlags=d.setFlags;
    }
    if (d.condition!=14) reads|=writes;
    p.readsCarry|=readsCarry;
    p.readsCpsr|=readsCpsr || d.condition!=14;
    p.writesFlags|=writesFlags;
    if (extra)
    {
        p.extraCycles|=1u<<p.count;
        if (d.condition!=14) p.conditionalExtraCycles|=1u<<p.count;
    }
    p.inputs|=reads&~p.writes; p.writes|=writes; p.used|=reads|writes;
    p.readMasks[p.count]=reads; p.writeMasks[p.count]=writes;
    p.encoded[p.count]=op; p.kinds[p.count]=kind; p.psr[p.count]=psr;
    p.ops[p.count++]=d;
    return true;
}
inline bool appendThumb(Plan &p, uint16_t op, uint32_t pc)
{
    Ps2Thumb::Decoded d;
    return Ps2Thumb::decode(op, pc, &d) && d.kind == Ps2Thumb::ARM_ALU &&
        !d.terminal && append(p, d.armOpcode,false,true);
}
inline unsigned referenceStep(const Plan &p,unsigned i,uint32_t *r,uint32_t *flags,uint32_t *spsr=nullptr,bool spsrValid=false)
{
    const bool taken=Ps2ArmAlu::conditionPassed(p.ops[i].condition,*flags);
    bool valid=true;
    if (p.kinds[i]==SAVED_PSR)
    {
        if (!spsr) return 0;
        const auto sys=ArmSystemOps::decode(p.encoded[i],false);
        valid=ArmSystemOps::execute(sys,r,*flags,*spsr,spsrValid,false,
            [](int,int,int,uint32_t*) { return false; })!=0;
    }
    else valid=p.kinds[i]==CACHE_NOP ||
        (p.kinds[i]==PSR ? Ps2ArmAlu::executePsrTransfer(p.encoded[i],r,flags) :
            Ps2ArmAlu::execute(p.encoded[i],r,flags));
    return valid ? 1u+(taken && ((p.extraCycles>>i)&1)) : 0u;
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
// ARM shifts by Rs use its low byte, unlike the EE's modulo-32 shifts.
// Explicitly distinguish zero, 1..31, 32 and >32 before using host shifts.
inline unsigned emitRegisterShift(const Ps2ArmAlu::Decoded &d,const int *regs,
    bool carry,uint32_t *out)
{
    using namespace R5900;
    const int rm=regs[d.rm];
    unsigned n=0;
    out[n++]=andi(R_V1,regs[d.rs],255);
    out[n++]=or_(R_V0,rm,R_ZERO);
    if (carry) out[n++]=or_(R_AT,R_A1,R_ZERO);
    const unsigned zero=n++; out[n++]=nop();
    if (d.shiftType==3)
    {
        out[n++]=subu(R_A3,R_ZERO,R_V1);
        out[n++]=srlv(R_V0,rm,R_V1);
        out[n++]=sllv(R_A3,rm,R_A3);
        out[n++]=or_(R_V0,R_V0,R_A3);
        if (carry) out[n++]=srl(R_AT,R_V0,31);
    }
    else
    {
        out[n++]=sltiu(R_A3,R_V1,32);
        const unsigned normal=n++; out[n++]=nop();
        if (d.shiftType==2)
        {
            out[n++]=sra(R_V0,rm,31);
            if (carry) out[n++]=srl(R_AT,rm,31);
        }
        else
        {
            out[n++]=or_(R_V0,R_ZERO,R_ZERO);
            if (carry)
            {
                out[n++]=addiu(R_A3,R_V1,-32);
                out[n++]=d.shiftType==0?andi(R_AT,rm,1):srl(R_AT,rm,31);
                out[n++]=movn(R_AT,R_ZERO,R_A3);
            }
        }
        const unsigned done=n++; out[n++]=nop();
        out[normal]=bne(R_A3,R_ZERO,n-normal-1);
        out[n++]=d.shiftType==0?sllv(R_V0,rm,R_V1):
            (d.shiftType==1?srlv(R_V0,rm,R_V1):srav(R_V0,rm,R_V1));
        if (carry)
        {
            out[n++]=d.shiftType==0?subu(R_A3,R_ZERO,R_V1):addiu(R_A3,R_V1,-1);
            out[n++]=srlv(R_AT,rm,R_A3);
            out[n++]=andi(R_AT,R_AT,1);
        }
        out[done]=beq(R_ZERO,R_ZERO,n-done-1);
    }
    out[zero]=beq(R_V1,R_ZERO,n-zero-1);
    return n;
}
inline unsigned emitPsr(const Ps2ArmAlu::DecodedPsrTransfer &d,const int *regs,uint32_t *out)
{
    using namespace R5900;
    if (!d.write) { out[0]=or_(regs[d.rd],R_A2,R_ZERO); return 1; }
    uint32_t mask=0;
    for(unsigned b=1;b<4;++b) if(d.fieldMask&(1u<<b)) mask|=0xFFu<<(8*b);
    unsigned n=loadConstant(out,R_V0,~mask);
    out[n++]=and_(R_A2,R_A2,R_V0);
    if(d.immediate) n+=loadConstant(out+n,R_V1,d.immediateValue&mask);
    else
    {
        n+=loadConstant(out+n,R_V0,mask);
        out[n++]=and_(R_V1,regs[d.rm],R_V0);
    }
    out[n++]=or_(R_A2,R_A2,R_V1);
    return n;
}
inline unsigned emitSavedPsr(const Ps2ArmAlu::DecodedPsrTransfer &d,const int *regs,uint32_t *out)
{
    using namespace R5900;
    unsigned n=0;
    out[n++]=lw(R_V0,376,R_A0);
    const unsigned skip=n++; out[n++]=nop();
    if (!d.write) out[n++]=lw(regs[d.rd],372,R_A0);
    else
    {
        uint32_t mask=0;
        for(unsigned b=0;b<4;++b) if(d.fieldMask&(1u<<b)) mask|=0xFFu<<(8*b);
        out[n++]=lw(R_A3,372,R_A0);
        n+=loadConstant(out+n,R_V0,~mask);
        out[n++]=and_(R_A3,R_A3,R_V0);
        if(d.immediate) n+=loadConstant(out+n,R_V1,d.immediateValue&mask);
        else
        {
            n+=loadConstant(out+n,R_V0,mask);
            out[n++]=and_(R_V1,regs[d.rm],R_V0);
        }
        out[n++]=or_(R_A3,R_A3,R_V1);
        out[n++]=sw(R_A3,372,R_A0);
    }
    out[skip]=beq(R_V0,R_ZERO,n-skip-1);
    return n;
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
    else if (d.registerShift) n+=emitRegisterShift(d,regs,false,out+n);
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
    else if (d.registerShift) n+=emitRegisterShift(d,regs,!arithmetic,out+n);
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
inline unsigned emit(const Plan &p, uint32_t pc, unsigned stride, uint32_t *out, bool budgeted=false)
{
    using namespace R5900;
    if (!p.count || (budgeted && p.count < 2) || (stride != 2 && stride != 4)) return 0;
    const int physical[] = {R_T0,R_T1,R_T2,R_T3,R_T4,R_T5,R_T6,R_T7,R_T8,R_T9};
    int regs[15] = {};
    unsigned stamp[15] = {};
    uint16_t dirty=0, prefixWrites=0;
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
    const unsigned baseCycles=maxCycles(p.extraCycles&~p.conditionalExtraCycles,p.count);
    if (p.conditionalExtraCycles)
    {
        out[n++]=addiu(R_V0,R_ZERO,budgeted ? 0 : baseCycles);
        out[n++]=sw(R_V0,84,R_A0);
    }
    // In budgeted mode cycleLimit (offset 96) is the desired guest
    // instruction count, prequalified against worst-case cycles by the
    // dispatcher. writeCount (offset 80) returns the exact prefix write
    // mask, NOT a memory-journal count; this leaf never writes guest memory.
    // All exits use the register allocation at that particular checkpoint.
    auto emitExit = [&](unsigned count, uint16_t flush)
    {
        for (unsigned r=0;r<15;++r)
            if (flush&(1u<<r)) out[n++]=sw(regs[r],r*4,R_A0);
        if (p.writesFlags) out[n++]=sw(R_A2,64,R_A0);
        n+=loadConstant(out+n,R_V0,pc+count*stride);
        out[n++]=sw(R_V0,68,R_A0);
        const unsigned base=maxCycles(p.extraCycles&~p.conditionalExtraCycles,count);
        if (p.conditionalExtraCycles && budgeted)
        {
            out[n++]=lw(R_V0,84,R_A0);
            out[n++]=addiu(R_V0,R_V0,base);
            out[n++]=sw(R_V0,84,R_A0);
        }
        else if (!p.conditionalExtraCycles)
        {
            out[n++]=addiu(R_V0,R_ZERO,base);
            out[n++]=sw(R_V0,84,R_A0);
        }
        if (budgeted)
        {
            out[n++]=ori(R_V0,R_ZERO,prefixWrites);
            out[n++]=sw(R_V0,80,R_A0);
        }
        if (budgeted || p.conditionalExtraCycles || base!=count)
            out[n++]=addiu(R_V0,R_ZERO,count);
        out[n++]=jr(R_RA);
        out[n++]=sw(R_V0,100,R_A0);
    };
    for (unsigned i=0;i<p.count;++i)
    {
        const auto &d=p.ops[i];
        if (spill)
        {
            const uint16_t reads=p.readMasks[i], writes=p.writeMasks[i];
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
        if (p.conditionalExtraCycles&(1u<<i))
        {
            out[n++]=lw(R_V0,84,R_A0);
            out[n++]=addiu(R_V0,R_V0,1);
            out[n++]=sw(R_V0,84,R_A0);
        }
        if (p.kinds[i]==CACHE_NOP) {}
        else if (p.kinds[i]==PSR) n+=emitPsr(p.psr[i],regs,out+n);
        else if (p.kinds[i]==SAVED_PSR) n+=emitSavedPsr(p.psr[i],regs,out+n);
        else if (d.setFlags) n+=emitFlagged(d,regs,out+n);
        else
        {
            // Carry can be changed by an earlier flag-setting instruction
            // or clobbered by the preceding predicate calculation.
            const bool carry = (d.operation>=5 && d.operation<=7) ||
                (!d.immediate && !d.registerShift && d.shiftType==3 && !d.shiftAmount);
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
        prefixWrites|=p.writeMasks[i];
        if (budgeted && i+1>=2 && i+1<p.count)
        {
            out[n++]=lw(R_V0,96,R_A0);
            out[n++]=addiu(R_V1,R_ZERO,i+1);
            const unsigned advance=n++;
            out[n++]=nop();
            emitExit(i+1,spill?dirty:prefixWrites);
            out[advance]=bne(R_V0,R_V1,n-advance-1);
        }
    }
    emitExit(p.count,spill?dirty:p.writes);
    return n;
}
}
#endif
