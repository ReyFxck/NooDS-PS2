// Checks the cycle budget the scheduler hands to native (JIT) blocks.
//  1. coreBlockBudget() against the original lockstep formula and its invariants.
//  2. The real Core::runNdsFrame() with a fake block runner: every budget it is
//     given must match the formula, never cross the next scheduler task, and
//     only exceed the ARM7 deadline when a sync quantum is set.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#define private public
#include "../src/core.h"
#undef private
#include "../src/cpu_backend.h"
#include "../src/settings.h"
#include "../src/ps2/arm9_dsp.h"
#include "../src/ps2/arm9_memory_ops.h"
#include "../src/ps2/arm9_branch.h"
#include "../src/ps2/arm9_copy_loop.h"
#include "../src/ps2/arm9_poll_loop.h"
#include "../src/ps2/arm9_rom_poll.h"
#include "../src/ps2/arm9_cache_loop.h"
#include "../src/ps2/arm9_fill_loop.h"
#include "../src/ps2/arm7_irq_prefix.h"
#include "../src/ps2/arm9_call_wait.h"
#include "../src/ps2/native_alu_trace.h"
#include "../src/ps2/arm_word_batch.h"
#include "r5900_leaf_sim.h"
#include "../src/ps2/counter_loop.h"
#include "../src/ps2/live_decode_cache.h"
#include "../src/ps2/arm_pc_ops.h"
#include "../src/ps2/arm_extra_mem.h"
#include "../src/ps2/arm_system_ops.h"
#include "../src/ps2/thumb_alu.h"

namespace
{
    uint64_t rngState = 0x2545F4914F6CDD1Dull;
    uint32_t rnd()
    {
        rngState ^= rngState << 13;
        rngState ^= rngState >> 7;
        rngState ^= rngState << 17;
        return static_cast<uint32_t>(rngState >> 16);
    }

    // The ARM9 budget logic of Core::runNdsFrame before the sync quantum existed
    uint32_t legacyBudget(uint32_t taskBudget, bool otherRuns, uint32_t otherDue)
    {
        uint32_t budget = taskBudget;
        if (otherRuns)
        {
            if (otherDue == 0)
                budget = 0;
            else
                budget = std::min(budget, otherDue);
        }
        return budget;
    }

    void testPureFunction()
    {
        for (int i = 0; i < 200000; i++)
        {
            const uint32_t task = rnd() % 5000;
            const bool runs = rnd() & 1;
            const uint32_t due = (rnd() % 4) ? rnd() % 3000 : 0;
            const uint32_t quantum = (rnd() % 3) ? rnd() % 300 : 0;

            // Quantum 0 is exactly the old behaviour
            assert(coreBlockBudget(task, runs, due, 0) == legacyBudget(task, runs, due));

            const uint32_t budget = coreBlockBudget(task, runs, due, quantum);
            assert(budget <= task);                                   // never crosses a task
            assert(budget >= legacyBudget(task, runs, due));          // never smaller than before
            if (!runs)
                assert(budget == task);
            else
                assert(budget == std::min<uint64_t>(task, static_cast<uint64_t>(due) + quantum));
        }
        // Re-evaluate a chain after wakeups and earlier scheduled tasks.
        assert(coreChainBudget(100, 7, 12, false, 0, 0, 0) == 5);
        assert(coreChainBudget(100, 7, 5, false, 0, 0, 0) == 0);
        assert(coreChainBudget(100, 7, 500, true, 9, 0, 0) == 2);
        assert(coreChainBudget(100, 7, 500, true, 0, 0, 0) == 0);
        assert(coreChainBudget(100, 7, 500, false, 0, 0, 0) == 93);
        assert(coreChainBudget(50, 7, 19, false, 0, 0, 1) == 2);
        assert(coreChainBudget(50, 7, 13, false, 0, 0, 1) == 0);
        // A just-scheduled deadline at or before the current cycle never
        // becomes a huge unsigned slot, even with a nonzero sync quantum.
        assert(coreCyclesUntil(50,50)==0);
        assert(coreCyclesUntil(49,50)==0);
        assert(coreCyclesUntil(51,50)==1);
        assert(coreCyclesUntil(0xFFFFFFFFu,0)==0xFFFFFFFFu);
        assert(coreBlockBudget(coreCyclesUntil(49,50),false,0,0)==0);
        assert(coreBlockBudget(coreCyclesUntil(49,50),true,123,64)==0);
        // No overflow with huge values
        assert(coreBlockBudget(0xFFFFFFFFu, true, 0xFFFFFFFFu, 0xFFFFFFFFu) == 0xFFFFFFFFu);
        assert(coreBlockBudget(100, true, 0xFFFFFFF0u, 0x100) == 100);
    }

    struct Ctx
    {
        Core *core;
        uint32_t quantum;
        long calls, ahead, withArm7Running, cycles;
        bool violation;
        uint32_t minimum;
    };

    int fakeRunner(void *context, Interpreter &, uint32_t budget, uint32_t *instructions)
    {
        Ctx *ctx = static_cast<Ctx*>(context);
        Core *core = ctx->core;
        const uint32_t task = core->tasks.front().cycles - core->globalCycles;
        const bool arm7Runs = core->interpreter[1].shouldRun();
        const uint32_t arm7Due = (core->arm7Cycles > core->globalCycles) ?
            core->arm7Cycles - core->globalCycles : 0;
        const uint32_t expected = coreBlockBudget(task, arm7Runs, arm7Due, ctx->quantum);
        const uint32_t legacy = legacyBudget(task, arm7Runs, arm7Due);

        ctx->calls++;
        if (arm7Runs) ctx->withArm7Running++;
        if (budget > expected || budget > task || budget < ctx->minimum)
            ctx->violation = true;
        if (budget > legacy)
            ctx->ahead++;

        *instructions = 1;
        const uint32_t committed = std::min<uint32_t>(budget, 7); // Commit a few cycles
        ctx->cycles += committed;
        return static_cast<int>(committed);
    }

