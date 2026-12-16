/*
    Copyright 2019-2021 Hydr8gon

    This file is part of NooDS.

    NooDS is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    NooDS is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with NooDS. If not, see <https://www.gnu.org/licenses/>.
*/

#include <algorithm>
#include <cstring>
#include <ctime>
#include <thread>

#include "core.h"
#include "cpu_backend.h"
#include "settings.h"

#ifdef NOODS_PS2
#include "ps2/arm9_poll_loop.h"
#include "ps2/arm9_cache_loop.h"

// The filter's learned minimum may describe a larger old native block or
// a previously taken branch. Offer verified short-loop candidates again
// only within the unchanged scheduler budget. The backend still checks
// full code, RAM mapping, flags, and event safety before committing.
static bool shortLoopBudgetFits(const Interpreter &cpu, uint32_t pc,
    bool thumb, bool arm7, uint32_t budget, uint32_t runnerMinimum, uint32_t quantum)
{
    if (thumb || quantum || budget < runnerMinimum || budget < 2u) return false;
    const uint32_t op = CpuBackendAccess::pipelineOpcode(cpu, 0);
    const uint32_t next = CpuBackendAccess::pipelineOpcode(cpu, 1);
    const unsigned region = pc >> 24;
    if (region == 2 || (arm7 && region == 3))
    {
        const int entry = Arm9PollLoop::directEntry(op, next);
        if (entry >= 0)
        {
            if (budget < Arm9PollLoop::candidateMinimumCycles(entry, op,
                CpuBackendAccess::readCpsr(cpu), arm7)) return false;
            const uint32_t base = pc - static_cast<unsigned>(entry) * 4u;
            if ((base >> 12) != (pc >> 12) || (base & 0xFFFu) > 0xFE8u)
                return false;
            auto &memory = CpuBackendAccess::getCore(cpu)->memory;
            const uint8_t *page = memory.getDirectReadPageCached(arm7, pc);
            if (!page) return false;
            uint32_t ops[5];
            std::memcpy(ops, page + (base & 0xFFFu), sizeof(ops));
            if (ops[entry] != op || ops[entry + 1] != next) return false;
            auto d = Arm9PollLoop::decode(ops, 3, base);
            if (!d.valid) return false;
            // A load entry alone must have a side-effect-free RAM source;
            // a pending test/branch may execute without another load.
            if (entry == 0)
            {
                const uint32_t value = CpuBackendAccess::readReg(cpu, d.base);
                const uint32_t address = d.add ? value + d.offset : value - d.offset;
                const unsigned dataRegion = address >> 24;
                if (dataRegion != 2 && !(arm7 && dataRegion == 3)) return false;
                if (!memory.getDirectReadPageCached(arm7, address)) return false;
            }
            return true;
        }
    }
    if (!arm7)
    {
        const int entry = Arm9CacheLoop::entryIndex(op, next);
        if (entry >= 0 && budget >= Arm9CacheLoop::minimumEntryCycles(
            static_cast<unsigned>(entry), CpuBackendAccess::readCpsr(cpu)))
        {
            const uint32_t base = pc - static_cast<unsigned>(entry) * 4u;
            if ((base >> 12) != (pc >> 12) || (base & 0xFFFu) > 0xFE8u)
                return false;
            const uint8_t *page = CpuBackendAccess::getCore(cpu)->memory.getDirectReadPageCached(0, pc);
            if (!page) return false;
            uint32_t ops[6];
            std::memcpy(ops, page + (base & 0xFFFu), sizeof(ops));
            return ops[entry] == op && ops[entry + 1] == next &&
                Arm9CacheLoop::decode(ops).valid;
        }
    }
    return false;
}
#endif

Core::Core(std::string ndsPath, std::string gbaPath, std::string ndsSavePath):
    cartridgeNds(this),
    cartridgeGba(this),
    cp15(this),
    divSqrt(this),
    dldi(this),
    dma { Dma(this, 0), Dma(this, 1) },
    gpu(this),
    gpu2D { Gpu2D(this, 0), Gpu2D(this, 1) },
    gpu3D(this),
    gpu3DRenderer(this),
    input(this),
    interpreter { Interpreter(this, 0), Interpreter(this, 1) },
    ipc(this),
    memory(this),
    rtc(this),
    spi(this),
    spu(this),
    timers { Timers(this, 0), Timers(this, 1) },
    wifi(this)
{
    // Schedule initial tasks for NDS mode
    resetCyclesTask = std::bind(&Core::resetCycles, this);
    schedule(Task(&resetCyclesTask, 0x7FFFFFFF, TASK_PROFILE_CORE));
    gpu.scheduleInit();
    spu.scheduleInit();

    // Load the NDS BIOS and firmware unless directly booting a GBA ROM
    if (ndsPath != "" || gbaPath == "" || !Settings::getDirectBoot())
    {
        memory.loadBios();
        spi.loadFirmware();
    }

    // Initialize the memory and CPUs
    memory.updateMap9(0x00000000, 0xFFFFFFFF);
    memory.updateMap7(0x00000000, 0xFFFFFFFF);
    interpreter[0].init();
    interpreter[1].init();

    if (gbaPath != "")
    {
        // Load the GBA BIOS unless directly booting an NDS ROM
        if (ndsPath == "" || !Settings::getDirectBoot())
            memory.loadGbaBios();

        // Load a GBA ROM
        cartridgeGba.loadRom(gbaPath);

        // Enable GBA mode right away if direct boot is enabled
        if (ndsPath == "" && Settings::getDirectBoot())
        {
            memory.write<uint16_t>(0, 0x4000304, 0x8003); // POWCNT1
            enterGbaMode();
        }
    }

    if (ndsPath != "")
    {
        // Load an NDS ROM, optionally keeping its save on a writable device.
        cartridgeNds.setSavePath(ndsSavePath);
        cartridgeNds.loadRom(ndsPath);

        // Prepare to boot the NDS ROM directly if direct boot is enabled
        if (Settings::getDirectBoot())
        {
            // Set some registers as the BIOS/firmware would
            cp15.write(1, 0, 0, 0x0005707D); // CP15 Control
            cp15.write(9, 1, 0, 0x0300000A); // Data TCM base/size
            cp15.write(9, 1, 1, 0x00000020); // Instruction TCM size
            memory.write<uint8_t>(0,  0x4000247,   0x03); // WRAMCNT
            memory.write<uint8_t>(0,  0x4000300,   0x01); // POSTFLG (ARM9)
            memory.write<uint8_t>(1,  0x4000300,   0x01); // POSTFLG (ARM7)
            memory.write<uint16_t>(0, 0x4000304, 0x0001); // POWCNT1
            memory.write<uint16_t>(1, 0x4000504, 0x0200); // SOUNDBIAS

            // Set some memory values as the BIOS/firmware would
            memory.write<uint32_t>(0, 0x27FF800, 0x00001FC2); // Chip ID 1
            memory.write<uint32_t>(0, 0x27FF804, 0x00001FC2); // Chip ID 2
            memory.write<uint16_t>(0, 0x27FF850,     0x5835); // ARM7 BIOS CRC
            memory.write<uint16_t>(0, 0x27FF880,     0x0007); // Message from ARM9 to ARM7
            memory.write<uint16_t>(0, 0x27FF884,     0x0006); // ARM7 boot task
            memory.write<uint32_t>(0, 0x27FFC00, 0x00001FC2); // Copy of chip ID 1
            memory.write<uint32_t>(0, 0x27FFC04, 0x00001FC2); // Copy of chip ID 2
            memory.write<uint16_t>(0, 0x27FFC10,     0x5835); // Copy of ARM7 BIOS CRC
            memory.write<uint16_t>(0, 0x27FFC40,     0x0001); // Boot indicator

            cartridgeNds.directBoot();
            interpreter[0].directBoot();
            interpreter[1].directBoot();
            spi.directBoot();
        }
    }
}

