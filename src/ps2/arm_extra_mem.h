#ifndef NOODS_ARM_EXTRA_MEM_H
#define NOODS_ARM_EXTRA_MEM_H
#include "arm_alu.h"

// Slow-but-compiled direct-RAM forms that the native fast emitters deliberately
// exclude. Preserve CPU-specific aliasing, journal ordering and PC semantics.
namespace ArmExtraMem
{
enum Kind : uint8_t { NONE, SCALAR, BLOCK };
struct Decoded
{
    Kind kind = NONE;
    uint8_t cond = 0, rn = 0, rd = 0, rm = 0, width = 0;
    uint8_t count = 0, stores = 0, shift = 0, amount = 0;
    uint16_t reads = 0, writes = 0, list = 0;
    uint32_t offset = 0;
    bool load = false, pre = false, add = false, wb = false;
    bool reg = false, sign = false, terminal = false, extra = false;
};
inline Decoded decode(uint32_t op)
{
    Decoded d;
    d.cond = op >> 28; d.rn = (op >> 16) & 15;
    d.rd = (op >> 12) & 15; d.rm = op & 15;
    if (d.cond == 15) return Decoded();
    d.pre = op & (1u<<24); d.add = op & (1u<<23); d.load = op & (1u<<20);
    d.wb = op & (1u<<21);
    if ((op & 0x0E400000u) == 0x08000000u)
    {
        d.list = op & 0xFFFF;
        if (!d.list || d.rn == 15) return Decoded();
        for (uint16_t m=d.list;m;m &= m-1) ++d.count;
        // Small ordinary cases stay on the inline R5900 path. Large
        // lists use the page-batched helper instead of unrolled stores.
        if (!(d.list & (1u<<d.rn)) && !(d.list & 0x8000u) && d.count < 8)
            return Decoded();
        // LDM PC without a base collision is already handled by ArmPcOps.
        if (d.load && (d.list & 0x8000u) && !(d.wb && (d.list & (1u<<d.rn))))
            return Decoded();
        d.kind = BLOCK; d.terminal = d.load && (d.list & 0x8000u);
        d.reads = 1u << d.rn;
        if (d.load) d.writes = d.list & 0x7FFFu;
        else { d.reads |= d.list & 0x7FFFu; d.stores = d.count; }
        if (d.wb) d.writes |= 1u << d.rn;
        d.width = 4;
        return d;
    }
    if ((op & 0x0C000000u) == 0x04000000u)
    {
        d.width = (op & (1u<<22)) ? 1 : 4;
        d.reg = op & (1u<<25);
        if (d.reg && (op & 16)) return Decoded();
        d.shift = (op >> 5)&3; d.amount = (op>>7)&31;
        d.offset = op & 4095u;
        // Native word/byte emitters already cover ordinary register operands.
        bool unusual = d.rn == 15 || d.rd == 15 ||
            (d.reg && (d.rm == 15 || (d.shift == 3 && !d.amount)));
        if (!unusual) return Decoded();
        if (d.load && d.width == 4 && d.rd == 15 && (!d.reg || d.rm != 15))
            return Decoded(); // ArmPcOps handles this.
        // A normal immediate word literal already has a specialized emitter.
        if (d.load && d.width == 4 && d.rn == 15 && !d.reg && d.rd != 15 && d.pre && !d.wb && !(d.offset&3u))
            return Decoded();
    }
    else if ((op & 0x0E000090u) == 0x00000090u)
    {
        unsigned type = (op >> 5)&3;
        if (!type || (!d.load && type != 1)) return Decoded();
        d.extra = true; d.width = type == 2 ? 1 : 2; d.sign = type >= 2;
        d.reg = !(op & (1u<<22));
        if (d.reg && (op & 0xF00)) return Decoded();
        d.offset = ((op>>4)&0xF0)|(op&15);
        if (d.rn != 15 && d.rd != 15 && (!d.reg || d.rm != 15)) return Decoded();
    }
    else return Decoded();

    // Do not admit unpredictable base-destination writebacks or user-memory
    // transfer variants; these require their own architectural gate.
    if (!d.pre && d.wb) return Decoded();
    d.wb |= !d.pre;
    if (d.wb && (d.rn == 15 || d.rn == d.rd)) return Decoded();
    d.kind = SCALAR; d.terminal = d.load && d.rd == 15;
    if (d.rn != 15) d.reads = 1u<<d.rn;
    if (d.reg && d.rm != 15) d.reads |= 1u<<d.rm;
    if (d.load && !d.terminal) d.writes = 1u<<d.rd;
    if (!d.load) { if (d.rd != 15) d.reads |= 1u<<d.rd; d.stores = 1; }
    if (d.wb) d.writes |= 1u<<d.rn;
    return d;
}
inline unsigned cycles(const Decoded &d, bool arm7)
{
    if (d.terminal) return d.kind == BLOCK ? d.count+4u : 5u;
    if (d.kind == BLOCK) return d.count + (arm7 ? (d.load ? 2u : 1u) : (d.count > 1 ? 0u : 1u));
    return arm7 ? (d.load ? 3u : 2u) : 1u;
}
template<class Read, class Write,class ReadMany,class WriteMany>
unsigned executeBatched(const Decoded &d, uint32_t pc, uint32_t *r, uint32_t &cpsr,
    uint32_t &nextPc, bool arm7, Read read, Write write,ReadMany readMany,WriteMany writeMany)
{
    if (!d.kind) return 0;
    if (!Ps2ArmAlu::conditionPassed(d.cond,cpsr)) return 1;
    uint32_t base = d.rn == 15 ? pc+8 : r[d.rn];
    uint32_t target = 0;
    if (d.kind == BLOCK)
    {
        const uint32_t bytes = d.count*4u, adjusted = d.add ? base+bytes : base-bytes;
        uint32_t address = d.add ? base+(d.pre ? 4u : 0u) : base-bytes+(d.pre ? 0u : 4u);
        const uint16_t baseBit = 1u<<d.rn;
        address &= ~3u;
        uint32_t values[16];
        if (d.load)
        {
            if (!readMany(address,d.count,values)) return 0;
            unsigned pos=0;
            for (unsigned i=0;i<15;++i) if (d.list&(1u<<i)) r[i]=values[pos++];
            if (d.wb && (!(d.list&baseBit) ||
                (!arm7 && (d.list==baseBit || (d.list & ~((uint32_t(baseBit)<<1)-1))))))
                r[d.rn]=adjusted;
            if (d.terminal) target=values[pos];
        }
        else
        {
            unsigned pos=0;
            for (unsigned i=0;i<16;++i)
                if (d.list & (1u<<i))
                {
                    // NooDS' block-store interpreter stores the architectural
                    // PC (pc+8), unlike scalar STR's pc+12 convention.
                    uint32_t value=i==15 ? pc+8 : r[i];
                    if (arm7 && d.wb && i==d.rn && (d.list&(baseBit-1)))
                        value=adjusted;
                    values[pos++]=value;
                }
            if (!writeMany(address,d.count,values)) return 0;
            if (d.wb) r[d.rn]=adjusted;
        }
    }
    else
    {
        uint32_t offset = d.offset;
        if (d.reg)
        {
            uint32_t value=d.rm==15 ? pc+8 : r[d.rm];
            if (d.extra) offset=value;
            else if (d.shift==3 && !d.amount) offset=(value>>1)|((cpsr&0x20000000u)<<2);
            else if (!Ps2ArmAlu::applyImmediateShift(value,d.shift,d.amount,&offset)) return 0;
        }
        uint32_t adjusted=d.add ? base+offset : base-offset;
        uint32_t address=d.pre ? adjusted : base;
        uint32_t aligned=address&~uint32_t(d.width-1);
        if (d.load)
        {
            if (!read(aligned,d.width,&target)) return 0;
            if (d.width==4 && (address&3))
            {
                unsigned shift=(address&3)*8;
                target=(target>>shift)|(target<<(32-shift));
            }
            else if (d.width==2)
            {
                if (d.sign) target=static_cast<int16_t>(target);
                if (arm7 && (address&1))
                    target=d.sign ? static_cast<uint32_t>(static_cast<int32_t>(target)>>8)
                        : (target>>8)|(target<<24);
            }
            else if (d.width==1 && d.sign) target=static_cast<int8_t>(target);
            if (!d.terminal) r[d.rd]=target;
        }
        else if (!write(aligned,d.width,d.rd==15 ? pc+12 : r[d.rd])) return 0;
        if (d.wb) r[d.rn]=adjusted;
    }
    if (d.terminal)
    {
        if (!arm7 && !d.extra && (target&1u)) cpsr|=32u;
        nextPc=target & ((cpsr&32u) ? ~1u : ~3u);
    }
    return cycles(d,arm7);
}
template<class Read,class Write>
unsigned execute(const Decoded &d,uint32_t pc,uint32_t *r,uint32_t &cpsr,
    uint32_t &nextPc,bool arm7,Read read,Write write)
{
    return executeBatched(d,pc,r,cpsr,nextPc,arm7,read,write,
        [&](uint32_t addr,unsigned count,uint32_t *values) {
            for(unsigned i=0;i<count;++i) if(!read(addr+i*4,4,&values[i])) return false;
            return true;
        }, [&](uint32_t addr,unsigned count,const uint32_t *values) {
            for(unsigned i=0;i<count;++i) if(!write(addr+i*4,4,values[i])) return false;
            return true;
        });
}
}
#endif
