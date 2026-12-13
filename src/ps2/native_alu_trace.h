#ifndef NOODS_NATIVE_ALU_TRACE_H
#define NOODS_NATIVE_ALU_TRACE_H
#include "arm_alu.h"
#include "r5900_emitter.h"
#include "thumb_alu.h"

namespace NativeAluTrace
{
// Pure, one-cycle, flag-preserving ALU operations only. No memory, PC,
// mode switches, exceptions, or helper calls can occur inside a trace.
constexpr unsigned MAX_OPS = 32;
constexpr unsigned MAX_WORDS = MAX_OPS * 7 + 40;
struct Plan
{
    Ps2ArmAlu::Decoded ops[MAX_OPS];
    uint32_t encoded[MAX_OPS];
    unsigned count = 0;
    bool readsCarry = false;
    uint16_t inputs = 0, writes = 0, used = 0;
};
inline bool append(Plan &p, uint32_t op)
{
    Ps2ArmAlu::Decoded d;
    if (p.count == MAX_OPS || !Ps2ArmAlu::decode(op, &d) ||
        d.condition != 14 || d.setFlags || !d.writesResult ||
        d.registerShift || d.rd >= 15 ||
        (d.operation >= 8 && d.operation <= 11))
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
    const uint16_t writes = 1u << d.rd;
    const uint16_t used = p.used | reads | writes;
    if (__builtin_popcount(static_cast<unsigned>(used)) > 10) return false;
    p.readsCarry |= (d.operation >= 5 && d.operation <= 7) ||
        (!d.immediate && d.shiftType == 3 && !d.shiftAmount);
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
        !d.writesFlags && !d.terminal && append(p, d.armOpcode);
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
// All touched guest registers are resident in caller-saved host GPRs.
// V0/V1 are scratch. T8/T9 are valid here because this leaf does not call
// helpers. The caller imports exactly the plan inputs.
inline unsigned emit(const Plan &p, uint32_t pc, unsigned stride, uint32_t *out)
{
    using namespace R5900;
    if (!p.count || (stride != 2 && stride != 4)) return 0;
    const int physical[] = {R_T0,R_T1,R_T2,R_T3,R_T4,R_T5,R_T6,R_T7,R_T8,R_T9};
    int regs[15] = {};
    unsigned n=0, allocated=0;
    for (unsigned r=0;r<15;++r)
        if (p.used & (1u<<r))
        {
            if (allocated>=10) return 0;
            regs[r]=physical[allocated++];
            if (p.inputs & (1u<<r)) out[n++]=lw(regs[r],r*4,R_A0);
        }
    if (p.readsCarry)
    {
        out[n++]=lw(R_A1,64,R_A0);
        out[n++]=srl(R_A1,R_A1,29);
        out[n++]=andi(R_A1,R_A1,1);
    }
    for (unsigned i=0;i<p.count;++i)
    {
        const auto &d=p.ops[i];
        const int dst=regs[d.rd], left=d.rn<15?regs[d.rn]:R_ZERO;
        int right=R_V0;
        if (d.immediate)
        {
            uint32_t v=d.immediateValue;
            if (d.operation==13 || d.operation==15)
            { n+=loadConstant(out+n,dst,d.operation==15?~v:v); continue; }
            if (d.operation==4 && (v<=0x7FFFu || v>=0xFFFF8000u))
            { out[n++]=addiu(dst,left,static_cast<int16_t>(v)); continue; }
            if (d.operation==2 && ((0u-v)<=0x7FFFu || (0u-v)>=0xFFFF8000u))
            { out[n++]=addiu(dst,left,static_cast<int16_t>(0u-v)); continue; }
            if (d.operation==14 && (~v)<=0xFFFFu)
            { out[n++]=andi(dst,left,static_cast<uint16_t>(~v)); continue; }
            if (v<=0xFFFFu)
            {
                if(d.operation==0){out[n++]=andi(dst,left,v);continue;}
                if(d.operation==1){out[n++]=xori(dst,left,v);continue;}
                if(d.operation==12){out[n++]=ori(dst,left,v);continue;}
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
    }
    for(unsigned r=0;r<15;++r)
        if(p.writes & (1u<<r)) out[n++]=sw(regs[r],r*4,R_A0);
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