void Core::resetCycles()
{
    // Reset the global cycle count periodically to prevent overflow
    tasks.forEachPending([&](Task &task)
    {
        task.cycles -= globalCycles;
    });
    arm9Cycles -= std::min(globalCycles, arm9Cycles);
    arm7Cycles -= std::min(globalCycles, arm7Cycles);
    timers[0].resetCycles();
    timers[1].resetCycles();
    spu.resetCycles(globalCycles);
    globalCycles -= globalCycles;
    schedule(Task(&resetCyclesTask, 0x7FFFFFFF, TASK_PROFILE_CORE));
}

void Core::runGbaFrame()
{
    // Run a frame in GBA mode
    while (frameCycles < 228 * 308 * 4) // 228 scanlines, 308 dots, 4 ARM7 cycles
    {
        uint32_t i = globalCycles;

        // Run the ARM7 until the next scheduled task
        if (arm7Cycles > globalCycles) globalCycles = arm7Cycles;
        while (interpreter[1].shouldRun() && tasks.front().cycles > arm7Cycles)
        {
#ifdef NOODS_PROFILE
            if (profileEnabled)
                runProfile.arm7Opcodes++;
#endif
            arm7Cycles = (globalCycles += interpreter[1].runOpcode());
        }

        // Jump to the next scheduled task
        globalCycles = tasks.front().cycles;
        frameCycles += globalCycles - i;

        // Run all tasks that are scheduled now
        while (tasks.front().cycles <= globalCycles)
        {
            Task currentTask = tasks.front();
#ifdef NOODS_PROFILE
            TaskProfileClass profileClass = currentTask.profileClass;
            bool sampleTask = false;
            clock_t taskStart = 0;
            if (profileEnabled)
            {
                runProfile.taskExecutions++;
                runProfile.taskClassCount[profileClass]++;
                sampleTask = profileSample64(
                    runProfile.taskClassSampleState[profileClass], profileClass);
                if (sampleTask)
                    taskStart = clock();
            }
#endif
            (*currentTask.task)();
#ifdef NOODS_PROFILE
            if (profileEnabled && sampleTask)
            {
                runProfile.taskClassTicks[profileClass] +=
                    static_cast<uint64_t>(clock() - taskStart);
                runProfile.taskClassSamples[profileClass]++;
            }
            if (profileEnabled)
                runProfile.estimatedLegacyFrontMoves += tasks.size() - 1;
#endif
#ifdef NOODS_PROFILE
            bool samplePop = profileEnabled && profileSample64(
                runProfile.schedulerPopSampleState, 0x601u);
            clock_t popStart = samplePop ? clock() : 0;
#endif
            tasks.popFront();
#ifdef NOODS_PROFILE
            if (samplePop)
            {
                runProfile.schedulerPopTicks +=
                    static_cast<uint64_t>(clock() - popStart);
                runProfile.schedulerPopSamples++;
            }
#endif
        }
    }

    // Count a frame
    frameCycles -= 228 * 308 * 4;
    fpsCount++;

    // Update the FPS and reset the counter every second
    std::chrono::duration<double> fpsTime = std::chrono::steady_clock::now() - lastFpsTime;
    if (fpsTime.count() >= 1.0f)
    {
        fps = fpsCount;
        fpsCount = 0;
        lastFpsTime = std::chrono::steady_clock::now();
    }
}

// If each running CPU executes unconditional ARM B . in ordinary RAM,
// neither can change code, wake a halted CPU or schedule an event.
// A halted CPU remains halted until a scheduled event, and its next due
// cycle and pipeline must remain untouched. Validate live instruction
// fetches before counting the original atomic slots before that event.
bool Core::tryIdlePairUntil(uint32_t deadline)
{
    if (!idlePairBatching || syncQuantum || deadline <= globalCycles)
        return false;
    const bool running[2]={interpreter[0].shouldRun(),interpreter[1].shouldRun()};
    if (!running[0] && !running[1]) return false;
    for (unsigned cpu=0; cpu<2; ++cpu)
    {
        if (!running[cpu]) continue;
        auto &interp = interpreter[cpu];
        if (CpuBackendAccess::isThumb(interp) ||
            CpuBackendAccess::pipelineOpcode(interp,0) != 0xEAFFFFFEu)
            return false;
        const uint32_t pc = CpuBackendAccess::nextInstructionAddress(interp);
        const unsigned region = pc >> 24;
        // Ordinary direct RAM only; exclude BIOS, IO, VRAM, ROM and
        // cross-page prefetch. ARM7 may also execute from its own WRAM.
        if ((region != 2 && !(cpu == 1 && region == 3)) ||
            (pc & 3u) || (pc & 4095u) > 4084u)
            return false;
        const uint8_t *page = memory.getDirectReadPage(cpu != 0, pc);
        if (!page) return false;
        uint32_t ops[2];
        std::memcpy(ops, page+(pc&4095u), sizeof(ops));
        if (ops[0] != 0xEAFFFFFEu ||
            ops[1] != CpuBackendAccess::pipelineOpcode(interp,1))
            return false;
    }
    uint32_t next9=arm9Cycles, next7=arm7Cycles, count9=0, count7=0;
    if ((running[0] && !coreIdleBranchSlots(globalCycles, deadline, arm9Cycles, 3, next9, count9)) ||
        (running[1] && !coreIdleBranchSlots(globalCycles, deadline, arm7Cycles, 6, next7, count7)))
        return false;
    arm9Cycles = next9;
    arm7Cycles = next7;
    globalCycles = deadline;
#ifdef NOODS_PROFILE
    if (profileEnabled)
    {
        runProfile.arm9Opcodes += count9;
        runProfile.arm7Opcodes += count7;
        runProfile.arm9IdleBranches += count9;
        runProfile.arm7IdleBranches += count7;
        CpuBackendAccess::accountIdleBranches(interpreter[0],count9);
        CpuBackendAccess::accountIdleBranches(interpreter[1],count7);
    }
#endif
    return true;
}