    // BIOS image made of "B ." (branch to self): both CPUs stay busy at a fixed
    // PC, so the scheduler keeps interleaving them like during real code.
    std::string fixture(int size, bool branchToSelf)
    {
        char path[] = "/tmp/noods-budget-XXXXXX";
        int fd = mkstemp(path);
        assert(fd >= 0);
        std::vector<uint8_t> data(size, 0);
        if (branchToSelf)
            for (int i = 0; i < size; i += 4)
            {
                data[i + 0] = 0xFE; data[i + 1] = 0xFF; data[i + 2] = 0xFF; data[i + 3] = 0xEA;
            }
        assert(write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()));
        assert(close(fd) == 0);
        return path;
    }

    void testArm9Instructions()
    {
        const auto b9 = fixture(0x1000, true), b7 = fixture(0x4000, true), fw = fixture(0x40000, false);
        Settings::setBios9Path(b9); Settings::setBios7Path(b7); Settings::setFirmwarePath(fw);
        Settings::setThreaded2D(0); Settings::setThreaded3D(0);
        std::unique_ptr<Core> core(new Core());
        // ARM7 channel control register reads must retain the same value at
        // each byte/halfword/word offset for all sixteen channels.
        for (unsigned ch=0;ch<16;ch++)
        {
            uint32_t addr=0x04000400u+ch*16u;
            core->spu.writeSoundCnt(ch,~0u,0x4055007Fu ^ (ch*0x00010101u));
            uint32_t v=core->spu.readSoundCnt(ch);
            assert(core->memory.read<uint32_t>(1,addr)==v);
            for (unsigned b=0;b<4;b++)
                assert(core->memory.read<uint8_t>(1,addr+b)==static_cast<uint8_t>(v>>(b*8u)));
            for (unsigned b=0;b<4;b+=2)
                assert(core->memory.read<uint16_t>(1,addr+b)==static_cast<uint16_t>(v>>(b*8u)));
            core->spu.writeSoundCnt(ch,~0u,0);
        }
        unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());
        // Hardware mailbox wraps at sixteen words; masks must not fire
        // write-only strobes for a byte the CPU did not write.
        {
            Ipc ipc(core.get());
            ipc.writeIpcFifoCnt(0, 0xFFFF, 0x8000);
            ipc.writeIpcFifoCnt(1, 0xFFFF, 0x8000);
            for (unsigned round=0;round<32;round++)
            {
                for(unsigned i=0;i<16;i++) ipc.writeIpcFifoSend(0,~0u,round*16+i);
                assert(ipc.readIpcFifoCnt(0)&2);
                ipc.writeIpcFifoSend(0,~0u,0xDEADBEEFu);
                assert(ipc.readIpcFifoCnt(0)&0x4000);
                ipc.writeIpcFifoCnt(0,0xFF00,0x0008); // masked clear
                assert(ipc.readIpcFifoCnt(0)&2);
                for(unsigned i=0;i<16;i++) assert(ipc.readIpcFifoRecv(1)==round*16+i);
                assert(ipc.readIpcFifoCnt(0)&1);
                ipc.writeIpcFifoCnt(0,0xFFFF,0xC000);
            }
            ipc.writeIpcFifoSend(0,~0u,123);
            ipc.writeIpcFifoCnt(0,0x00FF,8);
            assert(ipc.readIpcFifoCnt(0)&1);
            std::puts("IPC FIFO wrap, full, clear and masked strobes: OK");
        }
        {
            DivSqrt ds(core.get());
            ds.writeSqrtCnt(1,1);
            for (uint64_t root : {0ull,1ull,2ull,65535ull,65536ull,0xFFFFFFFEull,0xFFFFFFFFull})
            for (int offset=-1;offset<=1;offset++)
            {
                if (!root && offset<0) continue;
                const uint64_t value=root*root+offset;
                ds.writeSqrtParamL(~0u,static_cast<uint32_t>(value));
                ds.writeSqrtParamH(~0u,static_cast<uint32_t>(value>>32));
                const uint64_t got=ds.readSqrtResult();
                assert(got*got<=value && (got==0xFFFFFFFFull || (got+1)*(got+1)>value));
            }
            ds.writeSqrtParamL(~0u,~0u);
            ds.writeSqrtParamH(~0u,~0u);
            assert(ds.readSqrtResult()==0xFFFFFFFFu);
            ds.writeSqrtCnt(1,0);
            assert(ds.readSqrtResult()==65535u);
            for (unsigned mode : {1u,2u,3u})
            {
                ds.writeDivCnt(3,mode);
                for (int32_t num : {INT32_MIN,-999,0,999,INT32_MAX})
                for (int32_t den : {-999,-1,1,999})
                {
                    ds.writeDivNumerL(~0u,static_cast<uint32_t>(num));
                    ds.writeDivNumerH(~0u,num<0?~0u:0u);
                    ds.writeDivDenomL(~0u,static_cast<uint32_t>(den));
                    ds.writeDivDenomH(~0u,den<0?~0u:0u);
                    const uint64_t q=(uint64_t(ds.readDivResultH())<<32)|ds.readDivResultL();
                    const uint64_t rem=(uint64_t(ds.readDivRemResultH())<<32)|ds.readDivRemResultL();
                    assert(q==static_cast<uint64_t>(int64_t(num)/den));
                    assert(rem==static_cast<uint64_t>(int64_t(num)%den));
                }
            }
            std::puts("DIV/SQRT signed division and exact integer root boundaries: OK");
        }
        {
            // Partial IRQ-enable writes retain timer source and running state.
            auto &t=core->timers[0];
            t.writeTmCntL(2,0xFFFF,0xFFF0);
            t.writeTmCntH(2,0xFFFF,0x0081);
            const uint32_t deadline=t.endCycles[2];
            t.writeTmCntH(2,0x0040,0x0040);
            assert(t.readTmCntH(2)==0x00C1 && t.endCycles[2]==deadline && t.shifts[2]==6);
            t.writeTmCntH(2,4,4);
            assert(t.readTmCntH(2)==0x00C5 && t.shifts[2]==0);
            t.writeTmCntH(2,4,0);
            assert(t.readTmCntH(2)==0x00C1 && t.shifts[2]==6);
            t.writeTmCntH(2,0x80,0);
            // A disabled count-up timer must not advance on overflow.
            t.writeTmCntL(1,0xFFFF,0xFFFF);
            t.writeTmCntH(1,0xFFFF,0x0084);
            t.writeTmCntH(1,0x80,0);
            t.writeTmCntH(0,0xFFFF,0x80);
            t.endCycles[0]=core->getGlobalCycles();
            t.overflow(0);
            assert(t.readTmCntL(1)==0xFFFF);
            t.writeTmCntH(0,0x80,0);
            std::puts("Timer masked source transitions and disabled cascades: OK");
        }
        // AUX SPI narrow accesses must match the device's byte enables
        // for each CPU without touching adjacent registers. Whole words
        // still traverse the regular multi-register bus path.
        for (bool arm7 : {false,true})
        {
            auto &cart=core->cartridgeNds;
            const uint16_t old=cart.readAuxSpiCnt(arm7);
            core->memory.write<uint16_t>(arm7,0x040001A0u,0xFFFFu);
            assert(cart.readAuxSpiCnt(arm7)==0xE043u);
            assert(core->memory.read<uint16_t>(arm7,0x040001A0u)==0xE043u);
            core->memory.write<uint8_t>(arm7,0x040001A1u,0x20u);
            assert(core->memory.read<uint8_t>(arm7,0x040001A1u)==0x20u);
            assert(core->memory.read<uint8_t>(arm7,0x040001A0u)==0x43u);
            core->memory.write<uint8_t>(arm7,0x040001A0u,0x01u);
            assert(cart.readAuxSpiCnt(arm7)==0x2001u);
            assert(core->memory.read<uint8_t>(arm7,0x040001A2u)==cart.readAuxSpiData(arm7));
            assert((core->memory.read<uint32_t>(arm7,0x040001A0u)&0xFFFFFFu)==
                (uint32_t(cart.readAuxSpiData(arm7))<<16 | 0x2001u));
            cart.writeAuxSpiCnt(arm7,0xFFFFu,old);
        }
        // The narrow MMIO fast paths must preserve masks, one FIFO
        // transaction per write, device selection, and IRQ acknowledgement.
        // Compare with independently calculated masked register state.
        for (bool arm7 : {false, true})
        {
            auto &cpu = core->interpreter[arm7];
            auto &mem = core->memory;
            const uint32_t ie = cpu.ie, irf = cpu.irf;
            const uint8_t ime = cpu.ime;
            cpu.ime = 0;
            cpu.ie = 0;
            cpu.irf = 0xFFFFFFFFu;
            mem.write<uint32_t>(arm7,0x04000210u,0xFFFFFFFFu);
            const uint32_t allowed = arm7 ? 0x01FF3FFFu : 0x003F3F7Fu;
            assert(cpu.readIe() == allowed);
            mem.write<uint8_t>(arm7,0x04000211u,0);
            assert(cpu.readIe() == (allowed & ~0xFF00u));
            mem.write<uint16_t>(arm7,0x04000212u,0xFFFFu);
            assert(cpu.readIe() == (allowed & ~0xFF00u));
            mem.write<uint8_t>(arm7,0x04000215u,0x5Au);
            mem.write<uint16_t>(arm7,0x04000216u,0xCAFEu);
            assert(cpu.readIrf() == ~0xCAFE5A00u);
            mem.write<uint32_t>(arm7,0x04000214u,0xFFFFFFFFu);
            assert(!cpu.readIrf());
            mem.write<uint8_t>(arm7,0x04000208u,0xFFu);
            assert(mem.read<uint8_t>(arm7,0x04000208u)==1u);
            mem.write<uint8_t>(arm7,0x04000208u,0);
            assert(!mem.read<uint8_t>(arm7,0x04000208u));
            cpu.ie=ie; cpu.irf=irf; cpu.ime=ime;

            mem.write<uint8_t>(arm7,0x04000181u,0x0Bu);
            assert((core->ipc.readIpcSync(!arm7)&15u)==11u);
            mem.write<uint16_t>(arm7,0x04000180u,0);
            assert((core->ipc.readIpcSync(!arm7)&15u)==0);
            mem.write<uint16_t>(arm7,0x04000184u,0x8008u);
            mem.write<uint16_t>(!arm7,0x04000184u,0x8008u);
            mem.write<uint8_t>(arm7,0x04000189u,0xA5u);
            mem.write<uint16_t>(arm7,0x0400018Au,0x5AA5u);
            mem.write<uint32_t>(arm7,0x04000188u,0xAABBCCDDu);
            assert(mem.read<uint32_t>(!arm7,0x04100000u)==0x0000A500u);
            assert(mem.read<uint32_t>(!arm7,0x04100000u)==0x5AA50000u);
            assert(mem.read<uint32_t>(!arm7,0x04100000u)==0xAABBCCDDu);
            assert(core->ipc.readIpcFifoCnt(arm7)&1);
            mem.write<uint16_t>(arm7,0x04000184u,0);
            mem.write<uint16_t>(!arm7,0x04000184u,0);
            auto &cart = core->cartridgeNds;
            const uint64_t oldCmd = cart.romCmdOut[arm7];
            mem.write<uint32_t>(arm7,0x040001A8u,0x01234567u);
            mem.write<uint32_t>(arm7,0x040001ACu,0x89ABCDEFu);
            mem.write<uint8_t>(arm7,0x040001A9u,0xAAu);
            mem.write<uint16_t>(arm7,0x040001AEu,0x55AAu);
            assert(cart.romCmdOut[arm7]==0x55AACDEF0123AA67ull);
            cart.romCmdOut[arm7]=oldCmd;
            const uint32_t oldCtrl=cart.romCtrl[arm7];
            mem.write<uint8_t>(arm7,0x040001A4u,0x5Au);
            assert((cart.readRomCtrl(arm7)&255u)==0x5Au);
            cart.romCtrl[arm7]=oldCtrl;
        }
        {
            auto &mem=core->memory;
            const uint16_t old=core->spi.readSpiCnt();
            mem.write<uint16_t>(1,0x040001C0u,0xFFFFu);
            assert(mem.read<uint16_t>(1,0x040001C0u)==0xCF03u);
            mem.write<uint8_t>(1,0x040001C1u,0x01u);
            assert(mem.read<uint8_t>(1,0x040001C1u)==0x01u);
            mem.write<uint8_t>(1,0x040001C2u,0xA5u); // disabled SPIDATA
            assert(mem.read<uint8_t>(1,0x040001C2u)==0);
            assert((mem.read<uint32_t>(1,0x040001C0u)&0xFFFFFFu)==0x0103u);
            core->spi.writeSpiCnt(0xFFFFu,old);
            for (unsigned ch=0;ch<16;++ch)
            {
                const uint32_t addr=0x04000400u+ch*16u;
                mem.write<uint32_t>(1,addr,0x4055007Fu);
                mem.write<uint8_t>(1,addr+1,0xFFu);
                mem.write<uint16_t>(1,addr+2,0x1234u);
                assert(core->spu.readSoundCnt(ch)==(0x1234FF7Fu&0xFF7F837Fu));
                mem.write<uint32_t>(1,addr,0);
            }
        }
        std::puts("MMIO byte enables, IRQ acknowledgements, FIFO, ROM commands, SPI and all sound channels: OK");

        // Cached decoder results may only depend on live opcodes and PC/mode.
        // Exercise positive hits, negative hits, every changed word, PC
        // collisions, and Thumb/ARM mode changes. Never retain a page pointer.
        {
            LiveDecodeCache<Arm9PollLoop::Decoded,3> cache;
            uint32_t words[3]={0xE1D123B6u,0xE0122000u,0x1AFFFFFCu};
            bool hit=false;
            unsigned calls=0;
            auto get=[&](uint32_t pc){
                return cache.get(pc,words,[&](){
                    ++calls; return Arm9PollLoop::decode(words,3,pc);
                },hit);
            };
            const uint32_t pc=0x02113F18u;
            assert(get(pc).valid && !hit);
            for(unsigned i=0;i<1000;++i) assert(get(pc).valid && hit);
            assert(calls==1);
            for(unsigned i=0;i<3;++i)
            {
                const uint32_t old=words[i];
                words[i]=0xE1A00000u;
                assert(!get(pc).valid && !hit);
                assert(!get(pc).valid && hit);
                words[i]=old;
                assert(get(pc).valid && !hit);
            }
            assert(get(pc+0x1000u).valid && !hit);
            assert(get(pc).valid && !hit); // same hash slot
            LiveDecodeCache<CounterLoop::Decoded,2> counter;
            uint32_t arm[2]={0xE2500001u,0x1AFFFFFDu};
            auto decode=[&](){return CounterLoop::decode(arm,2,pc);};
            assert(counter.get(pc,arm,decode,hit).valid && !hit);
            assert(counter.get(pc,arm,decode,hit).valid && hit);
            const uint16_t thumb[2]={0x3801u,0xD1FDu};
            uint32_t wide[2]={thumb[0],thumb[1]};
            auto decodeThumb=[&](){return CounterLoop::decode(thumb,2,pc);};
            assert(counter.get(pc|1u,wide,decodeThumb,hit).valid && !hit);
            assert(counter.get(pc|1u,wide,decodeThumb,hit).stride==2 && hit);
            // Even identical bits cannot make a different mode reuse a decode.
            assert(!counter.get(pc,wide,[&](){return CounterLoop::decode(wide,2,pc);},hit).valid && !hit);
        }
        {
            bool hit=false;
            const uint32_t pc = 0x02001200u;
            uint32_t irq[] = {0xE10F1000u,0xE3C12080u,0xE1822000u,0xE121F002u};
            LiveDecodeCache<Arm7IrqPrefix::Decoded,4> cache;
            auto decode = [&] { return Arm7IrqPrefix::decode(irq); };
            assert(cache.get(pc,irq,decode,hit).valid && !hit);
            assert(cache.get(pc,irq,decode,hit).valid && hit);
            for (unsigned i=0;i<4;i++)
            {
                uint32_t old=irq[i]; irq[i]=0xE1A00000u;
                assert(!cache.get(pc,irq,decode,hit).valid && !hit);
                assert(!cache.get(pc,irq,decode,hit).valid && hit);
                irq[i]=old;
                assert(cache.get(pc,irq,decode,hit).valid && !hit);
            }
            uint32_t fill[] = {0xE1500001u,0x34802004u,0x3AFFFFFCu};
            LiveDecodeCache<Arm9FillLoop::Decoded,3> fillCache;
            auto fillFn = [&] { return Arm9FillLoop::decode(fill); };
            assert(fillCache.get(pc,fill,fillFn,hit).valid && !hit);
            assert(fillCache.get(pc,fill,fillFn,hit).valid && hit);
            fill[2]^=1;
            assert(!fillCache.get(pc,fill,fillFn,hit).valid && !hit);
            uint32_t walk[]={0xEE070F3Au,0xE2800020u,0xE1500001u,0xBAFFFFFBu};
            LiveDecodeCache<Arm9CacheLoop::Decoded,4> walkCache;
            auto walkFn = [&] { return Arm9CacheLoop::decode(walk); };
            assert(walkCache.get(pc,walk,walkFn,hit).valid && !hit);
            assert(walkCache.get(pc,walk,walkFn,hit).valid && hit);
            walk[3]^=1;
            assert(!walkCache.get(pc,walk,walkFn,hit).valid && !hit);
        }
        std::puts("IRQ, RAM fill and cache-walk decode signatures: OK");
        std::puts("Live poll/counter decode signatures, invalidation and ARM/Thumb separation: OK");
        // Sequential instruction fetches must reread live bytes, and the
        // two CPUs must retain independent mappings even on the same tag.
        for (bool arm7 : {false,true})
        {
            const uint32_t edge=0x023FAFFCu;
            auto &target=core->interpreter[arm7];
            core->memory.write<uint32_t>(arm7,edge,0xE3A00001u);
            core->memory.write<uint32_t>(arm7,edge+4,0xE3A01002u);
            core->memory.write<uint32_t>(arm7,edge+8,0xE3A02003u);
            assert(core->memory.fetch<uint32_t>(arm7,edge)==0xE3A00001u);
            assert(core->memory.fetch<uint32_t>(arm7,edge+4)==0xE3A01002u);
            assert(core->memory.fetch<uint16_t>(arm7,edge+5)==0x1002u);
            uint32_t first=0, second=0;
            core->memory.fetchPair<uint32_t>(arm7,edge,first,second);
            assert(first==0xE3A00001u && second==0xE3A01002u);
            core->memory.fetchPair<uint32_t>(arm7,edge+4,first,second);
            assert(first==0xE3A01002u && second==0xE3A02003u);
            core->memory.fetchPair<uint16_t>(arm7,edge+2,first,second);
            assert(first==0xE3A0u && second==0x1002u);
            core->memory.fetchPair<uint16_t>(arm7,edge+5,first,second);
            assert(first==0x1002u && second==0xE3A0u);

            core->memory.write<uint32_t>(arm7,edge+4,0xE3A01004u);
            assert(core->memory.fetch<uint32_t>(arm7,edge+4)==0xE3A01004u);
            const uint32_t oldFlags=CpuBackendAccess::readCpsr(target);
            CpuBackendAccess::writeCpsr(target,0x1Fu);
            CpuBackendAccess::branchTo(target,edge,false);
            assert(target.runOpcode()==1);
            // A previously prefetched instruction remains in the pipeline;
            // only the next fetch observes the backing memory update.
            core->memory.write<uint32_t>(arm7,edge+4,0xE3A01005u);
            assert(target.runOpcode()==1 && CpuBackendAccess::readReg(target,1)==4u);
            assert(target.runOpcode()==1 && CpuBackendAccess::readReg(target,2)==3u);
            core->memory.write<uint16_t>(arm7,edge+2,0x2007u);
            core->memory.write<uint16_t>(arm7,edge+4,0x2108u);
            CpuBackendAccess::branchTo(target,edge+2,true);
            assert(target.runOpcode()==1 && CpuBackendAccess::readReg(target,0)==7u);
            assert(target.runOpcode()==1 && CpuBackendAccess::readReg(target,1)==8u);
            CpuBackendAccess::writeCpsr(target,oldFlags);
        }
        // Remapping shared WRAM between CPUs must evict the instruction
        // cache for both processors even if the virtual address is unchanged.
        for (unsigned mode : {0u,1u,2u,3u,0u})
        {
            core->memory.writeWramCnt(mode);
            for (bool arm7 : {false,true})
            {
                const uint32_t addr=0x03000100u;
                if (core->memory.getDirectWritePage(arm7,addr))
                    core->memory.write<uint32_t>(arm7,addr,0x12345670u+mode+8u*arm7);
                assert(core->memory.fetch<uint32_t>(arm7,addr)==core->memory.read<uint32_t>(arm7,addr));
                assert(core->memory.fetch<uint16_t>(arm7,addr+2)==core->memory.read<uint16_t>(arm7,addr+2));
                uint32_t first=0,second=0;
                core->memory.fetchPair<uint32_t>(arm7,addr,first,second);
                assert(first==core->memory.read<uint32_t>(arm7,addr));
                assert(second==core->memory.read<uint32_t>(arm7,addr+4));

            }
        }
        std::puts("ARM9/ARM7 live instruction fetch, page crossing and WRAM remap: OK");
        // Video bank changes invalidate cached data pointers but not code
        // mapped outside VRAM. WRAM changes still invalidate all JIT code.
        const uint32_t staticEpoch = core->memory.getJitMapGeneration();
        uint32_t dataEpoch = core->memory.getMapGeneration();
        core->memory.writeVramCnt(0, 0x80u);
        assert(core->memory.getMapGeneration() != dataEpoch);
        assert(core->memory.getJitMapGeneration() == staticEpoch);
        dataEpoch = core->memory.getMapGeneration();
        core->memory.writeVramCnt(2, 0x82u); // ARM7-only VRAM bank
        assert(core->memory.getMapGeneration() != dataEpoch);
        assert(core->memory.getJitMapGeneration() == staticEpoch);
        core->memory.writeVramCnt(0, 0);
        core->memory.writeVramCnt(2, 0);
        core->memory.writeWramCnt(1);
        assert(core->memory.getJitMapGeneration() != staticEpoch);
        core->memory.writeWramCnt(0);
        assert(!Memory::isVramMapAddress(0x05FFFFFFu));
        assert(Memory::isVramMapAddress(0x06000000u));
        assert(Memory::isVramMapAddress(0x06FFFFFFu));
        assert(!Memory::isVramMapAddress(0x07000000u));
        std::puts("ARM9/ARM7 VRAM-only and executable map generations: OK");
        auto &cpu = core->interpreter[0];
        constexpr uint32_t pc = 0x02008000, ram = 0x02009000;

        // Every possible register list is traversed in the same increasing
        // order, including an empty list; no address is consumed for gaps.
        for (unsigned mask=0;mask<=0xFFFFu;++mask)
        {
            unsigned remaining=mask;
            for(unsigned r=0;r<16;++r)
                if(mask&(1u<<r))
                {
                    assert(remaining && static_cast<unsigned>(__builtin_ctz(remaining))==r);
                    remaining &= remaining-1u;
                }
            assert(!remaining);
        }
        // Independent architectural checks for all addressing modes,
        // user-bank transfers, empty/sparse/dense masks, and FIQ/IRQ banks.
        for (bool arm7 : {false,true})
        for (unsigned mode : {0x1Fu,0x11u,0x12u})
        for (unsigned flags=0;flags<32;++flags)
        for (unsigned trial=0;trial<16;++trial)
        {
            auto &target=core->interpreter[arm7];
            const bool p=flags&16, u=flags&8, user=flags&4, wb=flags&2, load=flags&1;
            const unsigned rn=4;
            const uint32_t mask=(trial==0?0u:trial==1?0x7FFFu:trial==2?0x4001u:rnd()&0x7FFFu)&~(1u<<rn);
            const unsigned count=__builtin_popcount(mask);
            const uint32_t base=ram+64, next=base+(u?count*4u:0u-count*4u);
            uint32_t usr[15],active[15], expectedMem[33];
            auto banked=[&](unsigned r){return (mode==0x11u && r>=8) || (mode==0x12u && r>=13);};
            CpuBackendAccess::writeCpsr(target,0xDFu);
            for(unsigned r=0;r<15;++r)
            {
                usr[r]=active[r]=r==rn?base:rnd();
                CpuBackendAccess::writeReg(target,r,usr[r]);
            }
            const uint32_t cpsr=0x80u|mode|(rnd()&0xF0000000u);
            CpuBackendAccess::writeCpsr(target,cpsr);
            for(unsigned r=0;r<15;++r)
                if(banked(r)) CpuBackendAccess::writeReg(target,r,active[r]=rnd());
            for(unsigned j=0;j<33;++j)
                core->memory.write<uint32_t>(arm7,ram+j*4u,expectedMem[j]=rnd());
            const uint32_t opcode=0xE8000000u|(flags<<20)|(rn<<16)|mask;
            core->memory.write<uint32_t>(arm7,pc,opcode);
            CpuBackendAccess::branchTo(target,pc,false);
            uint32_t addr=(u?base:base-count*4u)+(p==u?4u:0u);
            for(unsigned r=0;r<15;++r)
                if(mask&(1u<<r))
                {
                    unsigned j=(addr-ram)/4u;
                    assert(j<33);
                    if(load)
                    {
                        if(user || !banked(r)) usr[r]=expectedMem[j];
                        if(!user || !banked(r)) active[r]=expectedMem[j];
                    }
                    else expectedMem[j]=user?usr[r]:active[r];
                    addr+=4u;
                }
            if(wb) usr[rn]=active[rn]=next;
            const unsigned cycles=count+(load?(arm7?2u:count>1?0u:1u):(arm7||count<=1?1u:0u));
            assert(static_cast<unsigned>(target.runOpcode())==cycles);
            assert(CpuBackendAccess::nextInstructionAddress(target)==pc+4u);
            assert(CpuBackendAccess::readCpsr(target)==cpsr);
            for(unsigned r=0;r<15;++r) assert(CpuBackendAccess::readReg(target,r)==active[r]);
            CpuBackendAccess::writeCpsr(target,0xDFu);
            for(unsigned r=0;r<15;++r) assert(CpuBackendAccess::readReg(target,r)==usr[r]);
            for(unsigned j=0;j<33;++j)
                assert(core->memory.read<uint32_t>(arm7,ram+j*4u)==expectedMem[j]);
        }
        // Every Thumb LDMIA/STMIA list, including base in the list. R0-R7
        // stay unbanked across SYS/FIQ/IRQ; the two cores differ on writeback.
        for (bool arm7 : {false,true})
        for (unsigned mode : {0x1Fu,0x11u,0x12u})
        for (bool load : {false,true})
        for (unsigned mask=0;mask<256;++mask)
        {
            auto &target=core->interpreter[arm7];
            const unsigned rn=3, count=__builtin_popcount(mask);
            const uint32_t base=ram+64, end=base+4u*count;
            uint32_t regs[8],mem[8];
            CpuBackendAccess::writeCpsr(target,0x80u|mode);
            for(unsigned r=0;r<8;++r)
            {
                CpuBackendAccess::writeReg(target,r,regs[r]=r==rn?base:rnd());
                core->memory.write<uint32_t>(arm7,base+r*4u,mem[r]=rnd());
            }
            uint16_t opcode=(load?0xC800u:0xC000u)|(rn<<8)|mask;
            core->memory.write<uint16_t>(arm7,pc,opcode);
            CpuBackendAccess::branchTo(target,pc,true);
            if(!load && arm7 && (mask&(1u<<rn)) && (mask&((1u<<rn)-1u))) regs[rn]=end;
            unsigned j=0;
            for(unsigned r=0;r<8;++r)
                if(mask&(1u<<r))
                {
                    if(load) regs[r]=mem[j];
                    else mem[j]=regs[r];
                    ++j;
                }
            if(!load || !(mask&(1u<<rn)) || (!arm7 && (mask==(1u<<rn) || (mask&~((1u<<(rn+1))-1u)))))
                regs[rn]=end;
            const unsigned cycles=count+(load?(arm7?2u:count>1?0u:1u):(arm7||count<=1?1u:0u));
            assert(static_cast<unsigned>(target.runOpcode())==cycles);
            assert(CpuBackendAccess::nextInstructionAddress(target)==pc+2u);
            for(unsigned r=0;r<8;++r)
            {
                assert(CpuBackendAccess::readReg(target,r)==regs[r]);
                assert(core->memory.read<uint32_t>(arm7,base+r*4u)==mem[r]);
            }
        }
        for(bool arm7 : {false,true}) CpuBackendAccess::writeCpsr(core->interpreter[arm7],0x1Fu);
        std::puts("All 65536 register-list masks; ARM/Thumb transfers, modes and banks: OK");

        // A rejected sparse native commit must not modify even the first
        // valid destination. Check both pipeline paths and mixed banked GPRs.
        for(bool arm7 : {false,true})
        {
            auto &target=core->interpreter[arm7];
            CpuBackendAccess::writeCpsr(target,0xD1u);
            core->memory.write<uint32_t>(arm7,pc,0xE1A00000u);
            CpuBackendAccess::branchTo(target,pc,false);
            uint32_t regs[16],before[15];
            for(unsigned i=0;i<15;++i)
            {
                CpuBackendAccess::writeReg(target,i,before[i]=rnd());
                regs[i]=~before[i];
            }
            const uint8_t invalid2[]={0,15},invalid3[]={8,13,255};
            for(bool known : {false,true})
            {
                for(unsigned count : {2u,3u})
                {
                    const uint8_t *invalid=count==2?invalid2:invalid3;
                    const bool ok=known?
                        CpuBackendAccess::commitBlockStateSparseKnownPipeline(target,regs,invalid,count,0xD1u,pc+4u,0,0):
                        CpuBackendAccess::commitBlockStateSparse(target,regs,invalid,count,0xD1u,pc+4u);
                    assert(!ok);
                    assert(CpuBackendAccess::nextInstructionAddress(target)==pc);
                    assert(CpuBackendAccess::pipelineOpcode(target,0)==0xE1A00000u);
                    assert(CpuBackendAccess::readCpsr(target)==0xD1u);
                    for(unsigned r=0;r<15;++r) assert(CpuBackendAccess::readReg(target,r)==before[r]);
                }
            }
            CpuBackendAccess::writeCpsr(target,0x1Fu);
        }
        std::puts("Sparse native state rejects invalid writes atomically: OK");

        // Run the exact emitted R5900 words against the actual NooDS
        // interpreter, not just the portable ALU model. Check both CPUs,
        // ARM/Thumb, timing, destination aliases, all predicates and flags.
        {
            for (unsigned processor=0;processor<2;++processor)
            for (unsigned thumb=0;thumb<2;++thumb)
            for (unsigned trial=0;trial<1000;++trial)
            {
                auto &target=core->interpreter[processor];
                const unsigned stride=thumb?2:4;
                NativeAluTrace::Plan plan;
                const bool budgeted=trial%4<2;
                const unsigned limit=budgeted?NativeAluTrace::MAX_OPS:12;
                for (unsigned attempt=0;attempt<400 && plan.count<limit;++attempt)
                {
                    if (thumb)
                    {
                        uint16_t op=static_cast<uint16_t>(rnd());
                        unsigned i=plan.count;
                        if (NativeAluTrace::appendThumb(plan,op,pc+i*2))
                            core->memory.write<uint16_t>(processor,pc+i*2,op);
                    }
                    else
                    {
                        unsigned operation=rnd()%16, rn=rnd()%15, rd=rnd()%15;
                        const bool test=operation>=8 && operation<=11;
                        if (test) rd=0;
                        if (operation==13 || operation==15) rn=0;
                        uint32_t op=((trial%2?14:rnd()%15)<<28)|(operation<<21)|(rn<<16)|(rd<<12);
                        if(test || (rnd()&1)) op|=1u<<20;
                        if(rnd()&1) op|=0x02000000u|(rnd()&0xfffu);
                        else {
                            op|=(rnd()%15)|((rnd()%4)<<5);
                            if(rnd()&1) op|=16u|((rnd()%15)<<8);
                            else op|=(rnd()%32)<<7;
                        }
                        if ((rnd()&15)==0) op=(op&0xF0000000u)|0x010F0000u|(rd<<12);
                        else if ((rnd()&15)==0) op=(op&0xF0000000u)|0x0120F000u|((2u+2u*(rnd()%7))<<16)|(rnd()%15);
                        else if ((rnd()&15)==0) op=(op&0xF0000000u)|0x014F0000u|(rd<<12);
                        else if ((rnd()&15)==0) op=(op&0xF0000000u)|0x0160F000u|((1u+rnd()%15)<<16)|(rnd()%15);
                        else if ((rnd()&31)==0 && !processor) op=(op&0xF0000000u)|0x0E070F35u;
                        unsigned i=plan.count;
                        if (NativeAluTrace::append(plan,op,processor!=0))
                            core->memory.write<uint32_t>(processor,pc+i*4,op);
                    }
                }
                assert(plan.count>=2);
                uint32_t original[16]={};
                uint32_t cpsr=(rnd()&0xF8000000u)|(trial&1?0xDFu:0xD3u)|(thumb?0x20u:0u);
                for(unsigned r=0;r<15;++r)
                {
                    const uint32_t edges[]={0,1,0xFFFFFFFFu,0x80000000u,0x7FFFFFFFu,31,32,33,63,64,255,256};
                    original[r]=trial%4==0?edges[rnd()%12]:rnd();
                }
                const uint32_t initialSpsr=rnd();
                uint32_t code[NativeAluTrace::MAX_PREFIX_WORDS];
                unsigned words=NativeAluTrace::emit(plan,pc,stride,code,budgeted);
                assert(words && words<=(budgeted?NativeAluTrace::reservePrefixWords(plan.count):
                    NativeAluTrace::reserveWords(plan.count)));
                // Both CPU interpreters check EVERY exit of the same
                // budgeted leaf, with exactly the sparse live-in contract
                // used by the real dispatcher (invalid/unread GPRs poisoned).
                for (unsigned count=budgeted?2:plan.count;count<=plan.count;++count)
                {
                    uint32_t state[95]={};
                    CpuBackendAccess::writeCpsr(target,cpsr);
                    for(unsigned r=0;r<15;++r)
                    {
                        CpuBackendAccess::writeReg(target,r,original[r]);
                        state[r]=(plan.inputs&(1u<<r))?original[r]:0xDEADBEEFu;
                    }
                    CpuBackendAccess::branchTo(target,pc,thumb!=0);
                    state[16]=CpuBackendAccess::readCpsr(target);
                    CpuBackendAccess::writeSpsr(target,initialSpsr);
                    state[94]=CpuBackendAccess::readSpsr(target,state[93]);
                    state[24]=count;
                    executeNativeLeaf(code,words,state);
                    unsigned cycles=0;
                    uint16_t writes=0;
                    for(unsigned i=0;i<count;++i)
                    {
                        cycles+=target.runOpcode();
                        writes|=plan.writeMasks[i];
                    }
                    assert(cycles==state[21] && state[25]==count);
                    assert(!budgeted || (state[20]==writes &&
                        cycles<=NativeAluTrace::maxCycles(plan.extraCycles,count)));
                    assert(state[16]==CpuBackendAccess::readCpsr(target));
                    uint32_t actualSpsr=0;
                    bool validSpsr=CpuBackendAccess::readSpsr(target,actualSpsr);
                    assert(state[94]==validSpsr && state[93]==actualSpsr);
                    assert(state[17]==CpuBackendAccess::nextInstructionAddress(target));
                    for(unsigned r=0;r<15;++r)
                    {
                        const uint32_t value=(writes&(1u<<r))?state[r]:original[r];
                        if(value!=CpuBackendAccess::readReg(target,r))
                        {
                            std::fprintf(stderr,"TRACE mismatch cpu=%u thumb=%u trial=%u count=%u reg=%u native=%08X interp=%08X cpsr=%08X\n",processor,thumb,trial,count,r,value,CpuBackendAccess::readReg(target,r),cpsr);
                            for(unsigned q=0;q<count;++q) std::fprintf(stderr," %08X",plan.encoded[q]);
                            std::fprintf(stderr,"\n");
                            for(unsigned q=0;q<15;++q) std::fprintf(stderr,"r%u=%08X ",q,original[q]);
                            std::fprintf(stderr,"\n");
                            assert(false);
                        }
                        if (!(writes&(1u<<r)))
                            assert(state[r]==((plan.inputs&(1u<<r))?original[r]:0xDEADBEEFu));
                    }
                }
            }
            std::puts("ARM9/ARM7 native ALU traces vs interpreter (4000 ARM/Thumb sequences): OK");
        }

        // The interpreter is the JIT differential oracle. C++ shifts by
        // exactly 32 are undefined, but ARM ROR by 0/32/64 is well-defined.
        for (unsigned processor = 0; processor < 2; ++processor)
            for (bool thumb : {false, true})
                for (unsigned shift : {0u, 1u, 31u, 32u, 64u, 96u, 255u})
                {
                    auto &target = core->interpreter[processor];
                    uint32_t value = 0x81234567u;
                    unsigned rot = shift & 31u;
                    uint32_t expected = rot ? (value >> rot) | (value << (32u - rot)) : value;
                    CpuBackendAccess::writeCpsr(target, 0x1Fu);
                    CpuBackendAccess::writeReg(target, 0, value);
                    CpuBackendAccess::writeReg(target, 1, shift);
                    if (thumb) core->memory.write<uint16_t>(processor, pc, 0x41C8u);
                    else core->memory.write<uint32_t>(processor, pc, 0xE1B02170u);
                    CpuBackendAccess::branchTo(target, pc, thumb);
                    assert(target.runOpcode() > 0);
                    assert(CpuBackendAccess::readReg(target, thumb ? 0 : 2) == expected);
                    assert((CpuBackendAccess::readCpsr(target) & BIT(29)) ==
                        (shift && (expected & BIT(31)) ? BIT(29) : 0));
                }
        std::puts("ARM/Thumb interpreter rotate boundary values: OK");

        // PC-relative data, indirect returns and each LDM addressing mode.
        // Both CPU implementations are compared with their own interpreter.
        for (bool arm7 : {false, true})
        {
            auto &targetCpu = core->interpreter[arm7];
            const uint32_t ops[] = {0xE28F100Cu,0xE24F2C01u,0xE1A0300Fu,
                0xE1A0F004u,0xE594F000u,0xE494F004u,0xE5B4F004u,
                0xE59FF010u,0xE8948003u,0xE8B48003u,0xE9148003u,
                0xE9348003u,0xE9948003u,0xE9B48003u,0xE8148003u,
                0xE8348003u,0xE8BD8010u,0xE09F5002u,0xE08F5312u,
                0xE1A0508Fu,0xE1A0521Fu,0xE08FF002u,0xE1A0F082u,
                0xE794F002u,0xE794F102u};
            for (auto opcode : ops)
                for (unsigned trial = 0; trial < 16; ++trial)
                {
                    uint32_t op = (opcode & 0x0FFFFFFFu) | ((trial < 14 ? trial : 14u) << 28);
                    auto d = ArmPcOps::decode(op);
                    assert(d.kind);
                    uint32_t regs[16] = {};
                    for (unsigned i=0;i<15;++i) regs[i]=rnd();
                    regs[4] = ram + 64 + (trial&3);
                    regs[13] = ram + 64;
                    regs[2] = trial & 3;
                    regs[3] = trial & 7;
                    uint32_t cpsr = (rnd() & 0xF8000000u) | 0x1Fu;
                    uint32_t nextPc = pc + 4;
                    for (unsigned i=0;i<32;++i)
                        core->memory.write<uint32_t>(arm7,ram+i*4,pc+256+(i&3));
                    core->memory.write<uint32_t>(arm7,pc+24,pc+256+(trial&3));
                    core->memory.write<uint32_t>(arm7,pc,op);
                    CpuBackendAccess::writeCpsr(targetCpu,cpsr);
                    for (unsigned i=0;i<15;++i) CpuBackendAccess::writeReg(targetCpu,i,regs[i]);
                    CpuBackendAccess::branchTo(targetCpu,pc,false);
                    unsigned cycles=ArmPcOps::execute(d,pc,regs,cpsr,nextPc,arm7,
                        [&](uint32_t address,uint32_t *value) {
                            *value=core->memory.read<uint32_t>(arm7,address); return true;
                        });
                    assert(cycles && cycles == static_cast<unsigned>(targetCpu.runOpcode()));
                    assert(CpuBackendAccess::readCpsr(targetCpu)==cpsr);
                    assert(CpuBackendAccess::nextInstructionAddress(targetCpu)==nextPc);
                    for (unsigned i=0;i<15;++i) assert(CpuBackendAccess::readReg(targetCpu,i)==regs[i]);
                }
            uint32_t regs[16] = {}, before[16] = {};
            regs[13]=before[13]=ram;
            uint32_t cpsr=0x1F,nextPc=pc+4;
            unsigned reads=0;
            assert(!ArmPcOps::execute(ArmPcOps::decode(0xE8BD8003u),pc,regs,cpsr,nextPc,arm7,
                [&](uint32_t,uint32_t *v){ *v=123; return ++reads<2; }));
            assert(!std::memcmp(regs,before,sizeof(regs)) && nextPc==pc+4 && cpsr==0x1F);
        }
        assert(!ArmPcOps::decode(0xE8FD8001u).kind); // SPSR/banked return
        assert(!ArmPcOps::decode(0xE8B48010u).kind); // base/list writeback collision
        // High-register Thumb MOV from PC is unaligned PC+4, not ADR.
        for (bool arm7 : {false,true})
        {
            auto &target=core->interpreter[arm7];
            for (uint32_t address : {pc,pc+2})
            {
                Ps2Thumb::Decoded decoded;
                assert(Ps2Thumb::decode(0x4678,address,&decoded));
                core->memory.write<uint16_t>(arm7,address,0x4678);
                CpuBackendAccess::writeCpsr(target,0x3Fu);
                CpuBackendAccess::branchTo(target,address,true);
                assert(target.runOpcode()==1);
                assert(CpuBackendAccess::readReg(target,0)==decoded.target);
                assert(CpuBackendAccess::nextInstructionAddress(target)==address+2);
            }
        }
        std::puts("ARM9/ARM7 PC-relative and terminal transfers: OK");

        // Compare the newly admitted direct-memory and system instructions
        // against the actual ARM7/ARM9 interpreters, including skipped conditions.
        for (bool arm7 : {false,true})
        {
            auto &targetCpu=core->interpreter[arm7];
            std::vector<uint32_t> ops={0xE584F004u,0xE5C4F001u,0xE1C4F0B2u,
                0xE5DF1010u,0xE1DF10B2u,0xE7941062u,0xE7841062u,
                0xE59F1001u,0xE5D4F000u,0xE1D4F0B0u,0xE1D4F0D0u,0xE1D4F0F0u};
            for (unsigned flags=0;flags<16;++flags)
                for (unsigned list : {0x10u,0x12u,0x50u,0x52u,0x7FFFu,0xFFFFu,0x8003u,0x8011u,0x7FEFu,0x01EFu,0xFFEFu})
                {
                    uint32_t op=0xE8040000u | ((flags&1)<<24) | ((flags&2)<<22) |
                        ((flags&4)<<19) | ((flags&8)<<17) | list;
                    if (ArmExtraMem::decode(op).kind) ops.push_back(op);
                }
            auto read=[&](uint32_t a,unsigned w,uint32_t *v) {
                *v=w==4?core->memory.read<uint32_t>(arm7,a):w==2?
                    core->memory.read<uint16_t>(arm7,a):core->memory.read<uint8_t>(arm7,a);
                return true;
            };
            auto write=[&](uint32_t a,unsigned w,uint32_t v) {
                if(w==4) core->memory.write<uint32_t>(arm7,a,v);
                else if(w==2) core->memory.write<uint16_t>(arm7,a,v);
                else core->memory.write<uint8_t>(arm7,a,v);
                return true;
            };
            auto readMany=[&](uint32_t a,unsigned n,uint32_t *v) {
                return ArmWordBatch::read(a,n,v,[&](uint32_t addr) {
                    return core->memory.getDirectReadPage(arm7,addr);
                });
            };
            auto writeMany=[&](uint32_t a,unsigned n,const uint32_t *v) {
                struct Entry { uint32_t address,before,after; uint8_t size; } journal[16];
                uint32_t used=0;
                return ArmWordBatch::write(a,n,v,journal,used,16,[&](uint32_t addr) {
                    return core->memory.getDirectWritePage(arm7,addr);
                });
            };
            for (uint32_t opcode:ops)
                for(unsigned trial=0;trial<8;++trial)
                {
                    uint32_t op=(opcode&0x0FFFFFFFu)|((trial<4?14u:trial&1u)<<28);
                    auto d=ArmExtraMem::decode(op);
                    assert(d.kind);
                    uint32_t regs[16]={};
                    for(unsigned i=0;i<15;++i) regs[i]=rnd();
                    regs[4]=ram+128+(trial&3); regs[2]=4;
                    uint32_t cpsr=(rnd()&0xD8000000u)|0xDFu, nextPc=pc+4;
                    uint32_t expectedMem[64];
                    auto resetMem=[&]() {
                        for(unsigned i=0;i<64;++i) write(ram+i*4,4,pc+0x100+(i&3));
                    };
                    resetMem();
                    write(pc+16,4,0xDEADBEEF); write(pc+8,4,0x89ABCDEF);
                    write(pc,4,op);
                    CpuBackendAccess::writeCpsr(targetCpu,cpsr);
                    for(unsigned i=0;i<15;++i) CpuBackendAccess::writeReg(targetCpu,i,regs[i]);
                    CpuBackendAccess::branchTo(targetCpu,pc,false);
                    unsigned actual=targetCpu.runOpcode();
                    for(unsigned i=0;i<64;++i) read(ram+i*4,4,&expectedMem[i]);
                    resetMem();
                    unsigned cycles=ArmExtraMem::executeBatched(d,pc,regs,cpsr,nextPc,arm7,read,write,readMany,writeMany);
                    bool ok=cycles==actual && cpsr==CpuBackendAccess::readCpsr(targetCpu) &&
                        nextPc==CpuBackendAccess::nextInstructionAddress(targetCpu);
                    for(unsigned i=0;i<15;++i) ok &= regs[i]==CpuBackendAccess::readReg(targetCpu,i);
                    for(unsigned i=0;i<64;++i) { uint32_t v; read(ram+i*4,4,&v); ok &= v==expectedMem[i]; }
                    if(!ok) std::fprintf(stderr,"extra mem %08X cpu %u trial %u cycles %u/%u pc %08X/%08X\n",op,arm7,trial,cycles,actual,nextPc,CpuBackendAccess::nextInstructionAddress(targetCpu));
                    assert(ok);
                }
            for (unsigned op : {0xCC10u,0xCC12u,0xCC50u,0xCC52u,0xC410u,0xC412u,0xC450u,0xC452u,0xB4FFu,0xB5FFu,0xBCFFu,0xCCFFu,0xC4FFu})
            {
                Ps2Thumb::Decoded thumb;
                assert(Ps2Thumb::decode(op,pc,&thumb));
                auto d=ArmExtraMem::decode(thumb.armOpcode);
                assert(d.kind==ArmExtraMem::BLOCK);
                uint32_t regs[16]={}, expectedMem[64], cpsr=0xFFu, nextPc=pc+2;
                for(unsigned i=0;i<15;++i) regs[i]=rnd();
                regs[4]=ram+129; regs[13]=ram+129;
                auto resetMem=[&]() {for(unsigned i=0;i<64;++i) write(ram+i*4,4,pc+i*4);};
                resetMem();
                write(pc,2,op);
                CpuBackendAccess::writeCpsr(targetCpu,cpsr);
                for(unsigned i=0;i<15;++i) CpuBackendAccess::writeReg(targetCpu,i,regs[i]);
                CpuBackendAccess::branchTo(targetCpu,pc,true);
                unsigned actual=targetCpu.runOpcode();
                for(unsigned i=0;i<64;++i) read(ram+i*4,4,&expectedMem[i]);
                resetMem();
                assert(ArmExtraMem::executeBatched(d,pc,regs,cpsr,nextPc,arm7,read,write,readMany,writeMany)==actual);
                assert(CpuBackendAccess::nextInstructionAddress(targetCpu)==nextPc);
                for(unsigned i=0;i<15;++i) assert(regs[i]==CpuBackendAccess::readReg(targetCpu,i));
                for(unsigned i=0;i<64;++i) {uint32_t v;read(ram+i*4,4,&v);assert(v==expectedMem[i]);}
            }
            for (unsigned mode : {0xD3u,0xDFu})
            for(uint32_t op : {0xE14F1000u,0xE16FF002u,0xE368F4A5u,0xEE101F10u,0xEE071F15u})
            {
                auto d=ArmSystemOps::decode(op,arm7);
                if (!d.kind) { assert(arm7); continue; }
                uint32_t regs[16]={}, saved=0xA12345DFu;
                regs[1]=0xBEEF; regs[2]=0xFEDCBA98;
                CpuBackendAccess::writeCpsr(targetCpu,mode);
                CpuBackendAccess::writeSpsr(targetCpu,saved);
                bool valid=CpuBackendAccess::readSpsr(targetCpu,saved);
                for(unsigned i=0;i<15;++i) CpuBackendAccess::writeReg(targetCpu,i,regs[i]);
                write(pc,4,op);
                CpuBackendAccess::branchTo(targetCpu,pc,false);
                unsigned cycles=ArmSystemOps::execute(d,regs,mode,saved,valid,arm7,
                    [&](int cn,int cm,int cp,uint32_t *v){*v=core->cp15.read(cn,cm,cp);return true;});
                assert(cycles==static_cast<unsigned>(targetCpu.runOpcode()));
                uint32_t actualSaved;
                assert(CpuBackendAccess::readSpsr(targetCpu,actualSaved)==valid && actualSaved==saved);
                for(unsigned i=0;i<15;++i) assert(regs[i]==CpuBackendAccess::readReg(targetCpu,i));
            }
        }
        assert(!ArmSystemOps::decode(0xEE070F90u).kind); // WFI
        assert(!ArmSystemOps::decode(0xEE010F10u).kind); // CP15 control write
        std::puts("ARM9/ARM7 extra memory and system operations: OK");
        // Replay the precise LDRH/ANDS/BNE loop that dominates the game log.
        for (bool arm7 : {false,true})
        for (uint32_t load : {0xE1D123B6u, 0xE5912036u, 0xE5D12036u, 0xE5112036u, 0xE5512036u})
        for (uint32_t alu : {0xE1120000u,0xE0122000u,0xE3120001u,0xE3520000u,0xE3320000u,0xE3720001u,0xE3120101u,0xE1120080u})
        for (unsigned condition : {0u,1u,2u,3u,4u,5u,6u,7u,8u,9u,10u,11u,12u,13u})
        {
        const uint32_t pollOps[] = {load,
            alu,
            0x0AFFFFFCu | (condition << 28)};
        const auto standard = Arm9PollLoop::decode(pollOps, 3, pc);
        assert(standard.valid);
        assert(Arm9PollLoop::directEntry(pollOps[0],pollOps[1])==0);
        assert(Arm9PollLoop::directEntry(pollOps[1],pollOps[2])==1);
        assert(Arm9PollLoop::directEntry(pollOps[2],0xE1A00000u)==2);
        assert(Arm9PollLoop::directEntry(pollOps[1],pollOps[2]^1u)==-1);
        const auto quick = Arm9PollLoop::decodeSimpleAnd(pollOps[0], pollOps[1], pollOps[2]);
        assert(quick.valid == (load == 0xE1D123B6u && alu == 0xE0122000u && condition == 1));
        if (quick.valid)
        {
            assert(quick.base == standard.base && quick.result == standard.result &&
                quick.offset == standard.offset && quick.add == standard.add &&
                quick.opcode == standard.opcode && quick.condition == standard.condition);
        }
        const auto poll = quick.valid ? quick : standard;
        for (unsigned trial = 0; trial < (poll.loadSize == 2 ? 240u : 64u); ++trial)
        for (unsigned entry=0;entry<3;entry++)
        {
            uint32_t regs[16] = {};
            for (unsigned i = 0; i < 15; ++i) regs[i] = rnd();
            regs[0] = trial % 3 ? rnd() : 0;
            regs[1] = ram + (trial & 3);
            if (!poll.add) regs[1] += 0x6Cu;
            const uint32_t address = ram + 0x36u + (trial & 3);
            const uint32_t aligned = address & ~static_cast<uint32_t>(poll.loadSize - 1u);
            uint32_t value = rnd();
            uint32_t cpsr = (rnd() & 0xF8000000u) | 0x1Fu;
            uint32_t cycles = 0, nextPC = pc + entry*4u, budget = trial % 7 ? trial % 400 : trial * 8;
            auto &pollCpu = core->interpreter[arm7];
            CpuBackendAccess::writeCpsr(pollCpu, cpsr);
            for (unsigned i = 0; i < 15; ++i) CpuBackendAccess::writeReg(pollCpu,i,regs[i]);
            core->memory.write<uint32_t>(arm7, aligned & ~3u, value);
            for (unsigned i = 0; i < 3; ++i)
                core->memory.write<uint32_t>(arm7, pc + i*4, pollOps[i]);
            CpuBackendAccess::branchTo(pollCpu, nextPC, false);
            auto read = [&](uint32_t readAddress, unsigned width, uint32_t *out) {
                    assert(readAddress == aligned && width == poll.loadSize);
                    *out = width == 4 ? core->memory.read<uint32_t>(arm7,readAddress) :
                        width == 2 ? core->memory.read<uint16_t>(arm7,readAddress) :
                        core->memory.read<uint8_t>(arm7,readAddress);
                    return true;
                };
            unsigned instructions = arm7 ? Arm9PollLoop::runFrom<true>(poll, regs, cpsr, pc, entry, nextPC, cycles, budget, read) :
                Arm9PollLoop::runFrom(poll, regs, cpsr, pc, entry, nextPC, cycles, budget, read);
            unsigned actualCycles = 0;
            for (unsigned i = 0; i < instructions; ++i) actualCycles += pollCpu.runOpcode();
            assert(cycles == actualCycles && cycles <= budget);
            assert(CpuBackendAccess::readCpsr(pollCpu) == cpsr);
            assert(CpuBackendAccess::nextInstructionAddress(pollCpu) == nextPC);
            for (unsigned i = 0; i < 15; ++i)
                assert(CpuBackendAccess::readReg(pollCpu,i) == regs[i]);
        }
        uint32_t noReadRegs[16] = {}, flags = 0x1F, nextPoll = pc, pollCycles = 0;
        assert(!Arm9PollLoop::run(poll, noReadRegs, flags, pc, nextPoll,
            pollCycles, 100, [](uint32_t, unsigned, uint32_t *) { return false; }));
        assert(flags == 0x1F && nextPoll == pc && !pollCycles);
        }
        // Reject PC loads, register offsets, post-index/writeback and
        // conditional loads. Only immutable immediate RAM addresses qualify.
        for (uint32_t invalid : {0xE591F036u, 0xE59F2036u, 0xE7912003u,
            0xE4912036u, 0xE5B12036u, 0x15912036u, 0xE5911036u})
        {
            const uint32_t ops[] = {invalid, 0xE3520000u, 0x1AFFFFFCu};
            assert(!Arm9PollLoop::decode(ops, 3, pc).valid);
        }
        const uint32_t wordOps[] = {0xE5912036u,0xE3520000u,0x1AFFFFFCu};
        const auto wordPoll = Arm9PollLoop::decode(wordOps,3,pc);
        assert(wordPoll.valid && wordPoll.loadSize == 4);
        assert(Arm9PollLoop::minimumEntryCycles<true>(wordPoll,0,0x1F) == 3);
        assert(Arm9PollLoop::minimumEntryCycles(wordPoll,0,0x1F) == 1);
        assert(Arm9PollLoop::minimumEntryCycles(wordPoll,2,0x1F) == 3);
        assert(Arm9PollLoop::minimumEntryCycles(wordPoll,2,0x4000001F) == 1);
        std::puts("ARM9/ARM7 byte, halfword and word polling loop differential: OK");
        // Complete SDK mailbox wait, including every possible suspended
        // entry, nonzero/zero bits, register-shift boundaries and deadlines.
        {
            const uint32_t outer=pc, inner=pc+0x100u, literal=ram-0x388u;
            const uint32_t branch=0xEB000000u | (((inner-outer-16u)>>2)&0xFFFFFFu);
            for (unsigned i=0;i<5;++i)
                core->memory.write<uint32_t>(0,outer+i*4u,i==2?branch:Arm9CallWait::outerOps[i]);
            for (unsigned i=0;i<9;++i)
                core->memory.write<uint32_t>(0,inner+i*4u,Arm9CallWait::innerOps[i]);
            core->memory.write<uint32_t>(0,inner+36u,literal);
            auto read=[&](uint32_t address,uint32_t &value) {
                if ((address>>24)!=2 || (address&3u)) return false;
                value=core->memory.read<uint32_t>(0,address); return true;
            };
            for (unsigned trial=0;trial<360;++trial)
            for (unsigned entry=0;entry<14;++entry)
            {
                uint32_t r[16]={};
                for (unsigned i=0;i<15;++i) r[i]=rnd();
                r[4]=trial%16;
                r[5]=trial%3==0?rnd():trial%36;
                core->memory.write<uint32_t>(0,ram+r[4]*4u,trial%2?0u:rnd());
                CpuBackendAccess::writeCpsr(cpu,(rnd()&0xF8000000u)|0x1Fu);
                for (unsigned i=0;i<15;++i) CpuBackendAccess::writeReg(cpu,i,r[i]);
                CpuBackendAccess::branchTo(cpu,outer,false);
                // Enter via the real interpreter so pending flags/registers
                // match whichever instruction the scheduler stopped before.
                for (unsigned i=0;i<entry;++i) cpu.runOpcode();
                const uint32_t livePc=CpuBackendAccess::nextInstructionAddress(cpu);
                for (unsigned i=0;i<15;++i) r[i]=CpuBackendAccess::readReg(cpu,i);
                uint32_t flags=CpuBackendAccess::readCpsr(cpu);
                const auto d=Arm9CallWait::decode(livePc,
                    CpuBackendAccess::pipelineOpcode(cpu,0),
                    CpuBackendAccess::pipelineOpcode(cpu,1),r[14],read);
                assert(d.valid);
                uint32_t cycles=0,next=livePc,budget=trial%5?trial%45:trial*8;
                const unsigned n=Arm9CallWait::run(d,r,flags,next,cycles,budget,read);
                unsigned actual=0;
                for (unsigned i=0;i<n;++i) actual+=cpu.runOpcode();
                assert(actual==cycles && cycles<=budget);
                assert(next==CpuBackendAccess::nextInstructionAddress(cpu));
                uint32_t op0,op1;
                if (Arm9CallWait::knownPipeline(d,next,op0,op1))
                {
                    assert(op0==CpuBackendAccess::pipelineOpcode(cpu,0));
                    assert(op1==CpuBackendAccess::pipelineOpcode(cpu,1));
                }
                assert(flags==CpuBackendAccess::readCpsr(cpu));
                for (unsigned i=0;i<15;++i) assert(r[i]==CpuBackendAccess::readReg(cpu,i));
            }
            core->memory.write<uint32_t>(0,inner+20u,0xE1A00000u);
            assert(!Arm9CallWait::decode(outer,Arm9CallWait::outerOps[0],
                Arm9CallWait::outerOps[1],0,read).valid);
            // Both signature spans may straddle different 4 KiB pages.
            // No stale mailbox literal or pipeline word may be accepted.
            const uint32_t crossOuter=pc+0x3FF0u,crossInner=pc+0x5FF0u;
            const uint32_t crossBranch=0xEB000000u|(((crossInner-crossOuter-16u)>>2)&0xFFFFFFu);
            uint32_t outerWords[6],innerWords[10];
            for (unsigned i=0;i<5;++i)
                outerWords[i]=i==2?crossBranch:Arm9CallWait::outerOps[i];
            outerWords[5]=0xE1A00000u;
            for (unsigned i=0;i<9;++i) innerWords[i]=Arm9CallWait::innerOps[i];
            innerWords[9]=literal;
            for (unsigned i=0;i<6;++i) core->memory.write<uint32_t>(0,crossOuter+i*4,outerWords[i]);
            for (unsigned i=0;i<10;++i) core->memory.write<uint32_t>(0,crossInner+i*4,innerWords[i]);
            unsigned spanCalls=0;
            auto spanRead=[&](uint32_t addr,uint32_t *out,unsigned words) {
                ++spanCalls;
                for (unsigned i=0;i<words;++i)
                    if (!read(addr+i*4,out[i])) return false;
                return true;
            };
            Arm9CallWait::Verified verified;
            auto equals = [&](uint32_t addr, const uint32_t *expected, unsigned words) {
                for (unsigned i=0;i<words;++i)
                {
                    uint32_t word;
                    if (!read(addr+i*4,word) || word != expected[i]) return false;
                }
                return true;
            };
            verified.remember(Arm9CallWait::decodeSpan(crossOuter,outerWords[0],
                outerWords[1],crossOuter+12,spanRead));
            assert(verified.decoded.valid);
            for (unsigned entry=0;entry<14;++entry)
            {
                const bool inOuter=entry<5;
                const unsigned index=inOuter?entry:entry-5;
                const uint32_t livePc=(inOuter?crossOuter:crossInner)+index*4u;
                const uint32_t *ops=inOuter?outerWords:innerWords;
                spanCalls=0;
                auto d=Arm9CallWait::decodeSpan(livePc,ops[index],ops[index+1],
                    crossOuter+12,spanRead);
                assert(d.valid && d.entry==entry && d.literal==literal);
                assert(spanCalls==(entry==4?3u:2u));
                auto cached = verified.reuse(livePc,ops[index],ops[index+1],
                    crossOuter+12,equals,spanRead);
                assert(cached.valid && cached.entry==entry &&
                    cached.literal==d.literal && cached.branch==d.branch);
                assert(!verified.reuse(livePc,ops[index],ops[index+1]^1,
                    crossOuter+12,equals,spanRead).valid);
                if (!inOuter)
                    assert(!verified.reuse(livePc,ops[index],ops[index+1],
                        crossOuter+16,equals,spanRead).valid);
                uint32_t op0,op1;
                assert(Arm9CallWait::knownPipeline(d,livePc,op0,op1)==(entry!=4));
                if (entry!=4) assert(op0==ops[index] && op1==ops[index+1]);
                assert(!Arm9CallWait::decodeSpan(livePc,ops[index],ops[index+1]^1,
                    crossOuter+12,spanRead).valid);
            }
            for (unsigned entry=0;entry<14;++entry)
            {
                const bool inOuter=entry<5;
                const unsigned index=inOuter?entry:entry-5;
                const uint32_t addr=(inOuter?crossOuter:crossInner)+index*4u;
                const uint32_t word=(inOuter?outerWords:innerWords)[index];
                core->memory.write<uint32_t>(0,addr,word^1u);
                assert(!Arm9CallWait::decodeSpan(crossOuter,outerWords[0],outerWords[1],
                    crossOuter+12,spanRead).valid);
                assert(!verified.reuse(crossOuter,outerWords[0],outerWords[1],
                    crossOuter+12,equals,spanRead).valid);
                core->memory.write<uint32_t>(0,addr,word);
            }
            core->memory.write<uint32_t>(0,crossInner+36,literal+4);
            assert(!verified.reuse(crossOuter,outerWords[0],outerWords[1],
                crossOuter+12,equals,spanRead).valid);
            auto updated = Arm9CallWait::decodeSpan(crossOuter,outerWords[0],outerWords[1],
                crossOuter+12,spanRead);
            assert(updated.valid && updated.literal==literal+4);
            verified.remember(updated);
            assert(verified.reuse(crossOuter,outerWords[0],outerWords[1],
                crossOuter+12,equals,spanRead).literal==literal+4);
            std::puts("ARM9 SDK mailbox call wait differential: OK");
        }
        // Actual ARM interpreter differential for the card polling shape.
        // Substitute a RAM word for ROMCTRL in the reference to exercise
        // all four ready/busy combinations without consuming any ROM data.
        {
            const uint32_t ops[] = {0xE5962000u, 0xE2121502u, 0x0A000003u,
                0xE5951000u, 0xE3500C02u, 0x37881100u, 0x32800001u,
                0xE2121102u, 0x1AFFFFF6u};
            auto fetch = [&](uint32_t addr, uint32_t &word) {
                const unsigned idx = (addr - pc) / 4;
                if (idx >= sizeof(ops)/sizeof(ops[0])) return false;
                word = ops[idx]; return true;
            };
            auto poll = Arm9RomPoll::decode(pc, ops[0], ops[1], fetch);
            assert(poll.valid && poll.tail == 28);
            assert(Arm9RomPoll::address(poll, 0x040001A4u) == Arm9RomPoll::ROMCTRL);
            assert(!Arm9RomPoll::decode(pc, 0xE5B62000u, ops[1], fetch).valid);
            assert(!Arm9RomPoll::decode(pc, ops[0], 0xE2122502u, fetch).valid);
            for (unsigned i = 0; i < sizeof(ops)/sizeof(ops[0]); ++i)
                core->memory.write<uint32_t>(0,pc+i*4,ops[i]);
            assert(core->memory.read<uint32_t>(0,Arm9RomPoll::ROMCTRL) ==
                core->cartridgeNds.readRomCtrl(0));
            assert(core->memory.read<uint32_t>(0,0x04100010u) == 0);
            for (unsigned trial = 0; trial < 1600; ++trial)
            {
                uint32_t status = (rnd() & ~0x80800000u) |
                    ((trial & 1u) ? 0x80000000u : 0) |
                    ((trial & 2u) ? 0x00800000u : 0);
                uint32_t r[16] = {};
                for (unsigned i=0;i<15;++i) r[i]=rnd();
                r[6] = ram;
                uint32_t flags = (rnd() & 0xF8000000u) | 0x1Fu;
                uint32_t budget = 2 + (trial / 4) % 400;
                uint32_t next = pc, cycles = 0;
                core->memory.write<uint32_t>(0,ram,status);
                CpuBackendAccess::writeCpsr(cpu,flags);
                for (unsigned i=0;i<15;++i) CpuBackendAccess::writeReg(cpu,i,r[i]);
                CpuBackendAccess::branchTo(cpu,pc,false);
                unsigned guest = Arm9RomPoll::run(poll,status,r,flags,pc,next,cycles,budget);
                unsigned actual = 0;
                for (unsigned i=0;i<guest;++i) actual += cpu.runOpcode();
                assert(actual == cycles && cycles <= budget);
                assert(next == CpuBackendAccess::nextInstructionAddress(cpu));
                assert(flags == CpuBackendAccess::readCpsr(cpu));
                for (unsigned i=0;i<15;++i) assert(r[i] == CpuBackendAccess::readReg(cpu,i));
                if (status & 0x00800000u) assert(guest <= 3); // do not consume card data
            }
            std::puts("ARM9 ROMCTRL polling loop differential: OK");
        }

        // Startup fill loop: actual interpreter cycles, flags, registers and
        // memory contents agree for every tested deadline and partial page.
        {
            uint32_t ops[] = {0xE1510002u, 0x34810004u, 0x3AFFFFFCu};
            const auto d = Arm9FillLoop::decode(ops);
            assert(d.valid);
            for (unsigned i=0;i<3;i++) core->memory.write<uint32_t>(0,pc+i*4,ops[i]);
            ops[2] ^= 1; assert(!Arm9FillLoop::decode(ops).valid);
            // All three entry points, including live flags which may
            // differ from the current address/limit comparison.
            for (unsigned trial=0;trial<1000;trial++)
            for (unsigned entry=0;entry<3;entry++)
            {
                uint32_t r[16] = {};
                const uint32_t dst = ram + ((trial * 17u) & 1023u) * 4u;
                r[0]=rnd(); r[1]=dst;
                r[2]=dst+(trial%500u)-(trial%13==0 ? 512u : 0u);
                uint32_t flags=(rnd()&0xF8000000u)|0x1Fu, cycles=0;
                const uint32_t budget=trial%5==0 ? trial%600 : trial%12;
                uint32_t nextPc=pc+entry*4;
                unsigned words=0;
                for (unsigned i=0;i<15;i++) CpuBackendAccess::writeReg(cpu,i,r[i]);
                CpuBackendAccess::writeCpsr(cpu,flags);
                CpuBackendAccess::branchTo(cpu,nextPc,false);
                unsigned written=0;
                const unsigned n=Arm9FillLoop::runFrom(d,r,flags,pc,entry,nextPc,cycles,budget,words,
                    [&](uint32_t addr,uint32_t value,unsigned count) {
                        assert(addr==dst+written*4u && (addr&4095u)+count*4u<=4096u);
                        assert(value==r[0]);
                        for(unsigned i=0;i<count;i++) core->memory.write<uint32_t>(0,addr+i*4u,~value);
                        written+=count;
                        return count;
                    });
                unsigned actual=0;
                for (unsigned i=0;i<n;i++) actual+=cpu.runOpcode();
                assert(actual==cycles && cycles<=budget);
                assert(nextPc==CpuBackendAccess::nextInstructionAddress(cpu));
                assert(flags==CpuBackendAccess::readCpsr(cpu));
                for(unsigned i=0;i<15;i++) assert(r[i]==CpuBackendAccess::readReg(cpu,i));
                assert(words==written);
                for(unsigned i=0;i<words;i++) assert(core->memory.read<uint32_t>(0,dst+i*4)==r[0]);
            }
            std::puts("ARM9 startup fill differential: OK");
        }

        // IRQ prefix must stop before MSR, preserving live CPSR and
        // all banked registers. Test both CPUs and entries with short budgets.
        for (bool arm7 : {false,true})
        {
            auto &cpu7=core->interpreter[arm7];
            const uint32_t addr=arm7?0x03801000u:0x02062000u;
            uint32_t ops[]={0xE10F1000u,0xE3C12080u,0xE1822000u,0xE121F002u,0xE1A00000u};
            const auto d=Arm7IrqPrefix::decode(ops);
            assert(d.valid);
            for(unsigned i=0;i<5;i++) core->memory.write<uint32_t>(arm7,addr+i*4,ops[i]);
            for(unsigned trial=0;trial<1000;trial++)
            for(unsigned entry=0;entry<3;entry++)
            {
                assert(Arm7IrqPrefix::entryIndex(ops[entry],ops[entry+1])==int(entry));
                uint32_t r[16]={};
                uint32_t cpsr=(rnd()&0xF00000C0u)|0x1Fu;
                CpuBackendAccess::writeCpsr(cpu7,cpsr);
                for(unsigned i=0;i<15;i++) CpuBackendAccess::writeReg(cpu7,i,r[i]=rnd());
                CpuBackendAccess::branchTo(cpu7,addr+entry*4,false);
                unsigned n=Arm7IrqPrefix::run(d,r,cpsr,entry,trial%8,!arm7);
                unsigned actual=0;
                for(unsigned i=0;i<n;i++) actual+=cpu7.runOpcode();
                assert(actual==n+(n && !arm7 && entry==0 ? 1u:0u) &&
                    actual<=trial%8 && entry+n<=3);
                assert(CpuBackendAccess::readCpsr(cpu7)==cpsr);
                assert(CpuBackendAccess::nextInstructionAddress(cpu7)==addr+(entry+n)*4);
                for(unsigned i=0;i<15;i++) assert(r[i]==CpuBackendAccess::readReg(cpu7,i));
            }
            ops[3]^=1; assert(!Arm7IrqPrefix::decode(ops).valid);
            std::puts("ARM9/ARM7 IRQ restore prefix differential: OK");
        }

        // Immediate IRQ-mask prefix supports both CPUs, aliasing destination
        // registers and banked IRQ/SVC/FIQ modes. MSR must remain pending.
        for (bool arm7 : {false,true})
        for (bool setMask : {false,true})
        for (unsigned mode : {0x11u,0x12u,0x13u,0x1Fu})
        {
            auto &target=core->interpreter[arm7];
            const uint32_t addr=0x02062000u;
            for (unsigned trial=0;trial<128;++trial)
            {
                const unsigned rd=trial%15, rn=(trial/3)%15;
                uint32_t ops[]={0xE10F0000u|(rn<<12),
                    (setMask?0xE3800080u:0xE3C00080u)|(rn<<16)|(rd<<12),
                    0xE121F000u|rd,0xE1A00000u,0xE1A00000u};
                auto d=Arm7IrqPrefix::decode(ops);
                assert(d.valid && d.immediateOnly && d.setMask==setMask);
                for (unsigned i=0;i<5;i++) core->memory.write<uint32_t>(arm7,addr+i*4,ops[i]);
                uint32_t r[16]={};
                const uint32_t cpsr=(rnd()&0xF0000040u)|0x80u|mode, budget=trial%5;
                CpuBackendAccess::writeCpsr(target,cpsr);
                for (unsigned i=0;i<15;i++) CpuBackendAccess::writeReg(target,i,r[i]=rnd());
                // Recreate the same live state at each possible entry,
                // including when the previous slot ran only MRS.
                for (unsigned entry=0; entry<2; ++entry)
                {
                    assert(Arm7IrqPrefix::entryIndex(ops[entry],ops[entry+1])==int(entry));
                    uint32_t expected[16];
                    std::memcpy(expected,r,sizeof(expected));
                    for (unsigned i=0;i<15;i++) CpuBackendAccess::writeReg(target,i,r[i]);
                    CpuBackendAccess::branchTo(target,addr+entry*4,false);
                    const unsigned n=Arm7IrqPrefix::run(d,expected,cpsr,entry,budget,!arm7);
                    unsigned actual=0;
                    for (unsigned i=0;i<n;++i) actual+=target.runOpcode();
                    const unsigned firstCost=entry==0 && !arm7 ? 2u : 1u;
                    const unsigned want=budget<firstCost?0u:(entry==0 && budget>firstCost?2u:1u);
                    assert(n==want && actual==n+(n && entry==0 && !arm7 ? 1u:0u));
                    assert(actual<=budget && entry+n<=2);
                    assert(CpuBackendAccess::readCpsr(target)==cpsr);
                    assert(CpuBackendAccess::nextInstructionAddress(target)==addr+(entry+n)*4);
                    for (unsigned i=0;i<15;i++) assert(CpuBackendAccess::readReg(target,i)==expected[i]);
                }
                ops[2]^=0x10000u;
                assert(!Arm7IrqPrefix::decode(ops).valid);
            }
            CpuBackendAccess::writeCpsr(target,0x1Fu);
        }
        std::puts("ARM9/ARM7 immediate IRQ-mask prefixes, banks and aliases: OK");

        // Cache maintenance loop uses the interpreter as an oracle, including
        // partial branches and signed wraparound at the comparison.
        {
            assert(!Arm9CacheLoop::isCandidate(0xEE070F90u)); // WFI must stay in interpreter
            for (uint32_t mcr : {0xEE070F35u, 0xEE070F3Eu, 0xEE070F3Au, 0xEE070F3Du, 0xEE070F36u})
            {
            const uint32_t ops[] = {mcr,0xE2800020u,0xE1500001u,0xBAFFFFFBu};
            auto d=Arm9CacheLoop::decode(ops);
            assert(d.valid);
            for (unsigned i=0;i<4;i++) core->memory.write<uint32_t>(0,pc+i*4,ops[i]);
            for (unsigned trial=0;trial<1800;trial++)
            for (unsigned entry=0;entry<4;entry++)
            {
                uint32_t r[16] = {};
                for (unsigned i=0;i<15;i++) r[i]=rnd();
                if (trial%3==0) r[1]=r[0]+(trial%300)*32u;
                if (trial%3==1) { r[0]=0x7FFFFFE0u+(trial&31); r[1]=0x7FFFFFFFu; }
                uint32_t flags=(rnd()&0xF8000000u)|0x1Fu;
                uint32_t next=pc+entry*4u, cycles=0, budget=trial%900;
                CpuBackendAccess::writeCpsr(cpu,flags);
                for (unsigned i=0;i<15;i++) CpuBackendAccess::writeReg(cpu,i,r[i]);
                CpuBackendAccess::branchTo(cpu,next,false);
                const unsigned n=Arm9CacheLoop::runFrom(d,r,flags,pc,entry,next,cycles,budget);
                unsigned actual=0;
                for (unsigned i=0;i<n;i++) actual+=cpu.runOpcode();
                assert(actual==cycles && cycles<=budget);
                assert(next==CpuBackendAccess::nextInstructionAddress(cpu));
                assert(flags==CpuBackendAccess::readCpsr(cpu));
                for (unsigned i=0;i<15;i++) assert(r[i]==CpuBackendAccess::readReg(cpu,i));
            }
            }
            std::puts("ARM9 cache-line walk differential: OK");
        }

        for (bool arm7 : {false,true})
        for (bool thumb : {false,true})
        for (unsigned kind=0;kind<3;kind++)
        for (unsigned entry=0;entry<2;entry++)
        for (unsigned trial=0;trial<300;++trial)
        {
            auto &targetCpu=core->interpreter[arm7];
            const unsigned condition=kind==2 ? trial%14 : 1;
            uint32_t ops[]={kind==0?0xE2900001u:kind==1?0xE2500001u:0xE1500001u,
                0x0AFFFFFDu|(condition<<28)};
            uint16_t top[]={static_cast<uint16_t>(kind==0?0x3001:kind==1?0x3801:0x4288),
                static_cast<uint16_t>(0xD0FDu|(condition<<8))};
            auto loop=thumb?CounterLoop::decode(top,2,pc):CounterLoop::decode(ops,2,pc);
            assert(loop.valid && loop.counted==(kind!=2));
            assert(CounterLoop::isBackBranch(thumb?top[1]:ops[1],thumb));
            if(thumb)
                for(unsigned i=0;i<2;++i) core->memory.write<uint16_t>(arm7,pc+i*2,top[i]);
            else
                for(unsigned i=0;i<2;++i) core->memory.write<uint32_t>(arm7,pc+i*4,ops[i]);
            uint32_t regs[16]={}, flags=(rnd()&0xF8000000u)|0x1Fu|(thumb?0x20:0);
            regs[0]=trial%5==0?0x7FFFFFFFu-(trial%17u):trial%5==1?0x80000000u+(trial%17u):
                trial%5==2?trial%17u:trial%5==3?0u-(trial%17u):rnd();
            regs[1]=trial%4==0?regs[0]:rnd();
            CpuBackendAccess::writeCpsr(targetCpu,flags);
            CpuBackendAccess::writeReg(targetCpu,0,regs[0]);
            CpuBackendAccess::writeReg(targetCpu,1,regs[1]);
            uint32_t next=pc+entry*(thumb?2u:4u),cycles=0,budget=trial%257;
            CpuBackendAccess::branchTo(targetCpu,next,thumb);
            unsigned guest=CounterLoop::runFrom(loop,regs,flags,pc,entry,next,cycles,budget);
            unsigned actual=0;
            for(unsigned i=0;i<guest;++i) actual+=targetCpu.runOpcode();
            assert(cycles==actual && cycles<=budget);
            assert(flags==CpuBackendAccess::readCpsr(targetCpu));
            assert(regs[0]==CpuBackendAccess::readReg(targetCpu,0));
            assert(regs[1]==CpuBackendAccess::readReg(targetCpu,1));
            assert(next==CpuBackendAccess::nextInstructionAddress(targetCpu));
        }
        std::puts("ARM9/ARM7 ARM/Thumb counted loop differential: OK");


        for (bool arm7 : {false, true})
        {
            auto slotFor = [&](uint32_t key) {
                return arm7 ? core->arm7BlockFilterSlot(key) : core->arm9BlockFilterSlot(key);
            };
            uint32_t *slots = arm7 ? core->arm7BlockHotPc : core->arm9BlockHotPc;
            const uint32_t key = 0x02001234;
            const size_t first = slotFor(key);
            uint32_t collision = key + 4;
            while (slotFor(collision) != first) collision += 4;
            slots[first] = key;
            const size_t second = slotFor(collision);
            assert(second != first);
            slots[second] = collision;
            assert(slotFor(key) == first && slotFor(collision) == second);
            auto sampleFor = [&](uint32_t value) {
                return arm7 ? core->arm7HotSampleSlot(value) : core->arm9HotSampleSlot(value);
            };
            uint32_t *samplePc = arm7 ? core->arm7HotSamplePc : core->arm9HotSamplePc;
            uint8_t *sampleScore = arm7 ? core->arm7HotSampleScore : core->arm9HotSampleScore;
            size_t a = sampleFor(key);
            uint32_t other = key + 4;
            while (sampleFor(other) != a) other += 4;
            samplePc[a] = key; sampleScore[a] = 1;
            size_t b = sampleFor(other);
            assert(a != b);
            samplePc[b] = other; sampleScore[b] = 1;
            assert(sampleFor(key)==a && sampleFor(other)==b);
            slots[first] = slots[second] = 0;
        }

        // Known-pipeline commits must match real memory refills on both
        // processors and both modes, including a 4KB page boundary.
        for (unsigned processor = 0; processor < 2; ++processor)
            for (bool thumb : {false, true})
                for (bool crossPage : {false, true})
                {
                    auto &target = core->interpreter[processor];
                    uint32_t width = thumb ? 2u : 4u;
                    uint32_t address = crossPage ? 0x02008000u - width : pc;
                    uint32_t op0 = thumb ? 0x2001u : 0xE3A00001u;
                    uint32_t op1 = thumb ? 0x3002u : 0xE2800002u;
                    if (thumb)
                    {
                        core->memory.write<uint16_t>(processor, address, op0);
                        core->memory.write<uint16_t>(processor, address + width, op1);
                    }
                    else
                    {
                        core->memory.write<uint32_t>(processor, address, op0);
                        core->memory.write<uint32_t>(processor, address + width, op1);
                    }
                    uint32_t regs[16] = {};
                    regs[3] = 0x12345678;
                    uint8_t writes[] = {3};
                    CpuBackendAccess::writeCpsr(target, 0x1Fu);
                    uint32_t cpsr = 0x1Fu | (thumb ? BIT(5) : 0u);
                    assert(CpuBackendAccess::commitBlockStateSparse(target, regs,
                        writes, 1, cpsr, address));
                    assert(CpuBackendAccess::pipelineOpcode(target, 0) == op0);
                    assert(CpuBackendAccess::pipelineOpcode(target, 1) == op1);
                    uint32_t expectedPc = CpuBackendAccess::readReg(target, 15);
                    CpuBackendAccess::branchTo(target, address + 16, !thumb);
                    assert(CpuBackendAccess::commitBlockStateSparseKnownPipeline(
                        target, regs, writes, 1, cpsr, address, op0, op1));
                    assert(CpuBackendAccess::readReg(target, 15) == expectedPc);
                    assert(CpuBackendAccess::nextInstructionAddress(target) == address);
                    assert(CpuBackendAccess::readReg(target, 3) == regs[3]);
                    assert(CpuBackendAccess::readCpsr(target) == cpsr);
                    assert(CpuBackendAccess::pipelineOpcode(target, 0) == op0);
                    assert(CpuBackendAccess::pipelineOpcode(target, 1) == op1);
                }

        // Differential tests using the real NooDS interpreter, not just two
        // copies of the same portable DSP helper implementation.
        const uint32_t dspOps[] = {0xE16F0F11,0xE1020051,0xE1220051,0xE1420051,0xE1620051,
            0xE1003281,0xE10032A1,0xE10032C1,0xE10032E1,0xE1203281,0xE12032C1,
            0xE1430281,0xE14302A1,0xE14302C1,0xE14302E1,
            0xE1600281,0xE16002A1,0xE16002C1,0xE16002E1,0xE12002A1,0xE12002E1};
        for (uint32_t base : dspOps)
            for (unsigned trial = 0; trial < 300; ++trial)
            {
                uint32_t op = (base & 0x0FFFFFFFu) | ((trial%15) << 28);
                auto d = Arm9Dsp::decode(op);
                assert(d.kind != Arm9Dsp::NONE);
                uint32_t regs[16], cpsr = (rnd() & 0xF8000000u) | 0x1F;
                CpuBackendAccess::writeCpsr(cpu, cpsr);
                for (int i=0; i<15; ++i) CpuBackendAccess::writeReg(cpu,i,regs[i]=rnd());
                regs[15] = pc;
                core->memory.write<uint32_t>(0,pc,op);
                CpuBackendAccess::branchTo(cpu,pc,false);
                unsigned cycles = Arm9Dsp::execute(d,regs,cpsr);
                assert(cpu.runOpcode() == static_cast<int>(cycles));
                assert(CpuBackendAccess::readCpsr(cpu) == cpsr);
                for (int i=0;i<15;++i) assert(CpuBackendAccess::readReg(cpu,i)==regs[i]);
            }

        // Register and memory semantics of ARMv5 doubleword and swap ops.
        struct Buffer { uint32_t words[32]; };
        auto rw = [](void *ctx, uint32_t a, uint32_t *v) {
            if (a<ram || a>=ram+128 || (a&3)) return false;
            *v=static_cast<Buffer*>(ctx)->words[(a-ram)/4]; return true;
        };
        auto ww = [](void *ctx, uint32_t a, uint32_t v) {
            if (a<ram || a>=ram+128 || (a&3)) return false;
            static_cast<Buffer*>(ctx)->words[(a-ram)/4]=v; return true;
        };
        auto rb = [](void *ctx, uint32_t a, uint8_t *v) {
            if (a<ram || a>=ram+128) return false;
            *v=reinterpret_cast<uint8_t*>(ctx)[a-ram]; return true;
        };
        auto wb = [](void *ctx, uint32_t a, uint8_t v) {
            if (a<ram || a>=ram+128) return false;
            reinterpret_cast<uint8_t*>(ctx)[a-ram]=v; return true;
        };
        const uint32_t memOps[] = {0xE1C200D8,0xE1C200F8,0xE1E200D8,0xE1E200F8,
            0xE0C200D8,0xE0C200F8,0xE14200D8,0xE14200F8,
            0xE18200D3,0xE18200F3,0xE1020093,0xE1420093};
        for (uint32_t base : memOps)
            for (unsigned trial=0;trial<60;++trial)
            {
                uint32_t op=(base&0x0FFFFFFFu)|((trial%15)<<28);
                auto d=Arm9MemoryOps::decode(op);
                assert(d.kind!=Arm9MemoryOps::NONE);
                uint32_t regs[16]={}, cpsr=(rnd()&0xF8000000u)|0x1F;
                regs[0]=rnd();regs[1]=rnd();regs[2]=ram+32;regs[3]=8;
                CpuBackendAccess::writeCpsr(cpu,cpsr);
                for(int i=0;i<15;++i) CpuBackendAccess::writeReg(cpu,i,regs[i]);
                Buffer buf;
                for(unsigned i=0;i<32;++i)
                    core->memory.write<uint32_t>(0,ram+i*4,buf.words[i]=rnd());
                core->memory.write<uint32_t>(0,pc,op);
                CpuBackendAccess::branchTo(cpu,pc,false);
                unsigned cycles=Arm9MemoryOps::execute(d,regs,cpsr,&buf,rw,ww,rb,wb);
                assert(cycles && cpu.runOpcode()==static_cast<int>(cycles));
                assert(CpuBackendAccess::readCpsr(cpu)==cpsr);
                for(int i=0;i<15;++i) assert(CpuBackendAccess::readReg(cpu,i)==regs[i]);
                for(unsigned i=0;i<32;++i) assert(core->memory.read<uint32_t>(0,ram+i*4)==buf.words[i]);
            }

        for (uint32_t opcode : {0xFA000003u,0xFB000003u,0xFAFFFFFEu,0xFBFFFFFEu})
        {
            CpuBackendAccess::writeCpsr(cpu,0x1Fu);
            core->memory.write<uint32_t>(0,pc,opcode);
            CpuBackendAccess::branchTo(cpu,pc,false);
            assert(cpu.runOpcode()==3);
            assert(CpuBackendAccess::isThumb(cpu));
            assert(CpuBackendAccess::readReg(cpu,14)==pc+4);
            assert(CpuBackendAccess::nextInstructionAddress(cpu)==Arm9Branch::blxTarget(opcode,pc));
        }

        // Actual hot loop: compare each deadline-bounded run with instruction
        // stepping, checking the real copied data, flags, PC and writebacks.
        const uint32_t ops[4]={0xE151000C,0xB8B00004,0xB8A10004,0xBAFFFFFB};
        for(unsigned i=0;i<4;++i) core->memory.write<uint32_t>(0,pc+i*4,ops[i]);
        auto loop=Arm9CopyLoop::decode(ops,4,pc);
        assert(loop.valid);
        for(unsigned budget=0;budget<=72;++budget)
        {
            uint32_t regs[16]={ram,ram+64,0}, cpsr=0x1F, nextPc=pc,cycles=0;
            regs[12]=ram+64+5*4;
            CpuBackendAccess::writeCpsr(cpu,cpsr);
            for(int i=0;i<15;++i) CpuBackendAccess::writeReg(cpu,i,regs[i]);
            CpuBackendAccess::branchTo(cpu,pc,false);
            Buffer buf;
            for(unsigned i=0;i<32;++i)
                core->memory.write<uint32_t>(0,ram+i*4,buf.words[i]=rnd());
            unsigned instructions=Arm9CopyLoop::run(loop,regs,cpsr,pc,nextPc,cycles,budget,16,
                [&](uint32_t a,uint32_t *v){return rw(&buf,a,v);},
                [&](uint32_t a,uint32_t v){return ww(&buf,a,v);},
                [](uint32_t){return false;});
            unsigned actualCycles=0;
            for(unsigned i=0;i<instructions;++i) actualCycles+=cpu.runOpcode();
            assert(actualCycles==cycles && CpuBackendAccess::readCpsr(cpu)==cpsr);
            assert(CpuBackendAccess::nextInstructionAddress(cpu)==nextPc);
            for(int i=0;i<15;++i) assert(CpuBackendAccess::readReg(cpu,i)==regs[i]);
            for(unsigned i=0;i<32;++i) assert(core->memory.read<uint32_t>(0,ram+i*4)==buf.words[i]);
        }
