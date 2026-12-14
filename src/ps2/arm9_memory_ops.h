#ifndef NOODS_ARM9_MEMORY_OPS_H
#define NOODS_ARM9_MEMORY_OPS_H
#include "arm_alu.h"

namespace Arm9MemoryOps
{
enum Kind : uint8_t { NONE, LDRD, STRD, SWP, SWPB };
struct Decoded
{
    Kind kind = NONE;
    uint8_t condition = 0, rd = 0, rn = 0, rm = 0;
    bool immediate = false, pre = false, add = false, writeBack = false;
    uint8_t offset = 0, stores = 0;
    uint16_t reads = 0, writes = 0;
};
inline Decoded decode(uint32_t op, bool arm7 = false)
{
    Decoded d;
    d.condition = op >> 28;
    if (d.condition == 15) return Decoded();
    d.rd = (op >> 12)&15; d.rn = (op >> 16)&15; d.rm = op&15;
    if ((op & 0x0FB00FF0u) == 0x01000090u)
    {
        d.kind = op & (1u<<22) ? SWPB : SWP;
        d.reads = (1u<<d.rn) | (1u<<d.rm);
        d.writes = 1u<<d.rd; d.stores = 1;
    }
    else if (!arm7 && (op & 0x0E1000D0u) == 0x000000D0u)
    {
        d.kind = op & (1u<<5) ? STRD : LDRD;
        d.immediate = op & (1u<<22); d.pre = op & (1u<<24);
        d.add = op & (1u<<23);
        d.writeBack = !d.pre || (op & (1u<<21));
        if ((d.rd & 1) || d.rd >= 14 || d.rn == 15 ||
            (!d.pre && (op & (1u<<21))) ||
            (d.writeBack && (d.rn == d.rd || d.rn == d.rd+1)))
            return Decoded();
        d.reads = 1u<<d.rn;
        if (d.immediate) d.offset = ((op>>4)&0xF0) | (op&15);
        else
        {
            if (op & 0xF00u) return Decoded();
            d.reads |= 1u<<d.rm;
        }
        uint16_t pair = (1u<<d.rd) | (1u<<(d.rd+1));
        if (d.kind == LDRD) d.writes = pair;
        else { d.reads |= pair; d.stores = 2; }
        if (d.writeBack) d.writes |= 1u<<d.rn;
    }
    if ((d.reads | d.writes) & 0x8000u) return Decoded();
    return d;
}

template<class ReadMany,class WriteMany>
inline unsigned executeBatched(const Decoded &d, uint32_t *r, uint32_t cpsr,
    void *ctx, Ps2ArmAlu::ReadWord rw, Ps2ArmAlu::WriteWord ww,
    Ps2ArmAlu::ReadByte rb, Ps2ArmAlu::WriteByte wb, bool arm7,ReadMany readMany,WriteMany writeMany)
{
    if (d.kind == NONE || (arm7 && d.kind != SWP && d.kind != SWPB)) return 0;
    if (!Ps2ArmAlu::conditionPassed(d.condition, cpsr)) return 1;
    if (d.kind == SWP || d.kind == SWPB)
    {
        uint32_t address = r[d.rn], value = r[d.rm], result = 0;
        if (d.kind == SWPB)
        {
            uint8_t byte;
            if (!rb(ctx,address,&byte) || !wb(ctx,address,static_cast<uint8_t>(value))) return 0;
            result = byte;
        }
        else if (!rw(ctx,address,&result) || !ww(ctx,address,value)) return 0;
        r[d.rd] = result;
    }
    else
    {
        uint32_t offset = d.immediate ? d.offset : r[d.rm];
        uint32_t base = r[d.rn];
        uint32_t adjusted = d.add ? base+offset : base-offset;
        uint32_t address = d.pre ? adjusted : base;
        if (d.kind == LDRD)
        {
            uint32_t values[2];
            if (!readMany(address,2,values)) return 0;
            r[d.rd] = values[0]; r[d.rd+1] = values[1];
        }
        else { const uint32_t values[]={r[d.rd],r[d.rd+1]};
            if (!writeMany(address,2,values)) return 0; }
        if (d.writeBack) r[d.rn] = adjusted;
    }
    return arm7 ? 4 : 2;
}
inline unsigned execute(const Decoded &d,uint32_t *r,uint32_t cpsr,void *ctx,
    Ps2ArmAlu::ReadWord rw,Ps2ArmAlu::WriteWord ww,Ps2ArmAlu::ReadByte rb,
    Ps2ArmAlu::WriteByte wb,bool arm7=false)
{
    return executeBatched(d,r,cpsr,ctx,rw,ww,rb,wb,arm7,
        [&](uint32_t a,unsigned n,uint32_t *v) {
            for(unsigned i=0;i<n;++i) if(!rw(ctx,a+i*4,&v[i])) return false;
            return true;
        }, [&](uint32_t a,unsigned n,const uint32_t *v) {
            for(unsigned i=0;i<n;++i) if(!ww(ctx,a+i*4,v[i])) return false;
            return true;
        });
}
}
#endif
