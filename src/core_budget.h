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

#ifndef CORE_BUDGET_H
#define CORE_BUDGET_H

#include <cstdint>

// How many scheduler cycles one CPU may run ahead of the other CPU while it
// executes a native block. 0 keeps the original lockstep behaviour: a block
// may only run while it fits before the other CPU's next execution slot. The
// next scheduler task is never crossed, whatever the value is, so timers, DMA,
// the GPU and interrupts still fire at their exact cycle.
//
// A larger value lets the JIT run longer blocks when both CPUs are active, at
// the price of the other CPU observing this CPU's memory writes up to that many
// cycles late. Build with -DNOODS_SYNC_QUANTUM_DEFAULT=64 (or call
// Core::setSyncQuantum) to experiment.
#ifndef NOODS_SYNC_QUANTUM_DEFAULT
#define NOODS_SYNC_QUANTUM_DEFAULT 0
#endif

// A previous CPU operation can schedule a deadline at the current cycle.
// Clamp overdue deadlines rather than treating unsigned subtraction as
// a huge native execution slot.
inline uint32_t coreCyclesUntil(uint32_t deadline, uint32_t now)
{
    return deadline > now ? deadline - now : 0;
}

// Cycle budget for one native block.
//   taskBudget: cycles until the next scheduler task
//   otherRuns:  whether the other CPU is currently executing
//   otherDue:   cycles until the other CPU's next execution slot (0 if due now)
//   quantum:    allowed run-ahead, see above
inline uint32_t coreBlockBudget(uint32_t taskBudget, bool otherRuns,
    uint32_t otherDue, uint32_t quantum)
{
    if (!otherRuns)
        return taskBudget;
    // Check against the deadline before adding, avoiding overflow and
    // 64-bit work on the EE without changing the synchronization quantum.
    if (otherDue >= taskBudget || quantum >= taskBudget - otherDue)
        return taskBudget;
    return otherDue + quantum;
}

// A preceding native block may have scheduled a nearer event, halted, or
// woken the other CPU. Never expand the original slot; only shorten it.
inline uint32_t coreChainBudget(uint32_t original, uint32_t used,
    uint32_t taskDue, bool otherRuns, uint32_t otherDue,
    uint32_t quantum, unsigned cycleShift)
{
    const uint32_t current = coreBlockBudget(taskDue, otherRuns,
        otherDue, quantum) >> cycleShift;
    const uint32_t limit = (current < original) ? current : original;
    return used < limit ? limit - used : 0;
}

// Count atomic, side-effect-free self-branch starts strictly before a
// scheduler deadline. A final instruction may finish past the deadline,
// exactly as runNdsFrame's scalar executor does. Only used for 3-cycle
// ARM9 / 6-global-cycle ARM7 branches with unchanged CPU state.
inline bool coreIdleBranchSlots(uint32_t now, uint32_t deadline, uint32_t due,
    uint32_t period, uint32_t &next, uint32_t &count)
{
    count = 0;
    next = due;
    if (!period || deadline <= now || deadline > 0xFFFFFFFFu - (period - 1u))
        return false;
    const uint32_t start = due > now ? due : now;
    if (start >= deadline) return true;
    count = 1u + (deadline - 1u - start) / period;
    next = start + count * period;
    return true;
}

#endif // CORE_BUDGET_H