#ifdef NOODS_PS2
        // The hot game loop copies into OAM, not ordinary mapped RAM.
        // Verify mirrored palette/OAM writes participate in rollback.
        for (uint32_t region : {0x05000000u, 0x07000000u})
        {
            assert(core->memory.getDirectWritePage(0, region) == nullptr);
            assert(core->memory.getArm9SmallRegion(region,4) ==
                core->memory.getArm9SmallRegion(region+0x800,4));
            assert(!core->memory.getArm9SmallRegion(region+0x7ff,4));
            core->memory.write<uint32_t>(0,region+0x7fc,0xAABBCCDDu);
            MemoryWriteJournal journal;
            core->memory.beginWriteJournal(&journal, false);
            core->memory.write<uint32_t>(0,region+0xffc,0x12345678u);
            core->memory.write<uint16_t>(0,region+0x7fe,0x9999u);
            core->memory.endWriteJournal(&journal);
            assert(journal.count==2 && !journal.overflow);
            assert(core->memory.read<uint32_t>(0,region+0x7fc)==0x99995678u);
            core->memory.rollbackWriteJournal(journal);
            assert(core->memory.read<uint32_t>(0,region+0xffc)==0xAABBCCDDu);
        }
        // TCM mapping and load mode have priority over special-region
        // pointers, including rollback of a write-only TCM mapping.
        {
            constexpr uint32_t addr=0x05000000u;
            const uint32_t oldCtrl=core->cp15.read(1,0,0), oldDtcm=core->cp15.read(9,1,0);
            core->cp15.write(1,0,0,oldCtrl & ~(1u<<16));
            core->memory.write<uint32_t>(0,addr,0x12345678u);
            core->cp15.write(9,1,0,addr|0xAu);
            core->cp15.write(1,0,0,(oldCtrl|(1u<<16))&~(1u<<17));
            assert(!core->memory.getArm9SmallRegion(addr,4));
            assert(!core->memory.getArm9SmallRegion(addr,4,true));
            core->memory.write<uint32_t>(0,addr,0xCAFEBABEu);
            assert(core->memory.read<uint32_t>(0,addr)==0xCAFEBABEu);
            assert(core->memory.fetch<uint32_t>(0,addr)==0xCAFEBABEu);
            core->cp15.write(1,0,0,oldCtrl|(3u<<16));
            assert(core->memory.getArm9SmallRegion(addr,4));
            assert(!core->memory.getArm9SmallRegion(addr,4,true));
            assert(core->memory.read<uint32_t>(0,addr)==0x12345678u);
            assert(core->memory.fetch<uint32_t>(0,addr)==0x12345678u);
            MemoryWriteJournal journal;
            core->memory.beginWriteJournal(&journal,false);
            core->memory.write<uint32_t>(0,addr,0x55667788u);
            core->memory.endWriteJournal(&journal);
            core->memory.rollbackWriteJournal(journal);
            core->cp15.write(1,0,0,(oldCtrl|(1u<<16))&~(1u<<17));
            assert(core->memory.read<uint32_t>(0,addr)==0xCAFEBABEu);
            assert(core->memory.fetch<uint32_t>(0,addr)==0xCAFEBABEu);
            core->cp15.write(1,0,0,oldCtrl&~(1u<<16));
            assert(core->memory.read<uint32_t>(0,addr)==0x12345678u);
            assert(core->memory.fetch<uint32_t>(0,addr)==0x12345678u);
            core->cp15.write(9,1,0,oldDtcm);
            core->cp15.write(1,0,0,oldCtrl);
        }
        uint32_t regs[16]={ram,0x070003D0u,0}, cpsr=0x1F, next=pc, cycles=0;
        regs[12]=regs[1]+20;
        CpuBackendAccess::writeCpsr(cpu,cpsr);
        for(int i=0;i<15;++i) CpuBackendAccess::writeReg(cpu,i,regs[i]);
        CpuBackendAccess::branchTo(cpu,pc,false);
        uint32_t copy[5];
        for(unsigned i=0;i<5;++i) core->memory.write<uint32_t>(0,ram+i*4,copy[i]=rnd());
        MemoryWriteJournal journal;
        core->memory.beginWriteJournal(&journal,false);
        for(unsigned i=0;i<24;++i) cycles+=cpu.runOpcode();
        core->memory.endWriteJournal(&journal);
        assert(journal.count==5 && cycles==44);
        for(unsigned i=0;i<5;++i) assert(core->memory.read<uint32_t>(0,0x070003D0u+i*4)==copy[i]);
        core->memory.rollbackWriteJournal(journal);
