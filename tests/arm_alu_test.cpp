#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

#include "ps2/arm_word_batch.h"
#include "../src/ps2/arm_alu.h"
#include "../src/ps2/arm9_copy_loop.h"
#include "../src/ps2/arm9_dsp.h"
#include "../src/ps2/jit_compile_throttle.h"
#include "../src/ps2/jit_code_index.h"
#include "../src/ps2/native_alu_trace.h"
#include "../src/ps2/counter_loop.h"

namespace
{
uint32_t randomState = 0xC001D00Du;

uint32_t nextRandom()
{
    randomState ^= randomState << 13;
    randomState ^= randomState >> 17;
    randomState ^= randomState << 5;
    return randomState;
}

struct HalfwordMemory
{
    uint8_t bytes[512];
};

bool readHalfword(void *context, uint32_t address, uint16_t *value)
{
    HalfwordMemory *memory = static_cast<HalfwordMemory*>(context);
    if (!memory || !value || address + 1 >= sizeof(memory->bytes))
        return false;
    *value = static_cast<uint16_t>(memory->bytes[address] |
        (static_cast<uint16_t>(memory->bytes[address + 1]) << 8));
    return true;
}

bool writeHalfword(void *context, uint32_t address, uint16_t value)
{
    HalfwordMemory *memory = static_cast<HalfwordMemory*>(context);
    if (!memory || address + 1 >= sizeof(memory->bytes))
        return false;
    memory->bytes[address] = static_cast<uint8_t>(value);
    memory->bytes[address + 1] = static_cast<uint8_t>(value >> 8);
    return true;
}

bool readWord(void *context, uint32_t address, uint32_t *value)
{
    HalfwordMemory *memory = static_cast<HalfwordMemory*>(context);
    if (!memory || !value || address + 3 >= sizeof(memory->bytes))
        return false;
    *value = static_cast<uint32_t>(memory->bytes[address]) |
        (static_cast<uint32_t>(memory->bytes[address + 1]) << 8) |
        (static_cast<uint32_t>(memory->bytes[address + 2]) << 16) |
        (static_cast<uint32_t>(memory->bytes[address + 3]) << 24);
    return true;
}

bool writeWord(void *context, uint32_t address, uint32_t value)
{
    HalfwordMemory *memory = static_cast<HalfwordMemory*>(context);
    if (!memory || address + 3 >= sizeof(memory->bytes))
        return false;
    memory->bytes[address] = static_cast<uint8_t>(value);
    memory->bytes[address + 1] = static_cast<uint8_t>(value >> 8);
    memory->bytes[address + 2] = static_cast<uint8_t>(value >> 16);
    memory->bytes[address + 3] = static_cast<uint8_t>(value >> 24);
    return true;
}

bool readByte(void *context, uint32_t address, uint8_t *value)
{
    HalfwordMemory *memory = static_cast<HalfwordMemory*>(context);
    if (!memory || !value || address >= sizeof(memory->bytes))
        return false;
    *value = memory->bytes[address];
    return true;
}

bool writeByte(void *context, uint32_t address, uint8_t value)
{
    HalfwordMemory *memory = static_cast<HalfwordMemory*>(context);
    if (!memory || address >= sizeof(memory->bytes))
        return false;
    memory->bytes[address] = value;
    return true;
}


void expectResult(uint32_t opcode, uint8_t rd, uint32_t expected,
    const uint32_t source[16])
{
    uint32_t registers[16];
    std::memcpy(registers, source, sizeof(registers));
    assert(Ps2ArmAlu::execute(opcode, registers));
    assert(registers[rd] == expected);
}
}

#include "r5900_leaf_sim.h"

// The same emitted leaf must take every possible deadline exit correctly,
// not just the length requested when it was compiled. Repeat in descending
// budget order to exercise both short and long exits from identical code.
static void checkBudgetedLeaf(const NativeAluTrace::Plan &p, uint32_t pc,
    unsigned stride, const uint32_t *initial)
{
    uint32_t code[NativeAluTrace::MAX_PREFIX_WORDS];
    const unsigned n=NativeAluTrace::emit(p,pc,stride,code,true);
    assert(n && n<=NativeAluTrace::reservePrefixWords(p.count));
    unsigned costs[NativeAluTrace::MAX_OPS+1]={};
    unsigned writes[NativeAluTrace::MAX_OPS+1]={};
    uint32_t expected[NativeAluTrace::MAX_OPS+1][95];
    std::memcpy(expected[0],initial,sizeof(expected[0]));
    unsigned worst[NativeAluTrace::MAX_OPS+1]={};
    for (unsigned i=0;i<p.count;++i)
    {
        std::memcpy(expected[i+1],expected[i],sizeof(expected[0]));
        auto &st=expected[i+1];
        unsigned step=NativeAluTrace::referenceStep(p,i,st,&st[16],&st[93],st[94]);
        assert(step);
        costs[i+1]=costs[i]+step;
        writes[i+1]=writes[i]|p.writeMasks[i];
        worst[i+1]=worst[i]+1+((p.extraCycles>>i)&1);
    }
    for (int budget=worst[p.count]+1; budget>=0; --budget)
    {
        unsigned count=NativeAluTrace::fitPrefix(p.extraCycles,p.count,budget);
        assert(count<=p.count && worst[count]<=static_cast<unsigned>(budget));
        assert(count==p.count || worst[count+1]>static_cast<unsigned>(budget));
        if (count<2) continue;
        uint32_t st[95];
        std::memcpy(st,initial,sizeof(st));
        st[24]=count;
        st[20]=0xDEADu; st[21]=0xBEEFu; st[25]=0;
        executeNativeLeaf(code,n,st);
        assert(!std::memcmp(st,expected[count],17*sizeof(uint32_t)));
        assert(st[17]==pc+count*stride && st[20]==writes[count] &&
            st[21]==costs[count] && st[21]<=static_cast<unsigned>(budget) &&
            st[25]==count && st[93]==expected[count][93] && st[94]==initial[94]);
    }
}