void Core::runNdsFrame()
{
    if (arm9BlockRunner)
    {
        arm9BlockQuotaPaused = false;
        memset(arm9BlockFrameDeferred, 0, sizeof(arm9BlockFrameDeferred));
        // Cycle requirements can change with branch flags and native prefixes.
        // Re-offer a rotating fraction once per frame, not on every budget miss.
        for (size_t slot = arm9BudgetRefreshSlot; slot < ARM9_BLOCK_FILTER_SLOTS; slot += 16)
            if (arm9BlockMinCycles[slot] > arm9RunnerMinimum) arm9BlockMinCycles[slot] = arm9RunnerMinimum;
        arm9BudgetRefreshSlot = (arm9BudgetRefreshSlot + 1) & 15u;
    }
    if (arm7BlockRunner)
    {
        arm7BlockQuotaPaused = false;
        memset(arm7BlockFrameDeferred, 0, sizeof(arm7BlockFrameDeferred));
        for (size_t slot = arm7BudgetRefreshSlot; slot < ARM7_BLOCK_FILTER_SLOTS; slot += 16)
            if (arm7BlockMinCycles[slot] > arm7RunnerMinimum) arm7BlockMinCycles[slot] = arm7RunnerMinimum;
        arm7BudgetRefreshSlot = (arm7BudgetRefreshSlot + 1) & 15u;
    }
    // Run a frame in NDS mode
    while (frameCycles < 263 * 355 * 6) // 263 scanlines, 355 dots, 6 ARM9 cycles
    {
        uint32_t i = globalCycles;

        // Check once per scheduled deadline, not once per instruction.
        // Common game code does not enter this path.
        if (idlePairBatching)
        {
            const bool branch9=CpuBackendAccess::pipelineOpcode(interpreter[0],0)==0xEAFFFFFEu;
            const bool branch7=CpuBackendAccess::pipelineOpcode(interpreter[1],0)==0xEAFFFFFEu;
            if ((branch9 && (branch7 || !interpreter[1].shouldRun())) ||
                (branch7 && !interpreter[0].shouldRun()))
                tryIdlePairUntil(tasks.front().cycles);
        }

        // Run the CPUs until the next scheduled task
        while (tasks.front().cycles > globalCycles)
        {
            // Run the ARM9. A block backend may execute only while the whole
            // block fits before the next scheduler task and before the ARM7's
            // next execution slot. Otherwise preserve the original one-opcode
            // interpreter ordering exactly.
            if (interpreter[0].shouldRun() && globalCycles >= arm9Cycles)
            {
                int arm9StepCycles = 0;
                uint32_t arm9StepInstructions = 0;

                const bool arm9Offer = arm9BlockRunner && arm9BlockHotCount;
                const uint32_t taskRoom = arm9Offer
                    ? coreCyclesUntil(tasks.front().cycles, globalCycles) : 0;
                const bool otherRuns = arm9Offer && interpreter[1].shouldRun();
                const uint32_t otherDue = otherRuns
                    ? coreCyclesUntil(arm7Cycles, globalCycles) : 0;
                if (arm9Offer &&
                    (taskRoom < arm9RunnerMinimum ||
                     (!syncQuantum && otherRuns && otherDue < arm9RunnerMinimum)))
                {
#ifdef NOODS_PROFILE
                    if (profileEnabled) runProfile.arm9BlockNoSlot++;
#endif
                }
                else if (arm9Offer)
                {
                    uint32_t guestPc =
                        CpuBackendAccess::nextInstructionAddress(interpreter[0]);
                    const bool guestThumb =
                        CpuBackendAccess::isThumb(interpreter[0]);
                    const uint32_t guestKey =
                        arm9BlockKey(guestPc, guestThumb);
                    size_t hotSlot = arm9BlockFilterSlot(guestKey);
                    if (arm9BlockHotPc[hotSlot] == guestKey && !arm9BlockFrameDeferred[hotSlot])
                    {
#ifdef NOODS_PROFILE
                        if (profileEnabled)
                            runProfile.arm9BlockFilterHits++;
#endif
                        uint32_t cycleBudget = coreBlockBudget(
                            taskRoom, otherRuns, otherDue, syncQuantum);

                        uint32_t minCycles = arm9BlockMinCycles[hotSlot];
                        if (minCycles < arm9RunnerMinimum)
                            minCycles = arm9RunnerMinimum;

                        // For back-edge blocks (loops), allow entry with just
                        // the per-iteration cycle cost instead of the full
                        // block execution time. This avoids blockBudgetSkip
                        // rejecting hot loops like the one at 02113F1C.
                        if (arm9BlockBackEdge[hotSlot])
                        {
                            uint32_t iterCycles = arm9BlockIterCycles[hotSlot];
                            if (iterCycles > 0 && iterCycles < minCycles)
                                minCycles = iterCycles;
                        }

#ifdef NOODS_PS2
                        if (cycleBudget < minCycles && shortLoopBudgetFits(interpreter[0],
                                guestPc, guestThumb, false, cycleBudget, arm9RunnerMinimum, syncQuantum))
                        {
                            minCycles = arm9RunnerMinimum;
#ifdef NOODS_PROFILE
                            if (profileEnabled) runProfile.arm9ShortBudgetReoffers++;
#endif
                        }
#endif
                        if (cycleBudget < arm9RunnerMinimum || cycleBudget < minCycles)
                        {
#ifdef NOODS_PROFILE
                            if (profileEnabled)
                                runProfile.arm9BlockBudgetSkips++;
#endif
                        }
                        else
                        {
                            arm9StepCycles = arm9BlockRunner(
                                arm9BlockRunnerContext, interpreter[0],
                                cycleBudget, &arm9StepInstructions);
                            if (arm9StepCycles > 0)
                            {
                                arm9BlockHotFailures[hotSlot] = 0;
                                if (arm9StepCycles < arm9BlockMinCycles[hotSlot])
                                    arm9BlockMinCycles[hotSlot] = static_cast<uint8_t>(arm9StepCycles);
#ifdef NOODS_PROFILE
                                if (profileEnabled)
                                    runProfile.arm9BlockExecutions++;
#endif

                                // Stay inside this ARM9 scheduler slot while
                                // there is still room before the next ARM7
                                // execution/task deadline. This removes repeated
                                // Core loop + backend dispatch overhead without
                                // crossing any externally visible event.
                                constexpr uint32_t MAX_CHAINED_BLOCKS = 8;
                                uint32_t chainedBlocks = 1;
                                uint32_t usedCycles =
                                    static_cast<uint32_t>(arm9StepCycles);

                                while (chainedBlocks < MAX_CHAINED_BLOCKS &&
                                    usedCycles < cycleBudget)
                                {
                                    // A prior block can alter the next task or CPU halt state.
                                    if (!interpreter[0].shouldRun())
                                        break;
                                    uint32_t remaining = coreChainBudget(
                                        cycleBudget, usedCycles,
                                        tasks.front().cycles > globalCycles ?
                                            tasks.front().cycles - globalCycles : 0,
                                        interpreter[1].shouldRun(),
                                        arm7Cycles > globalCycles ?
                                            arm7Cycles - globalCycles : 0,
                                        syncQuantum, 0);
                                    if (remaining < arm9RunnerMinimum)
                                        break;
                                    uint32_t nextPc =
                                        CpuBackendAccess::nextInstructionAddress(
                                            interpreter[0]);
                                    const bool nextThumb =
                                        CpuBackendAccess::isThumb(interpreter[0]);
                                    const uint32_t nextKey =
                                        arm9BlockKey(nextPc, nextThumb);
                                    size_t nextSlot =
                                        arm9BlockFilterSlot(nextKey);
                                    if (arm9BlockHotPc[nextSlot] != nextKey || arm9BlockFrameDeferred[nextSlot])
                                        break;

#ifdef NOODS_PROFILE
                                    if (profileEnabled)
                                        runProfile.arm9BlockFilterHits++;
#endif

                                    uint32_t nextMin = arm9BlockMinCycles[nextSlot];
                                    if (!nextMin)
                                        nextMin = 1;
                                    // For back-edge blocks, use per-iteration cost
                                    if (arm9BlockBackEdge[nextSlot])
                                    {
                                        uint32_t iterCycles = arm9BlockIterCycles[nextSlot];
                                        if (iterCycles > 0 && iterCycles < nextMin)
                                            nextMin = iterCycles;
                                    }
#ifdef NOODS_PS2
                                    if (remaining < nextMin && shortLoopBudgetFits(interpreter[0],
                                            nextPc, nextThumb, false, remaining, arm9RunnerMinimum, syncQuantum))
                                    {
                                        nextMin = arm9RunnerMinimum;
#ifdef NOODS_PROFILE
                                        if (profileEnabled) runProfile.arm9ShortBudgetReoffers++;
#endif
                                    }
#endif
                                    if (remaining < nextMin || remaining < arm9RunnerMinimum)
                                        break;

                                    uint32_t nextInstructions = 0;
                                    int nextCycles = arm9BlockRunner(
                                        arm9BlockRunnerContext, interpreter[0],
                                        remaining, &nextInstructions);

                                    if (nextCycles > 0)
                                    {
                                        usedCycles +=
                                            static_cast<uint32_t>(nextCycles);
                                        arm9StepInstructions += nextInstructions
                                            ? nextInstructions : 1;
                                        arm9BlockHotFailures[nextSlot] = 0;
                                        if (nextCycles < arm9BlockMinCycles[nextSlot])
                                            arm9BlockMinCycles[nextSlot] = static_cast<uint8_t>(nextCycles);
                                        chainedBlocks++;
#ifdef NOODS_PROFILE
                                        if (profileEnabled)
                                        {
                                            runProfile.arm9BlockExecutions++;
                                            runProfile.arm9BlockChainedExecutions++;
                                        }
#endif
                                        continue;
                                    }

                                    if (nextCycles == ARM9_BLOCK_RUNNER_FRAME_DEFER)
                                    {
                                        arm9BlockFrameDeferred[nextSlot] = 1;
                                        arm9BlockQuotaPaused = true;
                                    }
                                    else if (nextCycles ==
                                        ARM9_BLOCK_RUNNER_PERMANENT_REJECT)
                                    {
                                        arm9BlockHotPc[nextSlot] = 0;
                                        arm9BlockMinCycles[nextSlot] = 0;
                                        arm9BlockHotFailures[nextSlot] = 0;
                                        if (arm9BlockHotCount)
                                            arm9BlockHotCount--;
#ifdef NOODS_PROFILE
                                        if (profileEnabled)
                                            runProfile.arm9BlockFilterDrops++;
#endif
                                    }
                                    else if (nextCycles < 0)
                                    {
                                        uint32_t required =
                                            static_cast<uint32_t>(-nextCycles);
                                        if (required > 0xFFu)
                                            required = 0xFFu;
                                        if (required >
                                            arm9BlockMinCycles[nextSlot])
                                        {
                                            arm9BlockMinCycles[nextSlot] =
                                                static_cast<uint8_t>(required);
                                        }
#ifdef NOODS_PROFILE
                                        if (profileEnabled)
                                            runProfile.arm9BlockBudgetSkips++;
#endif
                                    }
                                    else
                                    {
                                        uint8_t &failures =
                                            arm9BlockHotFailures[nextSlot];
                                        if (failures < 0xFFu)
                                            failures++;
                                        if (failures >= 8)
                                        {
                                            arm9BlockHotPc[nextSlot] = 0;
                                            arm9BlockMinCycles[nextSlot] = 0;
                                            failures = 0;
                                            if (arm9BlockHotCount)
                                                arm9BlockHotCount--;
#ifdef NOODS_PROFILE
                                            if (profileEnabled)
                                                runProfile.arm9BlockFilterDrops++;
#endif
                                        }
                                    }
                                    break;
                                }

                                arm9StepCycles =
                                    static_cast<int>(usedCycles);
                            }
                            else if (arm9StepCycles == ARM9_BLOCK_RUNNER_FRAME_DEFER)
                            {
                                arm9BlockFrameDeferred[hotSlot] = 1;
                                arm9BlockQuotaPaused = true;
                                arm9StepCycles = 0;
                            }
                            else if (arm9StepCycles ==
                                ARM9_BLOCK_RUNNER_PERMANENT_REJECT)
                            {
                                arm9BlockHotPc[hotSlot] = 0;
                                arm9BlockMinCycles[hotSlot] = 0;
                                arm9BlockHotFailures[hotSlot] = 0;
                                if (arm9BlockHotCount)
                                    arm9BlockHotCount--;
                                arm9StepCycles = 0;
#ifdef NOODS_PROFILE
                                if (profileEnabled)
                                    runProfile.arm9BlockFilterDrops++;
#endif
                            }
                            else if (arm9StepCycles < 0)
                            {
                                uint32_t required = static_cast<uint32_t>(
                                    -arm9StepCycles);
                                if (required > 0xFFu)
                                    required = 0xFFu;
                                if (required > arm9BlockMinCycles[hotSlot])
                                    arm9BlockMinCycles[hotSlot] =
                                        static_cast<uint8_t>(required);
#ifdef NOODS_PROFILE
                                if (profileEnabled)
                                    runProfile.arm9BlockBudgetSkips++;
#endif
                            }
                            else
                            {
                                uint8_t &failures = arm9BlockHotFailures[hotSlot];
                                if (failures < 0xFFu)
                                    failures++;

                                if (failures >= 8)
                                {
                                    arm9BlockHotPc[hotSlot] = 0;
                                    arm9BlockMinCycles[hotSlot] = 0;
                                    failures = 0;
                                    if (arm9BlockHotCount)
                                        arm9BlockHotCount--;
#ifdef NOODS_PROFILE
                                    if (profileEnabled)
                                        runProfile.arm9BlockFilterDrops++;
#endif
                                }
                            }
                        }
                    }
                }

                if (arm9StepCycles > 0)
                {
                    if (!arm9StepInstructions)
                        arm9StepInstructions = 1;
#ifdef NOODS_PROFILE
                    if (profileEnabled)
                        runProfile.arm9Opcodes += arm9StepInstructions;
#endif
                    arm9Cycles = globalCycles +
                        static_cast<uint32_t>(arm9StepCycles);
                }
                else
                {
                    // Most fallback instructions are not sampled. Keep the
                    // divider/zero-PC rules, but avoid an out-of-line call
                    // and Thumb decode until a sample is actually due.
                    if (arm9BlockRunner && !arm9BlockQuotaPaused)
                    {
                        const uint32_t pc =
                            CpuBackendAccess::nextInstructionAddress(interpreter[0]);
                        if (pc && ++arm9HotSampleDivider == 61)
                        {
                            arm9HotSampleDivider = 0;
                            sampleArm9HotPc(pc,
                                CpuBackendAccess::isThumb(interpreter[0]));
                        }
                    }
#ifdef NOODS_PROFILE
                    if (profileEnabled)
                        runProfile.arm9Opcodes++;
#endif
                    arm9Cycles = globalCycles + interpreter[0].runOpcode();
                }
            }

            // Run the ARM7 at half the speed of the ARM9. The optional
            // block backend receives ARM7-native cycles; its budget is the
            // remaining global scheduler room divided by two.
            if (interpreter[1].shouldRun() && globalCycles >= arm7Cycles)
            {
                int arm7StepCycles = 0;
                uint32_t arm7StepInstructions = 0;
                uint32_t arm7CycleBudget = 0;

                const bool arm7Offer = arm7BlockRunner && arm7BlockHotCount;
                const uint32_t taskRoom = arm7Offer
                    ? coreCyclesUntil(tasks.front().cycles, globalCycles) : 0;
                const bool otherRuns = arm7Offer && interpreter[0].shouldRun();
                const uint32_t otherDue = otherRuns
                    ? coreCyclesUntil(arm9Cycles, globalCycles) : 0;
                if (arm7Offer &&
                    (taskRoom < arm7RunnerMinimum * 2u ||
                     (!syncQuantum && otherRuns && otherDue < arm7RunnerMinimum * 2u)))
                {
#ifdef NOODS_PROFILE
                    if (profileEnabled) runProfile.arm7BlockNoSlot++;
#endif
                }
                else if (arm7Offer)
                {
                    uint32_t guestPc =
                        CpuBackendAccess::nextInstructionAddress(interpreter[1]);
                    const bool guestThumb =
                        CpuBackendAccess::isThumb(interpreter[1]);
                    const uint32_t guestKey =
                        arm7BlockKey(guestPc, guestThumb);
                    size_t hotSlot = arm7BlockFilterSlot(guestKey);
                    if (arm7BlockHotPc[hotSlot] == guestKey && !arm7BlockFrameDeferred[hotSlot])
                    {
#ifdef NOODS_PROFILE
                        if (profileEnabled)
                            runProfile.arm7BlockFilterHits++;
#endif
                        uint32_t globalBudget = coreBlockBudget(
                            taskRoom, otherRuns, otherDue, syncQuantum);

                        arm7CycleBudget = globalBudget >> 1;
                        uint32_t minCycles = arm7BlockMinCycles[hotSlot];
                        if (minCycles < arm7RunnerMinimum)
                            minCycles = arm7RunnerMinimum;

#ifdef NOODS_PS2
                        if (arm7CycleBudget < minCycles && shortLoopBudgetFits(interpreter[1],
                                guestPc, guestThumb, true, arm7CycleBudget, arm7RunnerMinimum, syncQuantum))
                        {
                            minCycles = arm7RunnerMinimum;
#ifdef NOODS_PROFILE
                            if (profileEnabled) runProfile.arm7ShortBudgetReoffers++;
#endif
                        }
#endif
                        if (!arm7CycleBudget || arm7CycleBudget < minCycles)
                        {
#ifdef NOODS_PROFILE
                            if (profileEnabled)
                                runProfile.arm7BlockBudgetSkips++;
#endif
                        }
                        else
                        {
                            arm7StepCycles = arm7BlockRunner(
                                arm7BlockRunnerContext, interpreter[1],
                                arm7CycleBudget, &arm7StepInstructions);

                            if (arm7StepCycles > 0)
                            {
                                arm7BlockHotFailures[hotSlot] = 0;
                                if (arm7StepCycles < arm7BlockMinCycles[hotSlot])
                                    arm7BlockMinCycles[hotSlot] = static_cast<uint8_t>(arm7StepCycles);
#ifdef NOODS_PROFILE
                                if (profileEnabled)
                                    runProfile.arm7BlockExecutions++;
#endif

                                // The conservative ARM7 subset survived the
                                // long run-389 test without the old black-screen
                                // regression. Allow one additional independently
                                // committed, already-hot block in the same scheduler
                                // slot. Stores/self-loops/internal chaining remain
                                // disabled; re-check both event and ARM9 deadlines
                                // before every further call.
                                constexpr uint32_t MAX_ARM7_CHAINED_BLOCKS = 4;
                                uint32_t chainedBlocks = 1;
                                uint32_t usedCycles =
                                    static_cast<uint32_t>(arm7StepCycles);

                                while (chainedBlocks < MAX_ARM7_CHAINED_BLOCKS &&
                                    usedCycles < arm7CycleBudget)
                                {
                                    // A prior block can alter the next task or CPU halt state.
                                    if (!interpreter[1].shouldRun())
                                        break;
                                    uint32_t remaining = coreChainBudget(
                                        arm7CycleBudget, usedCycles,
                                        tasks.front().cycles > globalCycles ?
                                            tasks.front().cycles - globalCycles : 0,
                                        interpreter[0].shouldRun(),
                                        arm9Cycles > globalCycles ?
                                            arm9Cycles - globalCycles : 0,
                                        syncQuantum, 1);
                                    if (remaining < arm7RunnerMinimum)
                                        break;
                                    uint32_t nextPc =
                                        CpuBackendAccess::nextInstructionAddress(
                                            interpreter[1]);
                                    const bool nextThumb =
                                        CpuBackendAccess::isThumb(interpreter[1]);
                                    const uint32_t nextKey =
                                        arm7BlockKey(nextPc, nextThumb);
                                    size_t nextSlot =
                                        arm7BlockFilterSlot(nextKey);
                                    if (arm7BlockHotPc[nextSlot] != nextKey || arm7BlockFrameDeferred[nextSlot])
                                        break;

#ifdef NOODS_PROFILE
                                    if (profileEnabled)
                                        runProfile.arm7BlockFilterHits++;
#endif

                                    uint32_t nextMin =
                                        arm7BlockMinCycles[nextSlot];
                                    if (!nextMin)
                                        nextMin = 1;
#ifdef NOODS_PS2
                                    if (remaining < nextMin && shortLoopBudgetFits(interpreter[1],
                                            nextPc, nextThumb, true, remaining, arm7RunnerMinimum, syncQuantum))
                                    {
                                        nextMin = arm7RunnerMinimum;
#ifdef NOODS_PROFILE
                                        if (profileEnabled) runProfile.arm7ShortBudgetReoffers++;
#endif
                                    }
#endif
                                    if (remaining < nextMin || remaining < arm7RunnerMinimum)
                                        break;

                                    uint32_t nextInstructions = 0;
                                    int nextCycles = arm7BlockRunner(
                                        arm7BlockRunnerContext,
                                        interpreter[1], remaining,
                                        &nextInstructions);

                                    if (nextCycles > 0)
                                    {
                                        usedCycles +=
                                            static_cast<uint32_t>(nextCycles);
                                        arm7StepInstructions +=
                                            nextInstructions
                                                ? nextInstructions : 1;
                                        arm7BlockHotFailures[nextSlot] = 0;
                                        if (nextCycles < arm7BlockMinCycles[nextSlot])
                                            arm7BlockMinCycles[nextSlot] = static_cast<uint8_t>(nextCycles);
                                        chainedBlocks++;
#ifdef NOODS_PROFILE
                                        if (profileEnabled)
                                        {
                                            runProfile.arm7BlockExecutions++;
                                            runProfile
                                                .arm7BlockChainedExecutions++;
                                        }
#endif
                                        continue;
                                    }

                                    if (nextCycles == ARM9_BLOCK_RUNNER_FRAME_DEFER)
                                    {
                                        arm7BlockFrameDeferred[nextSlot] = 1;
                                        arm7BlockQuotaPaused = true;
                                    }
                                    else if (nextCycles ==
                                        ARM9_BLOCK_RUNNER_PERMANENT_REJECT)
                                    {
                                        arm7BlockHotPc[nextSlot] = 0;
                                        arm7BlockMinCycles[nextSlot] = 0;
                                        arm7BlockHotFailures[nextSlot] = 0;
                                        if (arm7BlockHotCount)
                                            arm7BlockHotCount--;
#ifdef NOODS_PROFILE
                                        if (profileEnabled)
                                            runProfile.arm7BlockFilterDrops++;
#endif
                                    }
                                    else if (nextCycles < 0)
                                    {
                                        uint32_t required =
                                            static_cast<uint32_t>(-nextCycles);
                                        if (required > 0xFFu)
                                            required = 0xFFu;
                                        if (required >
                                            arm7BlockMinCycles[nextSlot])
                                        {
                                            arm7BlockMinCycles[nextSlot] =
                                                static_cast<uint8_t>(required);
                                        }
#ifdef NOODS_PROFILE
                                        if (profileEnabled)
                                            runProfile.arm7BlockBudgetSkips++;
#endif
                                    }
                                    else
                                    {
                                        uint8_t &failures =
                                            arm7BlockHotFailures[nextSlot];
                                        if (failures < 0xFFu)
                                            failures++;
                                        if (failures >= 8)
                                        {
                                            arm7BlockHotPc[nextSlot] = 0;
                                            arm7BlockMinCycles[nextSlot] = 0;
                                            failures = 0;
                                            if (arm7BlockHotCount)
                                                arm7BlockHotCount--;
#ifdef NOODS_PROFILE
                                            if (profileEnabled)
                                            {
                                                runProfile
                                                    .arm7BlockFilterDrops++;
                                            }
#endif
                                        }
                                    }
                                    break;
                                }

                                arm7StepCycles =
                                    static_cast<int>(usedCycles);
                            }
                            else if (arm7StepCycles == ARM9_BLOCK_RUNNER_FRAME_DEFER)
                            {
                                arm7BlockFrameDeferred[hotSlot] = 1;
                                arm7BlockQuotaPaused = true;
                                arm7StepCycles = 0;
                            }
                            else if (arm7StepCycles ==
                                ARM9_BLOCK_RUNNER_PERMANENT_REJECT)
                            {
                                arm7BlockHotPc[hotSlot] = 0;
                                arm7BlockMinCycles[hotSlot] = 0;
                                arm7BlockHotFailures[hotSlot] = 0;
                                if (arm7BlockHotCount)
                                    arm7BlockHotCount--;
                                arm7StepCycles = 0;
#ifdef NOODS_PROFILE
                                if (profileEnabled)
                                    runProfile.arm7BlockFilterDrops++;
#endif
                            }
                            else if (arm7StepCycles < 0)
                            {
                                uint32_t required =
                                    static_cast<uint32_t>(-arm7StepCycles);
                                if (required > 0xFFu)
                                    required = 0xFFu;
                                if (required > arm7BlockMinCycles[hotSlot])
                                    arm7BlockMinCycles[hotSlot] =
                                        static_cast<uint8_t>(required);
                                arm7StepCycles = 0;
#ifdef NOODS_PROFILE
                                if (profileEnabled)
                                    runProfile.arm7BlockBudgetSkips++;
#endif
                            }
                            else
                            {
                                uint8_t &failures =
                                    arm7BlockHotFailures[hotSlot];
                                if (failures < 0xFFu)
                                    failures++;
                                if (failures >= 8)
                                {
                                    arm7BlockHotPc[hotSlot] = 0;
                                    arm7BlockMinCycles[hotSlot] = 0;
                                    failures = 0;
                                    if (arm7BlockHotCount)
                                        arm7BlockHotCount--;
#ifdef NOODS_PROFILE
                                    if (profileEnabled)
                                        runProfile.arm7BlockFilterDrops++;
#endif
                                }
                            }
                        }
                    }
                }

                if (arm7StepCycles > 0)
                {
                    if (!arm7StepInstructions)
                        arm7StepInstructions = 1;
#ifdef NOODS_PROFILE
                    if (profileEnabled)
                        runProfile.arm7Opcodes += arm7StepInstructions;
#endif
                    arm7Cycles = globalCycles +
                        (static_cast<uint32_t>(arm7StepCycles) << 1);
                }
                else
                {
                    // Most fallback instructions are not sampled. Keep the
                    // divider/zero-PC rules, but avoid an out-of-line call
                    // and Thumb decode until a sample is actually due.
                    if (arm7BlockRunner && !arm7BlockQuotaPaused)
                    {
                        const uint32_t pc =
                            CpuBackendAccess::nextInstructionAddress(interpreter[1]);
                        if (pc && ++arm7HotSampleDivider == 67)
                        {
                            arm7HotSampleDivider = 0;
                            sampleArm7HotPc(pc,
                                CpuBackendAccess::isThumb(interpreter[1]));
                        }
                    }
#ifdef NOODS_PROFILE
                    if (profileEnabled)
                        runProfile.arm7Opcodes++;
#endif
                    arm7Cycles = globalCycles +
                        (static_cast<uint32_t>(interpreter[1].runOpcode()) << 1);
                }
            }

            // Count cycles up to the next soonest event
            const uint32_t deadline = tasks.front().cycles;
            globalCycles = std::min((interpreter[0].shouldRun() ? arm9Cycles : deadline),
                (interpreter[1].shouldRun() ? arm7Cycles : deadline));
        }

        // Jump to the next scheduled task
        globalCycles = tasks.front().cycles;
        frameCycles += globalCycles - i;

        // Run all tasks that are scheduled now
        while (tasks.front().cycles <= globalCycles)
        {
            Task currentTask = tasks.front();
#ifdef NOODS_PROFILE
            TaskProfileClass profileClass = currentTask.profileClass;
            bool sampleTask = false;
            clock_t taskStart = 0;
            if (profileEnabled)
            {
                runProfile.taskExecutions++;
                runProfile.taskClassCount[profileClass]++;
                sampleTask = profileSample64(
                    runProfile.taskClassSampleState[profileClass], profileClass);
                if (sampleTask)
                    taskStart = clock();
            }
#endif
            (*currentTask.task)();
#ifdef NOODS_PROFILE
            if (profileEnabled && sampleTask)
            {
                runProfile.taskClassTicks[profileClass] +=
                    static_cast<uint64_t>(clock() - taskStart);
                runProfile.taskClassSamples[profileClass]++;
            }
            if (profileEnabled)
                runProfile.estimatedLegacyFrontMoves += tasks.size() - 1;
#endif
#ifdef NOODS_PROFILE
            bool samplePop = profileEnabled && profileSample64(
                runProfile.schedulerPopSampleState, 0x601u);
            clock_t popStart = samplePop ? clock() : 0;
#endif
            tasks.popFront();
#ifdef NOODS_PROFILE
            if (samplePop)
            {
                runProfile.schedulerPopTicks +=
                    static_cast<uint64_t>(clock() - popStart);
                runProfile.schedulerPopSamples++;
            }
#endif
        }
    }

    // Count a frame
    frameCycles -= 263 * 355 * 6;
    fpsCount++;

    // Update the FPS and reset the counter every second
    std::chrono::duration<double> fpsTime = std::chrono::steady_clock::now() - lastFpsTime;
    if (fpsTime.count() >= 1.0f)
    {
        fps = fpsCount;
        fpsCount = 0;
        lastFpsTime = std::chrono::steady_clock::now();
    }
}