#endif
        // Reproduce the hardware self-test regression with distinct bytes
        // on both sides of an odd address; compare the shared signed helper
        // to the real ARM9 and ARM7 interpreters.
        for (unsigned cpuId = 0; cpuId < 2; ++cpuId)
        {
            auto &c = core->interpreter[cpuId];
            for (unsigned i = 0; i < 512; ++i)
            {
                uint16_t half = static_cast<uint16_t>(rnd());
                core->memory.write<uint16_t>(cpuId, ram, half);
                core->memory.write<uint8_t>(cpuId, ram+2, static_cast<uint8_t>(rnd()));
                for (unsigned odd = 0; odd < 2; ++odd)
                {
                    CpuBackendAccess::writeCpsr(c, 0x1F);
                    CpuBackendAccess::writeReg(c, 0, ram+odd);
                    core->memory.write<uint32_t>(cpuId, pc, 0xE1D010F0u);
                    CpuBackendAccess::branchTo(c, pc, false);
                    assert(c.runOpcode() == (cpuId ? 3 : 1));
                    assert(CpuBackendAccess::readReg(c, 1) ==
                        Ps2ArmAlu::signedHalfwordValue(half, ram+odd, cpuId != 0));
                }
            }
        }

        // ARM7 SWP/SWPB direct RAM, all valid condition codes and exact cycles.
        auto &cpu7 = core->interpreter[1];
        for (uint32_t base : {0xE1020093u, 0xE1420093u})
            for (unsigned trial=0; trial<300; ++trial)
            {
                uint32_t op = (base & 0x0FFFFFFFu) | ((trial%15)<<28);
                auto d=Arm9MemoryOps::decode(op,true);
                assert(d.kind == Arm9MemoryOps::SWP || d.kind == Arm9MemoryOps::SWPB);
                uint32_t r[16]={}, cpsr=(rnd()&0xF8000000u)|0x1F;
                r[2]=ram+32; r[3]=rnd();
                CpuBackendAccess::writeCpsr(cpu7,cpsr);
                for(int i=0;i<15;++i) CpuBackendAccess::writeReg(cpu7,i,r[i]);
                Buffer buf;
                for(unsigned i=0;i<32;++i)
                    core->memory.write<uint32_t>(1,ram+i*4,buf.words[i]=rnd());
                core->memory.write<uint32_t>(1,pc,op);
                CpuBackendAccess::branchTo(cpu7,pc,false);
                unsigned cycles=Arm9MemoryOps::execute(d,r,cpsr,&buf,rw,ww,rb,wb,true);
                assert(cycles && cpu7.runOpcode()==static_cast<int>(cycles));
                for(int i=0;i<15;++i) assert(CpuBackendAccess::readReg(cpu7,i)==r[i]);
                for(unsigned i=0;i<32;++i) assert(core->memory.read<uint32_t>(1,ram+i*4)==buf.words[i]);
            }
        assert(Arm9MemoryOps::decode(0xE1C200D8u,true).kind == Arm9MemoryOps::NONE);