int main()
{
    // Compare fast loop execution against instruction-by-instruction ARM
    // semantics, including deadline prefixes and signed/unsigned wraparound.
    for (unsigned mode=0;mode<2;++mode)
    for (uint32_t op : {0xE2500001u,0xE2900001u,0xE3500000u,0xE3100001u})
    for (uint32_t initial : {0u,1u,2u,3u,255u,0x7fffffffu,0x80000000u,0xffffffffu})
    for (unsigned budget=2;budget<1100;budget+=7)
    {
        uint32_t pc=0x02000000u, stride=mode?2:4;
        auto loop=CounterLoop::decodeAlu(op,1,stride);
        assert(loop.valid);
        uint32_t r[16]={initial}, ref[16]={initial}, cpsr=0xA000001Fu, flags=cpsr;
        unsigned cycles=0, guest=0, refCycles=0, refGuest=0;
        uint32_t next=pc, refNext=pc;
        guest=CounterLoop::run(loop,r,cpsr,pc,next,cycles,budget);
        assert(cycles<=budget && guest<=512 && guest>0);
        while(refCycles<cycles)
        {
            if(refNext==pc)
            {
                assert(Ps2ArmAlu::execute(op,ref,&flags));
                refNext+=stride; ++refCycles;
            }
            else
            {
                bool taken=Ps2ArmAlu::conditionPassed(1,flags);
                refCycles+=taken?3:1; refNext=taken?pc:pc+2*stride;
            }
            ++refGuest;
        }
        assert(refCycles==cycles && refGuest==guest && next==refNext &&
            cpsr==flags && !std::memcmp(r,ref,sizeof(r)));
    }
    {
        uint32_t ops[]={0xE2500001,0x1AFFFFFD};
        uint16_t thumb[]={0x3801,0xD1FD};
        assert(CounterLoop::decode(ops,2,0x2000000).valid);
        assert(CounterLoop::decode(thumb,2,0x2000000).valid);
        ops[1]=0x1BFFFFFD; // BL is not side-effect free.
        assert(!CounterLoop::decode(ops,2,0x2000000).valid);
    }
    // Differential checks of actual generated host words: full, short and
    // fused pure-ALU traces; random shifts/immediates and register aliases.
    for(unsigned trial=0;trial<10000;++trial)
    {
        NativeAluTrace::Plan p;
        const unsigned count=2+nextRandom()%31;
        const unsigned registers=2+nextRandom()%14;
        const unsigned ops[]={0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
        for(unsigned j=0;j<count;++j)
        {
            unsigned operation=ops[nextRandom()%16];
            unsigned rn=nextRandom()%registers, rd=nextRandom()%registers, rm=nextRandom()%registers;
            unsigned cond=trial%3==0 ? nextRandom()%15 : 14;
            bool test=operation>=8 && operation<=11;
            if (test) rd=0;
            uint32_t op=(cond<<28)|(operation<<21)|(rn<<16)|(rd<<12);
            if (test || (nextRandom()&1)) op|=1u<<20;
            if(operation==13 || operation==15) op&=~(15u<<16);
            if(nextRandom()&1) op|=0x02000000u|(nextRandom()&0xFFFu);
            else
            {
                unsigned kind=nextRandom()%4, shift=nextRandom()%32;
                op|=rm|(kind<<5);
                if(nextRandom()&1) op|=16u|((nextRandom()%registers)<<8);
                else op|=shift<<7;
            }
            if ((nextRandom()&15)==0) op=(cond<<28)|0x010F0000u|(rd<<12);
            else if ((nextRandom()&15)==0) op=(cond<<28)|0x0120F000u|((2u+2u*(nextRandom()%7))<<16)|rm;
            else if ((nextRandom()&15)==0) op=(cond<<28)|0x014F0000u|(rd<<12);
            else if ((nextRandom()&15)==0) op=(cond<<28)|0x0160F000u|((1u+nextRandom()%15)<<16)|rm;
            assert(NativeAluTrace::append(p,op,trial&1));
        }
        for(unsigned mode=0;mode<2;++mode)
        {
            uint32_t state[95]={}, expected[16], flags=nextRandom();
            for(unsigned r=0;r<16;++r) {
                const uint32_t edge[]={0,1,0xffffffffu,0x7fffffffu,0x80000000u,0x80000001u,31,32,33,63,64,255,256};
                state[r]=expected[r]=trial%4==0?edge[nextRandom()%13]:nextRandom();
                if(r<15 && (p.writes&(1u<<r)) && !(p.inputs&(1u<<r))) state[r]=0xDEADBEEFu;
            }
            state[16]=flags;
            uint32_t saved=nextRandom(); state[93]=saved; state[94]=mode;
            if (trial<1200)
            {
                uint32_t initial[95];
                std::memcpy(initial,state,sizeof(initial));
                std::memcpy(initial,expected,sizeof(expected));
                checkBudgetedLeaf(p,0x02000102,mode?2:4,initial);
            }
            unsigned cycles=0;
            for(unsigned j=0;j<count;++j) { unsigned step=NativeAluTrace::referenceStep(p,j,expected,&flags,&saved,mode); assert(step); cycles+=step; }
            assert(cycles<=NativeAluTrace::maxCycles(p.extraCycles,count));
            uint32_t code[NativeAluTrace::MAX_WORDS];
            unsigned stride=mode?2:4;
            unsigned n=NativeAluTrace::emit(p,0x02000102,stride,code);
            assert(n && n<=NativeAluTrace::reserveWords(p.count));
            executeNativeLeaf(code,n,state);
            assert(!std::memcmp(state,expected,sizeof(expected)));
            assert(state[16]==flags && state[17]==0x02000102+count*stride &&
                state[21]==cycles && state[25]==count && state[93]==saved);
        }
    }
    for (unsigned trial=0;trial<3000;++trial)
    {
        NativeAluTrace::Plan p;
        for (unsigned tries=0;tries<200 && p.count<16;++tries)
            NativeAluTrace::appendThumb(p,static_cast<uint16_t>(nextRandom()),0x02000000+p.count*2);
        assert(p.count>=2);
        uint32_t state[95]={},ref[16],flags=nextRandom();
        for(unsigned i=0;i<16;++i) state[i]=ref[i]=nextRandom();
        state[16]=flags;
        if (trial<600) checkBudgetedLeaf(p,0x02000000,2,state);
        for(unsigned i=0;i<p.count;++i) assert(Ps2ArmAlu::execute(p.encoded[i],ref,&flags));
        uint32_t code[NativeAluTrace::MAX_WORDS];
        const unsigned n=NativeAluTrace::emit(p,0x02000000,2,code);
        assert(n && n<=NativeAluTrace::reserveWords(p.count));
        executeNativeLeaf(code,n,state);
        assert(!std::memcmp(state,ref,sizeof(ref)) && state[16]==flags &&
            state[17]==0x02000000+p.count*2 && state[21]==p.count && state[25]==p.count);
    }
    {
        uint8_t pages[2][4096]={};
        struct Entry { uint32_t address,before,after; uint8_t size; } journal[16];
        auto lookup=[&](uint32_t a)->uint8_t* {
            return a<8192u?pages[a>>12]:nullptr;
        };
        uint32_t in[16], out[16], used=0;
        for(unsigned i=0;i<16;++i) in[i]=nextRandom();
        assert(ArmWordBatch::write(4080,16,in,journal,used,16,lookup));
        assert(used==16 && ArmWordBatch::read(4080,16,out,lookup));
        assert(!std::memcmp(in,out,sizeof(in)));
        for(unsigned i=0;i<16;++i)
        {
            assert(journal[i].address==4080+i*4 && journal[i].before==0 &&
                journal[i].after==in[i] && journal[i].size==4);
        }
        // Missing second page and full journal must not mutate anything.
        used=0;
        assert(!ArmWordBatch::write(8188,2,in,journal,used,16,lookup) && !used);
        assert(!ArmWordBatch::write(4080,16,in,journal,used,15,lookup) && !used);
        assert(!ArmWordBatch::write(4081,2,in,journal,used,16,lookup) && !used);
        assert(ArmWordBatch::read(4080,16,out,lookup) && !std::memcmp(in,out,sizeof(in)));
        assert(!ArmWordBatch::read(8188,2,out,lookup));
        for(unsigned off: {0u,4u,4032u,4084u,4092u,4096u})
        for(unsigned n=1;n<=16;++n)
        {
            used=0;
            assert(ArmWordBatch::write(off,n,in,journal,used,16,lookup));
            assert(ArmWordBatch::read(off,n,out,lookup));
            assert(!std::memcmp(in,out,n*4));
            for(unsigned i=n;i>0;--i)
                std::memcpy(lookup(journal[i-1].address)+(journal[i-1].address&4095),&journal[i-1].before,4);
        }
    }
    for(unsigned type=0;type<4;++type)
    for(unsigned amount: {0u,1u,31u,32u,33u,63u,64u,255u,256u,0xFFFFFFFFu})
    for(unsigned pred: {0u,1u,14u})
    for(unsigned carry=0;carry<2;++carry)
    {
        NativeAluTrace::Plan p;
        uint32_t op=(pred<<28)|0x01B00211u|(type<<5); // MOVS r0,r1,Rs=r2
        assert(NativeAluTrace::append(p,op));
        assert(NativeAluTrace::append(p,0xE10F3000u));
        uint32_t state[95]={},ref[16]={},flags=0x1Fu|(carry<<29);
        state[1]=ref[1]=0x80000003u; state[2]=ref[2]=amount; state[16]=flags;
        unsigned cycles=0;
        for(unsigned i=0;i<p.count;++i) cycles+=NativeAluTrace::referenceStep(p,i,ref,&flags);
        uint32_t code[NativeAluTrace::MAX_WORDS];
        unsigned n=NativeAluTrace::emit(p,0x2000000,4,code);
        executeNativeLeaf(code,n,state);
        assert(!std::memcmp(state,ref,sizeof(ref)) && state[16]==flags && state[21]==cycles);
        assert(NativeAluTrace::fitPrefix(p.extraCycles,2,3)==1);
    }
    {
        NativeAluTrace::Plan p;
        assert(!NativeAluTrace::append(p,0xE129F000)); // CPSR control field
        assert(!NativeAluTrace::append(p,0xEE070F90)); // WFI
        assert(!NativeAluTrace::append(p,0xE1A0F001)); // PC writes stay excluded
        NativeAluTrace::Plan flags;
        assert(NativeAluTrace::append(flags,0xE2900001));
        assert(NativeAluTrace::append(flags,0x02911001)); // conditional ADDS
        assert(flags.writesFlags && flags.readsCpsr);
        NativeAluTrace::Plan carry;
        assert(NativeAluTrace::append(carry,0xE2A00001)); // ADC reads carry
        assert(NativeAluTrace::append(carry,0xE1A00061)); // RRX reads carry
        assert(carry.readsCarry);
        assert(NativeAluTrace::appendThumb(p,0x4680,0x1000)); // MOV r8,r0
        assert(NativeAluTrace::appendThumb(p,0x4641,0x1002)); // MOV r1,r8
        assert(p.count==2 && p.inputs==1 && p.writes==0x102);
    }
    {
        JitCodePageIndex index;
        index.add(1,0x1010,0,10,0);
        index.add(2,0x1010,5,15,1);
        index.add(3,0x2010,0,10,2);
        unsigned hits=0;
        index.visit(1,0x1010,7,8,[&](uint32_t id){hits|=1u<<id;});
        assert(hits==3); // both aliases, not unrelated page
        hits=0;
        index.visit(3,0x2010,10,12,[&](uint32_t id){hits|=1u<<id;});
        assert(hits==0);
    }

    {
        assert(!jitMetadataCold(100, 41));
        assert(jitMetadataCold(100, 40));
        assert(!jitMetadataCold(20, 0xFFFFFFF0u));
        assert(jitMetadataCold(60, 0xFFFFFFF0u));
        JitBlockDirectory directory;
        for (uint32_t i = 0; i < 2048; ++i)
            assert(directory.insert(i * 4096 + (i & 1), i + 1));
        for (uint32_t i = 0; i < 2048; ++i)
            assert(directory.find(i * 4096 + (i & 1)) == i + 1);
        assert(directory.find(2) == 0 && !directory.overflowed());
        assert(directory.insert(0, 2049) && directory.find(0) == 2049);
        directory.clear();
        assert(directory.find(0) == 0 && directory.find(4097) == 0);
    }
    {
        JitCodePageIndex index;
        auto live = [](uint32_t id) { return id != 1; };
        index.add(13, 0x1010, 12, 16, 0);
        index.add(13, 0x1010, 24, 28, 1);
        index.add(14, 0, 0, 4, 2);
        index.add(13, 0x1010, 4092, 4096, 3);
        assert(index.overlaps(99, 0x1010, 15, 16, live));
        assert(!index.overlaps(13, 0x1010, 16, 24, live));
        assert(!index.overlaps(13, 0x1010, 24, 28, live));
        assert(index.overlaps(14, 0, 1, 2, live));
        assert(index.overlaps(13, 0, 4095, 4096, live));
        // Bulk stores must check the entire range, including later regions.
        assert(index.overlaps(99, 0x1010, 1024, 4096, live));
        assert(!index.overlaps(99, 0x1010, 1024, 4092, live));
        uint32_t probes = 0;
        assert(!index.overlaps(13, 0x1010, 1024, 1028, live, &probes));
        assert(probes == 0);
        index.add(13, 0x1010, 63, 65, 4);
        assert(index.overlaps(99, 0x1010, 64, 65, live));
        assert(index.overlaps(13, 0, 63, 64, live));
        index.clear();
        assert(!index.overlaps(13, 0x1010, 12, 16, live));
        // Dense code page with data-only holes: avoid walking the entire
        // page on every store, even if it is adjacent to compiled code.
        for (unsigned i = 0; i < 128; ++i)
            index.add(13, 0x1010, i * 32, i * 32 + 16, i + 2);
        probes = 0;
        for (unsigned i = 0; i < 128; ++i)
            assert(!index.overlaps(13, 0x1010, i * 32 + 16, i * 32 + 20, live, &probes));
        assert(probes < 128);
        for (unsigned i = 0; i < 128; ++i)
            assert(index.overlaps(99, 0x1010, i * 32, i * 32 + 1, live));
        index.clear();
        index.add(13, 0x1010, 62, 130, 5);
        bool visited = false;
        index.visit(99, 0x1010, 63, 129, [&](uint32_t id) {
            assert(id == 5); visited = true;
        });
        assert(visited);
        index.clear();
        struct Region { uint32_t guest; uintptr_t physical; uint16_t begin, end; };
        std::vector<Region> regions;
        for (uint32_t i = 0; i < 2000; ++i) {
            uint32_t guest = nextRandom() % 512;
            uintptr_t physical = (nextRandom() % 256) * 4096 + 16;
            uint16_t begin = nextRandom() % 4000;
            uint16_t end = begin + 1 + nextRandom() % 96;
            regions.push_back({guest, physical, begin, end});
            index.add(guest, physical, begin, end, i);
        }
        auto isLive = [](uint32_t id) { return id % 3 != 1; };
        for (unsigned i = 0; i < 10000; ++i) {
            uint32_t guest = nextRandom() % 512;
            uintptr_t physical = (nextRandom() % 256) * 4096 + 16;
            uint16_t begin = nextRandom() % 4000;
            uint16_t end = begin + 1 + nextRandom() % 96;
            bool expected = false;
            for (uint32_t j = 0; j < regions.size(); ++j) {
                const auto &r = regions[j];
                expected |= isLive(j) && (r.guest == guest || r.physical == physical)
                    && begin < r.end && end > r.begin;
            }
            assert(index.overlaps(guest, physical, begin, end, isLive) == expected);
            if (i < 500)
            {
                std::vector<bool> found(regions.size(), false);
                index.visit(guest, physical, begin, end,
                    [&](uint32_t id) { assert(id < found.size()); found[id] = true; });
                for (uint32_t j = 0; j < regions.size(); ++j)
                {
                    const auto &r = regions[j];
                    assert(found[j] == ((r.guest == guest || r.physical == physical)
                        && begin < r.end && end > r.begin));
                }
            }
        }
    }

    // Model the pathological boot: thousands of failed compiler offers per
    // frame and repeated cache resets. The quota never exceeds 16 attempts.
    // Cold optional variants cannot starve primary blocks during loads;
    // hot variants keep admission across deferral without unbounded counts.
    {
        for (bool budgeted : {false,true})
        {
            uint8_t requests=0;
            const unsigned threshold=budgeted?2:4;
            for (unsigned i=1;i<threshold;++i)
                assert(!NativeAluTrace::warmVariant(requests,budgeted));
            for (unsigned i=0;i<1024;++i)
                assert(NativeAluTrace::warmVariant(requests,budgeted));
            assert(requests==threshold);
        }
        for (unsigned capacity : {0u,1u,786432u,2097152u})
        {
            const unsigned highWater=capacity-capacity/8;
            assert(NativeAluTrace::variantFitsCache(highWater,capacity,0));
            assert(!NativeAluTrace::variantFitsCache(highWater,capacity,1));
            assert(!NativeAluTrace::variantFitsCache(highWater+1,capacity,0));
            if (highWater>=4)
                assert(NativeAluTrace::variantFitsCache(highWater-4,capacity,1));
        }
        JitCompileThrottle priority;
        for (unsigned limit : {0u,1u,3u,4u,16u,32u})
        {
            priority.beginFrame(limit);
            unsigned opt=0,normal=0;
            while(priority.acquireOptional()) ++opt;
            while(priority.acquire()) ++normal;
            assert(opt==limit/4 && normal==limit-opt);
            priority.beginFrame(limit,101);
            priority.chargeTicks(51);
            assert(!priority.acquireOptional());
            assert(priority.acquire()==(limit!=0)); // ordinary work still fits
            priority.chargeTicks(50);
            assert(!priority.acquire() && !priority.acquireOptional());
        }
        priority.beginFrame(16,UINT64_MAX);
        priority.chargeTicks(UINT64_MAX/2+1);
        assert(!priority.acquireOptional() && priority.acquire());
        priority.beginFrame(16);
        for (unsigned i=0;i<3;++i) assert(priority.acquire());
        for (unsigned i=0;i<4;++i) assert(priority.acquireOptional());
        for (unsigned i=0;i<9;++i) assert(priority.acquire());
        assert(!priority.acquire() && !priority.acquireOptional());
    }
    JitCompileThrottle throttle;
    constexpr uint32_t failedPc = 0x03803150u;
    throttle.beginFrame(16);
    assert(throttle.acquire());
    throttle.defer(failedPc);
    assert(!throttle.canRetry(failedPc));
    unsigned attempts = 1;
    for (unsigned i=0; i<10000; ++i)
        if (throttle.acquire()) ++attempts;
    assert(attempts == 16);
    for (unsigned f=1; f<60; ++f)
    {
        throttle.beginFrame(16);
        assert(!throttle.canRetry(failedPc));
        unsigned count=0;
        for (unsigned i=0; i<1000; ++i)
            if (throttle.acquire()) ++count;
        assert(count==16);
    }
    throttle.beginFrame(16);
    assert(throttle.canRetry(failedPc));
    assert(throttle.acquire());

    throttle.beginFrame(16, 100);
    assert(throttle.acquire());
    throttle.chargeTicks(40);
    assert(throttle.acquire());
    throttle.chargeTicks(60);
    assert(throttle.timeLimited() && !throttle.acquire());
    throttle.chargeTicks(UINT64_MAX); // Saturates instead of overflowing.
    assert(!throttle.acquire());
    throttle.beginFrame(2, 100);
    assert(!throttle.timeLimited() && throttle.acquire());
    throttle.chargeTicks(1);
    assert(throttle.acquire() && !throttle.acquire());
    throttle.beginFrame(2, 100);
    assert(throttle.acquire(2));
    assert(!throttle.acquire(2)); // Keep a slot for validation.
    assert(throttle.acquire() && !throttle.acquire());
    throttle.beginFrame(1, 100);
    assert(throttle.acquire());
    throttle.chargeTicks(150); // Atomic validation may cross the allowance.
    assert(throttle.timeLimited() && !throttle.acquire());

    uint32_t registers[16] = {};
    registers[0] = 0x12345678u;
    registers[1] = 0x01020304u;
    registers[11] = 0xF2345678u;

    expectResult(0xE060E001u, 14, 0xEECDAC8Cu, registers); // RSB
    expectResult(0xE1C0E001u, 14, 0x12345478u, registers); // BIC
    expectResult(0xE1E0E001u, 14, 0xFEFDFCFBu, registers); // MVN
    expectResult(0xE1A02181u, 2, 0x08101820u, registers);  // LSL #3
    expectResult(0xE1A03220u, 3, 0x01234567u, registers);  // LSR #4
    expectResult(0xE1A0424Bu, 4, 0xFF234567u, registers);  // ASR #4
    expectResult(0xE1A05460u, 5, 0x78123456u, registers);  // ROR #8
    expectResult(0xE1A06020u, 6, 0x00000000u, registers);  // LSR #32
    expectResult(0xE1A0704Bu, 7, 0xFFFFFFFFu, registers);  // ASR #32

    registers[8] = 0x000000FFu;
    registers[9] = 0x0000ABCDu;
    registers[14] = 8u;
    expectResult(0xE0098E18u, 8, 0x0000AB00u, registers); // AND r8,r9,r8,LSL r14
    expectResult(0xE1A08E58u, 8, 0x00000000u, registers); // MOV r8,r8,ASR r14 (source snapshot)

    uint32_t shifted = 0;
    assert(Ps2ArmAlu::applyRegisterShift(0x80000001u, 0, 32, &shifted) && shifted == 0);
    assert(Ps2ArmAlu::applyRegisterShift(0x80000001u, 1, 40, &shifted) && shifted == 0);
    assert(Ps2ArmAlu::applyRegisterShift(0x80000001u, 2, 40, &shifted) && shifted == 0xFFFFFFFFu);
    assert(Ps2ArmAlu::applyRegisterShift(0x12345678u, 3, 32, &shifted) && shifted == 0x12345678u);

    uint32_t cpsr = 0xB0000000u; // N=1, Z=0, C=1, V=1
    const bool expectedConditions[16] =
        { false, true, true, false, true, false, true, false,
          true, false, true, false, true, false, true, false };
    for (uint8_t condition = 0; condition < 16; condition++)
        assert(Ps2ArmAlu::conditionPassed(condition, cpsr) ==
            expectedConditions[condition]);

    // Conditional instructions that fail are exact no-ops.
    registers[1] = 0xA5A55A5Au;
    registers[2] = 0x11223344u;
    cpsr = 0;
    assert(Ps2ArmAlu::execute(0x01A02001u, registers, &cpsr)); // MOV.EQ r2,r1
    assert(registers[2] == 0x11223344u);
    cpsr = 0x40000000u;
    assert(Ps2ArmAlu::execute(0x01A02001u, registers, &cpsr));
    assert(registers[2] == 0xA5A55A5Au && cpsr == 0x40000000u);

    // Logical S operations in the admitted subset update N/Z and preserve C/V.
    registers[2] = 8;
    cpsr = 0x30000013u;
    assert(Ps2ArmAlu::execute(0xE2322008u, registers, &cpsr)); // EORS r2,r2,#8
    assert(registers[2] == 0 && cpsr == 0x70000013u);

    // Logical S operations take carry from the ARM barrel shifter.
    registers[1] = 0x00018000u;
    cpsr = 0x10000013u;
    assert(Ps2ArmAlu::execute(0xE1B01821u, registers, &cpsr)); // MOVS r1,r1,LSR #16
    assert(registers[1] == 1u && cpsr == 0x30000013u);
    registers[2] = 0x80000000u;
    cpsr = 0x10000013u;
    assert(Ps2ArmAlu::execute(0xE2121102u, registers, &cpsr)); // ANDS r1,r2,#0x80000000
    assert(registers[1] == 0x80000000u && cpsr == 0xB0000013u);

    // Short ARM MUL/MLA subset, including N/Z-only S flags and condition.
    {
        Ps2ArmAlu::DecodedMultiply multiply;
        assert(Ps2ArmAlu::decodeMultiply(0xE0040291u, &multiply));
        assert(!multiply.accumulate && !multiply.setFlags &&
            multiply.rd == 4 && multiply.rm == 1 && multiply.rs == 2);

        uint32_t mulState[16] = {};
        mulState[1] = 0xFFFFFFFEu;
        mulState[2] = 3u;
        mulState[3] = 10u;
        uint32_t mulCpsr = 0x30000013u;
        assert(Ps2ArmAlu::executeMultiply(0xE0040291u, mulState, &mulCpsr));
        assert(mulState[4] == 0xFFFFFFFAu && mulCpsr == 0x30000013u);

        assert(Ps2ArmAlu::executeMultiply(0xE0253291u, mulState, &mulCpsr));
        assert(mulState[5] == 4u);

        mulState[1] = 0u;
        mulState[4] = 0xFFFFFFFFu;
        assert(Ps2ArmAlu::executeMultiply(0xE0140291u, mulState, &mulCpsr));
        assert(mulState[4] == 0u && mulCpsr == 0x70000013u);

        mulState[1] = 7u;
        mulState[4] = 0xA5A55A5Au;
        mulCpsr = 0x00000013u; // EQ fails.
        assert(Ps2ArmAlu::executeMultiply(0x00040291u, mulState, &mulCpsr));
        assert(mulState[4] == 0xA5A55A5Au && mulCpsr == 0x00000013u);

        // Long multiply subset: UMULL/UMLAL/SMULL/SMLAL, including the
        // current NooDS N/Z flag semantics and conditional no-op behavior.
        Ps2ArmAlu::DecodedLongMultiply longMultiply;
        assert(Ps2ArmAlu::decodeLongMultiply(0xE0810392u, &longMultiply));
        assert(!longMultiply.signedMultiply && !longMultiply.accumulate &&
            !longMultiply.setFlags && longMultiply.rdLo == 0 &&
            longMultiply.rdHi == 1 && longMultiply.rm == 2 &&
            longMultiply.rs == 3);

        uint32_t longState[16] = {};
        longState[2] = 0xFFFFFFFFu;
        longState[3] = 2u;
        uint32_t longCpsr = 0x30000013u;
        assert(Ps2ArmAlu::executeLongMultiply(0xE0810392u,
            longState, &longCpsr)); // UMULL r0,r1,r2,r3
        assert(longState[0] == 0xFFFFFFFEu && longState[1] == 1u &&
            longCpsr == 0x30000013u);

        longState[0] = 5u;
        longState[1] = 1u;
        assert(Ps2ArmAlu::executeLongMultiply(0xE0A10392u,
            longState, &longCpsr)); // UMLAL
        assert(longState[0] == 3u && longState[1] == 3u);

        longState[2] = 0xFFFFFFFFu;
        longState[3] = 2u;
        assert(Ps2ArmAlu::executeLongMultiply(0xE0C10392u,
            longState, &longCpsr)); // SMULL
        assert(longState[0] == 0xFFFFFFFEu &&
            longState[1] == 0xFFFFFFFFu);

        longState[0] = 2u;
        longState[1] = 0u;
        longState[2] = 0xFFFFFFFFu;
        longState[3] = 2u;
        assert(Ps2ArmAlu::executeLongMultiply(0xE0E10392u,
            longState, &longCpsr)); // SMLAL
        assert(longState[0] == 0u && longState[1] == 0u);

        longState[0] = 0xA5A55A5Au;
        longState[1] = 0x11223344u;
        longState[2] = 0u;
        longState[3] = 7u;
        longCpsr = 0x30000013u;
        assert(Ps2ArmAlu::executeLongMultiply(0xE0910392u,
            longState, &longCpsr)); // UMULLS -> high==0 => Z
        assert(longState[0] == 0u && longState[1] == 0u &&
            longCpsr == 0x70000013u);

        longState[0] = 0xA5A55A5Au;
        longState[1] = 0x11223344u;
        longState[2] = 3u;
        longState[3] = 4u;
        longCpsr = 0x00000013u; // EQ fails.
        assert(Ps2ArmAlu::executeLongMultiply(0x00810392u,
            longState, &longCpsr));
        assert(longState[0] == 0xA5A55A5Au &&
            longState[1] == 0x11223344u &&
            longCpsr == 0x00000013u);

        assert(!Ps2ArmAlu::decodeLongMultiply(0xE08F0392u,
            &longMultiply));
    }

    // Arithmetic S operations calculate all four flags, including borrow and overflow.
    registers[5] = 0;
    cpsr = 0xF0000013u;
    assert(Ps2ArmAlu::execute(0xE2555001u, registers, &cpsr)); // SUBS r5,r5,#1
    assert(registers[5] == 0xFFFFFFFFu && cpsr == 0x80000013u);
    registers[5] = 0x80000000u;
    cpsr = 0x13u;
    assert(Ps2ArmAlu::execute(0xE2555001u, registers, &cpsr));
    assert(registers[5] == 0x7FFFFFFFu && cpsr == 0x30000013u);
    registers[1] = 0xFFFFFFFFu;
    cpsr = 0xF0000013u;
    assert(Ps2ArmAlu::execute(0xE2910001u, registers, &cpsr)); // ADDS r0,r1,#1
    assert(registers[0] == 0 && cpsr == 0x60000013u);

    // Carry-input ALU family: ADC/SBC/RSC must consume the old CPSR.C
    // independently of Operand2 shifter carry and generate exact C/V.
    {
        Ps2ArmAlu::Decoded carryDecoded;
        assert(Ps2ArmAlu::decode(0xE0A02001u, &carryDecoded)); // ADC
        assert(carryDecoded.operation == 5);
        assert(Ps2ArmAlu::decode(0xE0C02001u, &carryDecoded)); // SBC
        assert(carryDecoded.operation == 6);
        assert(Ps2ArmAlu::decode(0xE0E02001u, &carryDecoded)); // RSC
        assert(carryDecoded.operation == 7);

        for (int test = 0; test < 50000; test++)
        {
            const uint32_t left = nextRandom();
            const uint32_t right = nextRandom();
            const bool carryIn = (nextRandom() & 1u) != 0;
            const uint32_t lowCpsr = nextRandom() & 0x0FFFFFFFu;
            const uint32_t opcodes[] =
                { 0xE0B02001u, 0xE0D02001u, 0xE0F02001u };

            for (uint32_t operation = 0; operation < 3; operation++)
            {
                uint32_t state[16] = {};
                state[0] = left;
                state[1] = right;
                uint32_t flags = lowCpsr |
                    (carryIn ? 0x20000000u : 0u);
                assert(Ps2ArmAlu::execute(
                    opcodes[operation], state, &flags));

                uint32_t expected = 0;
                bool carry = false;
                bool overflow = false;
                if (operation == 0) // ADCS
                {
                    const uint64_t wide = static_cast<uint64_t>(left) +
                        right + static_cast<uint32_t>(carryIn);
                    expected = static_cast<uint32_t>(wide);
                    carry = wide > 0xFFFFFFFFull;
                    const int64_t signedWide =
                        static_cast<int64_t>(static_cast<int32_t>(left)) +
                        static_cast<int64_t>(static_cast<int32_t>(right)) +
                        static_cast<int64_t>(carryIn);
                    overflow = signedWide > 2147483647ll ||
                        signedWide < -2147483648ll;
                }
                else if (operation == 1) // SBCS
                {
                    const uint64_t borrow = carryIn ? 0ull : 1ull;
                    expected = left - right -
                        static_cast<uint32_t>(borrow);
                    carry = static_cast<uint64_t>(left) >=
                        static_cast<uint64_t>(right) + borrow;
                    const int64_t signedWide =
                        static_cast<int64_t>(static_cast<int32_t>(left)) -
                        static_cast<int64_t>(static_cast<int32_t>(right)) -
                        static_cast<int64_t>(borrow);
                    overflow = signedWide > 2147483647ll ||
                        signedWide < -2147483648ll;
                }
                else // RSCS
                {
                    const uint64_t borrow = carryIn ? 0ull : 1ull;
                    expected = right - left -
                        static_cast<uint32_t>(borrow);
                    carry = static_cast<uint64_t>(right) >=
                        static_cast<uint64_t>(left) + borrow;
                    const int64_t signedWide =
                        static_cast<int64_t>(static_cast<int32_t>(right)) -
                        static_cast<int64_t>(static_cast<int32_t>(left)) -
                        static_cast<int64_t>(borrow);
                    overflow = signedWide > 2147483647ll ||
                        signedWide < -2147483648ll;
                }

                uint32_t expectedFlags = lowCpsr;
                if (expected & 0x80000000u)
                    expectedFlags |= 0x80000000u;
                if (!expected)
                    expectedFlags |= 0x40000000u;
                if (carry)
                    expectedFlags |= 0x20000000u;
                if (overflow)
                    expectedFlags |= 0x10000000u;
                assert(state[2] == expected);
                assert(flags == expectedFlags);
            }
        }

        // Carry is an input even when S=0.
        uint32_t carryState[16] = {};
        carryState[0] = 0xFFFFFFFFu;
        carryState[1] = 0u;
        uint32_t carryCpsr = 0x20000013u;
        assert(Ps2ArmAlu::execute(
            0xE0A02001u, carryState, &carryCpsr));
        assert(carryState[2] == 0u &&
            carryCpsr == 0x20000013u);
        assert(!Ps2ArmAlu::execute(
            0xE0A02001u, carryState, nullptr));
    }

    // The steady-state hot loop compares r12/r2 without modifying any GPR.
    uint32_t cmpState[16] = {};
    cmpState[12] = 3;
    cmpState[2] = 5;
    uint32_t cmpBefore[16];
    std::memcpy(cmpBefore, cmpState, sizeof(cmpState));
    cpsr = 0xF0000013u;
    assert(Ps2ArmAlu::execute(0xE15C0002u, cmpState, &cpsr)); // CMP r12,r2
    assert(std::memcmp(cmpState, cmpBefore, sizeof(cmpState)) == 0);
    assert(cpsr == 0x80000013u);

    // A failed conditional test instruction is a complete no-op, flags included.
    cpsr = 0x00000013u;
    assert(Ps2ArmAlu::execute(0x015C0002u, cmpState, &cpsr)); // CMP.EQ r12,r2
    assert(std::memcmp(cmpState, cmpBefore, sizeof(cmpState)) == 0);
    assert(cpsr == 0x00000013u);

    // Differential flag coverage for result-writing and test/compare forms.
    for (int test = 0; test < 100000; test++)
    {
        uint32_t left = nextRandom();
        uint32_t right = nextRandom();
        uint32_t lowCpsr = nextRandom() & 0x0FFFFFFFu;
        const uint32_t opcodes[] =
            { 0xE0902001u, 0xE0502001u, 0xE0702001u, 0xE0302001u,
              0xE1100001u, 0xE1300001u, 0xE1500001u, 0xE1700001u };

        for (unsigned int operation = 0;
            operation < sizeof(opcodes) / sizeof(opcodes[0]); operation++)
        {
            uint32_t state[16] = {};
            state[0] = left;
            state[1] = right;
            uint32_t flags = lowCpsr | 0x30000000u; // Logical C/V reference.
            assert(Ps2ArmAlu::execute(opcodes[operation], state, &flags));

            uint32_t expected;
            bool carry;
            bool overflow;
            if (operation == 0 || operation == 7) // ADD/CMN
            {
                expected = left + right;
                carry = static_cast<uint64_t>(left) + right > 0xFFFFFFFFu;
                overflow = ((~(left ^ right) & (left ^ expected)) &
                    0x80000000u) != 0;
            }
            else if (operation == 1 || operation == 6) // SUB/CMP
            {
                expected = left - right;
                carry = left >= right;
                overflow = (((left ^ right) & (left ^ expected)) &
                    0x80000000u) != 0;
            }
            else if (operation == 2) // RSB
            {
                expected = right - left;
                carry = right >= left;
                overflow = (((right ^ left) & (right ^ expected)) &
                    0x80000000u) != 0;
            }
            else if (operation == 3 || operation == 5) // EOR/TEQ
            {
                expected = left ^ right;
                carry = true;
                overflow = true;
            }
            else // TST preserves C/V for an unshifted register Operand2.
            {
                expected = left & right;
                carry = true;
                overflow = true;
            }

            uint32_t expectedFlags = lowCpsr;
            if (expected & 0x80000000u) expectedFlags |= 0x80000000u;
            if (!expected) expectedFlags |= 0x40000000u;
            if (carry) expectedFlags |= 0x20000000u;
            if (overflow) expectedFlags |= 0x10000000u;
            if (operation < 4)
                assert(state[2] == expected);
            else
                assert(state[0] == left && state[1] == right && state[2] == 0);
            assert(flags == expectedFlags);
        }
    }

    Ps2ArmAlu::Decoded decoded;
    assert(Ps2ArmAlu::decode(0x11A02001u, &decoded));  // condition supported
    assert(decoded.condition == 1);
    assert(Ps2ArmAlu::decode(0xE1B02001u, &decoded));  // MOVS, carry preserved
    assert(decoded.setFlags);
    assert(Ps2ArmAlu::decode(0xE1B02181u, &decoded)); // shifted MOVS carries shifter C
    assert(Ps2ArmAlu::decode(0xE1A02061u, &decoded)); // MOV r2,r1,RRX
    assert(decoded.shiftType == 3 && decoded.shiftAmount == 0 &&
        !decoded.registerShift);
    {
        uint32_t rrxRegs[16] = {};
        rrxRegs[1] = 0x00000002u;
        uint32_t rrxCpsr = 0x20000013u; // C=1
        assert(Ps2ArmAlu::execute(0xE1A02061u, rrxRegs, &rrxCpsr));
        assert(rrxRegs[2] == 0x80000001u);
        assert(rrxCpsr == 0x20000013u); // S=0 preserves CPSR

        rrxRegs[1] = 0x00000001u;
        rrxCpsr = 0x00000013u;
        assert(Ps2ArmAlu::execute(0xE1B02061u, rrxRegs, &rrxCpsr));
        assert(rrxRegs[2] == 0u);
        assert((rrxCpsr & 0xF0000000u) == 0x60000000u); // Z=1,C=1

        rrxRegs[1] = 0x00000002u;
        rrxCpsr = 0x30000013u; // old C=1,V=1
        assert(Ps2ArmAlu::execute(0xE1B02061u, rrxRegs, &rrxCpsr));
        assert(rrxRegs[2] == 0x80000001u);
        assert((rrxCpsr & 0xF0000000u) == 0x90000000u); // N=1,C=0,V preserved

        // RRX consumes C even when S=0.
        assert(!Ps2ArmAlu::execute(0xE1A02061u, rrxRegs, nullptr));
    }
    assert(Ps2ArmAlu::decode(0xE1A02111u, &decoded));  // register-controlled LSL
    assert(decoded.registerShift && decoded.rs == 1);
    assert(Ps2ArmAlu::decode(0xE15C0002u, &decoded)); // hot CMP r12,r2
    assert(!decoded.writesResult && decoded.setFlags && decoded.rd == 0);
    assert(!Ps2ArmAlu::decode(0xE14C0002u, &decoded)); // CMP encoding requires S
    assert(!Ps2ArmAlu::decode(0xE15C1002u, &decoded)); // CMP encoding requires Rd=0
    assert(!Ps2ArmAlu::decode(0xE1A0F001u, &decoded)); // writes PC
    assert(!Ps2ArmAlu::decode(0xE1A0200Fu, &decoded)); // reads PC

    Ps2ArmAlu::InstructionInfo info;
    Ps2ArmAlu::inspect(0xE0098E18u, 0x020672F8u, &info);
    assert(info.kind == Ps2ArmAlu::KIND_DATA);
    assert(info.registerShift && info.rs == 14 && info.rm == 8);
    assert(info.readMask == ((1u << 9) | (1u << 8) | (1u << 14)));
    assert(info.writeMask == (1u << 8));
    assert(Ps2ArmAlu::rejectionReason(0xE0098E18u) == Ps2ArmAlu::REJECT_NONE);
    assert(Ps2ArmAlu::rejectionReason(0xE11190B8u) == Ps2ArmAlu::REJECT_NONE);
    assert(Ps2ArmAlu::rejectionReason(0xB18130BCu) == Ps2ArmAlu::REJECT_NONE);
    Ps2ArmAlu::inspect(0xE15C0002u, 0x02066E80u, &info);
    assert(info.kind == Ps2ArmAlu::KIND_DATA && info.writesFlags);
    assert(info.readMask == ((1u << 12) | (1u << 2)) && info.writeMask == 0);
    assert(Ps2ArmAlu::rejectionReason(0xE15C0002u) == Ps2ArmAlu::REJECT_NONE);
    Ps2ArmAlu::inspect(0xE0810293u, 0x02000000u, &info); // UMULL r0,r1,r3,r2
    assert(info.kind == Ps2ArmAlu::KIND_MULTIPLY);
    assert(info.readMask == ((1u << 2) | (1u << 3)));
    assert(info.writeMask == ((1u << 0) | (1u << 1)));
    assert(Ps2ArmAlu::rejectionReason(0x01A02001u) == Ps2ArmAlu::REJECT_NONE);

    // ARMv5TE-specific integer DSP/CLZ, including sticky saturation flag.
    {
        uint32_t r[16] = {}, psr = 0x60000013u;
        auto exec = [&](uint32_t op) {
            auto d = Arm9Dsp::decode(op);
            assert(d.kind != Arm9Dsp::NONE);
            assert(Ps2ArmAlu::rejectionReason(op) == Ps2ArmAlu::REJECT_NONE);
            return Arm9Dsp::execute(d, r, psr);
        };
        r[1] = 0; assert(exec(0xE16F0F11u) == 1 && r[0] == 32);
        r[1] = 0x00100000; exec(0xE16F0F11u); assert(r[0] == 11);
        exec(0x116F0F11u); assert(r[0] == 11); // NE fails
        r[1] = 0x7FFFFFFFu; r[2] = 1;
        exec(0xE1020051u); assert(r[0]==0x7FFFFFFF && (psr & (1u<<27)));
        r[1] = 10; r[2] = 3;
        exec(0xE1220051u); assert(r[0]==7);
        exec(0xE1420051u); assert(r[0]==16);
        exec(0xE1620051u); assert(r[0]==4 && (psr & (1u<<27)));
        psr = 0x13; r[1] = 0x80000000; r[2] = 1;
        exec(0xE1220051u); assert(r[0]==0x80000000 && (psr & (1u<<27)));
        r[1] = 0xFFFD0002u; r[2] = 0x0004FFFEu;
        exec(0xE1600281u); assert(r[0] == uint32_t(-4));
        exec(0xE16002A1u); assert(r[0] == 6);
        exec(0xE16002C1u); assert(r[0] == 8);
        exec(0xE16002E1u); assert(r[0] == uint32_t(-12));
        r[1] = 0x00020000; r[2] = 0x0004FFFE;
        exec(0xE12002A1u); assert(r[0] == uint32_t(-4));
        exec(0xE12002E1u); assert(r[0] == 8);
        r[1] = 2; r[2] = 3; r[3] = 0x7FFFFFFF; psr = 0x13;
        exec(0xE1003281u); assert(r[0] == 0x80000005 && (psr & (1u<<27)));
        r[1] = 2; r[2] = 3; r[3] = uint32_t(-7); psr = 0x13;
        exec(0xE1003281u); assert(r[0] == uint32_t(-1) && !(psr & (1u<<27)));
        r[0]=0xFFFFFFFFu; r[3]=0;
        assert(exec(0xE1430281u) == 2 && r[0] == 5 && r[3] == 1);
        assert(Arm9Dsp::decode(0xE16FFF11u).kind == Arm9Dsp::NONE);
        assert(Arm9Dsp::decode(0xF16F0F11u).kind == Arm9Dsp::NONE);
        assert(Arm9Dsp::decode(0xE0800001u).kind == Arm9Dsp::NONE);
    }

    // All four addressing modes, both load/store, single and multi-register
    // cases. In IA single-register transfers retain their dedicated emitter.
    for (unsigned p = 0; p < 2; ++p)
        for (unsigned u = 0; u < 2; ++u)
            for (unsigned n = 1; n <= 4; ++n)
            {
                if (n == 1 && !p && u) continue;
                const uint32_t mask = ((1u << n) - 1) << 1;
                uint32_t opcode = 0xE8200000u | (p << 24) | (u << 23) | mask;
                uint32_t base = 128;
                uint32_t start = u ? base + (p ? 4 : 0) : base - n*4 + (p ? 0 : 4);
                uint32_t regs[16] = {base, 0x1111, 0x2222, 0x3333, 0x4444};
                HalfwordMemory ram = {};
                uint32_t cpsr = 0x13;
                assert(Ps2ArmAlu::executeMultiBlockTransfer(opcode, regs, &cpsr,
                    &ram, readWord, writeWord));
                assert(regs[0] == (u ? base+n*4 : base-n*4));
                for (unsigned i = 0; i < n; ++i)
                {
                    uint32_t word;
                    assert(readWord(&ram, start+i*4, &word));
                    assert(word == (i+1)*0x1111u);
                    regs[i+1] = 0;
                }
                regs[0] = base;
                assert(Ps2ArmAlu::executeMultiBlockTransfer(opcode | (1u<<20),
                    regs, &cpsr, &ram, readWord, writeWord));
                for (unsigned i = 0; i < n; ++i) assert(regs[i+1] == (i+1)*0x1111u);
                // A failed EQ must not access memory or write back.
                regs[0] = base;
                assert(Ps2ArmAlu::executeMultiBlockTransfer(opcode & 0x0FFFFFFFu,
                    regs, &cpsr, &ram, readWord, writeWord));
                assert(regs[0] == base);
            }

    // The former game-specific shortcut must perform every real copy, including
    // the terminal failed condition and its four cycles. Compare against the
    // portable instruction implementations for varied deadlines and conditions.
    for (unsigned cond = 0; cond < 14; ++cond)
        for (unsigned trial = 0; trial < 200; ++trial)
        {
            uint32_t ops[4] = {0xE150000Cu, (cond<<28)|0x08B00004u,
                (cond<<28)|0x08A10004u, (cond<<28)|0x0AFFFFFBu};
            auto d = Arm9CopyLoop::decode(ops, 4, 0x02000100);
            assert(d.valid);
            uint32_t a[16] = {}, b[16] = {}, flagsA = nextRandom(), flagsB = flagsA;
            a[0] = nextRandom() % 16 * 4; a[1] = 128;
            a[12] = nextRandom() % 16 * 4;
            std::memcpy(b, a, sizeof(a));
            HalfwordMemory ma = {}, mb = {};
            for (unsigned i=0; i<128; i+=4) writeWord(&ma,i,nextRandom());
            mb = ma;
            uint32_t pc = 0x02000100, nextA = pc, nextB = pc, cyclesA = 0, cyclesB = 0;
            unsigned budget = nextRandom() % 80, stores = nextRandom() % 12;
            unsigned ia = Arm9CopyLoop::run(d, a, flagsA, pc, nextA, cyclesA,
                budget, stores, [&](uint32_t adr,uint32_t *v){return readWord(&ma,adr,v);},
                [&](uint32_t adr,uint32_t v){return writeWord(&ma,adr,v);},
                [](uint32_t){return false;});
            unsigned ib = 0;
            while (true)
            {
                uint32_t cmpFlags = flagsB;
                assert(Ps2ArmAlu::execute(ops[0], b, &cmpFlags));
                bool taken = Ps2ArmAlu::conditionPassed(cond, cmpFlags);
                unsigned cost = taken ? 8 : 4;
                if (cost > budget-cyclesB || (taken && !stores)) break;
                flagsB = cmpFlags;
                assert(Ps2ArmAlu::executeSingleBlockTransfer(ops[1], b, &flagsB,
                    &mb, readWord, writeWord));
                assert(Ps2ArmAlu::executeSingleBlockTransfer(ops[2], b, &flagsB,
                    &mb, readWord, writeWord));
                assert(Ps2ArmAlu::executeBranch(ops[3], pc+12, flagsB, &nextB, b));
                cyclesB += cost; ib += 4;
                if (!taken) break;
                --stores;
            }
            assert(ia==ib && cyclesA==cyclesB && nextA==nextB && flagsA==flagsB);
            assert(!std::memcmp(a,b,sizeof(a)) && !std::memcmp(&ma,&mb,sizeof(ma)));
        }

    // Deadline tails: compare every partial native copy-loop result with
    // a reference that executes the individual ARM instructions in order.
    for (unsigned cond = 0; cond < 14; ++cond)
        for (unsigned trial = 0; trial < 200; ++trial)
        {
            const uint32_t pc = 0x02000100;
            uint32_t ops[4] = {0xE150000Cu, (cond<<28)|0x08B00004u,
                (cond<<28)|0x08A10004u, (cond<<28)|0x0AFFFFFBu};
            auto d = Arm9CopyLoop::decode(ops, 4, pc);
            assert(d.valid);
            uint32_t a[16] = {}, b[16] = {}, fa = nextRandom(), fb = fa;
            a[0] = nextRandom() % 12 * 4;
            a[1] = 128;
            a[12] = nextRandom() % 20 * 4;
            a[2] = nextRandom();
            std::memcpy(b, a, sizeof(a));
            HalfwordMemory ma = {}, mb = {};
            for (unsigned i=0; i<128; i+=4) writeWord(&ma,i,nextRandom());
            mb = ma;
            uint32_t na=pc, nb=pc, ca=0, cb=0;
            unsigned budget=nextRandom()%64;
            unsigned ia=Arm9CopyLoop::run(d,a,fa,pc,na,ca,budget,16,
                [&](uint32_t adr,uint32_t *v){return readWord(&ma,adr,v);},
                [&](uint32_t adr,uint32_t v){return writeWord(&ma,adr,v);},
                [](uint32_t){return false;},true);
            unsigned ib=0;
            while (budget-cb >= 2)
            {
                assert(nb == pc);
                assert(Ps2ArmAlu::execute(ops[0],b,&fb));
                ++cb; ++ib; nb=pc+4;
                bool taken=Ps2ArmAlu::conditionPassed(cond,fb);
                unsigned memCost=taken?2:1, branchCost=taken?3:1;
                if (memCost>budget-cb) break;
                assert(Ps2ArmAlu::executeSingleBlockTransfer(ops[1],b,&fb,&mb,readWord,writeWord));
                cb+=memCost; ++ib; nb=pc+8;
                if (memCost>budget-cb) break;
                assert(Ps2ArmAlu::executeSingleBlockTransfer(ops[2],b,&fb,&mb,readWord,writeWord));
                cb+=memCost; ++ib; nb=pc+12;
                if(branchCost>budget-cb) break;
                assert(Ps2ArmAlu::executeBranch(ops[3],pc+12,fb,&nb,b));
                cb+=branchCost; ++ib;
                if(!taken) break;
            }
            assert(ia==ib && ca==cb && na==nb && fa==fb);
            assert(!std::memcmp(a,b,sizeof(a)) && !std::memcmp(&ma,&mb,sizeof(ma)));
        }

    // No store is permitted in a deadline tail when the address aliases
    // compiled code or the journal is full; resume with the completed load.
    {
        uint32_t ops[4] = {0xE150000Cu, 0xB8B00004u, 0xB8A10004u, 0xBAFFFFFBu};
        auto d=Arm9CopyLoop::decode(ops,4,0x02000100);
        assert(d.valid);
        for (unsigned guard = 0; guard < 2; ++guard)
        {
            uint32_t r[16]={}, flags=0, next=0x02000100, cycles=0;
            r[0]=0; r[1]=128; r[12]=4;
            unsigned writes=0;
            unsigned guest=Arm9CopyLoop::run(d,r,flags,0x02000100,next,cycles,7,guard?0:1,
                [](uint32_t,uint32_t *v){*v=123;return true;},
                [&](uint32_t,uint32_t){++writes;return true;},
                [](uint32_t){return true;},true);
            assert(guest==2 && cycles==3 && next==0x02000108 &&
                r[0]==4 && r[1]==128 && r[2]==123 && !writes);
        }
    }

    Ps2ArmAlu::DecodedMultiBlockTransfer multiBlock;
    assert(Ps2ArmAlu::decodeMultiBlockTransfer(
        0xE8B0000Eu, &multiBlock)); // LDMIA r0!,{r1-r3}
    assert(multiBlock.load && multiBlock.writeBack &&
        !multiBlock.decrementBefore && multiBlock.rn == 0 &&
        multiBlock.count == 3 && multiBlock.registerMask == 0x000Eu);
    assert(Ps2ArmAlu::decodeMultiBlockTransfer(
        0xE92D4030u, &multiBlock)); // STMDB r13!,{r4,r5,r14}
    assert(!multiBlock.load && multiBlock.writeBack &&
        multiBlock.decrementBefore && multiBlock.rn == 13 &&
        multiBlock.count == 3 && multiBlock.registerMask == 0x4030u);
    assert(Ps2ArmAlu::decodeMultiBlockTransfer(
        0xE92D47F0u, &multiBlock)); // STMDB sp!,{r4-r10,lr}
    assert(!multiBlock.load && multiBlock.writeBack &&
        multiBlock.decrementBefore && multiBlock.rn == 13 &&
        multiBlock.count == 8 && multiBlock.registerMask == 0x47F0u);
    assert(!Ps2ArmAlu::decodeMultiBlockTransfer(
        0xE8BD8030u, &multiBlock)); // PC list excluded.
    assert(!Ps2ArmAlu::decodeMultiBlockTransfer(
        0xE8B00003u, &multiBlock)); // base-in-list excluded.

    {
        HalfwordMemory multiMemory = {};
        uint32_t multiRegs[16] = {};
        uint32_t multiCpsr = 0x00000013u;
        multiRegs[0] = 0x20u;
        writeWord(&multiMemory, 0x20u, 0x11111111u);
        writeWord(&multiMemory, 0x24u, 0x22222222u);
        writeWord(&multiMemory, 0x28u, 0x33333333u);
        assert(Ps2ArmAlu::executeMultiBlockTransfer(
            0xE8B0000Eu, multiRegs, &multiCpsr,
            &multiMemory, readWord, writeWord));
        assert(multiRegs[0] == 0x2Cu &&
            multiRegs[1] == 0x11111111u &&
            multiRegs[2] == 0x22222222u &&
            multiRegs[3] == 0x33333333u);

        std::memset(&multiMemory, 0, sizeof(multiMemory));
        std::memset(multiRegs, 0, sizeof(multiRegs));
        multiRegs[13] = 0x40u;
        multiRegs[4] = 0x44444444u;
        multiRegs[5] = 0x55555555u;
        multiRegs[14] = 0xEEEEEEEEu;
        assert(Ps2ArmAlu::executeMultiBlockTransfer(
            0xE92D4030u, multiRegs, &multiCpsr,
            &multiMemory, readWord, writeWord));
        uint32_t value = 0;
        assert(multiRegs[13] == 0x34u);
        assert(readWord(&multiMemory, 0x34u, &value) && value == 0x44444444u);
        assert(readWord(&multiMemory, 0x38u, &value) && value == 0x55555555u);
        assert(readWord(&multiMemory, 0x3Cu, &value) && value == 0xEEEEEEEEu);

        std::memset(&multiMemory, 0, sizeof(multiMemory));
        std::memset(multiRegs, 0, sizeof(multiRegs));
        multiRegs[13] = 0x100u;
        for (uint32_t reg = 4; reg <= 10; reg++)
            multiRegs[reg] = 0x10000000u | reg;
        multiRegs[14] = 0xEEEEEEEEu;
        assert(Ps2ArmAlu::executeMultiBlockTransfer(
            0xE92D47F0u, multiRegs, &multiCpsr,
            &multiMemory, readWord, writeWord));
        assert(multiRegs[13] == 0xE0u);
        for (uint32_t slot = 0; slot < 7; slot++)
        {
            assert(readWord(&multiMemory, 0xE0u + slot * 4u, &value) &&
                value == (0x10000000u | (slot + 4u)));
        }
        assert(readWord(&multiMemory, 0xFCu, &value) &&
            value == 0xEEEEEEEEu);
    }

    // CPSR register-transfer subset used by hot ARM7 IRQ code.
    {
        Ps2ArmAlu::DecodedPsrTransfer psr;
        assert(Ps2ArmAlu::decodePsrTransfer(0xE10F1000u, &psr));
        assert(!psr.write && psr.rd == 1 && psr.condition == 0xEu);

        uint32_t psrRegs[16] = {};
        uint32_t psrCpsr = 0x60000092u;
        assert(Ps2ArmAlu::executePsrTransfer(
            0xE10F1000u, psrRegs, &psrCpsr));
        assert(psrRegs[1] == 0x60000092u &&
            psrCpsr == 0x60000092u);

        psrRegs[2] = 0xA5A50092u;
        assert(Ps2ArmAlu::decodePsrTransfer(0xE121F002u, &psr));
        assert(psr.write && psr.fieldMask == 1 && psr.rm == 2);
        assert(Ps2ArmAlu::executePsrTransfer(
            0xE121F002u, psrRegs, &psrCpsr));
        assert(psrCpsr == 0x60000092u); // CPSR_c preserves upper bytes.

        // Privileged control writes may change mode in the portable model;
        // the live R5900 backend separately guards banked-mode transitions.
        psrRegs[2] = 0x00000013u;
        assert(Ps2ArmAlu::executePsrTransfer(
            0xE121F002u, psrRegs, &psrCpsr));
        assert((psrCpsr & 0xFFu) == 0x13u);

        // User mode may only write I/F/T bits in the low CPSR byte.
        psrCpsr = 0xA0000010u;
        psrRegs[2] = 0x000000FFu;
        assert(Ps2ArmAlu::executePsrTransfer(
            0xE121F002u, psrRegs, &psrCpsr));
        assert((psrCpsr & 0xFFu) == 0xF0u);

        assert(Ps2ArmAlu::rejectionReason(0xE10F1000u) ==
            Ps2ArmAlu::REJECT_NONE);
        assert(Ps2ArmAlu::rejectionReason(0xE121F002u) ==
            Ps2ArmAlu::REJECT_NONE);

        assert(Ps2ArmAlu::decodePsrTransfer(0xE321F013u, &psr));
        assert(psr.write && psr.immediate &&
            psr.fieldMask == 1 && psr.immediateValue == 0x13u);
        psrCpsr = 0x60000092u;
        assert(Ps2ArmAlu::executePsrTransfer(
            0xE321F013u, psrRegs, &psrCpsr));
        assert((psrCpsr & 0xFFu) == 0x13u);

        // Rotated immediate feeds the selected high CPSR byte exactly.
        assert(Ps2ArmAlu::decodePsrTransfer(0xE328F4A5u, &psr));
        assert(psr.immediate && psr.fieldMask == 8 &&
            psr.immediateValue == 0xA5000000u);
        psrCpsr = 0x00000013u;
        assert(Ps2ArmAlu::executePsrTransfer(
            0xE328F4A5u, psrRegs, &psrCpsr));
        assert(psrCpsr == 0xA5000013u);

        assert(Ps2ArmAlu::rejectionReason(0xE321F013u) ==
            Ps2ArmAlu::REJECT_NONE);
        assert(!Ps2ArmAlu::decodePsrTransfer(0xE14F1000u, &psr)); // SPSR
    }

    Ps2ArmAlu::DecodedBranch branch;
    assert(Ps2ArmAlu::decodeBranch(0xBAFFFFFAu, &branch));
    assert(branch.condition == 0xB && !branch.link && branch.offset == -24);
    uint32_t nextPc = 0;
    assert(Ps2ArmAlu::executeBranch(0xBAFFFFFAu, 0x02066E90u,
        0x80000013u, &nextPc));
    assert(nextPc == 0x02066E80u); // LT taken
    assert(Ps2ArmAlu::executeBranch(0xBAFFFFFAu, 0x02066E90u,
        0x00000013u, &nextPc));
    assert(nextPc == 0x02066E94u); // LT not taken
    assert(Ps2ArmAlu::executeBranch(0xEA000006u, 0x0206094Cu,
        0x00000013u, &nextPc));
    assert(nextPc == 0x0206096Cu); // unconditional forward branch

    uint32_t branchRegs[16] = {};
    branchRegs[14] = 0xDEADBEEFu;
    assert(Ps2ArmAlu::decodeBranch(0xEBFFFFFAu, &branch));
    assert(branch.link && branch.offset == -24);
    assert(Ps2ArmAlu::executeBranch(0xEBFFFFFAu, 0x02066E90u,
        0x00000013u, &nextPc, branchRegs));
    assert(nextPc == 0x02066E80u && branchRegs[14] == 0x02066E94u);

    branchRegs[14] = 0x12345678u;
    assert(Ps2ArmAlu::executeBranch(0x0BFFFFFAu, 0x02066E90u,
        0x00000013u, &nextPc, branchRegs)); // BL.EQ fails
    assert(nextPc == 0x02066E94u && branchRegs[14] == 0x12345678u);

    assert(!Ps2ArmAlu::decodeBranch(0xFAFFFFFAu, &branch)); // BLX immediate
    assert(Ps2ArmAlu::rejectionReason(0xBAFFFFFAu) == Ps2ArmAlu::REJECT_NONE);
    assert(Ps2ArmAlu::rejectionReason(0xEBFFFFFAu) == Ps2ArmAlu::REJECT_NONE);

    Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
    assert(Ps2ArmAlu::decodeSingleBlockTransfer(0xB8B00004u, &blockTransfer));
    assert(blockTransfer.condition == 0xBu && blockTransfer.load &&
        blockTransfer.writeBack && blockTransfer.rn == 0 &&
        blockTransfer.reg == 2);
    assert(Ps2ArmAlu::decodeSingleBlockTransfer(0xB8A10004u, &blockTransfer));
    assert(!blockTransfer.load && blockTransfer.writeBack &&
        blockTransfer.rn == 1 && blockTransfer.reg == 2);
    assert(!Ps2ArmAlu::decodeSingleBlockTransfer(0xE8B0000Cu, &blockTransfer));
    assert(!Ps2ArmAlu::decodeSingleBlockTransfer(0xE8B08000u, &blockTransfer));
    assert(!Ps2ArmAlu::decodeSingleBlockTransfer(0xE8F00004u, &blockTransfer));
    assert(Ps2ArmAlu::rejectionReason(0xB8B00004u) ==
        Ps2ArmAlu::REJECT_NONE);
    assert(Ps2ArmAlu::rejectionReason(0xB8A10004u) ==
        Ps2ArmAlu::REJECT_NONE);

    HalfwordMemory blockMemory = {};
    assert(writeWord(&blockMemory, 0x40u, 0x12345678u));
    uint32_t blockRegs[16] = {};
    blockRegs[0] = 0x40u;
    uint32_t blockCpsr = 0x80000000u; // LT true: N != V.
    assert(Ps2ArmAlu::executeSingleBlockTransfer(0xB8B00004u, blockRegs,
        &blockCpsr, &blockMemory, readWord, writeWord));
    assert(blockRegs[2] == 0x12345678u && blockRegs[0] == 0x44u);

    blockRegs[1] = 0x48u;
    blockRegs[2] = 0x89ABCDEFu;
    assert(Ps2ArmAlu::executeSingleBlockTransfer(0xB8A10004u, blockRegs,
        &blockCpsr, &blockMemory, readWord, writeWord));
    uint32_t blockStored = 0;
    assert(readWord(&blockMemory, 0x48u, &blockStored));
    assert(blockStored == 0x89ABCDEFu && blockRegs[1] == 0x4Cu);

    // Failed LT condition is a complete no-op.
    blockRegs[0] = 0x60u;
    blockRegs[2] = 0xAAAAAAAAu;
    blockCpsr = 0;
    assert(Ps2ArmAlu::executeSingleBlockTransfer(0xB8B00004u, blockRegs,
        &blockCpsr, &blockMemory, readWord, writeWord));
    assert(blockRegs[0] == 0x60u && blockRegs[2] == 0xAAAAAAAAu);

    Ps2ArmAlu::DecodedBranchExchange bx;
    assert(Ps2ArmAlu::decodeBranchExchange(0xE12FFF1Eu, &bx));
    assert(bx.condition == 0xEu && bx.rm == 14 && !bx.link);
    assert(Ps2ArmAlu::decodeBranchExchange(0xE12FFF34u, &bx));
    assert(bx.condition == 0xEu && bx.rm == 4 && bx.link);
    assert(!Ps2ArmAlu::decodeBranchExchange(0xE12FFF1Fu, &bx));
    assert(!Ps2ArmAlu::decodeBranchExchange(0xE12FFF3Fu, &bx));
    assert(!Ps2ArmAlu::decodeBranchExchange(0xF12FFF1Eu, &bx));
    assert(Ps2ArmAlu::rejectionReason(0xE12FFF1Eu) ==
        Ps2ArmAlu::REJECT_NONE);
    assert(Ps2ArmAlu::rejectionReason(0xE12FFF34u) ==
        Ps2ArmAlu::REJECT_NONE);

    uint32_t bxRegs[16] = {};
    uint32_t bxCpsr = 0x00000013u;
    uint32_t bxNextPc = 0x02000004u;
    bxRegs[14] = 0x02000101u;
    assert(Ps2ArmAlu::executeBranchExchange(0xE12FFF1Eu, bxRegs,
        &bxCpsr, &bxNextPc));
    assert(bxNextPc == 0x02000100u && (bxCpsr & (1u << 5)));

    bxRegs[14] = 0x02000200u;
    assert(Ps2ArmAlu::executeBranchExchange(0xE12FFF1Eu, bxRegs,
        &bxCpsr, &bxNextPc));
    assert(bxNextPc == 0x02000200u && !(bxCpsr & (1u << 5)));

    // Failed condition leaves both target and T bit untouched.
    bxRegs[14] = 0x02000301u;
    bxCpsr = 0x00000013u; // Z clear, EQ fails.
    bxNextPc = 0x02000004u;
    assert(Ps2ArmAlu::executeBranchExchange(0x012FFF1Eu, bxRegs,
        &bxCpsr, &bxNextPc));
    assert(bxNextPc == 0x02000004u && bxCpsr == 0x00000013u);

    // ARM9 BLX register is BX plus LR=current+4. The target must be read
    // before LR is updated so BLX lr remains well-defined.
    bxRegs[4] = 0x02000401u;
    bxRegs[14] = 0xDEADBEEFu;
    bxCpsr = 0x00000013u;
    bxNextPc = 0x02001004u;
    assert(Ps2ArmAlu::executeBranchExchange(0xE12FFF34u, bxRegs,
        &bxCpsr, &bxNextPc, 0x02001000u));
    assert(bxRegs[14] == 0x02001004u);
    assert(bxNextPc == 0x02000400u && (bxCpsr & (1u << 5)));

    bxRegs[14] = 0x02000501u;
    bxCpsr = 0x00000013u;
    bxNextPc = 0x02002004u;
    assert(Ps2ArmAlu::executeBranchExchange(0xE12FFF3Eu, bxRegs,
        &bxCpsr, &bxNextPc, 0x02002000u)); // BLX lr reads old LR first
    assert(bxNextPc == 0x02000500u && bxRegs[14] == 0x02002004u);

    bxRegs[4] = 0x02000601u;
    bxRegs[14] = 0xA5A55A5Au;
    bxCpsr = 0x00000013u; // EQ fails.
    bxNextPc = 0x02003004u;
    assert(Ps2ArmAlu::executeBranchExchange(0x012FFF34u, bxRegs,
        &bxCpsr, &bxNextPc, 0x02003000u));
    assert(bxRegs[14] == 0xA5A55A5Au &&
        bxNextPc == 0x02003004u && bxCpsr == 0x00000013u);

    Ps2ArmAlu::DecodedHalfwordTransfer transfer;
    assert(Ps2ArmAlu::decodeHalfwordTransfer(0xE11190B8u, &transfer));
    assert(transfer.load && !transfer.immediate && transfer.preIndex &&
        !transfer.addOffset && !transfer.writeBack && transfer.rn == 1 &&
        transfer.rd == 9 && transfer.rm == 8);
    assert(Ps2ArmAlu::decodeHalfwordTransfer(0xB19030BCu, &transfer));
    assert(transfer.load && transfer.condition == 0xBu && transfer.rm == 12);
    assert(Ps2ArmAlu::decodeHalfwordTransfer(0xE1F120B4u, &transfer));
    assert(transfer.load && transfer.immediate && transfer.writeBack &&
        transfer.immediateOffset == 4);
    assert(!Ps2ArmAlu::decodeHalfwordTransfer(0xE1F110B4u, &transfer));
    assert(!Ps2ArmAlu::decodeHalfwordTransfer(0xE1D1F0B4u, &transfer));

    // Signed extra loads share the halfword encoding family. LDRSB/LDRSH are
    // load-only; the corresponding S=1 store encodings remain outside the
    // admitted subset (doubleword/reserved forms).
    assert(Ps2ArmAlu::decodeHalfwordTransfer(0xE1D120D0u, &transfer));
    assert(transfer.load && transfer.signedLoad && transfer.byteLoad &&
        transfer.immediate && transfer.rn == 1 && transfer.rd == 2);
    assert(Ps2ArmAlu::decodeHalfwordTransfer(0xE1D120F0u, &transfer));
    assert(transfer.load && transfer.signedLoad && !transfer.byteLoad &&
        transfer.immediate && transfer.rn == 1 && transfer.rd == 2);
    assert(Ps2ArmAlu::decodeHalfwordTransfer(0xE19120D3u, &transfer));
    assert(transfer.load && transfer.signedLoad && transfer.byteLoad &&
        !transfer.immediate && transfer.rm == 3);
    assert(!Ps2ArmAlu::decodeHalfwordTransfer(0xE1C120D0u, &transfer));
    assert(!Ps2ArmAlu::decodeHalfwordTransfer(0xE1C120F0u, &transfer));
    assert(Ps2ArmAlu::rejectionReason(0xE1D120D0u) ==
        Ps2ArmAlu::REJECT_NONE);
    assert(Ps2ArmAlu::rejectionReason(0xE1D120F0u) ==
        Ps2ArmAlu::REJECT_NONE);

    HalfwordMemory halfwordMemory = {};
    halfwordMemory.bytes[0x44] = 0xCD;
    halfwordMemory.bytes[0x45] = 0xAB;
    uint32_t transferRegs[16] = {};
    transferRegs[1] = 0x48;
    transferRegs[8] = 4;
    cpsr = 0;
    assert(Ps2ArmAlu::executeHalfwordTransfer(0xE11190B8u, transferRegs,
        &cpsr, &halfwordMemory, readHalfword, writeHalfword));
    assert(transferRegs[9] == 0xABCDu && transferRegs[1] == 0x48u);

    // Failed conditions are memory-free no-ops; taken post-index forms use
    // the old address and apply writeback only after a successful transfer.
    transferRegs[3] = 0x5678u;
    transferRegs[1] = 0x80u;
    transferRegs[2] = 6u;
    cpsr = 0;
    assert(Ps2ArmAlu::executeHalfwordTransfer(0x008130B2u, transferRegs,
        &cpsr, &halfwordMemory, readHalfword, writeHalfword)); // STRH.EQ skipped
    assert(transferRegs[1] == 0x80u && halfwordMemory.bytes[0x80] == 0);
    cpsr = 0x40000000u;
    assert(Ps2ArmAlu::executeHalfwordTransfer(0x008130B2u, transferRegs,
        &cpsr, &halfwordMemory, readHalfword, writeHalfword));
    assert(transferRegs[1] == 0x86u && halfwordMemory.bytes[0x80] == 0x78 &&
        halfwordMemory.bytes[0x81] == 0x56);

    // Differential address/writeback sweep across immediate and register
    // offsets, add/subtract and pre/post-index forms.
    for (int test = 0; test < 10000; test++)
    {
        bool immediate = (nextRandom() & 1u) != 0;
        bool preIndex = (nextRandom() & 1u) != 0;
        bool addOffset = (nextRandom() & 1u) != 0;
        bool writeBack = preIndex && ((nextRandom() & 1u) != 0);
        uint32_t offset = nextRandom() & 0x3Fu;
        uint32_t base = addOffset ? 0x100u : 0x180u;
        uint32_t opcode = 0xE00000B0u | (1u << 20) | (1u << 16) |
            (2u << 12);
        if (immediate)
            opcode |= (1u << 22) | ((offset & 0xF0u) << 4) | (offset & 0xFu);
        else
            opcode |= 3u;
        if (preIndex) opcode |= 1u << 24;
        if (addOffset) opcode |= 1u << 23;
        if (writeBack) opcode |= 1u << 21;

        uint32_t state[16] = {};
        state[1] = base;
        state[3] = offset;
        uint32_t address = preIndex
            ? (addOffset ? base + offset : base - offset) : base;
        halfwordMemory.bytes[address] = static_cast<uint8_t>(test);
        halfwordMemory.bytes[address + 1] = static_cast<uint8_t>(test >> 8);
        assert(Ps2ArmAlu::executeHalfwordTransfer(opcode, state, &cpsr,
            &halfwordMemory, readHalfword, writeHalfword));
        assert(state[2] == static_cast<uint16_t>(test));
        assert(state[1] == ((writeBack || !preIndex)
            ? (addOffset ? base + offset : base - offset) : base));
    }

    Ps2ArmAlu::DecodedByteTransfer byteTransfer;
    assert(Ps2ArmAlu::decodeByteTransfer(0xE4C14001u, &byteTransfer));
    assert(!byteTransfer.load && !byteTransfer.preIndex &&
        byteTransfer.writeBack && byteTransfer.rn == 1 &&
        byteTransfer.rd == 4 && byteTransfer.immediateOffset == 1);
    uint32_t byteRegs[16] = {};
    byteRegs[1] = 0x40u;
    byteRegs[4] = 0x1234ABCDu;
    cpsr = 0;
    assert(Ps2ArmAlu::executeByteTransfer(0xE4C14001u, byteRegs, &cpsr,
        &halfwordMemory, readByte, writeByte));
    assert(halfwordMemory.bytes[0x40] == 0xCDu && byteRegs[1] == 0x41u);

    Ps2ArmAlu::DecodedLiteralLoad literalLoad;
    assert(Ps2ArmAlu::decodeLiteralLoad(0xE59F201Cu, &literalLoad));
    assert(literalLoad.addOffset && literalLoad.rd == 2 &&
        literalLoad.immediateOffset == 0x1Cu);
    HalfwordMemory literalMemory = {};
    assert(writeWord(&literalMemory, 0x124u, 0x89ABCDEFu));
    uint32_t literalRegs[16] = {};
    assert(Ps2ArmAlu::executeLiteralLoad(0xE59F201Cu, 0x100u,
        literalRegs, &cpsr, &literalMemory, readWord));
    assert(literalRegs[2] == 0x89ABCDEFu);
    assert(Ps2ArmAlu::rejectionReason(0xE59F201Cu) ==
        Ps2ArmAlu::REJECT_NONE);
    assert(Ps2ArmAlu::rejectionReason(0xE4C14001u) ==
        Ps2ArmAlu::REJECT_NONE);

    Ps2ArmAlu::DecodedSingleTransfer single;
    assert(Ps2ArmAlu::decodeSingleTransfer(0xE5912004u, &single)); // LDR r2,[r1,#4]
    assert(single.load && !single.registerOffset && single.preIndex &&
        single.addOffset && !single.writeBack && single.rn == 1 &&
        single.rd == 2 && single.immediateOffset == 4);
    assert(Ps2ArmAlu::decodeSingleTransfer(0xE7A12083u, &single)); // STR r2,[r1,r3,LSL#1]!
    assert(!single.load && single.registerOffset && single.writeBack &&
        single.rm == 3 && single.shiftType == 0 && single.shiftAmount == 1);
    assert(!Ps2ArmAlu::decodeSingleTransfer(0xE5D12000u, &single)); // byte transfer
    assert(!Ps2ArmAlu::decodeSingleTransfer(0xE591F000u, &single)); // PC destination
    assert(!Ps2ArmAlu::decodeSingleTransfer(0xE4911004u, &single)); // post-index Rn==Rd
    assert(Ps2ArmAlu::rejectionReason(0xE5912004u) == Ps2ArmAlu::REJECT_NONE);

    // Word transfer semantics: immediate/register offsets, writeback and
    // conditional no-op behavior.
    HalfwordMemory wordMemory = {};
    wordMemory.bytes[0x104] = 0x78;
    wordMemory.bytes[0x105] = 0x56;
    wordMemory.bytes[0x106] = 0x34;
    wordMemory.bytes[0x107] = 0x12;
    uint32_t wordRegs[16] = {};
    wordRegs[1] = 0x100;
    cpsr = 0;
    assert(Ps2ArmAlu::executeSingleTransfer(0xE5912004u, wordRegs, &cpsr,
        &wordMemory, readWord, writeWord));
    assert(wordRegs[2] == 0x12345678u && wordRegs[1] == 0x100u);

    wordRegs[2] = 0x89ABCDEFu;
    wordRegs[3] = 2u;
    assert(Ps2ArmAlu::executeSingleTransfer(0xE7A12083u, wordRegs, &cpsr,
        &wordMemory, readWord, writeWord));
    assert(wordRegs[1] == 0x104u);
    uint32_t storedWord = 0;
    assert(readWord(&wordMemory, 0x104u, &storedWord));
    assert(storedWord == 0x89ABCDEFu);

    wordRegs[1] = 0x120u;
    wordRegs[2] = 0xCAFEBABEu;
    cpsr = 0;
    assert(Ps2ArmAlu::executeSingleTransfer(0x05812004u, wordRegs, &cpsr,
        &wordMemory, readWord, writeWord)); // STR.EQ skipped
    assert(wordRegs[1] == 0x120u);
    uint32_t untouched = 0;
    assert(readWord(&wordMemory, 0x124u, &untouched));
    assert(untouched == 0);

    // Randomized addressing/writeback sweep for LDR word.
    for (int test = 0; test < 10000; test++)
    {
        bool registerOffset = (nextRandom() & 1u) != 0;
        bool preIndex = (nextRandom() & 1u) != 0;
        bool addOffset = (nextRandom() & 1u) != 0;
        bool writeBack = preIndex && ((nextRandom() & 1u) != 0);
        uint32_t offset = (nextRandom() & 0x1Cu);
        uint32_t base = addOffset ? 0x100u : 0x180u;
        uint32_t opcode = 0xE4000000u | (1u << 20) | (1u << 16) |
            (2u << 12);
        if (registerOffset)
        {
            opcode |= 1u << 25;
            opcode |= 3u; // r3, LSL #0
        }
        else
        {
            opcode |= offset;
        }
        if (preIndex) opcode |= 1u << 24;
        if (addOffset) opcode |= 1u << 23;
        if (writeBack) opcode |= 1u << 21;

        uint32_t state[16] = {};
        state[1] = base;
        state[3] = offset;
        uint32_t address = preIndex
            ? (addOffset ? base + offset : base - offset) : base;
        uint32_t value = nextRandom();
        assert(writeWord(&wordMemory, address, value));
        assert(Ps2ArmAlu::executeSingleTransfer(opcode, state, &cpsr,
            &wordMemory, readWord, writeWord));
        assert(state[2] == value);
        assert(state[1] == ((writeBack || !preIndex)
            ? (addOffset ? base + offset : base - offset) : base));
    }

    char text[96] = {};
    Ps2ArmAlu::format(0xE0098E18u, 0x020672F8u, text, sizeof(text));
    assert(std::strstr(text, "AND.AL") && std::strstr(text, "LSL r14"));
    Ps2ArmAlu::format(0xE11190B8u, 0x020672F0u, text, sizeof(text));
    assert(std::strstr(text, "LDRH.AL") && std::strstr(text, "[r1,-r8]"));

    // Hot ARM9 copy loop: LDMIA r0!,{r2} / STMIA r1!,{r2}. The profiler
    // must report block-transfer semantics and include base writeback in the
    // dependency masks instead of formatting these as bogus r255 LDR/STR.
    Ps2ArmAlu::inspect(0xB8B00004u, 0x0210F490u, &info);
    assert(info.kind == Ps2ArmAlu::KIND_MULTI_MEMORY);
    assert(info.rn == 0 && info.readMask == (1u << 0));
    assert(info.writeMask == ((1u << 0) | (1u << 2)));
    Ps2ArmAlu::format(0xB8B00004u, 0x0210F490u, text, sizeof(text));
    assert(std::strstr(text, "LDMIA.LT") && std::strstr(text, "r0!") &&
        std::strstr(text, "{r2}"));

    Ps2ArmAlu::inspect(0xB8A10004u, 0x0210F494u, &info);
    assert(info.kind == Ps2ArmAlu::KIND_MULTI_MEMORY);
    assert(info.readMask == ((1u << 1) | (1u << 2)));
    assert(info.writeMask == (1u << 1));
    Ps2ArmAlu::format(0xB8A10004u, 0x0210F494u, text, sizeof(text));
    assert(std::strstr(text, "STMIA.LT") && std::strstr(text, "r1!") &&
        std::strstr(text, "{r2}"));

    return 0;
}
