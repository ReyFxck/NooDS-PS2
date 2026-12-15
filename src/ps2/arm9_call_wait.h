#ifndef NOODS_ARM9_CALL_WAIT_H
#define NOODS_ARM9_CALL_WAIT_H

#include "arm_alu.h"

namespace Arm9CallWait
{
// SDK wait for a bit in a RAM mailbox, through a small leaf function.
// Match every instruction and the actual BL target, never a game PC.
// A suspended call can resume at any of the fourteen instructions.
constexpr uint32_t outerOps[] = {
    0xE1A00005u, 0xE1A01004u, 0xEB000000u, 0xE3500000u, 0x0AFFFFFAu
};
constexpr uint32_t innerOps[] = {
    0xE59F201Cu, 0xE3A03001u, 0xE0821101u, 0xE1A02013u,
    0xE5910388u, 0xE0120000u, 0x03A03000u, 0xE1A00003u, 0xE12FFF1Eu
};
struct Decoded
{
    bool valid = false;
    uint32_t outer = 0, inner = 0, literal = 0, branch = 0;
    unsigned entry = 0;
};

inline bool candidate(uint32_t op, uint32_t next)
{
    if ((op & 0xFF000000u) == 0xEB000000u && next == outerOps[3]) return true;
    if (op == outerOps[1] && (next & 0xFF000000u) == 0xEB000000u) return true;
    if (op == outerOps[4]) return true;
    for (unsigned i = 0; i < 8; ++i)
        if (op == innerOps[i] && next == innerOps[i+1]) return true;
    return (op == outerOps[0] && next == outerOps[1]) ||
        (op == outerOps[3] && next == outerOps[4]) || (op == innerOps[8] && (next >> 24) == 2);
}

template<class ReadWords>
Decoded decodeSpan(uint32_t pc, uint32_t op, uint32_t next, uint32_t lr, ReadWords readWords)
{
    Decoded d;
    if (!candidate(op,next)) return d;
    bool inOuter = false;
    for (unsigned i=0;i<5;++i)
    {
        const bool match = i == 2 ? (op & 0xFF000000u) == outerOps[2] :
            op == outerOps[i];
        if (match)
        {
            d.outer = pc - i * 4u;
            d.entry = i;
            inOuter = true;
            break;
        }
    }
    if (!inOuter)
    {
        if (lr & 3u) return {};
        d.outer = lr - 12u;
    }
    uint32_t outer[5], inner[10];
    if (!readWords(d.outer,outer,5)) return {};
    const uint32_t branch=outer[2];
    if ((branch & 0xFF000000u) != outerOps[2]) return {};
    for (unsigned i=0;i<5;++i)
        if (i!=2 && outer[i]!=outerOps[i]) return {};
    const uint32_t displacement = (branch & 0x800000u ? 0xFC000000u : 0u) |
        ((branch & 0xFFFFFFu) << 2);
    d.inner = d.outer + 16u + displacement;
    if (!readWords(d.inner,inner,10)) return {};
    for (unsigned i=0;i<9;++i)
        if (inner[i]!=innerOps[i]) return {};
    if (!inOuter)
    {
        const unsigned offset = pc - d.inner;
        if (offset >= 36u || (offset & 3u)) return {};
        d.entry = 5u + offset/4u;
    }
    // Compare both live pipeline words against the verified snapshots.
    // Only the outer branch's fall-through is outside those two spans.
    uint32_t current, following;
    if (inOuter)
    {
        current=outer[d.entry];
        if (d.entry==4)
        {
            if (!readWords(pc+4u,&following,1)) return {};
        }
        else following=outer[d.entry+1];
    }
    else
    {
        current=inner[d.entry-5];
        following=inner[d.entry-4];
    }
    if (current!=op || following!=next) return {};
    d.literal=inner[9];
    d.branch=branch;
    d.valid = true;
    return d;
}

template<class Read>
Decoded decode(uint32_t pc, uint32_t op, uint32_t next, uint32_t lr, Read read)
{
    return decodeSpan(pc,op,next,lr,[&](uint32_t address,uint32_t *out,unsigned words) {
        for (unsigned i=0;i<words;++i)
            if (!read(address+i*4u,out[i])) return false;
        return true;
    });
}

// These instructions were fetched and checked at entry. The loop has
// no stores or events, so the same snapshot supplies a resumed pipeline.
// A fall-through outside the validated span still requires live reads.
inline bool knownPipeline(const Decoded &d, uint32_t pc, uint32_t &op0, uint32_t &op1)
{
    if (!d.valid || (pc & 3u)) return false;
    const uint32_t outerOffset=pc-d.outer, innerOffset=pc-d.inner;
    if (outerOffset<16u)
    {
        const unsigned i=outerOffset/4u;
        op0=i==2?d.branch:outerOps[i];
        op1=i==1?d.branch:outerOps[i+1];
        return true;
    }
    if (innerOffset<36u)
    {
        const unsigned i=innerOffset/4u;
        op0=innerOps[i];
        op1=i==8?d.literal:innerOps[i+1];
        return true;
    }
    return false;
}

template<class Read>
unsigned run(const Decoded &d, uint32_t *r, uint32_t &flags, uint32_t &next,
    uint32_t &cycles, uint32_t budget, Read read)
{
    if (!d.valid) return 0;
    unsigned entry = d.entry, guest = 0;
    cycles = 0;
    // 14 instructions, three taken branches and one register-shift extra
    // cycle: 21 cycles while waiting, 19 on successful exit.
    while (cycles < budget && guest < 3584)
    {
        const unsigned remaining = budget - cycles;
        if (entry == 0 && remaining >= 21u)
        {
            const uint32_t address = d.literal + r[4]*4u;
            uint32_t word;
            if (!read(address+0x388u,word)) break;
            const unsigned shift = r[5] & 255u;
            const uint32_t mask = shift < 32 ? 1u << shift : 0u;
            const bool waiting = !(word & mask);
            unsigned count = waiting ? remaining / 21u : 1u;
            if (count > 128u) count = 128u;
            r[0] = r[3] = !waiting;
            r[1] = address; r[2] = mask; r[14] = d.outer+12u;
            flags = (flags & 0x0FFFFFFFu) | (waiting ? 0x60000000u : 0x20000000u);
            cycles += count * (waiting ? 21u : 19u);
            guest += count * 14u;
            if (!waiting) { next=d.outer+20u; return guest; }
            continue;
        }
        unsigned cost = 1;
        if (entry == 2 || entry == 13 || (entry == 4 && (flags & 0x40000000u)))
            cost = 3;
        else if (entry == 8) cost = 2; // register-controlled shift
        if (remaining < cost) break;
        switch (entry)
        {
            case 0: r[0]=r[5]; entry=1; break;
            case 1: r[1]=r[4]; entry=2; break;
            case 2: r[14]=d.outer+12u; entry=5; break;
            case 3:
                flags=(flags&0x0FFFFFFFu)|(r[0]&0x80000000u)|
                    (r[0]==0?0x40000000u:0u)|0x20000000u;
                entry=4; break;
            case 4:
                if (!(flags & 0x40000000u))
                {
                    cycles+=cost; ++guest; next=d.outer+20u; return guest;
                }
                entry=0; break;
            case 5: r[2]=d.literal; entry=6; break;
            case 6: r[3]=1; entry=7; break;
            case 7: r[1]=r[2]+r[1]*4u; entry=8; break;
            case 8: {
                const unsigned shift=r[0]&255u;
                r[2]=shift<32?r[3]<<shift:0u; entry=9; break;
            }
            case 9: {
                uint32_t value;
                if (!read(r[1]+0x388u,value)) { next=d.inner+16u; return guest; }
                r[0]=value; entry=10; break;
            }
            case 10: {
                const uint32_t result=r[0]=r[2]&r[0]; // ANDS r0,r2,r0, no shift
                flags=(flags&0x3FFFFFFFu)|(result&0x80000000u)|
                    (result==0?0x40000000u:0u);
                entry=11; break;
            }
            case 11: if (flags&0x40000000u) r[3]=0; entry=12; break;
            case 12: r[0]=r[3]; entry=13; break;
            case 13:
                // A resumed leaf is only allowed with the verified LR.
                if (r[14]!=d.outer+12u) { next=d.inner+32u; return guest; }
                entry=3; break;
            default: return guest;
        }
        cycles += cost; ++guest;
    }
    next = entry < 5 ? d.outer+entry*4u : d.inner+(entry-5u)*4u;
    return guest;
}
}
#endif