#ifdef NOODS_PS2
        // Actual ARM7-only WRAM, with ARM and Thumb scalar/multi stores.
        // The old differential gate opened the ARM9 journal and would
        // leave these writes behind. Verify exact address, width, order
        // and restoration through the ARM7 memory map.
        constexpr uint32_t wram=0x03800100u;
        assert(core->memory.getDirectWritePage(1,wram));
        const uint32_t armStores[]={0xE5801000u,0xE5C01000u,0xE1C010B0u,0xE8A00006u};
        const uint16_t thumbStores[]={0x6001u,0x7001u,0x8001u,0xC006u};
        const unsigned sizes[]={4,1,2,4};
        for (unsigned thumb=0;thumb<2;++thumb)
            for (unsigned i=0;i<4;++i)
            {
                core->memory.write<uint32_t>(1,wram,0x11223344u);
                core->memory.write<uint32_t>(1,wram+4,0x55667788u);
                CpuBackendAccess::writeCpsr(cpu7,0x1F);
                CpuBackendAccess::writeReg(cpu7,0,wram);
                CpuBackendAccess::writeReg(cpu7,1,0xAABBCCDDu);
                CpuBackendAccess::writeReg(cpu7,2,0x10203040u);
                if(thumb)
                {
                    Ps2Thumb::Decoded d;
                    assert(Ps2Thumb::decode(thumbStores[i],pc,&d) && d.kind==Ps2Thumb::ARM_STORE);
                    core->memory.write<uint16_t>(1,pc,thumbStores[i]);
                }
                else core->memory.write<uint32_t>(1,pc,armStores[i]);
                CpuBackendAccess::branchTo(cpu7,pc,thumb != 0);
                MemoryWriteJournal journal;
                core->memory.beginWriteJournal(&journal,true);
                assert(cpu7.runOpcode()>0);
                core->memory.endWriteJournal(&journal);
                assert(!journal.overflow && journal.count==(i==3 ? 2u : 1u));
                assert(journal.entries[0].address==wram && journal.entries[0].size==sizes[i]);
                if(i==3)
                    assert(journal.entries[1].address==wram+4 && journal.entries[1].after==0x10203040u);
                core->memory.rollbackWriteJournal(journal);
                assert(core->memory.read<uint32_t>(1,wram)==0x11223344u);
                assert(core->memory.read<uint32_t>(1,wram+4)==0x55667788u);
            }