void Core::sampleArm9HotPc(uint32_t pc, bool thumb)
{
    const uint32_t key = arm9BlockKey(pc, thumb);
    size_t sampleSlot = arm9HotSampleSlot(key);
    uint32_t &sampleKey = arm9HotSamplePc[sampleSlot];
    uint8_t &score = arm9HotSampleScore[sampleSlot];

    if (sampleKey == key)
    {
        if (score < 0xFFu)
            score++;
    }
    else if (score)
    {
#ifdef NOODS_PROFILE
        if (profileEnabled)
            runProfile.arm9HotSampleCollisions++;
#endif
        score--;
        return;
    }
    else
    {
#ifdef NOODS_PROFILE
        if (profileEnabled && sampleKey)
            runProfile.arm9HotSampleCollisions++;
#endif
        sampleKey = key;
        score = 1;
    }

    if (score < 8)
        return;

    size_t hotSlot = arm9BlockFilterSlot(key);
    if (arm9BlockHotPc[hotSlot] != key)
    {
        if (!arm9BlockHotPc[hotSlot])
            arm9BlockHotCount++;
#ifdef NOODS_PROFILE
        else if (profileEnabled)
            runProfile.arm9BlockFilterCollisions++;
#endif
        arm9BlockHotPc[hotSlot] = key;
        arm9BlockHotFailures[hotSlot] = 0;
        arm9BlockMinCycles[hotSlot] = 1;
        arm9BlockFrameDeferred[hotSlot] = 0;
        arm9BlockBackEdge[hotSlot] = 0;
        arm9BlockIterCycles[hotSlot] = 0;
#ifdef NOODS_PROFILE
        if (profileEnabled)
        {
            runProfile.arm9AutoHotPromotions++;
            if (thumb)
                runProfile.arm9ThumbAutoHotPromotions++;
        }
#endif
    }
    score = 0;
}

