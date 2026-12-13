#ifndef NOODS_ARM_SYSTEM_OPS_H
#define NOODS_ARM_SYSTEM_OPS_H
#include "arm_alu.h"

namespace ArmSystemOps
{
enum Kind : uint8_t { NONE, MRS_SPSR, MSR_SPSR, MRC_CP15, CACHE_NOOP };
struct Decoded
{
    Kind kind = NONE;
    uint8_t cond=0, rd=0, rm=0, fields=0, cn=0, cm=0, cp=0;
    uint16_t reads=0, writes=0;
    uint32_t value=0;
    bool immediate=false;
};
inline Decoded decode(uint32_t op, bool arm7=false)
{
    Decoded d; d.cond=op>>28; d.rd=(op>>12)&15; d.rm=op&15;
    if (d.cond==15) return Decoded();
    if ((op&0x0FFF0FFFu)==0x014F0000u && d.rd!=15)
    {
        d.kind=MRS_SPSR; d.reads=d.writes=1u<<d.rd; // user/system MRS preserves destination
    }
    else if ((op&0x0FF0FFF0u)==0x0160F000u || (op&0x0FF0F000u)==0x0360F000u)
    {
        d.fields=(op>>16)&15; d.immediate=op&(1u<<25);
        if (!d.fields || (!d.immediate && d.rm==15)) return Decoded();
        d.kind=MSR_SPSR;
        if (d.immediate)
        {
            unsigned rot=((op>>8)&15)*2; d.value=op&255;
            if (rot) d.value=(d.value>>rot)|(d.value<<(32-rot));
        }
        else d.reads=1u<<d.rm;
    }
    else if (!arm7 && (op&0x0FE00F10u)==0x0E000F10u && d.rd!=15)
    {
        d.cn=(op>>16)&15; d.cm=op&15; d.cp=(op>>5)&7;
        if (op&(1u<<20))
        {
            // Pure CP15 latches only; unknown registers stay interpreter-side.
            bool known=(d.cn==0 && d.cm==0 && d.cp<=1) ||
                (d.cn==1 && d.cm==0 && d.cp==0) ||
                (d.cn==2 && d.cm==0 && d.cp<=1) ||
                (d.cn==3 && d.cm==0 && d.cp==0) ||
                (d.cn==5 && d.cm==0 && d.cp<4) ||
                (d.cn==6 && d.cm<8 && d.cp<=1) ||
                (d.cn==9 && d.cm==1 && d.cp<=1);
            if (!known) return Decoded();
            d.kind=MRC_CP15; d.writes=1u<<d.rd;
        }
        else if (d.cn==7 && !((d.cm==0 && d.cp==4) || (d.cm==8 && d.cp==2)))
            d.kind=CACHE_NOOP; // matches NooDS' cacheless CP15 implementation
    }
    return d;
}
inline unsigned cycles(const Decoded &d,bool arm7) { return d.kind==MRS_SPSR && !arm7 ? 2u : 1u; }
template<class Read>
unsigned execute(const Decoded &d,uint32_t *r,uint32_t cpsr,uint32_t &spsr,bool valid,bool arm7,Read read)
{
    if (!d.kind) return 0;
    if (!Ps2ArmAlu::conditionPassed(d.cond,cpsr)) return 1;
    if (d.kind==MRS_SPSR) { if (valid) r[d.rd]=spsr; }
    else if (d.kind==MSR_SPSR && valid)
    {
        const uint32_t value=d.immediate?d.value:r[d.rm];
        uint32_t mask=0;
        for (unsigned b=0;b<4;++b) if (d.fields&(1u<<b)) mask|=0xFFu<<(8*b);
        spsr=(spsr&~mask)|(value&mask);
    }
    else if (d.kind==MRC_CP15)
    {
        uint32_t value;
        if (!read(d.cn,d.cm,d.cp,&value)) return 0;
        r[d.rd]=value;
    }
    return cycles(d,arm7);
}
}
#endif