#endif
        std::puts("ARM7 signed loads, SWP and transactional ARM/Thumb stores: OK");
        std::puts("ARM9 opcode/loop differential: OK");
    }

    int fakeDeferredRunner(void *context, Interpreter &, uint32_t, uint32_t *instructions)
    {
        ++*static_cast<unsigned *>(context);
        *instructions = 0;
        return ARM9_BLOCK_RUNNER_FRAME_DEFER;
    }

    void testIdlePairBatching()
    {
        // Compare exact arithmetic to the scalar scheduler's branch starts.
        for (unsigned trial=0;trial<12000;++trial)
        {
            const uint32_t now=rnd()%10000, deadline=now+1+rnd()%500;
            const uint32_t due=now > 12 ? now-12+rnd()%32 : now+rnd()%32;
            const uint32_t period=(trial&1)?3:6;
            uint32_t next=0,count=0,ref=due,refCount=0;
            while (std::max(now,ref)<deadline)
            {
                ref=std::max(now,ref)+period;
                ++refCount;
            }
            assert(coreIdleBranchSlots(now,deadline,due,period,next,count));
            assert(next==ref && count==refCount);
        }
        uint32_t next=0,count=0;
        assert(!coreIdleBranchSlots(0,0xFFFFFFFFu,0,6,next,count));
        const auto b9=fixture(0x1000,true), b7=fixture(0x4000,true), fw=fixture(0x40000,false);
        Settings::setBios9Path(b9); Settings::setBios7Path(b7); Settings::setFirmwarePath(fw);
        Settings::setThreaded2D(0); Settings::setThreaded3D(0);
        auto makeCore=[&](bool enabled) {
            std::unique_ptr<Core> c(new Core());
            c->setSyncQuantum(0);
            c->setIdlePairBatching(enabled);
            c->setProfileEnabled(true);
            for(unsigned i=0;i<2;++i)
            {
                const uint32_t pc=0x02008000+i*0x1000;
                c->memory.write<uint32_t>(i,pc,0xEAFFFFFEu);
                c->memory.write<uint32_t>(i,pc+4,0xE1A00000u);
                c->memory.write<uint32_t>(i,pc+8,0xE1A00000u);
                CpuBackendAccess::branchTo(c->interpreter[i],pc,false);
            }
            return c;
        };
        auto scalar=makeCore(false), fast=makeCore(true);
        // Reject stale prefetched opcodes, Thumb, and nonzero quantum.
        fast->memory.write<uint32_t>(0,0x02008004,0xE2800001u);
        assert(!fast->tryIdlePairUntil(fast->globalCycles+12));
        fast->memory.write<uint32_t>(0,0x02008004,0xE1A00000u);
        fast->setSyncQuantum(1);
        assert(!fast->tryIdlePairUntil(fast->globalCycles+12));
        fast->setSyncQuantum(0);
        CpuBackendAccess::branchTo(fast->interpreter[0],0x02008000,true);
        assert(!fast->tryIdlePairUntil(fast->globalCycles+12));
        CpuBackendAccess::branchTo(fast->interpreter[0],0x02008000,false);
        // Only one CPU is active: the halted CPU's pipeline and deadline
        // stay untouched until a scheduled wake. Compare both directions,
        // with the sleeping CPU's prefetched word deliberately stale.
        for(unsigned sleeping=0;sleeping<2;++sleeping)
        {
            auto a=makeCore(false), b=makeCore(true);
            for(auto *c:{a.get(),b.get()})
            {
                c->interpreter[sleeping].halt(0);
                c->memory.write<uint32_t>(sleeping,0x02008004+sleeping*0x1000,0xE2800001u);
            }
            a->runNdsFrame(); b->runNdsFrame();
            assert(a->globalCycles==b->globalCycles);
            assert(a->arm9Cycles==b->arm9Cycles && a->arm7Cycles==b->arm7Cycles);
            assert(a->getRunProfile().arm9Opcodes==b->getRunProfile().arm9Opcodes);
            assert(a->getRunProfile().arm7Opcodes==b->getRunProfile().arm7Opcodes);
            assert((sleeping?b->getRunProfile().arm7IdleBranches:b->getRunProfile().arm9IdleBranches)==0);
            assert((sleeping?b->getRunProfile().arm9IdleBranches:b->getRunProfile().arm7IdleBranches)>0);
            auto wake=[sleeping](Core &c) {
                // Restore the sleeping CPU's live code before waking it.
                c.memory.write<uint32_t>(sleeping,0x02008004+sleeping*0x1000,0xE1A00000u);
                c.interpreter[sleeping].unhalt(0);
            };
            std::function<void()> wa=[&]{wake(*a);},wb=[&]{wake(*b);};
            a->schedule(Task(&wa,37,TASK_PROFILE_OTHER));
            b->schedule(Task(&wb,37,TASK_PROFILE_OTHER));
            a->runNdsFrame(); b->runNdsFrame();
            assert(a->globalCycles==b->globalCycles);
            assert(a->arm9Cycles==b->arm9Cycles && a->arm7Cycles==b->arm7Cycles);
            assert(a->getRunProfile().taskExecutions==b->getRunProfile().taskExecutions);
            assert(a->getRunProfile().arm9Opcodes==b->getRunProfile().arm9Opcodes);
            assert(a->getRunProfile().arm7Opcodes==b->getRunProfile().arm7Opcodes);
            for(unsigned cpu=0;cpu<2;++cpu)
            {
                auto &ia=a->interpreter[cpu], &ib=b->interpreter[cpu];
                assert(CpuBackendAccess::readCpsr(ia)==CpuBackendAccess::readCpsr(ib));
                for(unsigned i=0;i<16;++i)
                    assert(CpuBackendAccess::readReg(ia,i)==CpuBackendAccess::readReg(ib,i));
                for(unsigned i=0;i<2;++i)
                    assert(CpuBackendAccess::pipelineOpcode(ia,i)==CpuBackendAccess::pipelineOpcode(ib,i));
                assert(ia.getProfile().instructions==ib.getProfile().instructions);
            }
        }
        unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());
        // During the second frame a scheduled event replaces the idle
        // opcodes. The old prefetched branch may execute once as usual,
        // then MOV must run before the CPUs can batch the new self-loop.
        auto mutate = [](Core &c) {
            for(unsigned i=0;i<2;++i)
            {
                const uint32_t pc=0x02008000+i*0x1000;
                c.memory.write<uint32_t>(i,pc,0xE3A00007u); // MOV r0,#7
                c.memory.write<uint32_t>(i,pc+4,0xEAFFFFFEu);
            }
        };
        std::function<void()> scalarEvent=[&]{ mutate(*scalar); };
        std::function<void()> fastEvent=[&]{ mutate(*fast); };
        for(unsigned frame=0;frame<2;++frame)
        {
            if(frame==1)
            {
                scalar->schedule(Task(&scalarEvent,127,TASK_PROFILE_OTHER));
                fast->schedule(Task(&fastEvent,127,TASK_PROFILE_OTHER));
            }
            scalar->runNdsFrame(); fast->runNdsFrame();
            assert(fast->globalCycles==scalar->globalCycles);
            assert(fast->arm9Cycles==scalar->arm9Cycles && fast->arm7Cycles==scalar->arm7Cycles);
            assert(fast->frameCycles==scalar->frameCycles);
            assert(fast->getRunProfile().arm9Opcodes==scalar->getRunProfile().arm9Opcodes);
            assert(fast->getRunProfile().arm7Opcodes==scalar->getRunProfile().arm7Opcodes);
            assert(fast->getRunProfile().taskExecutions==scalar->getRunProfile().taskExecutions);
            assert(fast->getRunProfile().arm9IdleBranches>0 && fast->getRunProfile().arm7IdleBranches>0);
            for(unsigned cpu=0;cpu<2;++cpu)
            {
                auto &a=scalar->interpreter[cpu]; auto &b=fast->interpreter[cpu];
                assert(CpuBackendAccess::readCpsr(a)==CpuBackendAccess::readCpsr(b));
                for(int reg=0;reg<16;++reg)
                    assert(CpuBackendAccess::readReg(a,reg)==CpuBackendAccess::readReg(b,reg));
                for(int i=0;i<2;++i)
                    assert(CpuBackendAccess::pipelineOpcode(a,i)==CpuBackendAccess::pipelineOpcode(b,i));
                assert(a.getProfile().instructions==b.getProfile().instructions);
                if(frame==1) assert(CpuBackendAccess::readReg(b,0)==7);
            }
        }
        std::puts("Exact dual/single ARM idle branches preserve event deadlines and CPU state: OK");
    }

    void testFrameDeferred()
    {
        const auto b9 = fixture(0x1000, true), b7 = fixture(0x4000, true), fw = fixture(0x40000, false);
        Settings::setBios9Path(b9); Settings::setBios7Path(b7); Settings::setFirmwarePath(fw);
        Settings::setThreaded2D(0); Settings::setThreaded3D(0);
        std::unique_ptr<Core> core(new Core());
        unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());
        core->setSyncQuantum(16);
        unsigned calls[2] = {};
        uint32_t key9, key7;
        // ARM7 BIOS starts at address zero; use shared RAM to avoid the
        // hot filter's zero sentinel.
        key9 = 0x02008000; key7 = 0x02009000;
        core->memory.write<uint32_t>(0, key9, 0xEAFFFFFEu);
        core->memory.write<uint32_t>(1, key7, 0xEAFFFFFEu);
        CpuBackendAccess::branchTo(core->interpreter[0], key9, false);
        CpuBackendAccess::branchTo(core->interpreter[1], key7, false);
        core->addArm9BlockHotPcs(&key9, 1);
        core->addArm7BlockHotPcs(&key7, 1);
        core->setArm9BlockRunner(&calls[0], fakeDeferredRunner);
        core->setArm7BlockRunner(&calls[1], fakeDeferredRunner);
        for (unsigned frame = 1; frame <= 2; ++frame)
        {
            core->runNdsFrame();
            assert(calls[0] == frame && calls[1] == frame);
            assert(core->arm9BlockHotPc[core->arm9BlockFilterSlot(key9)] == key9);
            assert(core->arm7BlockHotPc[core->arm7BlockFilterSlot(key7)] == key7);
        }
        std::puts("ARM9/ARM7 compile quota preserves hot PCs across frames: OK");
    }

    struct ShortBudgetContext
    {
        unsigned calls = 0;
        uint32_t expectedBudget = 2;
    };

    int shortBudgetRunner(void *opaque, Interpreter &cpu, uint32_t budget,
        uint32_t *instructions)
    {
        auto &ctx=*static_cast<ShortBudgetContext *>(opaque);
        assert(budget == ctx.expectedBudget);
        ++ctx.calls;
        cpu.halt(2);
        *instructions=1;
        return 1;
    }

    void testShortBudgetReoffers()
    {
        // Start precisely at the test suffix, with an obsolete large
        // minimum and only two cycles before a scheduled event. Test
        // a live poll on both CPUs, a cache-walk suffix on ARM9, and an
        // unrelated/mutated signature that must not bypass the filter.
        for (unsigned scenario=0;scenario<4;++scenario)
        {
            const bool arm7=scenario==1;
            const bool cache=scenario==2;
            const bool valid=scenario!=3;
            const auto b9=fixture(0x1000,true), b7=fixture(0x4000,true),
                fw=fixture(0x40000,false);
            Settings::setBios9Path(b9); Settings::setBios7Path(b7);
            Settings::setFirmwarePath(fw); Settings::setThreaded2D(0);
            Settings::setThreaded3D(0);
            std::unique_ptr<Core> core(new Core());
            unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());
            core->setSyncQuantum(0);
            core->setProfileEnabled(true);
            core->interpreter[!arm7].halt(2);
            const uint32_t base=0x0200D000u;
            const uint32_t poll[]={valid?0xE1D123B6u:0xE1A02000u,
                0xE0122000u,0x1AFFFFFCu,0xE1A00000u,0xE1A00000u,0xE1A00000u};
            const uint32_t walk[]={0xEE070F3Au,0xE2800020u,0xE1500001u,
                0xBAFFFFFBu,0xE1A00000u,0xE1A00000u};
            for(unsigned i=0;i<6;++i) core->memory.write<uint32_t>(arm7,base+i*4,
                cache?walk[i]:poll[i]);
            const uint32_t pc=base+(cache?8u:4u);
            CpuBackendAccess::branchTo(core->interpreter[arm7],pc,false);
            ShortBudgetContext ctx;
            if (arm7)
            {
                core->addArm7BlockHotPcs(&pc,1);
                const size_t slot=core->arm7BlockFilterSlot(pc);
                core->arm7BlockMinCycles[slot]=100;
                core->arm7BudgetRefreshSlot=(slot+1)&15u;
                core->setArm7BlockRunner(&ctx,shortBudgetRunner,2);
            }
            else
            {
                core->addArm9BlockHotPcs(&pc,1);
                const size_t slot=core->arm9BlockFilterSlot(pc);
                core->arm9BlockMinCycles[slot]=100;
                core->arm9BudgetRefreshSlot=(slot+1)&15u;
                core->setArm9BlockRunner(&ctx,shortBudgetRunner,2);
            }
            const uint32_t deadline=arm7?4u:2u;
            bool eventRan=false;
            std::function<void()> event=[&] {
                assert(core->globalCycles==deadline);
                eventRan=true;
                core->interpreter[arm7].halt(2);
            };
            core->schedule(Task(&event,deadline));
            core->runNdsFrame();
            assert(eventRan && ctx.calls==unsigned(valid));
            const auto &p=core->getRunProfile();
            assert((arm7?p.arm7ShortBudgetReoffers:p.arm9ShortBudgetReoffers)==unsigned(valid));
        }
        std::puts("Live poll/cache suffix reoffers preserve scheduler deadlines: OK");
    }

    struct RescheduleCtx
    {
        Core *core;
        bool arm7;
        unsigned calls = 0;
        uint32_t firstCycle = 0;
        bool eventRan = false;
        std::function<void()> event;
    };

    int rescheduleRunner(void *opaque, Interpreter &cpu, uint32_t budget,
        uint32_t *instructions)
    {
        auto &ctx = *static_cast<RescheduleCtx *>(opaque);
        ++ctx.calls;
        if (ctx.calls == 1)
        {
            assert(budget >= 1);
            ctx.firstCycle = ctx.core->globalCycles;
            // Tighten the task deadline after the first block. A second
            // native block at the same scheduler timestamp would cross it.
            ctx.core->schedule(Task(&ctx.event, ctx.arm7 ? 2u : 1u));
            *instructions = 1;
            return 1;
        }
        assert(ctx.eventRan);
        // A subsequent native block halts this CPU. It must not be chained.
        if (ctx.calls == 2)
        {
            cpu.halt(2);
            *instructions = 1;
            return 1;
        }
        assert(false && "Chained block executed a halted CPU");
        return 0;
    }

    void testRescheduledChain()
    {
        for (bool arm7 : {false, true})
        {
            const auto b9 = fixture(0x1000, true), b7 = fixture(0x4000, true),
                fw = fixture(0x40000, false);
            Settings::setBios9Path(b9); Settings::setBios7Path(b7); Settings::setFirmwarePath(fw);
            Settings::setThreaded2D(0); Settings::setThreaded3D(0);
            std::unique_ptr<Core> core(new Core());
            unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());
            core->setSyncQuantum(0);
            RescheduleCtx ctx;
            ctx.core = core.get();
            ctx.arm7 = arm7;
            ctx.event = [&] {
                assert(core->globalCycles == ctx.firstCycle + (arm7 ? 2u : 1u));
                ctx.eventRan = true;
            };
            core->interpreter[!arm7].halt(2);
            const uint32_t pc = 0x0200B000u;
            core->memory.write<uint32_t>(arm7, pc, 0xEAFFFFFEu);
            CpuBackendAccess::branchTo(core->interpreter[arm7], pc, false);
            if (arm7)
            {
                core->addArm7BlockHotPcs(&pc, 1);
                core->setArm7BlockRunner(&ctx, rescheduleRunner);
            }
            else
            {
                core->addArm9BlockHotPcs(&pc, 1);
                core->setArm9BlockRunner(&ctx, rescheduleRunner);
            }
            core->runNdsFrame();
            assert(ctx.eventRan && ctx.calls == 2);
        }
        std::puts("ARM9/ARM7 chaining observes newly scheduled events and halts: OK");
    }

    Ctx runFrame(uint32_t quantum, uint8_t minimum = 1)
    {
        const std::string b9 = fixture(0x1000, true), b7 = fixture(0x4000, true), fw = fixture(0x40000, false);
        Settings::setBios9Path(b9); Settings::setBios7Path(b7); Settings::setFirmwarePath(fw);
        Settings::setThreaded2D(0); Settings::setThreaded3D(0);
        std::unique_ptr<Core> core(new Core());
        unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());

        Ctx ctx = {core.get(), quantum, 0, 0, 0, 0, false, minimum};
        core->setSyncQuantum(quantum);
        assert(core->getSyncQuantum() == quantum);

        // Make the current ARM9 PC a hot block entry. The fake runner never
        // moves the PC, so every scheduler visit offers the same block.
        const uint32_t key = core->arm9BlockKey(
            CpuBackendAccess::nextInstructionAddress(core->interpreter[0]),
            CpuBackendAccess::isThumb(core->interpreter[0]));
        const size_t slot = core->arm9BlockFilterSlot(key);
        core->arm9BlockHotPc[slot] = key;
        core->arm9BlockMinCycles[slot] = 1;
        core->arm9BlockHotCount = 1;
        core->setArm9BlockRunner(&ctx, fakeRunner, minimum);

        core->runNdsFrame();
        return ctx;
    }
}