void Core::addArm9BlockHotPcs(const uint32_t *pcs, size_t count,
                             const bool *backEdge,
                             const uint8_t *iterCycles)
{
    if (!pcs)
        return;

    for (size_t i = 0; i < count; i++)
    {
        uint32_t pc = pcs[i];
        if (!pc)
            continue;

        const uint32_t key = arm9BlockKey(pc, false);
        size_t slot = arm9BlockFilterSlot(key);
        if (!arm9BlockHotPc[slot])
            arm9BlockHotCount++;

        if (arm9BlockHotPc[slot] != key)
        {
#ifdef NOODS_PROFILE
            if (profileEnabled && arm9BlockHotPc[slot])
                runProfile.arm9BlockFilterCollisions++;
#endif
            arm9BlockHotFailures[slot] = 0;
            arm9BlockMinCycles[slot] = 1;
            arm9BlockFrameDeferred[slot] = 0;
        }

        arm9BlockHotPc[slot] = key;

        // Store backEdge and iterCycles info for budget optimization
        if (backEdge && backEdge[i])
        {
            arm9BlockBackEdge[slot] = 1;
            if (iterCycles && iterCycles[i] > 0)
                arm9BlockIterCycles[slot] = iterCycles[i];
            else
                arm9BlockIterCycles[slot] = 1; // Conservative default
        }
        else
        {
            arm9BlockBackEdge[slot] = 0;
            arm9BlockIterCycles[slot] = 0;
        }
    }
}