int main()
{
    static_assert(alignof(Core) <= alignof(std::max_align_t),
        "Core must be safe to allocate via ordinary C++11 new");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testPureFunction();
    testIdlePairBatching();
    testArm9Instructions();
    testFrameDeferred();
    testShortBudgetReoffers();
    testRescheduledChain();

    Ctx base = runFrame(0);
    assert(!base.violation);
    assert(base.calls > 0);
    assert(base.ahead == 0); // Original lockstep: never beyond the ARM7 deadline

    for (uint8_t minimum : {2, 3, 7})
    for (uint32_t quantum : {0u, 1u, 64u})
    {
        Ctx ctx=runFrame(quantum,minimum);
        assert(!ctx.violation);
        if (!quantum) assert(ctx.ahead==0);
    }
    std::puts("Minimum native budget respects CPU and task deadlines: OK");

    long aheadTotal = 0;
    const uint32_t quanta[] = {1, 16, 64, 1000};
    for (int q = 0; q < 4; q++)
    {
        Ctx ctx = runFrame(quanta[q]);
        assert(!ctx.violation);
        assert(ctx.cycles >= base.cycles); // At least as much time runs inside native blocks
        aheadTotal += ctx.ahead;
        printf("quantum %4u: block offers=%ld, cycles in blocks=%ld, beyond ARM7 deadline=%ld\n",
            quanta[q], ctx.calls, ctx.cycles, ctx.ahead);
    }
    printf("quantum    0: block offers=%ld, cycles in blocks=%ld, beyond ARM7 deadline=%ld\n",
        base.calls, base.cycles, base.ahead);

    // The knob must actually do something when the ARM7 is active
    if (base.withArm7Running > 0)
        assert(aheadTotal > 0);
    printf("core_budget_test: OK\n");
    return 0;
}