void Core::sampleArm7HotPc(uint32_t pc, bool thumb)
{
    const uint32_t key = arm7BlockKey(pc, thumb);
    size_t sampleSlot = arm7HotSampleSlot(key);
    uint32_t &sampleKey = arm7HotSamplePc[sampleSlot];
    uint8_t &score = arm7HotSampleScore[sampleSlot];

    if (sampleKey == key)
    {
        if (score < 0xFFu)
            score++;
    }
    else if (score)
    {
#ifdef NOODS_PROFILE
        if (profileEnabled)
            runProfile.arm7HotSampleCollisions++;
#endif
        score--;
        return;
    }
    else
    {
#ifdef NOODS_PROFILE
        if (profileEnabled && sampleKey)
            runProfile.arm7HotSampleCollisions++;
#endif
        sampleKey = key;
        score = 1;
    }

    if (score < 8)
        return;

    size_t hotSlot = arm7BlockFilterSlot(key);
    if (arm7BlockHotPc[hotSlot] != key)
    {
        if (!arm7BlockHotPc[hotSlot])
            arm7BlockHotCount++;
#ifdef NOODS_PROFILE
        else if (profileEnabled)
            runProfile.arm7BlockFilterCollisions++;
#endif
        arm7BlockHotPc[hotSlot] = key;
        arm7BlockHotFailures[hotSlot] = 0;
        arm7BlockMinCycles[hotSlot] = 1;
        arm7BlockFrameDeferred[hotSlot] = 0;
#ifdef NOODS_PROFILE
        if (profileEnabled)
        {
            runProfile.arm7AutoHotPromotions++;
            if (thumb)
                runProfile.arm7ThumbAutoHotPromotions++;
        }
#endif
    }
    score = 0;
}

void Core::addArm7BlockHotPcs(const uint32_t *pcs, size_t count)
{
    if (!pcs)
        return;

    for (size_t i = 0; i < count; i++)
    {
        uint32_t pc = pcs[i];
        if (!pc)
            continue;

        // External hot-PC seeds predate the Thumb backend and are ARM
        // addresses. Live Thumb PCs are promoted mode-aware by
        // sampleArm7HotPc().
        const uint32_t key = arm7BlockKey(pc, false);
        size_t slot = arm7BlockFilterSlot(key);
        if (!arm7BlockHotPc[slot])
            arm7BlockHotCount++;

        if (arm7BlockHotPc[slot] != key)
        {
#ifdef NOODS_PROFILE
            if (profileEnabled && arm7BlockHotPc[slot])
                runProfile.arm7BlockFilterCollisions++;
#endif
            arm7BlockHotFailures[slot] = 0;
            arm7BlockMinCycles[slot] = 1;
            arm7BlockFrameDeferred[slot] = 0;
        }
        arm7BlockHotPc[slot] = key;
    }
}

void Core::schedule(Task task)
{
    // Add a task to the scheduler, sorted by least to most cycles until execution
    task.cycles += globalCycles;
#ifdef NOODS_PROFILE
    bool sampleInsert = profileEnabled && profileSample64(
        runProfile.schedulerInsertSampleState, 0x600u);
    clock_t insertStart = sampleInsert ? clock() : 0;
#endif
    SchedulerInsertResult insertResult = tasks.insert(task,
#ifdef NOODS_PROFILE
        profileEnabled
#else
        false
#endif
    );

#ifdef NOODS_PROFILE
    if (profileEnabled)
    {
        runProfile.scheduleCalls++;
        if (sampleInsert)
        {
            uint64_t elapsed = static_cast<uint64_t>(clock() - insertStart);
            // Compactions are measured exhaustively below. Remove their time
            // from the sampled insert estimate to avoid double counting.
            runProfile.schedulerInsertTicks +=
                (elapsed > insertResult.compactionTicks)
                    ? elapsed - insertResult.compactionTicks : 0;
            runProfile.schedulerInsertSamples++;
        }
        if (insertResult.compactedMoves)
        {
            runProfile.queueCompactions++;
            runProfile.queueCompactionMoves += insertResult.compactedMoves;
            runProfile.queueCompactionTicks += insertResult.compactionTicks;
        }
        if (insertResult.tiedWithExisting)
            runProfile.schedulerTieInserts++;
        if (tasks.size() > runProfile.maxTaskDepth)
            runProfile.maxTaskDepth = static_cast<uint32_t>(tasks.size());
    }
#endif
}

void Core::enterGbaMode()
{
    // Switch to GBA mode
    gbaMode = true;
    runFunc = &Core::runGbaFrame;

    // Reset the scheduler and schedule initial tasks for GBA mode
    tasks.clear();
    schedule(Task(&resetCyclesTask, 1, TASK_PROFILE_CORE));
    gpu.gbaScheduleInit();
    spu.gbaScheduleInit();

    // Reset the ARM7 for GBA mode
    memory.updateMap7(0x00000000, 0xFFFFFFFF);
    interpreter[1].init();

    // Set VRAM blocks A and B to plain access mode
    // This is used by the GPU to access the VRAM borders
    memory.write<uint8_t>(0, 0x4000240, 0x80); // VRAMCNT_A
    memory.write<uint8_t>(0, 0x4000241, 0x80); // VRAMCNT_B
}
