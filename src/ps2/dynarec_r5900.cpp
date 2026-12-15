#include "../memory.h"
#include "../core.h"
#include "../cpu_backend.h"
#include "arm_alu.h"
#include "arm9_dsp.h"
#include "arm9_memory_ops.h"
#include "arm9_branch.h"
#include "arm9_rom_poll.h"
#include "arm9_cache_loop.h"
#include "arm9_fill_loop.h"
#include "arm9_call_wait.h"
#include "arm7_irq_prefix.h"
#include "arm_pc_ops.h"
#include "arm_extra_mem.h"
#include "arm_word_batch.h"
#include "arm_system_ops.h"
#include "dynarec_r5900.h"
#include "r5900_emitter.h"
#include "r5900_alu_flags.h"
#include "thumb_alu.h"
#include "native_alu_trace.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <type_traits>

#ifdef NOODS_PROFILE
#define DYNAREC_PROFILE(statement) do { statement; } while (0)
#else
#define DYNAREC_PROFILE(statement) do { } while (0)
#endif

namespace
{
// Only cold compilation/validation paths read the clock. The existing
// instruction-count and scheduler guards remain independent of this quota.
class CompileWorkScope
{
public:
    CompileWorkScope(JitCompileThrottle &throttle, R5900DynarecProfile &profile):
        throttle(throttle), profile(profile), start(clock()) {}
    ~CompileWorkScope()
    {
        const clock_t end = clock();
        if (start == static_cast<clock_t>(-1) || end == static_cast<clock_t>(-1) ||
            end < start) return;
        const uint64_t ticks = static_cast<uint64_t>(end) - static_cast<uint64_t>(start);
        throttle.chargeTicks(ticks);
        DYNAREC_PROFILE(profile.activeCompileTicks += ticks);
    }
private:
    JitCompileThrottle &throttle;
    R5900DynarecProfile &profile;
    clock_t start;
};
#ifdef NOODS_PROFILE
// Measure only real reclamation, not every hot dispatch or allocation.
// This time is a subset of compile work (not an additional phase).
class CodeReclaimScope
{
public:
    explicit CodeReclaimScope(R5900DynarecProfile &p): profile(p), start(clock()) {}
    ~CodeReclaimScope()
    {
        const clock_t end=clock();
        if(start==static_cast<clock_t>(-1)||end==static_cast<clock_t>(-1)||end<start) return;
        const uint64_t ticks=static_cast<uint64_t>(end)-static_cast<uint64_t>(start);
        profile.activeCodeReclaimTicks+=ticks;
        profile.activeCodeMaxReclaimTicks=std::max(profile.activeCodeMaxReclaimTicks,ticks);
    }
private:
    R5900DynarecProfile &profile;
    clock_t start;
};

void recordFallback(R5900DynarecProfile &profile, uint32_t pc, uint32_t opcode)
{
    R5900FallbackProfile *empty = nullptr;
    for (size_t i = 0; i < 16; i++)
    {
        auto &entry = profile.topFallback[i];
        if (entry.count && entry.pc == pc && entry.opcode == opcode)
        {
            entry.count++;
            return;
        }
        if (!entry.count && !empty) empty = &entry;
    }
    if (empty)
    {
        empty->pc = pc;
        empty->opcode = opcode;
        empty->count = 1;
        return;
    }

    // Bounded Misra-Gries reduction: no allocation and no trace spam.
    for (size_t i = 0; i < 16; i++)
        profile.topFallback[i].count--;
}

void recordActiveFallback(R5900DynarecProfile &profile, uint32_t pc,
    R5900ActiveFallbackReason reason)
{
#if NOODS_PROFILE_LEVEL < 2
    (void)profile;
    (void)pc;
    (void)reason;
    return;
#else
    // Heavy-hitter attribution is diagnostic, not an exact counter. Sample
    // one fallback in 64 so pathological loops cannot make profiling itself
    // dominate the JIT dispatch path.
    if ((++profile.activeFallbackSampleCounter & 63u) != 0)
        return;

    R5900ActiveFallbackProfile *empty = nullptr;
    for (size_t i = 0; i < 16; i++)
    {
        auto &entry = profile.topActiveFallback[i];
        if (entry.count && entry.pc == pc && entry.reason == reason)
        {
            entry.count++;
            return;
        }
        if (!entry.count && !empty) empty = &entry;
    }
    if (empty)
    {
        empty->pc = pc;
        empty->reason = static_cast<uint8_t>(reason);
        empty->count = 1;
        return;
    }

    // Bounded heavy-hitter reduction, matching topFallback[].
    for (size_t i = 0; i < 16; i++)
        profile.topActiveFallback[i].count--;
#endif
}
#endif
}

DynarecR5900::DynarecR5900(Memory *memory, uint8_t targetCpuId):
    memory(memory), targetCpuId(targetCpuId ? 1u : 0u)
{
}

bool DynarecR5900::init(size_t cacheBytes)
{
    if (!memory || !cache.init(cacheBytes))
        return false;

    mappedGeneration = memory->getJitMapGeneration();
    mappedDataGeneration = memory->getMapGeneration();
    blocks.clear();
    clearActiveLookups();
    return emitProbe();
}

void DynarecR5900::clearActiveLookups()
{
    blockDirectory.clear();
    codePageIndex.clear();
    std::memset(activeRejectedPc, 0, sizeof(activeRejectedPc));
    std::memset(activeRejectedKind, 0, sizeof(activeRejectedKind));
}

void DynarecR5900::cacheActiveBlock(uint32_t key, uint16_t indexPlusOne)
{
    // Only the newest compiled version is reachable from the directory.
    // Retire the superseded metadata so writes to old ranges do not trigger
    // invalidation and cold-boundary compaction can reclaim its slot.
    const uint16_t previous = blockDirectory.find(key);
    if (previous && previous != indexPlusOne && previous <= blocks.size())
        blocks[previous - 1].mapGeneration = 0;
    blockDirectory.insert(key, indexPlusOne);
}

void DynarecR5900::cacheActiveReject(uint32_t pc, ActiveRejectKind kind)
{
    size_t slot = activeLookupSlot(pc);
    activeRejectedPc[slot] = pc;
    activeRejectedKind[slot] = static_cast<uint8_t>(kind);
}

DynarecR5900::ActiveRejectKind DynarecR5900::findActiveReject(
    uint32_t pc) const
{
    size_t slot = activeLookupSlot(pc);
    if (activeRejectedKind[slot] && activeRejectedPc[slot] == pc)
        return static_cast<ActiveRejectKind>(activeRejectedKind[slot]);
    return ACTIVE_REJECT_NONE;
}

void DynarecR5900::beginFrame()
{
    ++usageFrame;
    // Cap cold work without penalizing already verified blocks. ARM7 keeps
    // its own allowance so ARM9 scene loads cannot starve it.
    const uint64_t ticks = static_cast<uint64_t>(CLOCKS_PER_SEC) *
        (targetCpuId ? 6u : 12u) / 1000u;
    // ARM9 was hitting the count quota thousands of times while cold
    // compilation remained well below its time allowance. Admit more hot
    // entries without relaxing the existing 12 ms hard work budget.
    // ARM7 transitions can churn many distinct hot PCs. Permit more count
    // slots but retain the original 6 ms hard work allowance.
    compileThrottle.beginFrame(targetCpuId ? 24u : 32u,
        std::max<uint64_t>(1, ticks));
}

bool DynarecR5900::allowCompileAttempt(uint32_t key, unsigned minRemaining)
{
    if (!compileThrottle.canRetry(key))
    {
        DYNAREC_PROFILE(profile.activeCompileCooldown++);
        return false;
    }
    if (!compileThrottle.acquire(minRemaining))
    {
        DYNAREC_PROFILE(profile.activeCompileThrottled++;
            if (compileThrottle.timeLimited()) profile.activeCompileTimeDefers++);
        return false;
    }
    return true;
}

void DynarecR5900::shutdown()
{
    blocks.clear();
    clearActiveLookups();
    cache.shutdown();
    mappedGeneration = mappedDataGeneration = 0;
    probeCode = nullptr;
}

void DynarecR5900::reset()
{
    DYNAREC_PROFILE(profile.activeCacheResets++);
    blocks.clear();
    clearActiveLookups();
    cache.reset();
    mappedGeneration = memory ? memory->getJitMapGeneration() : 0;
    mappedDataGeneration = memory ? memory->getMapGeneration() : 0;
    probeCode = nullptr;
}

bool DynarecR5900::synchronizeMemoryMap()
{
    if (!memory)
        return false;

    uint32_t generation = memory->getJitMapGeneration();
    uint32_t dataGeneration = memory->getMapGeneration();
    if (generation != mappedGeneration)
    {
        reset();
        DYNAREC_PROFILE(profile.mapInvalidations++);
        return true;
    }
    if (dataGeneration == mappedDataGeneration)
        return false;

    // No embedded non-VRAM page pointer changed. Dynamic page caches can
    // point anywhere (including VRAM), so discard those for ALL blocks.
    mappedDataGeneration = dataGeneration;
    DYNAREC_PROFILE(profile.activeVramRefreshes++);
    for (auto &block : blocks)
    {
        block.cachedReadTag = block.cachedWriteTag = 0;
        block.cachedReadPage = block.cachedWritePage = nullptr;
        if (block.mapGeneration == mappedGeneration && block.usesVramMap)
        {
            block.mapGeneration = 0;
            DYNAREC_PROFILE(profile.activeVramBlockInvalidations++);
        }
    }
    // Verification rejects can now have different memory mappings.
    std::memset(activeRejectedKind, 0, sizeof(activeRejectedKind));
    return true;
}

// Retire all versions of this key, without throwing away unrelated code.
void DynarecR5900::invalidateBlockKey(uint32_t pc, bool thumb)
{
    uint32_t key = pc | (thumb ? 1u : 0u);
    if (!blockDirectory.overflowed())
    {
        const uint16_t id = blockDirectory.find(key);
        if (id && id <= blocks.size()) blocks[id - 1].mapGeneration = 0;
    }
    else
        for (auto &block : blocks)
            if (block.guestPc == pc && block.thumb == thumb)
                block.mapGeneration = 0;
    size_t slot = activeLookupSlot(key);
    if (activeRejectedPc[slot] == key) activeRejectedKind[slot] = 0;
    DYNAREC_PROFILE(profile.activeEntryInvalidations++);
}

const R5900CompiledBlock *DynarecR5900::findBlock(uint32_t pc, bool thumb) const
{
    const uint32_t key = pc | (thumb ? 1u : 0u);
    if (!blockDirectory.overflowed())
    {
        uint16_t id = blockDirectory.find(key);
        if (!id || id > blocks.size()) return nullptr;
        const auto &block = blocks[id - 1];
        return block.mapGeneration == mappedGeneration ? &block : nullptr;
    }
    // Defensive fallback if the metadata ceiling is ever raised above
    // directory capacity. Never resurrect an older retired version.
    for (size_t i = blocks.size(); i > 0; --i)
    {
        const auto &block = blocks[i - 1];
        if (block.guestPc == pc && block.thumb == thumb)
            return block.mapGeneration == mappedGeneration ? &block : nullptr;
    }
    return nullptr;
}

R5900CompiledBlock *DynarecR5900::findMutableBlock(uint32_t pc, bool thumb)
{
    auto *block = const_cast<R5900CompiledBlock *>(findBlock(pc, thumb));
    if (block && block->lastUseFrame != usageFrame)
        block->lastUseFrame = usageFrame;
    return block;
}

void DynarecR5900::rememberCompiledCodePages(const R5900CompiledBlock &block, uint32_t id)
{
    if (!memory || block.guestEndPc <= block.guestPc || blocks.empty())
        return;
    uint32_t address = block.guestPc;
    while (address < block.guestEndPc)
    {
        uint32_t offset = address & 0xFFFu;
        uint32_t count = std::min<uint32_t>(4096 - offset, block.guestEndPc - address);
        const auto *page = memory->getDirectReadPage(targetCpuId != 0, address);
        codePageIndex.add(address >> 12, reinterpret_cast<uintptr_t>(page),
            static_cast<uint16_t>(offset), static_cast<uint16_t>(offset + count), id);
        address += count;
    }
}

bool DynarecR5900::compactRetiredBlocks()
{
    // Called only on a cold dispatch before acquiring a block pointer for
    // execution. The executable addresses do not change; rebuild both
    // metadata indices because their stable vector IDs are being reassigned.
    const auto retired = [&](const R5900CompiledBlock &b) {
        return b.mapGeneration != mappedGeneration;
    };
    size_t count = std::count_if(blocks.begin(), blocks.end(), retired);
    if (count < 64)
    {
        // Metadata exhaustion alone should not discard a hot working set
        // when executable bytes are still available. First count eligible
        // cold entries, then evict at most 256 in one cold dispatch. Do not
        // do partial work if the cache is almost entirely live and hot.
        const auto cold = [&](const R5900CompiledBlock &b) {
            return !retired(b) && jitMetadataCold(usageFrame, b.lastUseFrame);
        };
        const size_t available = std::count_if(blocks.begin(), blocks.end(), cold);
        if (available + count < 64) return false;
        size_t evicted = 0;
        for (auto &b : blocks)
        {
            if (evicted >= 256) break;
            if (cold(b))
            {
                b.mapGeneration = 0;
                ++evicted;
            }
        }
        count += evicted;
        DYNAREC_PROFILE(profile.activeMetadataColdEvictions += evicted);
    }
    removeRetiredBlocks();
    return true;
}

void DynarecR5900::removeRetiredBlocks()
{
    const size_t oldCount = blocks.size();
    blocks.erase(std::remove_if(blocks.begin(), blocks.end(), [&](const R5900CompiledBlock &b) {
        return b.mapGeneration != mappedGeneration;
    }), blocks.end());
    if (blocks.size() == oldCount) return;
    blockDirectory.clear();
    codePageIndex.clear();
    for (size_t i = 0; i < blocks.size(); ++i)
    {
        const auto &b = blocks[i];
        blockDirectory.insert(b.guestPc | (b.thumb ? 1u : 0u),
            static_cast<uint16_t>(i + 1));
        rememberCompiledCodePages(b, static_cast<uint32_t>(i));
    }
    DYNAREC_PROFILE(profile.activeMetadataCompactions++;
        profile.activeMetadataReclaimed += oldCount - blocks.size());
}

// Collect the complete executable ownership set at a cold scheduler boundary.
// No native function or block pointer may be in use during reclamation.
// Ordinary block code and live prefix leaves remain at their original address.
bool DynarecR5900::rebuildLiveCodeArena(std::vector<JitCodeArena::WeightedSpan> *weighted)
{
    std::vector<JitCodeArena::Span> live;
    live.reserve(blocks.size() * 2u + 1u);
    if (weighted) { weighted->clear(); weighted->reserve(blocks.size()*2u); }
    JitCodeArena::Span span;
    if (probeCode)
    {
        if (!cache.spanFor(probeCode, 4, span)) return false;
        live.push_back(span);
    }
    for (const auto &b : blocks)
    {
        if (b.mapGeneration != mappedGeneration) continue;
        const uint32_t age = usageFrame - b.lastUseFrame;
        const unsigned cost = !b.activeReady ? 1u :
            (age < 2u ? 64u : age < 15u ? 16u : age < 60u ? 4u : 1u);
        if (!cache.spanFor(b.hostCode,b.hostWords,span)) return false;
        live.push_back(span);
        if (weighted) weighted->push_back({span,cost});
        if (b.nativePrefix.code)
        {
            if (!cache.spanFor(b.nativePrefix.code,b.nativePrefix.hostWords,span)) return false;
            live.push_back(span);
            if (weighted) weighted->push_back({span,std::max(1u,cost/4u)});
        }
        // Fused leaves use successor pointer identity. They are all dropped
        // before addresses can be reused; an old trace can never match a
        // different block subsequently emitted into the same allocation.
        if (b.nativeTrace.code) return false;
    }
    return cache.rebuild(std::move(live));
}

bool DynarecR5900::prepareCompileSpace()
{
    // Worst-case generic emitter: 32 guest ops, plus self-loop setup.
    constexpr size_t maxReservation =
        (R5900_ANALYSIS_MAX_INSTRUCTIONS * 384u + 128u) * sizeof(uint32_t);
    const size_t margin = std::max(maxReservation,
        cache.capacity() / (targetCpuId ? 8u : 16u));
    auto enough = [&] {
        return cache.freeBytes() >= margin && cache.largestFreeBytes() >= maxReservation;
    };
    if (blocks.size() < 2048 && enough()) return true;
#ifdef NOODS_PROFILE
    CodeReclaimScope reclaimWork(profile);
#endif
    const size_t oldBytes = cache.usedBytes();

    // Metadata-only pressure: retain the previous conservative age-based
    // eviction policy first. If everything is hot, retire only the least
    // recent 128 entries instead of throwing away the entire code cache.
    if (blocks.size() >= 2048 && !compactRetiredBlocks())
    {
        std::vector<size_t> oldest;
        oldest.reserve(blocks.size());
        for (size_t i=0;i<blocks.size();++i)
            if (blocks[i].mapGeneration == mappedGeneration) oldest.push_back(i);
        const size_t count = std::min<size_t>(128, oldest.size());
        if (count < oldest.size())
            std::nth_element(oldest.begin(),oldest.begin()+count,oldest.end(),
                [&](size_t a,size_t b) {
                    const uint32_t aa=usageFrame-blocks[a].lastUseFrame;
                    const uint32_t ab=usageFrame-blocks[b].lastUseFrame;
                    return aa != ab ? aa > ab : a < b;
                });
        for (size_t i=0;i<count;++i) blocks[oldest[i]].mapGeneration=0;
        DYNAREC_PROFILE(profile.activeMetadataPressureEvictions+=count);
    }
    // Do not keep any trace identity across a potential executable-address
    // reuse. Prefixes are local to their owner and remain eligible.
    for (auto &b : blocks)
    {
        DYNAREC_PROFILE(if (b.nativeTrace.code) profile.activeCodeRetiredVariants++);
        b.nativeTrace = R5900NativeVariant();
    }

    std::vector<JitCodeArena::WeightedSpan> weighted;
    if (!rebuildLiveCodeArena(&weighted)) return false;
    if (!enough())
    {
        // A bounded 128 KiB window guarantees a contiguous reservation even
        // when retired allocations are fragmented. Score windows by the age
        // of overlapping primary blocks; optional prefix leaves cost less.
        // The startup probe remains pinned. Nothing is relocated.
        JitCodeArena::Span pinned{0,0}, window;
        if (probeCode && !cache.spanFor(probeCode,4,pinned)) return false;
        if (!JitCodeArena::chooseWindow(cache.capacity(),128*1024,weighted,pinned,window))
            return false;
        for (auto &b : blocks)
        {
            if (b.mapGeneration != mappedGeneration) continue;
            JitCodeArena::Span span;
            if (!cache.spanFor(b.hostCode,b.hostWords,span)) return false;
            if (JitCodeArena::overlaps(window,span))
            {
                b.mapGeneration=0;
                DYNAREC_PROFILE(profile.activeCodeRetiredBlocks++);
                continue;
            }
            if (b.nativePrefix.code)
            {
                if (!cache.spanFor(b.nativePrefix.code,b.nativePrefix.hostWords,span)) return false;
                if (JitCodeArena::overlaps(window,span))
                {
                    b.nativePrefix=R5900NativeVariant();
                    DYNAREC_PROFILE(profile.activeCodeRetiredVariants++);
                }
            }
        }
        if (!rebuildLiveCodeArena() || !enough()) return false;
        DYNAREC_PROFILE(profile.activeCodeWindowRetires++);
    }
    removeRetiredBlocks();
    if (blocks.size() >= 2048) return false;
    DYNAREC_PROFILE(profile.activeCodeReclaims++;
        if (oldBytes > cache.usedBytes()) profile.activeCodeReclaimedBytes+=oldBytes-cache.usedBytes());
    (void)oldBytes;
    return true;
}

bool DynarecR5900::blockCodeMatches(const R5900CompiledBlock *candidate) const
{
    if (!memory || !candidate || !candidate->guestInstructions ||
        candidate->guestInstructions > R5900_ANALYSIS_MAX_INSTRUCTIONS)
        return false;
    uint32_t size = candidate->thumb ? 2u : 4u;
    uint32_t i = 0;
    while (i < candidate->guestInstructions)
    {
        uint32_t address = candidate->guestPc + i * size;
        const uint8_t *page = memory->getDirectReadPageCached(targetCpuId != 0, address);
        if (!page) return false;
        uint32_t offset = address & 0xFFFu;
        uint32_t count = std::min(candidate->guestInstructions - i,
            (0x1000u - offset) / size);
        if (!count) return false;
        const void *expected = candidate->codeOpcodes + i * size;
        if (std::memcmp(page + offset, expected, count * size))
            return false;
        i += count;
    }
    return true;
}

bool DynarecR5900::arm7StoreTouchesCode(const R5900CompiledBlock *block,
    uint32_t address, uint8_t size)
{
    if (!block || !memory) return true;
    const uint8_t *writePage = memory->getDirectWritePageCached(1, address);
    if (!writePage) return true;
    if ((address & 0xFFFu) + size > 4096u
        ? writeOverlapsCompiledCode(address, size)
        : writeRangeOverlapsCode(address, size, writePage)) return true;
    const uint32_t width = block->thumb ? 2u : 4u;
    for (unsigned i = 0; i < 2; ++i)
    {
        uint32_t fetch = block->guestEndPc + i * width;
        const uint8_t *readPage = memory->getDirectReadPageCached(1, fetch);
        if (readPage == writePage &&
            (address & 0xFFFu) < (fetch & 0xFFFu) + width &&
            (fetch & 0xFFFu) < (address & 0xFFFu) + size)
            return true;
    }
    return false;
}

bool DynarecR5900::writeRangeOverlapsCode(uint32_t address, uint32_t size,
    const uint8_t *page)
{
    if (!size) return false;
    if (!page || size > 4096u - (address & 4095u)) return true;
    if (blocks.empty()) return false;
    DYNAREC_PROFILE(profile.activeCodeWriteChecks++);
    const uint16_t offset = address & 0xFFFu;
#ifdef NOODS_PROFILE
    uint32_t probes = 0;
#endif
    const bool hit = codePageIndex.overlaps(address >> 12,
        reinterpret_cast<uintptr_t>(page), offset, offset + size,
        [&](uint32_t id) { return id < blocks.size() &&
            blocks[id].mapGeneration == mappedGeneration; },
#ifdef NOODS_PROFILE
        &probes
#else
        nullptr
#endif
        );
    DYNAREC_PROFILE(profile.activeCodeWriteProbes += probes;
        if (hit) profile.activeCodeWriteHits++);
    return hit;
}

bool DynarecR5900::writeOverlapsCompiledCode(uint32_t address, uint8_t size)
{
    if (!memory || !size || blocks.empty()) return false;
    uint32_t remaining = size;
    while (remaining)
    {
        const uint32_t count = std::min<uint32_t>(4096 - (address & 0xFFFu), remaining);
        auto *page = memory->getDirectWritePageCached(targetCpuId != 0, address);
        // Palette/OAM are mirrored 2 KiB arrays, not executable sparse
        // pages. Only exempt the very same direct small-region write that
        // generated stores/rollback use; unknown mappings still fail closed.
        if (!page && !targetCpuId && memory->getArm9SmallRegion(address, count, true))
        {
            DYNAREC_PROFILE(profile.activeSmallRegionWriteChecks++);
        }
        else if (writeRangeOverlapsCode(address, count, page))
            return true;
        address += count;
        remaining -= count;
    }
    return false;
}

void DynarecR5900::retireWrittenCode(uint32_t address, uint8_t size)
{
    uint32_t remaining=size;
    while(remaining)
    {
        uint32_t offset=address&0xFFFu;
        uint32_t count=std::min<uint32_t>(4096-offset,remaining);
        auto *page=memory->getDirectWritePageCached(targetCpuId!=0,address);
        codePageIndex.visit(address>>12,reinterpret_cast<uintptr_t>(page),
            static_cast<uint16_t>(offset),static_cast<uint16_t>(offset+count),
            [&](uint32_t index) {
                if(index>=blocks.size()) return;
                auto &block=blocks[index];
                if(block.mapGeneration!=mappedGeneration) return;
                block.mapGeneration=0;
                uint32_t key=block.guestPc|(block.thumb?1u:0u);
                size_t slot=activeLookupSlot(key);
                if(activeRejectedPc[slot]==key) activeRejectedKind[slot]=0;
                DYNAREC_PROFILE(profile.activeSelectiveRetired++);
            });
        address+=count;
        remaining-=count;
    }
}

bool DynarecR5900::analyzeArmBlock(uint32_t pc, R5900BlockAnalysis *analysis,
    size_t maxInstructions)
{
    if (!memory || !analysis || !maxInstructions)
        return false;

    synchronizeMemoryMap();
    *analysis = R5900BlockAnalysis();
    analysis->startPc = pc;
    maxInstructions = std::min(maxInstructions, R5900_ANALYSIS_MAX_INSTRUCTIONS);
#ifdef NOODS_PROFILE
    profile.compileAttempts++;
    // This lookup is telemetry-only.
    if (findBlock(pc, false))
        profile.lookupHits++;
    else
        profile.lookupMisses++;
#endif

    for (size_t i = 0; i < maxInstructions; i++)
    {
        uint32_t address = pc + static_cast<uint32_t>(i * 4);
        uint8_t *page = memory->getDirectReadPage(0, address);
        if (!page)
        {
            if (analysis->firstUnsupported == 0xFFu)
                analysis->firstUnsupported = static_cast<uint8_t>(i);
            break;
        }

        R5900AnalyzedInstruction &instruction =
            analysis->instructions[analysis->instructionCount];
        instruction.pc = address;
        std::memcpy(&instruction.opcode, page + (address & 0xFFFu),
            sizeof(instruction.opcode));
        Ps2ArmAlu::inspect(instruction.opcode, address, &instruction.info);
        instruction.reason = Ps2ArmAlu::rejectionReason(instruction.opcode);

        Ps2ArmAlu::DecodedHalfwordTransfer halfTransfer;
        Ps2ArmAlu::DecodedByteTransfer byteTransfer;
        Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
        Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
        Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
        if (ArmExtraMem::decode(instruction.opcode).stores ||
            (Ps2ArmAlu::decodeHalfwordTransfer(instruction.opcode,
                &halfTransfer) && !halfTransfer.load) ||
            (Ps2ArmAlu::decodeByteTransfer(instruction.opcode,
                &byteTransfer) && !byteTransfer.load) ||
            (Ps2ArmAlu::decodeSingleTransfer(instruction.opcode,
                &singleTransfer) && !singleTransfer.load) ||
            (Ps2ArmAlu::decodeSingleBlockTransfer(instruction.opcode,
                &blockTransfer) && !blockTransfer.load) ||
            (Ps2ArmAlu::decodeMultiBlockTransfer(instruction.opcode,
                &multiBlockTransfer) && !multiBlockTransfer.load))
        {
            analysis->writesMemory = true;
        }

        analysis->instructionCount++;
        analysis->readMask |= instruction.info.readMask;
        analysis->writeMask |= instruction.info.writeMask;
        if (instruction.reason == Ps2ArmAlu::REJECT_NONE)
            analysis->supportedInstructions++;
        else if (analysis->firstUnsupported == 0xFFu)
            analysis->firstUnsupported = static_cast<uint8_t>(i);

        if (instruction.info.kind == Ps2ArmAlu::KIND_BRANCH)
        {
            analysis->branchTarget = instruction.info.branchTarget;
            analysis->backEdge = instruction.info.backEdge;
        }

        if (instruction.info.terminatesBlock)
            break;
    }

    analysis->endPc = analysis->instructionCount
        ? analysis->instructions[analysis->instructionCount - 1].pc + 4u
        : pc;
#ifdef NOODS_PROFILE
    profile.guestInstructions += analysis->instructionCount;
    profile.supportedInstructions += analysis->supportedInstructions;
    profile.largestBlock = std::max(profile.largestBlock,
        static_cast<uint32_t>(analysis->instructionCount));

    if (analysis->instructionCount && analysis->firstUnsupported == 0xFFu)
    {
        profile.compileSuccess++;
    }
    else
    {
        profile.compileRejected++;
        profile.fallbackCount++;
        Ps2ArmAlu::RejectReason reason = Ps2ArmAlu::REJECT_MEMORY;
        if (analysis->firstUnsupported < analysis->instructionCount)
        {
            const R5900AnalyzedInstruction &unsupported =
                analysis->instructions[analysis->firstUnsupported];
            reason = unsupported.reason;
            recordFallback(profile, unsupported.pc, unsupported.opcode);

            uint32_t rejectedOpcode = unsupported.opcode;
            bool longMultiply =
                (rejectedOpcode & 0x0F8000F0u) == 0x00800090u;
            bool extraTransfer =
                (rejectedOpcode & 0x0E000090u) == 0x00000090u;
            uint8_t extraType =
                static_cast<uint8_t>((rejectedOpcode >> 5) & 0x3u);
            bool signedLoad = extraTransfer &&
                (rejectedOpcode & BIT(20)) &&
                (extraType == 2u || extraType == 3u);
            if (longMultiply)
                profile.longMultiplyRejects++;
            if (signedLoad)
                profile.signedLoadRejects++;
        }
        profile.rejectReason[reason]++;
    }
#endif

    return analysis->instructionCount != 0;
}

bool DynarecR5900::isDirectArmHalfwordAccess(uint32_t opcode,
    uint32_t address) const
{
    Ps2ArmAlu::DecodedHalfwordTransfer transfer;
    if (!memory || !Ps2ArmAlu::decodeHalfwordTransfer(opcode, &transfer))
        return false;
    if (!transfer.byteLoad && (address & 0xFFFu) == 0xFFFu)
        return false;

    return transfer.load
        ? memory->getDirectReadPage(0, address) != nullptr
        : memory->getDirectWritePage(0, address) != nullptr;
}

bool DynarecR5900::isDirectArmWordAccess(uint32_t opcode,
    uint32_t address) const
{
    Ps2ArmAlu::DecodedSingleTransfer transfer;
    if (!memory || !Ps2ArmAlu::decodeSingleTransfer(opcode, &transfer) ||
        (address & 3u) || (address & 0xFFFu) > 0xFFCu)
        return false;

    return transfer.load
        ? memory->getDirectReadPage(0, address) != nullptr
        : memory->getDirectWritePage(0, address) != nullptr;
}

bool DynarecR5900::emitProbe()
{
    // Emit a tiny valid leaf function:
    //   v0 = 0x4E44 ("ND")
    //   return
    // It is executed only as a bootstrap self-test. Its purpose is to validate
    // allocator, encoding and EE cache synchronization without touching emulated state.
    uint32_t *code = cache.reserveWords(4);
    if (!code)
        return false;

    probeCode = code;
    code[0] = R5900::lui(R5900::R_V0, 0);
    code[1] = R5900::ori(R5900::R_V0, R5900::R_V0, 0x4E44);
    code[2] = R5900::jr(R5900::R_RA);
    code[3] = R5900::nop();

    cache.commitWords(4);
    cache.syncExecutable(code, code + 4);
    return true;
}


bool DynarecR5900::runProbe(uint32_t *value) const
{
    if (!probeCode)
        return false;

    typedef uint32_t (*ProbeFunction)();
    ProbeFunction function = reinterpret_cast<ProbeFunction>(probeCode);
    uint32_t result = function();

    if (value)
        *value = result;

    return result == 0x4E44u;
}


namespace
{
struct ArmMemoryWrite
{
    uint32_t address;
    uint32_t before;
    uint32_t after;
    uint8_t size;
};

struct ArmAluState
{
    uint32_t r[16];
    uint32_t cpsr;
    uint32_t nextPc;
    Memory *memory;
    uint32_t memoryFault;
    uint32_t writeCount;
    uint32_t cycles;
    uint32_t readCacheTag;
    uint8_t *readCachePage;
    uint32_t cycleLimit;
    uint32_t guestExecuted;
    uint32_t writeCacheTag;
    uint8_t *writeCachePage;
    ArmMemoryWrite writes[16];

    // Kept after the generated-code ABI payload so every existing R5900
    // offset remains unchanged. 0 = ARM9, 1 = ARM7.
    uint32_t cpuId;
    // Appended after the native payload; existing assembly offsets unchanged.
    uint32_t spsr = 0;
    uint32_t spsrValid = 0;
    Cp15 *cp15 = nullptr;
};
static_assert(offsetof(ArmAluState, cpsr) == 64,
    "R5900 ARM-state CPSR ABI offset");
static_assert(offsetof(ArmAluState, nextPc) == 68,
    "R5900 ARM-state next-PC ABI offset");
static_assert(offsetof(ArmAluState, cycles) == 84,
    "R5900 ARM-state cycle ABI offset");
static_assert(offsetof(ArmAluState, readCacheTag) == 88,
    "R5900 ARM-state read-cache tag ABI offset");
static_assert(offsetof(ArmAluState, readCachePage) == 92,
    "R5900 ARM-state read-cache page ABI offset");
static_assert(offsetof(ArmAluState, cycleLimit) == 96,
    "R5900 ARM-state cycle-limit ABI offset");
static_assert(offsetof(ArmAluState, guestExecuted) == 100,
    "R5900 ARM-state guest-executed ABI offset");
static_assert(offsetof(ArmAluState, writeCacheTag) == 104,
    "R5900 ARM-state write-cache tag ABI offset");
static_assert(offsetof(ArmAluState, writeCachePage) == 108,
    "R5900 ARM-state write-cache page ABI offset");
static_assert(offsetof(ArmAluState, writes) == 112,
    "R5900 ARM-state write-journal ABI offset");
static_assert(offsetof(ArmAluState, cpuId) == 368,
    "R5900 ARM-state CPU-ID ABI offset");
static_assert(offsetof(ArmAluState, spsr) == 372 && offsetof(ArmAluState,spsrValid) == 376,
    "R5900 saved status ABI offsets");
static_assert(sizeof(ArmMemoryWrite) == 16,
    "R5900 ARM write-journal entry ABI size");

void initArmSystemState(ArmAluState &state, const Interpreter &cpu)
{
    state.spsrValid = CpuBackendAccess::readSpsr(cpu, state.spsr);
    state.cp15 = CpuBackendAccess::isArm9(cpu) ? &CpuBackendAccess::getCore(cpu)->cp15 : nullptr;
}

bool applyArmAlu(uint32_t opcode, ArmAluState *state)
{
    Ps2ArmAlu::Decoded decoded;
    if (!state || !Ps2ArmAlu::decode(opcode, &decoded))
        return false;

    bool passed = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    if (!Ps2ArmAlu::execute(opcode, state->r, &state->cpsr))
        return false;

    // The interpreter checks the ARM condition before decoding the operand.
    // A register-specified shift therefore costs its extra cycle only when the
    // instruction actually executes; a failed condition costs exactly 1.
    state->cycles += (passed && decoded.registerShift) ? 2u : 1u;
    return true;
}

uint32_t arm7MultiplyM(int32_t value)
{
    if (value >= -256 && value < 256)
        return 1u;
    if (value >= -65536 && value < 65536)
        return 2u;
    if (value >= -16777216 && value < 16777216)
        return 3u;
    return 4u;
}

// Generated non-leaf calls pass the state in a0 and the opcode in a1.
bool applyArmPsrTransfer(ArmAluState *state, uint32_t opcode)
{
    Ps2ArmAlu::DecodedPsrTransfer decoded;
    if (!state || !Ps2ArmAlu::decodePsrTransfer(opcode, &decoded))
        return false;

    const bool passed =
        Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    if (!passed)
    {
        state->cycles += 1u;
        return true;
    }

    if (decoded.write)
    {
        const uint32_t oldCpsr = state->cpsr;
        uint32_t nextCpsr = oldCpsr;
        if (!Ps2ArmAlu::executePsrTransfer(opcode, state->r, &nextCpsr))
            return false;

        // Mode/T switches need the interpreter's bank/pipeline semantics.
        // A low-byte write with IRQs still enabled can schedule an IRQ even
        // when unchanged, so do not speculate it in a differential block.
        if (((nextCpsr ^ oldCpsr) & 0x3Fu) ||
            ((decoded.fieldMask & 1u) && !(nextCpsr & 0x80u)))
        {
            state->memoryFault = 1u;
            state->cycles += 1u;
            return false;
        }
        state->cpsr = nextCpsr;
        state->cycles += 1u;
        return true;
    }

    if (!Ps2ArmAlu::executePsrTransfer(opcode, state->r, &state->cpsr))
        return false;
    state->cycles += state->cpuId ? 1u : 2u;
    return true;
}

bool applyArmMultiply(uint32_t opcode, ArmAluState *state)
{
    Ps2ArmAlu::DecodedMultiply decoded;
    if (!state || !Ps2ArmAlu::decodeMultiply(opcode, &decoded))
        return false;

    bool passed = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    int32_t multiplier = static_cast<int32_t>(state->r[decoded.rs]);
    if (!Ps2ArmAlu::executeMultiply(opcode, state->r, &state->cpsr))
        return false;

    if (!passed)
    {
        state->cycles += 1u;
    }
    else if (state->cpuId)
    {
        // Match Interpreter::mul/mla/muls/mlas on ARM7. Rs determines m from
        // multiplier early termination: upper [31:8]/[31:16]/[31:24] bits
        // must all be sign bits for m=1/2/3. S changes flags but adds no cycles.
        uint32_t m = arm7MultiplyM(multiplier);
        state->cycles += m + 1u + (decoded.accumulate ? 1u : 0u);
    }
    else
    {
        // ARM9 has the existing fixed timing model.
        state->cycles += decoded.setFlags ? 4u : 2u;
    }
    return true;
}

bool applyArmLongMultiply(uint32_t opcode, ArmAluState *state)
{
    Ps2ArmAlu::DecodedLongMultiply decoded;
    if (!state || !Ps2ArmAlu::decodeLongMultiply(opcode, &decoded))
        return false;

    bool passed = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    int32_t multiplier = static_cast<int32_t>(state->r[decoded.rs]);
    if (!Ps2ArmAlu::executeLongMultiply(opcode, state->r, &state->cpsr))
        return false;

    if (!passed)
    {
        state->cycles += 1u;
    }
    else if (state->cpuId)
    {
        uint32_t m = arm7MultiplyM(multiplier);
        state->cycles += m + 2u + (decoded.accumulate ? 1u : 0u);
    }
    else
    {
        state->cycles += decoded.setFlags ? 5u : 3u;
    }
    return true;
}

uint8_t *getArm9CachedReadPage(ArmAluState *state, uint32_t address)
{
    if (!state || !state->memory)
        return nullptr;

    uint32_t tag = (address >> 12) + 1u;
    if (state->readCacheTag == tag && state->readCachePage)
        return state->readCachePage;

    uint8_t *page = state->memory->getDirectReadPageCached(state->cpuId != 0, address);
    if (!page)
        return nullptr;

    state->readCacheTag = tag;
    state->readCachePage = page;
    return page;
}

bool readDirectArm9Halfword(void *context, uint32_t address, uint16_t *value)
{
    ArmAluState *state = static_cast<ArmAluState*>(context);
    Memory *memory = state ? state->memory : nullptr;
    uint32_t offset = address & 0xFFFu;
    if (!memory || !value || (address & 1u) || offset == 0xFFFu)
        return false;

    uint8_t *data = !state->cpuId ? memory->getArm9SmallRegion(address, 2) : nullptr;
    if (!data)
    {
        uint8_t *page = getArm9CachedReadPage(state, address);
        if (!page) return false;
        data = page + offset;
    }
    std::memcpy(value, data, sizeof(*value));
    return true;
}

uint32_t refillArm9ByteReadCache(ArmAluState *state,
    uint32_t address)
{
    if (!state || !state->memory)
    {
        if (state)
            state->memoryFault = 1;
        return 0;
    }

    if (!state->cpuId)
        if (uint8_t *data = state->memory->getArm9SmallRegion(address, 1))
        {
            return *data;
        }

    uint8_t *page = state->memory->getDirectReadPageCached(state->cpuId != 0, address);
    if (!page)
    {
        state->memoryFault = 1;
        return 0;
    }

    state->readCacheTag = (address >> 12) + 1u;
    state->readCachePage = page;
    return page[address & 0xFFFu];
}

uint32_t refillArm9WordReadCache(ArmAluState *state,
    uint32_t address)
{
    if (!state || !state->memory || (address & 3u) ||
        (address & 0xFFFu) > 0xFFCu)
    {
        if (state)
            state->memoryFault = 1;
        return 0;
    }

    if (!state->cpuId)
        if (uint8_t *data = state->memory->getArm9SmallRegion(address, 4))
        {
            uint32_t value;
            std::memcpy(&value, data, sizeof(value));
            return value;
        }

    uint8_t *page = state->memory->getDirectReadPageCached(state->cpuId != 0, address);
    if (!page)
    {
        state->memoryFault = 1;
        return 0;
    }

    state->readCacheTag = (address >> 12) + 1u;
    state->readCachePage = page;
    uint32_t offset = address & 0xFFFu;
    uint32_t value;
    std::memcpy(&value,page+offset,sizeof(value));
    return value;
}

uint32_t refillArm9HalfwordReadCache(ArmAluState *state,
    uint32_t address)
{
    if (!state || !state->memory || (address & 1u) ||
        (address & 0xFFFu) == 0xFFFu)
    {
        if (state)
            state->memoryFault = 1;
        return 0;
    }

    if (!state->cpuId)
        if (uint8_t *data = state->memory->getArm9SmallRegion(address, 2))
        {
            uint16_t value;
            std::memcpy(&value, data, sizeof(value));
            return value;
        }

    uint8_t *page = state->memory->getDirectReadPageCached(state->cpuId != 0, address);
    if (!page)
    {
        state->memoryFault = 1;
        return 0;
    }

    state->readCacheTag = (address >> 12) + 1u;
    state->readCachePage = page;
    uint32_t offset = address & 0xFFFu;
    uint16_t value;
    std::memcpy(&value,page+offset,sizeof(value));
    return value;
}

uint8_t *getArm9CachedWritePage(ArmAluState *state, uint32_t address)
{
    if (!state || !state->memory)
        return nullptr;

    uint32_t tag = (address >> 12) + 1u;
    if (state->writeCacheTag == tag && state->writeCachePage)
        return state->writeCachePage;

    uint8_t *page = state->memory->getDirectWritePageCached(state->cpuId != 0, address);
    if (!page)
        return nullptr;

    state->writeCacheTag = tag;
    state->writeCachePage = page;
    return page;
}

bool writeDirectArm9Halfword(void *context, uint32_t address, uint16_t value)
{
    ArmAluState *state = static_cast<ArmAluState*>(context);
    Memory *memory = state ? state->memory : nullptr;
    uint32_t offset = address & 0xFFFu;
    if (!memory || (address & 1u) || offset == 0xFFFu || state->writeCount >= 16)
        return false;

    uint8_t *data = !state->cpuId ? memory->getArm9SmallRegion(address, 2, true) : nullptr;
    if (!data)
    {
        uint8_t *page = getArm9CachedWritePage(state, address);
        if (!page) return false;
        data = page + offset;
    }

    ArmMemoryWrite &write = state->writes[state->writeCount++];
    write.address = address;
    uint16_t before;
    std::memcpy(&before, data, sizeof(before));
    write.before = before;
    write.after = value;
    write.size = 2;
    std::memcpy(data, &value, sizeof(uint16_t));
    return true;
}

void restoreArmMemoryWrites(ArmAluState *state)
{
    if (!state || !state->memory)
        return;

    for (uint32_t i = state->writeCount; i > 0; i--)
    {
        const ArmMemoryWrite &write = state->writes[i - 1];
        uint32_t offset = write.address & 0xFFFu;
        if (!write.size || offset + write.size > 0x1000u) continue;
        uint8_t *data = !state->cpuId ? state->memory->getArm9SmallRegion(write.address, write.size, true) : nullptr;
        if (!data)
        {
            uint8_t *page = state->memory->getDirectWritePageCached(state->cpuId != 0, write.address);
            if (!page) continue;
            data = page + offset;
        }
        data[0] = static_cast<uint8_t>(write.before);
        if (write.size >= 2)
            data[1] = static_cast<uint8_t>(write.before >> 8);
        if (write.size == 4)
        {
            data[2] = static_cast<uint8_t>(write.before >> 16);
            data[3] = static_cast<uint8_t>(write.before >> 24);
        }
    }
}

class ArmMemoryWriteGuard
{
    public:
        explicit ArmMemoryWriteGuard(ArmAluState *state): state(state) {}
        ~ArmMemoryWriteGuard() { restoreNow(); }

        void restoreNow()
        {
            if (!active)
                return;
            restoreArmMemoryWrites(state);
            active = false;
        }

        void dismiss() { active = false; }

    private:
        ArmAluState *state;
        bool active = true;
};

// Store helpers are defined below their matching read helpers. Keep the
// predecoded store fast path independent of source ordering.
bool writeDirectArm9Byte(void *context, uint32_t address, uint8_t value);
bool writeDirectArm9Word(void *context, uint32_t address, uint32_t value);

bool applyArmHalfwordRegisterStoreFast(ArmAluState *state,
    uint32_t packed)
{
    if (!state || !state->memory)
        return false;

    uint8_t rn = static_cast<uint8_t>(packed & 0xFu);
    uint8_t rd = static_cast<uint8_t>((packed >> 4) & 0xFu);
    uint8_t rm = static_cast<uint8_t>((packed >> 8) & 0xFu);
    bool addOffset = (packed & BIT(12)) != 0;
    bool preIndex = (packed & BIT(13)) != 0;
    bool writeBack = (packed & BIT(14)) != 0;

    uint32_t base = state->r[rn];
    uint32_t offset = state->r[rm];
    uint32_t adjusted = addOffset ? base + offset : base - offset;
    uint32_t address = preIndex ? adjusted : base;

    if (!writeDirectArm9Halfword(state, address,
        static_cast<uint16_t>(state->r[rd])))
    {
        state->memoryFault = 1;
        return false;
    }

    if (writeBack)
        state->r[rn] = adjusted;
    return true;
}

bool applyArmRegisterStoreFast(ArmAluState *state, uint32_t packed)
{
    if (!state || !state->memory)
        return false;

    uint8_t rn = static_cast<uint8_t>(packed & 0xFu);
    uint8_t rd = static_cast<uint8_t>((packed >> 4) & 0xFu);
    uint8_t rm = static_cast<uint8_t>((packed >> 8) & 0xFu);
    bool addOffset = (packed & BIT(12)) != 0;
    bool writeBack = (packed & BIT(13)) != 0;
    bool word = (packed & BIT(14)) != 0;
    uint8_t shiftType = static_cast<uint8_t>((packed >> 15) & 3u);
    uint8_t shiftAmount = static_cast<uint8_t>((packed >> 17) & 0x1Fu);
    bool preIndex = (packed & BIT(22)) != 0;

    uint32_t offset = 0;
    if (!Ps2ArmAlu::applyImmediateShift(state->r[rm], shiftType,
        shiftAmount, &offset))
    {
        state->memoryFault = 1;
        return false;
    }

    uint32_t base = state->r[rn];
    uint32_t adjusted = addOffset ? base + offset : base - offset;
    uint32_t address = preIndex ? adjusted : base;
    bool ok = word
        ? writeDirectArm9Word(state, address, state->r[rd])
        : writeDirectArm9Byte(state, address,
            static_cast<uint8_t>(state->r[rd]));
    if (!ok)
    {
        state->memoryFault = 1;
        return false;
    }

    if (writeBack)
        state->r[rn] = adjusted;
    return true;
}

bool applyArmImmediateStoreFast(ArmAluState *state, uint32_t packed)
{
    if (!state || !state->memory)
        return false;

    uint8_t rn = static_cast<uint8_t>(packed & 0xFu);
    uint8_t rd = static_cast<uint8_t>((packed >> 4) & 0xFu);
    uint32_t offset = (packed >> 8) & 0xFFFu;
    bool addOffset = (packed & BIT(20)) != 0;
    bool preIndex = (packed & BIT(21)) != 0;
    bool writeBack = (packed & BIT(22)) != 0;
    uint8_t sizeCode = static_cast<uint8_t>((packed >> 23) & 3u);

    uint32_t base = state->r[rn];
    uint32_t adjusted = addOffset ? base + offset : base - offset;
    uint32_t address = preIndex ? adjusted : base;
    bool ok = false;

    switch (sizeCode)
    {
        case 0:
            ok = writeDirectArm9Byte(state, address,
                static_cast<uint8_t>(state->r[rd]));
            break;
        case 1:
            ok = writeDirectArm9Halfword(state, address,
                static_cast<uint16_t>(state->r[rd]));
            break;
        case 2:
            ok = writeDirectArm9Word(state, address, state->r[rd]);
            break;
        default:
            break;
    }

    if (!ok)
    {
        state->memoryFault = 1;
        return false;
    }

    if (writeBack)
        state->r[rn] = adjusted;
    return true;
}

bool applyArmHalfwordTransfer(ArmAluState *state, uint32_t opcode)
{
    if (!state || !state->memory)
        return false;

    Ps2ArmAlu::DecodedHalfwordTransfer decoded;
    if (!Ps2ArmAlu::decodeHalfwordTransfer(opcode, &decoded))
        return false;
    bool passed = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);

    if (!passed)
    {
        state->cycles += 1u;
        return true;
    }

    if (decoded.signedLoad)
    {
        uint32_t base = state->r[decoded.rn];
        uint32_t offset = decoded.immediate
            ? decoded.immediateOffset : state->r[decoded.rm];
        uint32_t adjusted =
            decoded.addOffset ? base + offset : base - offset;
        uint32_t address = decoded.preIndex ? adjusted : base;

        if (decoded.byteLoad)
        {
            uint8_t *page = getArm9CachedReadPage(state, address);
            if (!page)
            {
                state->memoryFault = 1;
                return false;
            }
            state->r[decoded.rd] = static_cast<uint32_t>(
                static_cast<int32_t>(static_cast<int8_t>(
                    page[address & 0xFFFu])));
        }
        else
        {
            uint16_t value = 0;
            if (!readDirectArm9Halfword(state, address & ~1u, &value))
            {
                state->memoryFault = 1;
                return false;
            }
            state->r[decoded.rd] = Ps2ArmAlu::signedHalfwordValue(
                value, address, state->cpuId != 0);
        }

        if (decoded.writeBack)
            state->r[decoded.rn] = adjusted;
        state->cycles += state->cpuId ? 3u : 1u;
        return true;
    }

    if (Ps2ArmAlu::executeHalfwordTransfer(opcode, state->r, &state->cpsr,
        state, readDirectArm9Halfword, writeDirectArm9Halfword))
    {
        if (state->cpuId)
            state->cycles += decoded.load ? 3u : 2u;
        else
            state->cycles += 1u;
        return true;
    }

    state->memoryFault = 1;
    return false;
}

bool readDirectArm9Byte(void *context, uint32_t address, uint8_t *value)
{
    ArmAluState *state = static_cast<ArmAluState*>(context);
    Memory *memory = state ? state->memory : nullptr;
    if (!memory || !value)
        return false;
    uint8_t *data = !state->cpuId ? memory->getArm9SmallRegion(address, 1) : nullptr;
    if (!data)
    {
        uint8_t *page = getArm9CachedReadPage(state, address);
        if (!page) return false;
        data = page + (address & 0xFFFu);
    }
    *value = *data;
    return true;
}

bool writeDirectArm9Byte(void *context, uint32_t address, uint8_t value)
{
    ArmAluState *state = static_cast<ArmAluState*>(context);
    Memory *memory = state ? state->memory : nullptr;
    if (!memory || state->writeCount >= 16)
        return false;
    uint32_t offset = address & 0xFFFu;
    uint8_t *data = !state->cpuId ? memory->getArm9SmallRegion(address, 1, true) : nullptr;
    if (!data)
    {
        uint8_t *page = getArm9CachedWritePage(state, address);
        if (!page) return false;
        data = page + offset;
    }
    ArmMemoryWrite &entry = state->writes[state->writeCount++];
    entry.address = address;
    entry.before = data[0];
    entry.after = value;
    entry.size = 1;
    data[0] = value;
    return true;
}

bool readDirectArm9Word(void *context, uint32_t address, uint32_t *value)
{
    ArmAluState *state = static_cast<ArmAluState*>(context);
    Memory *memory = state ? state->memory : nullptr;
    uint32_t offset = address & 0xFFFu;
    if (!memory || !value || (address & 3u) || offset > 0xFFCu)
        return false;

    uint8_t *data = !state->cpuId ? memory->getArm9SmallRegion(address, 4) : nullptr;
    if (!data)
    {
        uint8_t *page = getArm9CachedReadPage(state, address);
        if (!page) return false;
        data = page + offset;
    }
    std::memcpy(value, data, sizeof(*value));
    return true;
}

bool writeDirectArm9Word(void *context, uint32_t address, uint32_t value)
{
    ArmAluState *state = static_cast<ArmAluState*>(context);
    Memory *memory = state ? state->memory : nullptr;
    uint32_t offset = address & 0xFFFu;
    if (!memory || (address & 3u) || offset > 0xFFCu ||
        state->writeCount >= 16)
        return false;

    uint8_t *data = !state->cpuId ? memory->getArm9SmallRegion(address, 4, true) : nullptr;
    if (!data)
    {
        uint8_t *page = getArm9CachedWritePage(state, address);
        if (!page) return false;
        data = page + offset;
    }

    ArmMemoryWrite &write = state->writes[state->writeCount++];
    write.address = address;
    std::memcpy(&write.before, data, sizeof(value));
    write.after = value;
    write.size = 4;
    std::memcpy(data, &value, sizeof(value));
    return true;
}

bool readDirectWordBatch(ArmAluState *state,uint32_t addr,unsigned count,uint32_t *values)
{
    if (ArmWordBatch::read(addr,count,values,[&](uint32_t a) {
        return getArm9CachedReadPage(state,a);
    })) return true;
    for(unsigned i=0;i<count;++i) if(!readDirectArm9Word(state,addr+i*4,&values[i])) return false;
    return true;
}
bool writeDirectWordBatch(ArmAluState *state,uint32_t addr,unsigned count,const uint32_t *values)
{
    if (state->writeCount>16 || count>16-state->writeCount) return false;
    if (ArmWordBatch::write(addr,count,values,state->writes,state->writeCount,16,
        [&](uint32_t a) { return getArm9CachedWritePage(state,a); })) return true;
    for(unsigned i=0;i<count;++i) if(!writeDirectArm9Word(state,addr+i*4,values[i])) return false;
    return true;
}

bool applyArmByteTransfer(ArmAluState *state, uint32_t opcode)
{
    if (!state || !state->memory)
        return false;

    Ps2ArmAlu::DecodedByteTransfer decoded;
    if (!Ps2ArmAlu::decodeByteTransfer(opcode, &decoded))
        return false;
    bool passed = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);

    if (Ps2ArmAlu::executeByteTransfer(opcode, state->r, &state->cpsr,
        state, readDirectArm9Byte, writeDirectArm9Byte))
    {
        if (!passed)
            state->cycles += 1u;
        else if (state->cpuId)
            state->cycles += decoded.load ? 3u : 2u;
        else
            state->cycles += 1u;
        return true;
    }
    state->memoryFault = 1;
    return false;
}

bool applyArmLiteralLoad(ArmAluState *state, uint32_t opcode, uint32_t pc)
{
    if (!state || !state->memory)
        return false;

    Ps2ArmAlu::DecodedLiteralLoad decoded;
    if (!Ps2ArmAlu::decodeLiteralLoad(opcode, &decoded))
        return false;
    bool passed = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);

    if (Ps2ArmAlu::executeLiteralLoad(opcode, pc, state->r, &state->cpsr,
        state, readDirectArm9Word))
    {
        if (!passed)
            state->cycles += 1u;
        else
            state->cycles += state->cpuId ? 3u : 1u;
        return true;
    }
    state->memoryFault = 1;
    return false;
}

bool applyArmSingleTransfer(ArmAluState *state, uint32_t opcode)
{
    if (!state || !state->memory)
        return false;

    Ps2ArmAlu::DecodedSingleTransfer decoded;
    if (!Ps2ArmAlu::decodeSingleTransfer(opcode, &decoded))
        return false;
    bool passed = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);

    if (Ps2ArmAlu::executeSingleTransfer(opcode, state->r, &state->cpsr,
        state, readDirectArm9Word, writeDirectArm9Word))
    {
        if (!passed)
            state->cycles += 1u;
        else if (state->cpuId)
            state->cycles += decoded.load ? 3u : 2u;
        else
            state->cycles += 1u;
        return true;
    }

    state->memoryFault = 1;
    return false;
}

bool applyArmBranchExchangeAt(ArmAluState *state, uint32_t opcode,
    uint32_t pc)
{
    if (!state)
        return false;
    Ps2ArmAlu::DecodedBranchExchange decoded;
    if (!Ps2ArmAlu::decodeBranchExchange(opcode, &decoded))
        return false;
    // BLX register is ARM9-only in NooDS. Never let the ARM7 portable shadow
    // accidentally validate it just because the common decoder recognizes it.
    if (decoded.link && state->cpuId)
        return false;

    bool taken = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    if (!Ps2ArmAlu::executeBranchExchange(opcode, state->r,
        &state->cpsr, &state->nextPc, pc))
        return false;
    state->cycles += taken ? 3u : 1u;
    return true;
}

bool applyArmBranchExchange(ArmAluState *state, uint32_t opcode)
{
    Ps2ArmAlu::DecodedBranchExchange decoded;
    if (!Ps2ArmAlu::decodeBranchExchange(opcode, &decoded) || decoded.link)
        return false;
    return applyArmBranchExchangeAt(state, opcode, 0);
}

bool applyArmBranch(ArmAluState *state, uint32_t opcode, uint32_t pc)
{
    if (!state)
        return false;
    Ps2ArmAlu::DecodedBranch decoded;
    if (!Ps2ArmAlu::decodeBranch(opcode, &decoded))
        return false;
    bool taken = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    if (!Ps2ArmAlu::executeBranch(opcode, pc, state->cpsr,
        &state->nextPc, state->r))
        return false;
    state->cycles += taken ? 3u : 1u;
    return true;
}

bool applyArmSingleBlockTransferFast(ArmAluState *state,
    uint32_t packed)
{
    if (!state || !state->memory)
        return false;

    uint8_t rn = static_cast<uint8_t>(packed & 0xFu);
    uint8_t reg = static_cast<uint8_t>((packed >> 4) & 0xFu);
    bool load = (packed & BIT(8)) != 0;
    bool writeBack = (packed & BIT(9)) != 0;
    uint32_t address = state->r[rn];

    if (load)
    {
        uint32_t value = 0;
        if (!readDirectArm9Word(state, address, &value))
        {
            state->memoryFault = 1;
            return false;
        }
        state->r[reg] = value;
    }
    else if (!writeDirectArm9Word(state, address, state->r[reg]))
    {
        state->memoryFault = 1;
        return false;
    }

    if (writeBack)
        state->r[rn] = address + 4u;
    return true;
}

bool applyArmSingleBlockTransfer(ArmAluState *state, uint32_t opcode)
{
    if (!state || !state->memory)
        return false;
    Ps2ArmAlu::DecodedSingleBlockTransfer decoded;
    if (!Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &decoded))
        return false;
    bool taken = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    if (Ps2ArmAlu::executeSingleBlockTransfer(opcode, state->r, &state->cpsr,
        state, readDirectArm9Word, writeDirectArm9Word))
    {
        if (!taken)
            state->cycles += 1u;
        else if (state->cpuId)
            state->cycles += decoded.load ? 3u : 2u;
        else
            state->cycles += 2u;
        return true;
    }

    state->memoryFault = 1;
    return false;
}

bool applyArmMultiBlockTransfer(ArmAluState *state, uint32_t opcode)
{
    if (!state || !state->memory)
        return false;

    Ps2ArmAlu::DecodedMultiBlockTransfer decoded;
    if (!Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &decoded))
        return false;
    bool taken = Ps2ArmAlu::conditionPassed(decoded.condition, state->cpsr);
    if (Ps2ArmAlu::executeMultiBlockTransfer(opcode, state->r, &state->cpsr,
        state, readDirectArm9Word, writeDirectArm9Word))
    {
        if (!taken)
            state->cycles += 1u;
        else if (state->cpuId)
            state->cycles += decoded.count + (decoded.load ? 2u : 1u);
        else
            state->cycles += std::max<uint32_t>(2u, decoded.count);
        return true;
    }

    state->memoryFault = 1;
    return false;
}

bool applyArmMultiBlockTransferFast(ArmAluState *state, uint32_t opcode)
{
    if (!state || !state->memory)
        return false;

    if (Ps2ArmAlu::executeMultiBlockTransfer(opcode, state->r, &state->cpsr,
        state, readDirectArm9Word, writeDirectArm9Word))
        return true;

    state->memoryFault = 1;
    return false;
}

size_t emitArmCycleAdd(uint32_t amount, uint32_t *code,
    bool registerCycles = false)
{
    if (!code || !amount || amount > 0x7FFFu)
        return 0;

    // Multi-instruction blocks keep their cycle accumulator in caller-saved
    // t8. Standalone self-test snippets retain the old memory-backed form.
    if (registerCycles)
    {
        code[0] = R5900::addiu(R5900::R_T8, R5900::R_T8,
            static_cast<int16_t>(amount));
        return 1;
    }

    size_t words = 0;
    code[words++] = R5900::lw(R5900::R_T6, 84, R5900::R_A0);
    code[words++] = R5900::addiu(R5900::R_T6, R5900::R_T6,
        static_cast<int16_t>(amount));
    code[words++] = R5900::sw(R5900::R_T6, 84, R5900::R_A0);
    return words;
}

size_t emitArmCondition(uint8_t condition, uint32_t *code,
    bool registerCpsr = false)
{
    if (!code || condition == 0xEu)
        return 0;

    size_t words = 0;
    int cpsrSource = registerCpsr ? R5900::R_V1 : R5900::R_T5;
    if (!registerCpsr)
        code[words++] = R5900::lw(cpsrSource, 64, R5900::R_A0);
    switch (condition & 0xFu)
    {
        case 0x0: // EQ: Z
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 30);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0x1: // NE: !Z
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 30);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::xori(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0x2: // CS: C
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 29);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0x3: // CC: !C
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 29);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::xori(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0x4: // MI: N
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 31);
            break;
        case 0x5: // PL: !N
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 31);
            code[words++] = R5900::xori(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0x6: // VS: V
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 28);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0x7: // VC: !V
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 28);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::xori(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0x8: // HI: C && !Z
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 29);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::srl(R5900::R_T6, cpsrSource, 30);
            code[words++] = R5900::andi(R5900::R_T6, R5900::R_T6, 1);
            code[words++] = R5900::xori(R5900::R_T6, R5900::R_T6, 1);
            code[words++] = R5900::and_(R5900::R_T7, R5900::R_T7, R5900::R_T6);
            break;
        case 0x9: // LS: !C || Z
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 29);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::xori(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::srl(R5900::R_T6, cpsrSource, 30);
            code[words++] = R5900::andi(R5900::R_T6, R5900::R_T6, 1);
            code[words++] = R5900::or_(R5900::R_T7, R5900::R_T7, R5900::R_T6);
            break;
        case 0xA: // GE: N == V
        case 0xB: // LT: N != V
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 31);
            code[words++] = R5900::srl(R5900::R_T6, cpsrSource, 28);
            code[words++] = R5900::andi(R5900::R_T6, R5900::R_T6, 1);
            code[words++] = R5900::xor_(R5900::R_T7, R5900::R_T7, R5900::R_T6);
            if (condition == 0xAu)
                code[words++] = R5900::xori(R5900::R_T7, R5900::R_T7, 1);
            break;
        case 0xC: // GT: !Z && N == V
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 30);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::xori(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::srl(R5900::R_T6, cpsrSource, 31);
            code[words++] = R5900::srl(R5900::R_T4, cpsrSource, 28);
            code[words++] = R5900::andi(R5900::R_T4, R5900::R_T4, 1);
            code[words++] = R5900::xor_(R5900::R_T6, R5900::R_T6, R5900::R_T4);
            code[words++] = R5900::xori(R5900::R_T6, R5900::R_T6, 1);
            code[words++] = R5900::and_(R5900::R_T7, R5900::R_T7, R5900::R_T6);
            break;
        case 0xD: // LE: Z || N != V
            code[words++] = R5900::srl(R5900::R_T7, cpsrSource, 30);
            code[words++] = R5900::andi(R5900::R_T7, R5900::R_T7, 1);
            code[words++] = R5900::srl(R5900::R_T6, cpsrSource, 31);
            code[words++] = R5900::srl(R5900::R_T4, cpsrSource, 28);
            code[words++] = R5900::andi(R5900::R_T4, R5900::R_T4, 1);
            code[words++] = R5900::xor_(R5900::R_T6, R5900::R_T6, R5900::R_T4);
            code[words++] = R5900::or_(R5900::R_T7, R5900::R_T7, R5900::R_T6);
            break;
        default: // NV never executes as a normal ARM data instruction.
            code[words++] = R5900::or_(R5900::R_T7,
                R5900::R_ZERO, R5900::R_ZERO);
            break;
    }
    return words;
}

size_t emitArmEqNeBranchFromResult(uint32_t opcode, uint32_t pc,
    uint32_t *code, bool registerCycles)
{
    Ps2ArmAlu::DecodedBranch decoded;
    if (!code || !Ps2ArmAlu::decodeBranch(opcode, &decoded) ||
        decoded.link ||
        (decoded.condition != 0x0u && decoded.condition != 0x1u))
        return 0;

    uint32_t fallthrough = pc + 4u;
    uint32_t target = pc + 8u + static_cast<uint32_t>(decoded.offset);
    size_t words = 0;

    // Base branch cost is one cycle. The previous S instruction left the
    // exact result in t2, so EQ/NE can test Z without re-extracting CPSR.Z.
    // Write the fallthrough first because a generated self-loop may arrive
    // here with nextPc still holding the target from a previous iteration.
    words += emitArmCycleAdd(1, code + words, registerCycles);
    code[words++] = R5900::lui(R5900::R_T3,
        static_cast<uint16_t>(fallthrough >> 16));
    code[words++] = R5900::ori(R5900::R_T3, R5900::R_T3,
        static_cast<uint16_t>(fallthrough));
    code[words++] = R5900::sw(R5900::R_T3, 68, R5900::R_A0);
    size_t notTakenBranch = words;
    code[words++] = (decoded.condition == 0x0u)
        ? R5900::bne(R5900::R_T2, R5900::R_ZERO, 0)
        : R5900::beq(R5900::R_T2, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    // Taken B costs three cycles total.
    words += emitArmCycleAdd(2, code + words, registerCycles);
    code[words++] = R5900::lui(R5900::R_T3,
        static_cast<uint16_t>(target >> 16));
    code[words++] = R5900::ori(R5900::R_T3, R5900::R_T3,
        static_cast<uint16_t>(target));
    code[words++] = R5900::sw(R5900::R_T3, 68, R5900::R_A0);

    size_t done = words;
    size_t distance = done - (notTakenBranch + 1);
    if (distance > 0x7FFFu)
        return 0;
    code[notTakenBranch] = (decoded.condition == 0x0u)
        ? R5900::bne(R5900::R_T2, R5900::R_ZERO,
            static_cast<int16_t>(distance))
        : R5900::beq(R5900::R_T2, R5900::R_ZERO,
            static_cast<int16_t>(distance));
    return words;
}

size_t emitArmCcCsBranchFromCompare(uint32_t opcode, uint32_t pc,
    uint32_t *code, bool registerCycles)
{
    Ps2ArmAlu::DecodedBranch decoded;
    if (!code || !Ps2ArmAlu::decodeBranch(opcode, &decoded) ||
        decoded.link ||
        (decoded.condition != 0x2u && decoded.condition != 0x3u))
        return 0;

    uint32_t fallthrough = pc + 4u;
    uint32_t target = pc + 8u + static_cast<uint32_t>(decoded.offset);
    size_t words = 0;

    // CMP has already produced the exact architectural flags, so CPSR stays
    // correct for later observation. T0 and T1 still hold CMP's unsigned
    // operands here: T0 < T1 is precisely the borrow condition (C == 0).
    words += emitArmCycleAdd(1, code + words, registerCycles);
    code[words++] = R5900::lui(R5900::R_T3,
        static_cast<uint16_t>(fallthrough >> 16));
    code[words++] = R5900::ori(R5900::R_T3, R5900::R_T3,
        static_cast<uint16_t>(fallthrough));
    code[words++] = R5900::sw(R5900::R_T3, 68, R5900::R_A0);
    code[words++] = R5900::sltu(R5900::R_T7,
        R5900::R_T0, R5900::R_T1);

    size_t notTakenBranch = words;
    // CS/HS is taken when there is no borrow; CC/LO is taken on borrow.
    code[words++] = (decoded.condition == 0x2u)
        ? R5900::bne(R5900::R_T7, R5900::R_ZERO, 0)
        : R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    // Taken B costs three cycles total.
    words += emitArmCycleAdd(2, code + words, registerCycles);
    code[words++] = R5900::lui(R5900::R_T3,
        static_cast<uint16_t>(target >> 16));
    code[words++] = R5900::ori(R5900::R_T3, R5900::R_T3,
        static_cast<uint16_t>(target));
    code[words++] = R5900::sw(R5900::R_T3, 68, R5900::R_A0);

    size_t done = words;
    size_t distance = done - (notTakenBranch + 1);
    if (distance > 0x7FFFu)
        return 0;
    code[notTakenBranch] = (decoded.condition == 0x2u)
        ? R5900::bne(R5900::R_T7, R5900::R_ZERO,
            static_cast<int16_t>(distance))
        : R5900::beq(R5900::R_T7, R5900::R_ZERO,
            static_cast<int16_t>(distance));
    return words;
}

size_t emitArmBranchInstruction(uint32_t opcode, uint32_t pc, uint32_t *code,
    bool registerCycles = false, bool registerCpsr = false,
    bool reuseCondition = false)
{
    if (!code)
        return 0;

    Ps2ArmAlu::DecodedBranch decoded;
    if (!Ps2ArmAlu::decodeBranch(opcode, &decoded))
        return 0;

    uint32_t fallthrough = pc + 4u;
    uint32_t target = pc + 8u + static_cast<uint32_t>(decoded.offset);
    size_t words = 0;

    // Every ARM instruction consumes one cycle even when its condition fails.
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        code[words++] = R5900::lui(R5900::R_T2,
            static_cast<uint16_t>(fallthrough >> 16));
        code[words++] = R5900::ori(R5900::R_T2, R5900::R_T2,
            static_cast<uint16_t>(fallthrough));
        if (!reuseCondition)
            words += emitArmCondition(decoded.condition, code + words,
                registerCpsr);

        // Patch this after cycle emission: register-backed accounting is one
        // host instruction while the standalone memory-backed form is three.
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
        words += emitArmCycleAdd(2, code + words, registerCycles);
    }
    else
    {
        // Taken B/BL costs three ARM9 cycles total.
        words += emitArmCycleAdd(2, code + words, registerCycles);
    }

    if (decoded.link)
    {
        uint32_t returnAddress = pc + 4u;
        code[words++] = R5900::lui(R5900::R_T3,
            static_cast<uint16_t>(returnAddress >> 16));
        code[words++] = R5900::ori(R5900::R_T3, R5900::R_T3,
            static_cast<uint16_t>(returnAddress));
        code[words++] = R5900::sw(R5900::R_T3, 14 * 4, R5900::R_A0);
    }

    code[words++] = R5900::lui(R5900::R_T2,
        static_cast<uint16_t>(target >> 16));
    code[words++] = R5900::ori(R5900::R_T2, R5900::R_T2,
        static_cast<uint16_t>(target));

    size_t nextPcStore = words;
    code[words++] = R5900::sw(R5900::R_T2, 68, R5900::R_A0);

    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = nextPcStore - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }
    return words;
}

size_t emitArmFlags(const Ps2ArmAlu::Decoded &decoded, uint32_t *code,
    bool registerCpsr = false, bool logicalCarryValid = false)
{
    if (!code || !decoded.setFlags)
        return 0;

    size_t words = 0;
    int cpsrReg = registerCpsr ? R5900::R_V1 : R5900::R_T5;
    bool arithmetic = decoded.operation == 2 || decoded.operation == 3 ||
        decoded.operation == 4 || decoded.operation == 5 ||
        decoded.operation == 6 || decoded.operation == 7 ||
        decoded.operation == 10 || decoded.operation == 11;
    if (!registerCpsr)
        code[words++] = R5900::lw(cpsrReg, 64, R5900::R_A0);
    uint16_t flagPreserveMaskHi = arithmetic
        ? 0x0FFFu
        : (logicalCarryValid ? 0x1FFFu : 0x3FFFu);
    code[words++] = R5900::lui(R5900::R_T6, flagPreserveMaskHi);
    code[words++] = R5900::ori(R5900::R_T6, R5900::R_T6, 0xFFFFu);
    code[words++] = R5900::and_(cpsrReg, cpsrReg, R5900::R_T6);

    // N and Z are common to every admitted S operation.
    code[words++] = R5900::srl(R5900::R_T6, R5900::R_T2, 31);
    code[words++] = R5900::sll(R5900::R_T6, R5900::R_T6, 31);
    code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T6);
    code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T2, 1);
    code[words++] = R5900::sll(R5900::R_T6, R5900::R_T6, 30);
    code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T6);

    if (!arithmetic && logicalCarryValid)
    {
        code[words++] = R5900::sll(R5900::R_T7, R5900::R_T7, 29);
        code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T7);
    }

    if (arithmetic)
    {
        // ADC/SBC/RSC precompute exact carry/no-borrow in A1 and signed
        // overflow in V0 while their intermediate 32-bit result is still
        // available. This avoids trying to reconstruct carry-in afterward.
        if (decoded.operation == 5 || decoded.operation == 6 ||
            decoded.operation == 7)
        {
            code[words++] = R5900::sll(R5900::R_A1,
                R5900::R_A1, 29);
            code[words++] = R5900::sll(R5900::R_V0,
                R5900::R_V0, 28);
            code[words++] = R5900::or_(cpsrReg,
                cpsrReg, R5900::R_A1);
            code[words++] = R5900::or_(cpsrReg,
                cpsrReg, R5900::R_V0);
        }
        else if (decoded.operation == 2 || decoded.operation == 10) // SUB/CMP: T0 - T1
        {
            // ARM C is NOT-borrow. R5900 word values are sign-extended in
            // 64-bit GPRs, but that mapping preserves their unsigned 32-bit
            // ordering, so SLTU gives the exact borrow bit directly.
            code[words++] = R5900::sltu(R5900::R_T3,
                R5900::R_T0, R5900::R_T1);
            code[words++] = R5900::xori(R5900::R_T3, R5900::R_T3, 1);
            code[words++] = R5900::xor_(R5900::R_T4, R5900::R_T0, R5900::R_T1);
            code[words++] = R5900::xor_(R5900::R_T6, R5900::R_T0, R5900::R_T2);
        }
        else if (decoded.operation == 3) // RSB: T1 - T0
        {
            code[words++] = R5900::sltu(R5900::R_T3,
                R5900::R_T1, R5900::R_T0);
            code[words++] = R5900::xori(R5900::R_T3, R5900::R_T3, 1);
            code[words++] = R5900::xor_(R5900::R_T4, R5900::R_T1, R5900::R_T0);
            code[words++] = R5900::xor_(R5900::R_T6, R5900::R_T1, R5900::R_T2);
        }
        else // ADD: T0 + T1
        {
            // Unsigned addition carries exactly when the wrapped result is
            // below either input.
            code[words++] = R5900::sltu(R5900::R_T3,
                R5900::R_T2, R5900::R_T0);
            code[words++] = R5900::xor_(R5900::R_T4, R5900::R_T0, R5900::R_T1);
            code[words++] = R5900::nor_(R5900::R_T4, R5900::R_T4, R5900::R_ZERO);
            code[words++] = R5900::xor_(R5900::R_T6, R5900::R_T0, R5900::R_T2);
        }
        if (decoded.operation != 5 && decoded.operation != 6 &&
            decoded.operation != 7)
        {
            code[words++] = R5900::and_(R5900::R_T4,
                R5900::R_T4, R5900::R_T6);
            code[words++] = R5900::srl(R5900::R_T4,
                R5900::R_T4, 31);
            code[words++] = R5900::sll(R5900::R_T3,
                R5900::R_T3, 29);
            code[words++] = R5900::sll(R5900::R_T4,
                R5900::R_T4, 28);
            code[words++] = R5900::or_(cpsrReg,
                cpsrReg, R5900::R_T3);
            code[words++] = R5900::or_(cpsrReg,
                cpsrReg, R5900::R_T4);
        }
    }
    if (!registerCpsr)
        code[words++] = R5900::sw(cpsrReg, 64, R5900::R_A0);
    return words;
}

size_t emitArmAluInstruction(uint32_t opcode, uint32_t *code,
    bool registerCycles = false, bool registerCpsr = false,
    int forwardedGuestReg = -1, bool suppressResultStore = false,
    bool oneCycleRegisterShift = false)
{
    if (!code)
        return 0;

    Ps2ArmAlu::Decoded decoded;
    if (!Ps2ArmAlu::decode(opcode, &decoded))
        return 0;
    size_t words = 0;
    bool logicalSetFlags = decoded.setFlags &&
        (decoded.operation == 0 || decoded.operation == 1 ||
         decoded.operation == 8 || decoded.operation == 9 ||
         decoded.operation == 12 || decoded.operation == 13 ||
         decoded.operation == 14 || decoded.operation == 15);
    bool logicalCarryValid = false;
    // Every ARM instruction costs one cycle even when its condition fails.
    // Register-specified shifts add their second cycle only on the taken path.
    words += emitArmCycleAdd(1, code + words, registerCycles);
    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }
    if (decoded.registerShift && !oneCycleRegisterShift)
        words += emitArmCycleAdd(1, code + words, registerCycles);

    const bool carryInputOperation =
        decoded.operation == 5 || decoded.operation == 6 ||
        decoded.operation == 7;
    const bool rrx = !decoded.immediate && !decoded.registerShift &&
        decoded.shiftType == 3 && decoded.shiftAmount == 0;
    if (carryInputOperation || rrx)
    {
        if (registerCpsr)
            code[words++] = R5900::srl(R5900::R_T9,
                R5900::R_V1, 29);
        else
        {
            code[words++] = R5900::lw(R5900::R_T9,
                64, R5900::R_A0);
            code[words++] = R5900::srl(R5900::R_T9,
                R5900::R_T9, 29);
        }
        code[words++] = R5900::andi(R5900::R_T9,
            R5900::R_T9, 1u);
    }

    if (decoded.operation != 13 && decoded.operation != 15)
    {
        if (forwardedGuestReg >= 0 &&
            decoded.rn == static_cast<uint8_t>(forwardedGuestReg))
        {
            code[words++] = R5900::or_(R5900::R_T0,
                R5900::R_T2, R5900::R_ZERO);
        }
        else
        {
            code[words++] = R5900::lw(R5900::R_T0,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        }
    }

    if (decoded.immediate)
    {
        if (logicalSetFlags && decoded.immediateRotate)
        {
            code[words++] = R5900::addiu(R5900::R_T7, R5900::R_ZERO,
                static_cast<int16_t>((decoded.immediateValue >> 31) & 1u));
            logicalCarryValid = true;
        }
        code[words++] = R5900::lui(R5900::R_T1,
            static_cast<uint16_t>(decoded.immediateValue >> 16));
        code[words++] = R5900::ori(R5900::R_T1, R5900::R_T1,
            static_cast<uint16_t>(decoded.immediateValue));
    }
    else
    {
        if (forwardedGuestReg >= 0 &&
            decoded.rm == static_cast<uint8_t>(forwardedGuestReg))
        {
            code[words++] = R5900::or_(R5900::R_T1,
                R5900::R_T2, R5900::R_ZERO);
        }
        else
        {
            code[words++] = R5900::lw(R5900::R_T1,
                static_cast<int16_t>(decoded.rm * 4), R5900::R_A0);
        }

        if (!decoded.registerShift && logicalSetFlags)
        {
            uint8_t carryShift = 0;
            bool hasCarry = false;
            if (rrx)
            {
                code[words++] = R5900::andi(R5900::R_T7,
                    R5900::R_T1, 1u);
                logicalCarryValid = true;
            }
            switch (decoded.shiftType)
            {
                case 0: // LSL #0 preserves C; LSL #1..31 exports bit 32-n.
                    if (decoded.shiftAmount)
                    {
                        carryShift = static_cast<uint8_t>(
                            32u - decoded.shiftAmount);
                        hasCarry = true;
                    }
                    break;
                case 1: // LSR #0 encodes LSR #32.
                case 2: // ASR #0 encodes ASR #32.
                    carryShift = decoded.shiftAmount
                        ? static_cast<uint8_t>(decoded.shiftAmount - 1u)
                        : 31u;
                    hasCarry = true;
                    break;
                case 3: // RRX exports bit 0; ROR #n exports n-1.
                    if (!rrx)
                    {
                        carryShift = static_cast<uint8_t>(
                            decoded.shiftAmount - 1u);
                        hasCarry = true;
                    }
                    break;
                default:
                    break;
            }

            if (hasCarry)
            {
                code[words++] = R5900::srl(R5900::R_T7,
                    R5900::R_T1, carryShift);
                code[words++] = R5900::andi(R5900::R_T7,
                    R5900::R_T7, 1u);
                logicalCarryValid = true;
            }
        }

        if (decoded.registerShift)
        {
            if (forwardedGuestReg >= 0 &&
                decoded.rs == static_cast<uint8_t>(forwardedGuestReg))
            {
                code[words++] = R5900::or_(R5900::R_T3,
                    R5900::R_T2, R5900::R_ZERO);
            }
            else
            {
                code[words++] = R5900::lw(R5900::R_T3,
                    static_cast<int16_t>(decoded.rs * 4), R5900::R_A0);
            }
            code[words++] = R5900::andi(R5900::R_T3, R5900::R_T3, 0xFFu);

            if (logicalSetFlags)
            {
                // T6 holds the old ARM carry so amount==0 can preserve it.
                if (registerCpsr)
                    code[words++] = R5900::srl(R5900::R_T6, R5900::R_V1, 29);
                else
                {
                    code[words++] = R5900::lw(R5900::R_T6, 64, R5900::R_A0);
                    code[words++] = R5900::srl(R5900::R_T6, R5900::R_T6, 29);
                }
                code[words++] = R5900::andi(R5900::R_T6, R5900::R_T6, 1u);

                switch (decoded.shiftType)
                {
                    case 0: // LSL Rs
                        code[words++] = R5900::subu(R5900::R_T4,
                            R5900::R_ZERO, R5900::R_T3);
                        code[words++] = R5900::srlv(R5900::R_T7,
                            R5900::R_T1, R5900::R_T4);
                        code[words++] = R5900::andi(R5900::R_T7,
                            R5900::R_T7, 1u);
                        code[words++] = R5900::sltiu(R5900::R_T5,
                            R5900::R_T3, 33u);
                        code[words++] = R5900::movz(R5900::R_T7,
                            R5900::R_ZERO, R5900::R_T5);
                        break;
                    case 1: // LSR Rs
                        code[words++] = R5900::addiu(R5900::R_T4,
                            R5900::R_T3, -1);
                        code[words++] = R5900::srlv(R5900::R_T7,
                            R5900::R_T1, R5900::R_T4);
                        code[words++] = R5900::andi(R5900::R_T7,
                            R5900::R_T7, 1u);
                        code[words++] = R5900::sltiu(R5900::R_T5,
                            R5900::R_T3, 33u);
                        code[words++] = R5900::movz(R5900::R_T7,
                            R5900::R_ZERO, R5900::R_T5);
                        break;
                    case 2: // ASR Rs
                        code[words++] = R5900::addiu(R5900::R_T4,
                            R5900::R_T3, -1);
                        code[words++] = R5900::srlv(R5900::R_T7,
                            R5900::R_T1, R5900::R_T4);
                        code[words++] = R5900::andi(R5900::R_T7,
                            R5900::R_T7, 1u);
                        code[words++] = R5900::srl(R5900::R_T5,
                            R5900::R_T1, 31);
                        code[words++] = R5900::sltiu(R5900::R_T4,
                            R5900::R_T3, 32u);
                        code[words++] = R5900::movz(R5900::R_T7,
                            R5900::R_T5, R5900::R_T4);
                        break;
                    case 3: // ROR Rs
                        code[words++] = R5900::addiu(R5900::R_T4,
                            R5900::R_T3, -1);
                        code[words++] = R5900::srlv(R5900::R_T7,
                            R5900::R_T1, R5900::R_T4);
                        code[words++] = R5900::andi(R5900::R_T7,
                            R5900::R_T7, 1u);
                        break;
                    default:
                        return 0;
                }

                // Every register-shift form preserves the old C when Rs[7:0]
                // is zero. MOVN applies the saved carry only for that case.
                code[words++] = R5900::sltiu(R5900::R_T5,
                    R5900::R_T3, 1u);
                code[words++] = R5900::movn(R5900::R_T7,
                    R5900::R_T6, R5900::R_T5);
                logicalCarryValid = true;
            }

            switch (decoded.shiftType)
            {
                case 0: // ARM LSL Rs: amounts >= 32 produce zero.
                    code[words++] = R5900::sllv(R5900::R_T1, R5900::R_T1, R5900::R_T3);
                    code[words++] = R5900::sltiu(R5900::R_T4, R5900::R_T3, 32);
                    code[words++] = R5900::movz(R5900::R_T1, R5900::R_ZERO, R5900::R_T4);
                    break;
                case 1: // ARM LSR Rs: amounts >= 32 produce zero.
                    code[words++] = R5900::srlv(R5900::R_T1, R5900::R_T1, R5900::R_T3);
                    code[words++] = R5900::sltiu(R5900::R_T4, R5900::R_T3, 32);
                    code[words++] = R5900::movz(R5900::R_T1, R5900::R_ZERO, R5900::R_T4);
                    break;
                case 2: // ARM ASR Rs: amounts >= 32 replicate bit 31.
                    code[words++] = R5900::sra(R5900::R_T2, R5900::R_T1, 31);
                    code[words++] = R5900::srav(R5900::R_T1, R5900::R_T1, R5900::R_T3);
                    code[words++] = R5900::sltiu(R5900::R_T4, R5900::R_T3, 32);
                    code[words++] = R5900::movz(R5900::R_T1, R5900::R_T2, R5900::R_T4);
                    break;
                case 3: // ARM ROR Rs uses the low five bits after zero check.
                    code[words++] = R5900::subu(R5900::R_T4, R5900::R_ZERO, R5900::R_T3);
                    code[words++] = R5900::srlv(R5900::R_T2, R5900::R_T1, R5900::R_T3);
                    code[words++] = R5900::sllv(R5900::R_T1, R5900::R_T1, R5900::R_T4);
                    code[words++] = R5900::or_(R5900::R_T1, R5900::R_T1, R5900::R_T2);
                    break;
                default:
                    return 0;
            }
        }
        else
        {
            switch (decoded.shiftType)
            {
                case 0:
                    if (decoded.shiftAmount)
                        code[words++] = R5900::sll(R5900::R_T1, R5900::R_T1,
                            decoded.shiftAmount);
                    break;
                case 1:
                    if (decoded.shiftAmount)
                        code[words++] = R5900::srl(R5900::R_T1, R5900::R_T1,
                            decoded.shiftAmount);
                    else
                        code[words++] = R5900::or_(R5900::R_T1,
                            R5900::R_ZERO, R5900::R_ZERO);
                    break;
                case 2:
                    code[words++] = R5900::sra(R5900::R_T1, R5900::R_T1,
                        decoded.shiftAmount ? decoded.shiftAmount : 31);
                    break;
                case 3:
                    if (rrx)
                    {
                        code[words++] = R5900::srl(R5900::R_T1,
                            R5900::R_T1, 1);
                        code[words++] = R5900::sll(R5900::R_T6,
                            R5900::R_T9, 31);
                        code[words++] = R5900::or_(R5900::R_T1,
                            R5900::R_T1, R5900::R_T6);
                    }
                    else
                    {
                        code[words++] = R5900::srl(R5900::R_T2,
                            R5900::R_T1, decoded.shiftAmount);
                        code[words++] = R5900::sll(R5900::R_T3,
                            R5900::R_T1, 32u - decoded.shiftAmount);
                        code[words++] = R5900::or_(R5900::R_T1,
                            R5900::R_T2, R5900::R_T3);
                    }
                    break;
                default:
                    return 0;
            }
        }
    }

    switch (decoded.operation)
    {
        case 0:  code[words++] = R5900::and_(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 1:  code[words++] = R5900::xor_(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 2:  code[words++] = R5900::subu(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 3:  code[words++] = R5900::subu(R5900::R_T2, R5900::R_T1, R5900::R_T0); break;
        case 4:
            code[words++] = R5900::addu(R5900::R_T2,
                R5900::R_T0, R5900::R_T1);
            break;
        case 5: // ADC
        {
            code[words++] = R5900::addu(R5900::R_T6,
                R5900::R_T0, R5900::R_T1);
            if (decoded.setFlags)
            {
                // Unsigned carry across both additions.
                code[words++] = R5900::sltu(R5900::R_A1,
                    R5900::R_T6, R5900::R_T0);
            }
            code[words++] = R5900::addu(R5900::R_T2,
                R5900::R_T6, R5900::R_T9);
            if (decoded.setFlags)
            {
                code[words++] = R5900::sltu(R5900::R_T3,
                    R5900::R_T2, R5900::R_T6);
                code[words++] = R5900::or_(R5900::R_A1,
                    R5900::R_A1, R5900::R_T3);

                // The final result includes carry-in. Intermediate signed
                // overflows can cancel, so use the original operands and the
                // final result, matching the interpreter.
                words += emitArmCarryOverflow(code + words, false, false);
            }
            break;
        }
        case 6: // SBC
        case 7: // RSC
        {
            // T9 becomes the ARM borrow input (1-C).
            code[words++] = R5900::xori(R5900::R_T9,
                R5900::R_T9, 1u);
            const int leftReg = decoded.operation == 6
                ? R5900::R_T0 : R5900::R_T1;
            const int rightReg = decoded.operation == 6
                ? R5900::R_T1 : R5900::R_T0;
            code[words++] = R5900::subu(R5900::R_T6,
                leftReg, rightReg);
            if (decoded.setFlags)
            {
                code[words++] = R5900::sltu(R5900::R_T3,
                    leftReg, rightReg);
                code[words++] = R5900::xori(R5900::R_A1,
                    R5900::R_T3, 1u);
            }
            code[words++] = R5900::subu(R5900::R_T2,
                R5900::R_T6, R5900::R_T9);
            if (decoded.setFlags)
            {
                code[words++] = R5900::sltu(R5900::R_T3,
                    R5900::R_T6, R5900::R_T9);
                code[words++] = R5900::xori(R5900::R_T3,
                    R5900::R_T3, 1u);
                code[words++] = R5900::and_(R5900::R_A1,
                    R5900::R_A1, R5900::R_T3);

                // Use the original operands and final result; overflow in
                // the first subtraction can be undone by the borrow input.
                words += emitArmCarryOverflow(code + words, true,
                    decoded.operation == 7);
            }
            break;
        }
        case 8:  code[words++] = R5900::and_(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 9:  code[words++] = R5900::xor_(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 10: code[words++] = R5900::subu(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 11: code[words++] = R5900::addu(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 12: code[words++] = R5900::or_(R5900::R_T2, R5900::R_T0, R5900::R_T1); break;
        case 13: code[words++] = R5900::or_(R5900::R_T2, R5900::R_T1, R5900::R_ZERO); break;
        case 14:
            code[words++] = R5900::nor_(R5900::R_T1, R5900::R_T1, R5900::R_ZERO);
            code[words++] = R5900::and_(R5900::R_T2, R5900::R_T0, R5900::R_T1);
            break;
        case 15: code[words++] = R5900::nor_(R5900::R_T2, R5900::R_T1, R5900::R_ZERO); break;
        default: return 0;
    }

    if (decoded.writesResult && !suppressResultStore)
        code[words++] = R5900::sw(R5900::R_T2,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    words += emitArmFlags(decoded, code + words, registerCpsr,
        logicalCarryValid);
    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = words - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }
    return words;
}

size_t emitArmHalfwordLoadCachedInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    bool suppressResultStore = false, uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedHalfwordTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeHalfwordTransfer(opcode, &decoded) ||
        !decoded.load)
        return 0;

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    if (targetCpuId)
        words += emitArmCycleAdd(2, code + words, registerCycles);

    // t0 = effective address.
    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
    if (decoded.immediate)
    {
        int32_t delta = decoded.addOffset
            ? static_cast<int32_t>(decoded.immediateOffset)
            : -static_cast<int32_t>(decoded.immediateOffset);
        if (decoded.preIndex && delta)
            code[words++] = R5900::addiu(R5900::R_T0, R5900::R_T0,
                static_cast<int16_t>(delta));
    }
    else
    {
        if (!decoded.preIndex)
            code[words++] = R5900::or_(R5900::R_T6,
                R5900::R_T0, R5900::R_ZERO);
        code[words++] = R5900::lw(R5900::R_T1,
            static_cast<int16_t>(decoded.rm * 4), R5900::R_A0);
        code[words++] = decoded.addOffset
            ? R5900::addu(R5900::R_T0, R5900::R_T0, R5900::R_T1)
            : R5900::subu(R5900::R_T0, R5900::R_T0, R5900::R_T1);
        if (!decoded.preIndex)
        {
            code[words++] = R5900::or_(R5900::R_T9,
                R5900::R_T0, R5900::R_ZERO);
            code[words++] = R5900::or_(R5900::R_T0,
                R5900::R_T6, R5900::R_ZERO);
        }
    }

    // Halfword loads need aligned host LH/LHU and two bytes inside the page.
    // LDRSB is byte-sized, so neither restriction applies.
    size_t oddBranch = static_cast<size_t>(-1);
    size_t crossBranch = static_cast<size_t>(-1);
    if (!decoded.byteLoad)
    {
        code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 1);
        oddBranch = words;
        code[words++] = R5900::bne(R5900::R_T4, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    if (!decoded.byteLoad)
    {
        code[words++] = R5900::xori(R5900::R_T5, R5900::R_T4, 0x0FFFu);
        crossBranch = words;
        code[words++] = R5900::beq(R5900::R_T5, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    // Compare the one-page JIT-local cache tag.
    code[words++] = R5900::srl(R5900::R_T1, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T1, R5900::R_T1, 1);
    code[words++] = R5900::lw(R5900::R_T2, 88, R5900::R_A0);
    size_t missBranch = words;
    code[words++] = R5900::bne(R5900::R_T1, R5900::R_T2, 0);
    code[words++] = R5900::nop();

    // Cache hit: use EE sign-extending loads directly for LDRSB/LDRSH.
    code[words++] = R5900::lw(R5900::R_T3, 92, R5900::R_A0);
    code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
    if (decoded.signedLoad)
    {
        code[words++] = decoded.byteLoad
            ? R5900::lb(R5900::R_T2, 0, R5900::R_T3)
            : R5900::lh(R5900::R_T2, 0, R5900::R_T3);
    }
    else
    {
        code[words++] = R5900::lhu(R5900::R_T2, 0, R5900::R_T3);
    }
    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_T2,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    if (decoded.writeBack)
    {
        if (decoded.preIndex)
        {
            code[words++] = R5900::sw(R5900::R_T0,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        }
        else
        {
            if (!decoded.immediate)
            {
                code[words++] = R5900::sw(R5900::R_T9,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
            else
            {
                int32_t delta = decoded.addOffset
                    ? static_cast<int32_t>(decoded.immediateOffset)
                    : -static_cast<int32_t>(decoded.immediateOffset);
                if (delta)
                    code[words++] = R5900::addiu(R5900::R_T6,
                        R5900::R_T0, static_cast<int16_t>(delta));
                else
                    code[words++] = R5900::or_(R5900::R_T6,
                        R5900::R_T0, R5900::R_ZERO);
                code[words++] = R5900::sw(R5900::R_T6,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
        }
    }
    size_t hitDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    // Miss/unsafe path: synchronize caller-saved block state, resolve through
    // Memory's cache once, and seed the JIT-local page cache for later loop
    // iterations.
    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    if (decoded.writeBack)
    {
        code[words++] = R5900::sw(R5900::R_T0, 20, R5900::R_SP);
        if (!decoded.preIndex && !decoded.immediate)
            code[words++] = R5900::sw(R5900::R_T9, 16, R5900::R_SP);
    }
    code[words++] = R5900::or_(R5900::R_A1, R5900::R_T0, R5900::R_ZERO);
    uintptr_t helper = decoded.byteLoad
        ? reinterpret_cast<uintptr_t>(&refillArm9ByteReadCache)
        : reinterpret_cast<uintptr_t>(&refillArm9HalfwordReadCache);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    if (decoded.writeBack)
    {
        code[words++] = R5900::lw(R5900::R_T0, 20, R5900::R_SP);
        if (!decoded.preIndex && !decoded.immediate)
            code[words++] = R5900::lw(R5900::R_T9, 16, R5900::R_SP);
    }
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    if (decoded.signedLoad)
    {
        uint8_t shift = decoded.byteLoad ? 24u : 16u;
        code[words++] = R5900::sll(R5900::R_V0, R5900::R_V0, shift);
        code[words++] = R5900::sra(R5900::R_V0, R5900::R_V0, shift);
    }
    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_V0,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    code[words++] = R5900::or_(R5900::R_T2,
        R5900::R_V0, R5900::R_ZERO);
    if (decoded.writeBack)
    {
        if (decoded.preIndex)
        {
            code[words++] = R5900::sw(R5900::R_T0,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        }
        else
        {
            if (!decoded.immediate)
            {
                code[words++] = R5900::sw(R5900::R_T9,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
            else
            {
                int32_t delta = decoded.addOffset
                    ? static_cast<int32_t>(decoded.immediateOffset)
                    : -static_cast<int32_t>(decoded.immediateOffset);
                if (delta)
                    code[words++] = R5900::addiu(R5900::R_T6,
                        R5900::R_T0, static_cast<int16_t>(delta));
                else
                    code[words++] = R5900::or_(R5900::R_T6,
                        R5900::R_T0, R5900::R_ZERO);
                code[words++] = R5900::sw(R5900::R_T6,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
        }
    }
    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    size_t done = words;

    auto patchBeq = [&](size_t branch, int rs, int rt, size_t target)
    {
        if (branch == static_cast<size_t>(-1))
            return true;
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::beq(rs, rt, static_cast<int16_t>(distance));
        return true;
    };
    auto patchBne = [&](size_t branch, int rs, int rt, size_t target)
    {
        if (branch == static_cast<size_t>(-1))
            return true;
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::bne(rs, rt, static_cast<int16_t>(distance));
        return true;
    };

    if (!patchBne(oddBranch, R5900::R_T4, R5900::R_ZERO, slowPath) ||
        !patchBeq(crossBranch, R5900::R_T5, R5900::R_ZERO, slowPath) ||
        !patchBne(missBranch, R5900::R_T1, R5900::R_T2, slowPath) ||
        !patchBeq(hitDoneBranch, R5900::R_ZERO, R5900::R_ZERO, done))
        return 0;

    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = done - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }
    return words;
}

size_t emitArmRegisterOffsetAddress(uint8_t rn, uint8_t rm,
    uint8_t shiftType, uint8_t shiftAmount, bool addOffset, uint32_t *code);

size_t emitArmHalfwordRegisterStoreFastInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedHalfwordTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeHalfwordTransfer(opcode, &decoded) ||
        decoded.load || decoded.immediate)
        return 0;

    uint32_t packed = static_cast<uint32_t>(decoded.rn) |
        (static_cast<uint32_t>(decoded.rd) << 4) |
        (static_cast<uint32_t>(decoded.rm) << 8) |
        (decoded.addOffset ? BIT(12) : 0u) |
        (decoded.preIndex ? BIT(13) : 0u) |
        (decoded.writeBack ? BIT(14) : 0u);

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    if (targetCpuId)
        words += emitArmCycleAdd(1u, code + words, registerCycles);

    // t0 = original base, t1 = register offset, t2 = adjusted base.
    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
    code[words++] = R5900::lw(R5900::R_T1,
        static_cast<int16_t>(decoded.rm * 4), R5900::R_A0);
    code[words++] = decoded.addOffset
        ? R5900::addu(R5900::R_T2, R5900::R_T0, R5900::R_T1)
        : R5900::subu(R5900::R_T2, R5900::R_T0, R5900::R_T1);
    if (decoded.preIndex)
        code[words++] = R5900::or_(R5900::R_T0,
            R5900::R_T2, R5900::R_ZERO);

    // SH needs an aligned host address; odd guest addresses retain the exact
    // bytewise helper behavior.
    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 1);
    size_t oddBranch = words;
    code[words++] = R5900::bne(R5900::R_T4, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::srl(R5900::R_T4, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T4, R5900::R_T4, 1);
    code[words++] = R5900::lw(R5900::R_T5, 104, R5900::R_A0);
    size_t missBranch = words;
    code[words++] = R5900::bne(R5900::R_T4, R5900::R_T5, 0);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_T3, 108, R5900::R_A0);
    size_t nullBranch = words;
    code[words++] = R5900::beq(R5900::R_T3, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::lw(R5900::R_T5, 80, R5900::R_A0);
    code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T5, 16);
    size_t journalFullBranch = words;
    code[words++] = R5900::beq(R5900::R_T6, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
    code[words++] = R5900::lw(R5900::R_T1,
        static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);

    // Journal address/before/after/size (16-byte entry at state+112).
    code[words++] = R5900::sll(R5900::R_T6, R5900::R_T5, 4);
    code[words++] = R5900::addiu(R5900::R_T7, R5900::R_A0, 112);
    code[words++] = R5900::addu(R5900::R_T7, R5900::R_T7, R5900::R_T6);
    code[words++] = R5900::lhu(R5900::R_T6, 0, R5900::R_T3);
    code[words++] = R5900::sw(R5900::R_T0, 0, R5900::R_T7);
    code[words++] = R5900::sw(R5900::R_T6, 4, R5900::R_T7);
    code[words++] = R5900::sw(R5900::R_T1, 8, R5900::R_T7);
    code[words++] = R5900::addiu(R5900::R_T6, R5900::R_ZERO, 2);
    code[words++] = R5900::sw(R5900::R_T6, 12, R5900::R_T7);
    code[words++] = R5900::sh(R5900::R_T1, 0, R5900::R_T3);
    code[words++] = R5900::addiu(R5900::R_T5, R5900::R_T5, 1);
    code[words++] = R5900::sw(R5900::R_T5, 80, R5900::R_A0);

    if (decoded.writeBack)
        code[words++] = R5900::sw(R5900::R_T2,
            static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);

    size_t fastDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(packed >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(packed));
    uintptr_t helper =
        reinterpret_cast<uintptr_t>(&applyArmHalfwordRegisterStoreFast);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);

    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    size_t done = words;
    auto patchBne = [&](size_t branch, int rs, int rt, size_t target)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::bne(rs, rt, static_cast<int16_t>(distance));
        return true;
    };
    auto patchBeq = [&](size_t branch, int rs, int rt, size_t target)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::beq(rs, rt, static_cast<int16_t>(distance));
        return true;
    };

    if (!patchBne(oddBranch, R5900::R_T4, R5900::R_ZERO, slowPath) ||
        !patchBne(missBranch, R5900::R_T4, R5900::R_T5, slowPath) ||
        !patchBeq(nullBranch, R5900::R_T3, R5900::R_ZERO, slowPath) ||
        !patchBeq(journalFullBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBeq(fastDoneBranch, R5900::R_ZERO, R5900::R_ZERO, done))
        return 0;

    if (conditionBranch != static_cast<size_t>(-1) &&
        !patchBeq(conditionBranch, R5900::R_T7, R5900::R_ZERO, done))
        return 0;

    return words;
}

size_t emitArmRegisterStoreFastInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    uint8_t targetCpuId = 0)
{
    if (!code)
        return 0;

    uint8_t rn = 0, rd = 0, rm = 0, condition = 0;
    uint8_t shiftType = 0, shiftAmount = 0;
    bool addOffset = false, preIndex = false, writeBack = false, word = false;

    Ps2ArmAlu::DecodedByteTransfer byte;
    Ps2ArmAlu::DecodedSingleTransfer single;
    if (Ps2ArmAlu::decodeByteTransfer(opcode, &byte) &&
        !byte.load && byte.registerOffset)
    {
        rn = byte.rn; rd = byte.rd; rm = byte.rm;
        condition = byte.condition;
        shiftType = byte.shiftType;
        shiftAmount = byte.shiftAmount;
        addOffset = byte.addOffset;
        preIndex = byte.preIndex;
        writeBack = byte.writeBack;
        word = false;
    }
    else if (Ps2ArmAlu::decodeSingleTransfer(opcode, &single) &&
        !single.load && single.registerOffset)
    {
        rn = single.rn; rd = single.rd; rm = single.rm;
        condition = single.condition;
        shiftType = single.shiftType;
        shiftAmount = single.shiftAmount;
        addOffset = single.addOffset;
        preIndex = single.preIndex;
        writeBack = single.writeBack;
        word = true;
    }
    else
    {
        return 0;
    }

    // RRX register-offset addressing remains outside the decoded subset.
    if (shiftType == 3 && !shiftAmount)
        return 0;

    uint32_t packed = static_cast<uint32_t>(rn) |
        (static_cast<uint32_t>(rd) << 4) |
        (static_cast<uint32_t>(rm) << 8) |
        (addOffset ? BIT(12) : 0u) |
        (writeBack ? BIT(13) : 0u) |
        (word ? BIT(14) : 0u) |
        (static_cast<uint32_t>(shiftType) << 15) |
        (static_cast<uint32_t>(shiftAmount) << 17) |
        (preIndex ? BIT(22) : 0u);

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (condition != 0xEu)
    {
        words += emitArmCondition(condition, code + words, registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    if (targetCpuId)
        words += emitArmCycleAdd(1u, code + words, registerCycles);

    // Post-index stores use the original base as the memory address but
    // still need the adjusted value for writeback after a successful store.
    if (!preIndex)
        code[words++] = R5900::lw(R5900::R_T6,
            static_cast<int16_t>(rn * 4), R5900::R_A0);

    size_t addressWords = emitArmRegisterOffsetAddress(rn, rm,
        shiftType, shiftAmount, addOffset, code + words);
    if (!addressWords)
        return 0;
    words += addressWords;

    if (!preIndex)
    {
        // emitArmRegisterOffsetAddress may use t2/t3 for ROR, so preserve the
        // original post-index base in t6, which the address emitter never uses.
        code[words++] = R5900::or_(R5900::R_T4,
            R5900::R_T0, R5900::R_ZERO);
        code[words++] = R5900::or_(R5900::R_T0,
            R5900::R_T6, R5900::R_ZERO);
        code[words++] = R5900::or_(R5900::R_T2,
            R5900::R_T4, R5900::R_ZERO);
    }

    size_t alignBranch = static_cast<size_t>(-1);
    if (word)
    {
        code[words++] = R5900::andi(R5900::R_T6, R5900::R_T0, 3);
        alignBranch = words;
        code[words++] = R5900::bne(R5900::R_T6, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    code[words++] = R5900::srl(R5900::R_T5, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T5, R5900::R_T5, 1);
    code[words++] = R5900::lw(R5900::R_T6, 104, R5900::R_A0);
    size_t cacheMissBranch = words;
    code[words++] = R5900::bne(R5900::R_T5, R5900::R_T6, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::lw(R5900::R_T3, 108, R5900::R_A0);
    size_t nullPageBranch = words;
    code[words++] = R5900::beq(R5900::R_T3, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::lw(R5900::R_T5, 80, R5900::R_A0);
    code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T5, 16);
    size_t journalFullBranch = words;
    code[words++] = R5900::beq(R5900::R_T6, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
    code[words++] = R5900::lw(R5900::R_T1,
        static_cast<int16_t>(rd * 4), R5900::R_A0);

    code[words++] = R5900::sll(R5900::R_T6, R5900::R_T5, 4);
    code[words++] = R5900::addiu(R5900::R_T7, R5900::R_A0, 112);
    code[words++] = R5900::addu(R5900::R_T7, R5900::R_T7, R5900::R_T6);
    code[words++] = word
        ? R5900::lw(R5900::R_T6, 0, R5900::R_T3)
        : R5900::lbu(R5900::R_T6, 0, R5900::R_T3);
    code[words++] = R5900::sw(R5900::R_T0, 0, R5900::R_T7);
    code[words++] = R5900::sw(R5900::R_T6, 4, R5900::R_T7);
    code[words++] = R5900::sw(R5900::R_T1, 8, R5900::R_T7);
    code[words++] = R5900::addiu(R5900::R_T6, R5900::R_ZERO,
        static_cast<int16_t>(word ? 4 : 1));
    code[words++] = R5900::sw(R5900::R_T6, 12, R5900::R_T7);
    code[words++] = word
        ? R5900::sw(R5900::R_T1, 0, R5900::R_T3)
        : R5900::sb(R5900::R_T1, 0, R5900::R_T3);
    code[words++] = R5900::addiu(R5900::R_T5, R5900::R_T5, 1);
    code[words++] = R5900::sw(R5900::R_T5, 80, R5900::R_A0);

    if (writeBack)
        code[words++] = R5900::sw(preIndex ? R5900::R_T0 : R5900::R_T2,
            static_cast<int16_t>(rn * 4), R5900::R_A0);

    size_t fastDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(packed >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(packed));
    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmRegisterStoreFast);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);

    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    size_t done = words;
    auto patchBne = [&](size_t branch, int rs, int rt, size_t target)
    {
        if (branch == static_cast<size_t>(-1))
            return true;
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::bne(rs, rt, static_cast<int16_t>(distance));
        return true;
    };
    auto patchBeq = [&](size_t branch, int rs, int rt, size_t target)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::beq(rs, rt, static_cast<int16_t>(distance));
        return true;
    };

    if (!patchBne(alignBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBne(cacheMissBranch, R5900::R_T5, R5900::R_T6, slowPath) ||
        !patchBeq(nullPageBranch, R5900::R_T3, R5900::R_ZERO, slowPath) ||
        !patchBeq(journalFullBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBeq(fastDoneBranch, R5900::R_ZERO, R5900::R_ZERO, done))
        return 0;

    if (conditionBranch != static_cast<size_t>(-1) &&
        !patchBeq(conditionBranch, R5900::R_T7, R5900::R_ZERO, done))
        return 0;

    return words;
}

size_t emitArmImmediateStoreFastInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    uint8_t targetCpuId = 0)
{
    if (!code)
        return 0;

    uint8_t rn = 0, rd = 0, condition = 0;
    uint32_t offset = 0;
    bool addOffset = false, preIndex = false, writeBack = false;
    uint8_t sizeCode = 3;

    Ps2ArmAlu::DecodedHalfwordTransfer half;
    Ps2ArmAlu::DecodedByteTransfer byte;
    Ps2ArmAlu::DecodedSingleTransfer word;
    if (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &half) &&
        !half.load && half.immediate)
    {
        rn = half.rn; rd = half.rd; condition = half.condition;
        offset = half.immediateOffset;
        addOffset = half.addOffset;
        preIndex = half.preIndex;
        writeBack = half.writeBack;
        sizeCode = 1;
    }
    else if (Ps2ArmAlu::decodeByteTransfer(opcode, &byte) &&
        !byte.load && !byte.registerOffset)
    {
        rn = byte.rn; rd = byte.rd; condition = byte.condition;
        offset = byte.immediateOffset;
        addOffset = byte.addOffset;
        preIndex = byte.preIndex;
        writeBack = byte.writeBack;
        sizeCode = 0;
    }
    else if (Ps2ArmAlu::decodeSingleTransfer(opcode, &word) &&
        !word.load && !word.registerOffset)
    {
        rn = word.rn; rd = word.rd; condition = word.condition;
        offset = word.immediateOffset;
        addOffset = word.addOffset;
        preIndex = word.preIndex;
        writeBack = word.writeBack;
        sizeCode = 2;
    }
    else
    {
        return 0;
    }

    uint32_t packed = static_cast<uint32_t>(rn) |
        (static_cast<uint32_t>(rd) << 4) |
        ((offset & 0xFFFu) << 8) |
        (addOffset ? BIT(20) : 0u) |
        (preIndex ? BIT(21) : 0u) |
        (writeBack ? BIT(22) : 0u) |
        (static_cast<uint32_t>(sizeCode) << 23);

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (condition != 0xEu)
    {
        words += emitArmCondition(condition, code + words, registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    // ARM7 direct word stores cost 2 cycles versus 1 on ARM9. Byte/halfword
    // forms are not part of the guarded ARM7 subset yet.
    if (targetCpuId && sizeCode <= 2)
        words += emitArmCycleAdd(1, code + words, registerCycles);

    // Compute the ARM effective address in t0. Post-index writeback is
    // recomputed only after a successful store, preserving fallback semantics.
    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(rn * 4), R5900::R_A0);
    int32_t delta = addOffset ? static_cast<int32_t>(offset)
                              : -static_cast<int32_t>(offset);
    if (preIndex && delta)
        code[words++] = R5900::addiu(R5900::R_T0, R5900::R_T0,
            static_cast<int16_t>(delta));

    // Host SH/SW require natural alignment. NooDS' bytewise halfword helper
    // still accepts odd ARM addresses, so those stay on the exact slow path.
    size_t alignBranch = static_cast<size_t>(-1);
    if (sizeCode == 1)
    {
        code[words++] = R5900::andi(R5900::R_T6, R5900::R_T0, 1);
        alignBranch = words;
        code[words++] = R5900::bne(R5900::R_T6, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }
    else if (sizeCode == 2)
    {
        code[words++] = R5900::andi(R5900::R_T6, R5900::R_T0, 3);
        alignBranch = words;
        code[words++] = R5900::bne(R5900::R_T6, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    // One-page persistent write cache. A miss calls the existing exact helper,
    // which also seeds these fields for the next hot iteration/dispatch.
    code[words++] = R5900::srl(R5900::R_T5, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T5, R5900::R_T5, 1);
    code[words++] = R5900::lw(R5900::R_T6, 104, R5900::R_A0);
    size_t cacheMissBranch = words;
    code[words++] = R5900::bne(R5900::R_T5, R5900::R_T6, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::lw(R5900::R_T3, 108, R5900::R_A0);
    size_t nullPageBranch = words;
    code[words++] = R5900::beq(R5900::R_T3, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    // Ensure the fixed 16-entry transactional journal still has room.
    code[words++] = R5900::lw(R5900::R_T5, 80, R5900::R_A0);
    code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T5, 16);
    size_t journalFullBranch = words;
    code[words++] = R5900::beq(R5900::R_T6, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
    code[words++] = R5900::lw(R5900::R_T1,
        static_cast<int16_t>(rd * 4), R5900::R_A0);

    // t7 = &state->writes[writeCount], ArmMemoryWrite is 16 bytes.
    code[words++] = R5900::sll(R5900::R_T6, R5900::R_T5, 4);
    code[words++] = R5900::addiu(R5900::R_T7, R5900::R_A0, 112);
    code[words++] = R5900::addu(R5900::R_T7, R5900::R_T7, R5900::R_T6);

    // Capture the exact pre-store value for transactional rollback/differential.
    if (sizeCode == 0)
        code[words++] = R5900::lbu(R5900::R_T6, 0, R5900::R_T3);
    else if (sizeCode == 1)
        code[words++] = R5900::lhu(R5900::R_T6, 0, R5900::R_T3);
    else
        code[words++] = R5900::lw(R5900::R_T6, 0, R5900::R_T3);

    code[words++] = R5900::sw(R5900::R_T0, 0, R5900::R_T7);
    code[words++] = R5900::sw(R5900::R_T6, 4, R5900::R_T7);
    code[words++] = R5900::sw(R5900::R_T1, 8, R5900::R_T7);
    code[words++] = R5900::addiu(R5900::R_T6, R5900::R_ZERO,
        static_cast<int16_t>(sizeCode == 0 ? 1 : (sizeCode == 1 ? 2 : 4)));
    code[words++] = R5900::sw(R5900::R_T6, 12, R5900::R_T7);

    if (sizeCode == 0)
        code[words++] = R5900::sb(R5900::R_T1, 0, R5900::R_T3);
    else if (sizeCode == 1)
        code[words++] = R5900::sh(R5900::R_T1, 0, R5900::R_T3);
    else
        code[words++] = R5900::sw(R5900::R_T1, 0, R5900::R_T3);

    code[words++] = R5900::addiu(R5900::R_T5, R5900::R_T5, 1);
    code[words++] = R5900::sw(R5900::R_T5, 80, R5900::R_A0);

    if (writeBack)
    {
        if (preIndex)
        {
            code[words++] = R5900::sw(R5900::R_T0,
                static_cast<int16_t>(rn * 4), R5900::R_A0);
        }
        else
        {
            code[words++] = R5900::or_(R5900::R_T2, R5900::R_T0,
                R5900::R_ZERO);
            if (delta)
                code[words++] = R5900::addiu(R5900::R_T2, R5900::R_T2,
                    static_cast<int16_t>(delta));
            code[words++] = R5900::sw(R5900::R_T2,
                static_cast<int16_t>(rn * 4), R5900::R_A0);
        }
    }

    size_t fastDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    // Cold/unsafe path: reuse the already differential-gated C++ helper.
    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(packed >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(packed));
    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmImmediateStoreFast);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);

    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    size_t done = words;
    auto patchBne = [&](size_t branch, int rs, int rt, size_t target)
    {
        if (branch == static_cast<size_t>(-1))
            return true;
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::bne(rs, rt, static_cast<int16_t>(distance));
        return true;
    };
    auto patchBeq = [&](size_t branch, int rs, int rt, size_t target)
    {
        if (branch == static_cast<size_t>(-1))
            return true;
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::beq(rs, rt, static_cast<int16_t>(distance));
        return true;
    };

    if (!patchBne(alignBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBne(cacheMissBranch, R5900::R_T5, R5900::R_T6, slowPath) ||
        !patchBeq(nullPageBranch, R5900::R_T3, R5900::R_ZERO, slowPath) ||
        !patchBeq(journalFullBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBeq(fastDoneBranch, R5900::R_ZERO, R5900::R_ZERO, done))
        return 0;

    if (conditionBranch != static_cast<size_t>(-1) &&
        !patchBeq(conditionBranch, R5900::R_T7, R5900::R_ZERO, done))
        return 0;

    return words;
}
size_t emitArmHalfwordTransferInstruction(uint32_t opcode, uint32_t *code)
{
    Ps2ArmAlu::DecodedHalfwordTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeHalfwordTransfer(opcode, &decoded))
        return 0;

    // Call a tightly bounded C++ helper while the dynarec is shadow-only. It
    // accepts direct ARM9 pages exclusively, so MMIO and cross-page accesses
    // never reach generated code. t9 carries the callee
    // address as required by the MIPS ABI; a0 and ra survive the nested call.
    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmHalfwordTransfer);
    size_t words = 0;
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(opcode));
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    return words;
}

size_t emitArmRegisterOffsetAddress(uint8_t rn, uint8_t rm,
    uint8_t shiftType, uint8_t shiftAmount, bool addOffset, uint32_t *code)
{
    if (!code)
        return 0;

    size_t words = 0;
    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(rn * 4), R5900::R_A0);
    code[words++] = R5900::lw(R5900::R_T1,
        static_cast<int16_t>(rm * 4), R5900::R_A0);

    switch (shiftType)
    {
        case 0: // LSL
            if (shiftAmount)
                code[words++] = R5900::sll(R5900::R_T1,
                    R5900::R_T1, shiftAmount);
            break;
        case 1: // LSR #0 means LSR #32
            if (shiftAmount)
                code[words++] = R5900::srl(R5900::R_T1,
                    R5900::R_T1, shiftAmount);
            else
                code[words++] = R5900::or_(R5900::R_T1,
                    R5900::R_ZERO, R5900::R_ZERO);
            break;
        case 2: // ASR #0 means ASR #32
            code[words++] = R5900::sra(R5900::R_T1, R5900::R_T1,
                shiftAmount ? shiftAmount : 31);
            break;
        case 3: // RRX was rejected by the decoder; amount is 1..31 here.
            if (!shiftAmount)
                return 0;
            code[words++] = R5900::srl(R5900::R_T2,
                R5900::R_T1, shiftAmount);
            code[words++] = R5900::sll(R5900::R_T3,
                R5900::R_T1, 32u - shiftAmount);
            code[words++] = R5900::or_(R5900::R_T1,
                R5900::R_T2, R5900::R_T3);
            break;
        default:
            return 0;
    }

    code[words++] = addOffset
        ? R5900::addu(R5900::R_T0, R5900::R_T0, R5900::R_T1)
        : R5900::subu(R5900::R_T0, R5900::R_T0, R5900::R_T1);
    return words;
}

size_t emitArmByteLoadCachedInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    bool suppressResultStore = false, uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedByteTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeByteTransfer(opcode, &decoded) ||
        !decoded.load)
        return 0;

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    if (targetCpuId)
        words += emitArmCycleAdd(2, code + words, registerCycles);

    if (decoded.registerOffset)
    {
        if (!decoded.preIndex)
            code[words++] = R5900::lw(R5900::R_T6,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        size_t addressWords = emitArmRegisterOffsetAddress(decoded.rn,
            decoded.rm, decoded.shiftType, decoded.shiftAmount,
            decoded.addOffset, code + words);
        if (!addressWords)
            return 0;
        words += addressWords;
        if (!decoded.preIndex)
        {
            code[words++] = R5900::or_(R5900::R_T9,
                R5900::R_T0, R5900::R_ZERO);
            code[words++] = R5900::or_(R5900::R_T0,
                R5900::R_T6, R5900::R_ZERO);
        }
    }
    else
    {
        code[words++] = R5900::lw(R5900::R_T0,
            static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        int32_t delta = decoded.addOffset
            ? static_cast<int32_t>(decoded.immediateOffset)
            : -static_cast<int32_t>(decoded.immediateOffset);
        if (decoded.preIndex && delta)
            code[words++] = R5900::addiu(R5900::R_T0, R5900::R_T0,
                static_cast<int16_t>(delta));
    }

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    code[words++] = R5900::srl(R5900::R_T1, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T1, R5900::R_T1, 1);
    code[words++] = R5900::lw(R5900::R_T2, 88, R5900::R_A0);
    size_t missBranch = words;
    code[words++] = R5900::bne(R5900::R_T1, R5900::R_T2, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::lw(R5900::R_T3, 92, R5900::R_A0);
    code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
    code[words++] = R5900::lbu(R5900::R_T2, 0, R5900::R_T3);
    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_T2,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    if (decoded.writeBack)
    {
        if (decoded.preIndex)
        {
            code[words++] = R5900::sw(R5900::R_T0,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        }
        else
        {
            if (decoded.registerOffset)
            {
                code[words++] = R5900::sw(R5900::R_T9,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
            else
            {
                int32_t delta = decoded.addOffset
                    ? static_cast<int32_t>(decoded.immediateOffset)
                    : -static_cast<int32_t>(decoded.immediateOffset);
                if (delta)
                    code[words++] = R5900::addiu(R5900::R_T6,
                        R5900::R_T0, static_cast<int16_t>(delta));
                else
                    code[words++] = R5900::or_(R5900::R_T6,
                        R5900::R_T0, R5900::R_ZERO);
                code[words++] = R5900::sw(R5900::R_T6,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
        }
    }
    size_t hitDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    if (decoded.writeBack)
    {
        code[words++] = R5900::sw(R5900::R_T0, 20, R5900::R_SP);
        if (!decoded.preIndex && decoded.registerOffset)
            code[words++] = R5900::sw(R5900::R_T9, 16, R5900::R_SP);
    }
    code[words++] = R5900::or_(R5900::R_A1, R5900::R_T0, R5900::R_ZERO);
    uintptr_t helper = reinterpret_cast<uintptr_t>(&refillArm9ByteReadCache);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    if (decoded.writeBack)
    {
        code[words++] = R5900::lw(R5900::R_T0, 20, R5900::R_SP);
        if (!decoded.preIndex && decoded.registerOffset)
            code[words++] = R5900::lw(R5900::R_T9, 16, R5900::R_SP);
    }
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_V0,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    code[words++] = R5900::or_(R5900::R_T2,
        R5900::R_V0, R5900::R_ZERO);
    if (decoded.writeBack)
    {
        if (decoded.preIndex)
        {
            code[words++] = R5900::sw(R5900::R_T0,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        }
        else
        {
            if (decoded.registerOffset)
            {
                code[words++] = R5900::sw(R5900::R_T9,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
            else
            {
                int32_t delta = decoded.addOffset
                    ? static_cast<int32_t>(decoded.immediateOffset)
                    : -static_cast<int32_t>(decoded.immediateOffset);
                if (delta)
                    code[words++] = R5900::addiu(R5900::R_T6,
                        R5900::R_T0, static_cast<int16_t>(delta));
                else
                    code[words++] = R5900::or_(R5900::R_T6,
                        R5900::R_T0, R5900::R_ZERO);
                code[words++] = R5900::sw(R5900::R_T6,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
        }
    }
    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    size_t done = words;
    size_t missDistance = slowPath - (missBranch + 1);
    size_t doneDistance = done - (hitDoneBranch + 1);
    if (missDistance > 0x7FFFu || doneDistance > 0x7FFFu)
        return 0;
    code[missBranch] = R5900::bne(R5900::R_T1, R5900::R_T2,
        static_cast<int16_t>(missDistance));
    code[hitDoneBranch] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO,
        static_cast<int16_t>(doneDistance));

    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = done - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }

    return words;
}

size_t emitArmByteTransferInstruction(uint32_t opcode, uint32_t *code)
{
    Ps2ArmAlu::DecodedByteTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeByteTransfer(opcode, &decoded))
        return 0;

    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmByteTransfer);
    size_t words = 0;
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1, static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1, static_cast<uint16_t>(opcode));
    code[words++] = R5900::lui(R5900::R_T9, static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9, static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    return words;
}

size_t emitArmLiteralLoadDirectInstruction(uint32_t opcode, uint32_t pc,
    uint32_t *code, Memory *memory, bool registerCycles, bool registerCpsr,
    bool suppressResultStore = false, uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedLiteralLoad decoded;
    if (!code || !memory || !Ps2ArmAlu::decodeLiteralLoad(opcode, &decoded))
        return 0;

    uint32_t base = pc + 8u;
    uint32_t address = decoded.addOffset
        ? base + decoded.immediateOffset
        : base - decoded.immediateOffset;
    if ((address & 3u) || (address & 0xFFFu) > 0xFFCu)
        return 0;

    uint8_t *page =
        memory->getDirectReadPage(targetCpuId != 0, address);
    if (!page)
        return 0;

    uintptr_t hostAddress = reinterpret_cast<uintptr_t>(
        page + (address & 0xFFFu));
    if (hostAddress > 0xFFFFFFFFu)
        return 0;

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    if (targetCpuId)
        words += emitArmCycleAdd(2, code + words, registerCycles);

    code[words++] = R5900::lui(R5900::R_T0,
        static_cast<uint16_t>(hostAddress >> 16));
    code[words++] = R5900::ori(R5900::R_T0, R5900::R_T0,
        static_cast<uint16_t>(hostAddress));
    code[words++] = R5900::lw(R5900::R_T1, 0, R5900::R_T0);
    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_T1,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    code[words++] = R5900::or_(R5900::R_T2,
        R5900::R_T1, R5900::R_ZERO);

    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = words - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }
    return words;
}

size_t emitArmLiteralLoadInstruction(uint32_t opcode, uint32_t pc,
    uint32_t *code)
{
    Ps2ArmAlu::DecodedLiteralLoad decoded;
    if (!code || !Ps2ArmAlu::decodeLiteralLoad(opcode, &decoded))
        return 0;

    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmLiteralLoad);
    size_t words = 0;
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1, static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1, static_cast<uint16_t>(opcode));
    code[words++] = R5900::lui(R5900::R_A2, static_cast<uint16_t>(pc >> 16));
    code[words++] = R5900::ori(R5900::R_A2, R5900::R_A2, static_cast<uint16_t>(pc));
    code[words++] = R5900::lui(R5900::R_T9, static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9, static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    return words;
}

size_t emitArmWordLoadCachedInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    bool suppressResultStore = false, uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedSingleTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeSingleTransfer(opcode, &decoded) ||
        !decoded.load)
        return 0;

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    // NooDS models a normal ARM7 word load as 3 cycles versus 1 on ARM9.
    // These two extra cycles are on the taken path only.
    if (targetCpuId)
        words += emitArmCycleAdd(2, code + words, registerCycles);

    if (decoded.registerOffset)
    {
        if (!decoded.preIndex)
            code[words++] = R5900::lw(R5900::R_T6,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        size_t addressWords = emitArmRegisterOffsetAddress(decoded.rn,
            decoded.rm, decoded.shiftType, decoded.shiftAmount,
            decoded.addOffset, code + words);
        if (!addressWords)
            return 0;
        words += addressWords;
        if (!decoded.preIndex)
        {
            code[words++] = R5900::or_(R5900::R_T9,
                R5900::R_T0, R5900::R_ZERO);
            code[words++] = R5900::or_(R5900::R_T0,
                R5900::R_T6, R5900::R_ZERO);
        }
    }
    else
    {
        code[words++] = R5900::lw(R5900::R_T0,
            static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        int32_t delta = decoded.addOffset
            ? static_cast<int32_t>(decoded.immediateOffset)
            : -static_cast<int32_t>(decoded.immediateOffset);
        if (decoded.preIndex && delta)
            code[words++] = R5900::addiu(R5900::R_T0, R5900::R_T0,
                static_cast<int16_t>(delta));
    }

    // Generic ARM9 word helper currently admits aligned accesses only.
    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 3);
    size_t unalignedBranch = words;
    code[words++] = R5900::bne(R5900::R_T4, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    code[words++] = R5900::srl(R5900::R_T1, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T1, R5900::R_T1, 1);
    code[words++] = R5900::lw(R5900::R_T2, 88, R5900::R_A0);
    size_t missBranch = words;
    code[words++] = R5900::bne(R5900::R_T1, R5900::R_T2, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::lw(R5900::R_T3, 92, R5900::R_A0);
    code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
    code[words++] = R5900::lw(R5900::R_T2, 0, R5900::R_T3);
    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_T2,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    if (decoded.writeBack)
    {
        if (decoded.preIndex)
        {
            code[words++] = R5900::sw(R5900::R_T0,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        }
        else
        {
            if (decoded.registerOffset)
            {
                code[words++] = R5900::sw(R5900::R_T9,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
            else
            {
                int32_t delta = decoded.addOffset
                    ? static_cast<int32_t>(decoded.immediateOffset)
                    : -static_cast<int32_t>(decoded.immediateOffset);
                if (delta)
                    code[words++] = R5900::addiu(R5900::R_T6,
                        R5900::R_T0, static_cast<int16_t>(delta));
                else
                    code[words++] = R5900::or_(R5900::R_T6,
                        R5900::R_T0, R5900::R_ZERO);
                code[words++] = R5900::sw(R5900::R_T6,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
        }
    }
    size_t hitDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    if (decoded.writeBack)
    {
        code[words++] = R5900::sw(R5900::R_T0, 20, R5900::R_SP);
        if (!decoded.preIndex && decoded.registerOffset)
            code[words++] = R5900::sw(R5900::R_T9, 16, R5900::R_SP);
    }
    code[words++] = R5900::or_(R5900::R_A1, R5900::R_T0, R5900::R_ZERO);
    uintptr_t helper = reinterpret_cast<uintptr_t>(&refillArm9WordReadCache);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    if (decoded.writeBack)
    {
        code[words++] = R5900::lw(R5900::R_T0, 20, R5900::R_SP);
        if (!decoded.preIndex && decoded.registerOffset)
            code[words++] = R5900::lw(R5900::R_T9, 16, R5900::R_SP);
    }
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_V0,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
    code[words++] = R5900::or_(R5900::R_T2,
        R5900::R_V0, R5900::R_ZERO);
    if (decoded.writeBack)
    {
        if (decoded.preIndex)
        {
            code[words++] = R5900::sw(R5900::R_T0,
                static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        }
        else
        {
            if (decoded.registerOffset)
            {
                code[words++] = R5900::sw(R5900::R_T9,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
            else
            {
                int32_t delta = decoded.addOffset
                    ? static_cast<int32_t>(decoded.immediateOffset)
                    : -static_cast<int32_t>(decoded.immediateOffset);
                if (delta)
                    code[words++] = R5900::addiu(R5900::R_T6,
                        R5900::R_T0, static_cast<int16_t>(delta));
                else
                    code[words++] = R5900::or_(R5900::R_T6,
                        R5900::R_T0, R5900::R_ZERO);
                code[words++] = R5900::sw(R5900::R_T6,
                    static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
            }
        }
    }
    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    size_t done = words;
    auto patchBne = [&](size_t branch, int rs, int rt, size_t target)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::bne(rs, rt, static_cast<int16_t>(distance));
        return true;
    };
    auto patchBeq = [&](size_t branch, int rs, int rt, size_t target)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::beq(rs, rt, static_cast<int16_t>(distance));
        return true;
    };

    if (!patchBne(unalignedBranch, R5900::R_T4, R5900::R_ZERO, slowPath) ||
        !patchBne(missBranch, R5900::R_T1, R5900::R_T2, slowPath) ||
        !patchBeq(hitDoneBranch, R5900::R_ZERO, R5900::R_ZERO, done))
        return 0;

    if (conditionBranch != static_cast<size_t>(-1) &&
        !patchBeq(conditionBranch, R5900::R_T7, R5900::R_ZERO, done))
        return 0;

    return words;
}

size_t emitArmSingleTransferInstruction(uint32_t opcode, uint32_t *code)
{
    Ps2ArmAlu::DecodedSingleTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeSingleTransfer(opcode, &decoded))
        return 0;

    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmSingleTransfer);
    size_t words = 0;
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(opcode));
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    return words;
}

size_t emitArmSingleBlockTransferFastInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    int forwardedGuestReg = -1, uint8_t forwardedCondition = 0xEu,
    bool reuseCondition = false, uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedSingleBlockTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &decoded))
        return 0;

    uint32_t packed = static_cast<uint32_t>(decoded.rn) |
        (static_cast<uint32_t>(decoded.reg) << 4) |
        (decoded.load ? BIT(8) : 0u) |
        (decoded.writeBack ? BIT(9) : 0u);

    size_t words = 0;

    // Failed condition costs one ARM9 cycle; taken one-register LDM/STM costs 2.
    words += emitArmCycleAdd(1, code + words, registerCycles);
    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        if (!reuseCondition)
            words += emitArmCondition(decoded.condition, code + words,
                registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }
    words += emitArmCycleAdd(
        (targetCpuId && decoded.load) ? 2u : 1u,
        code + words, registerCycles);

    // If the immediately preceding generated instruction left the exact store
    // value in t2 under the same ARM condition, preserve it before the cache
    // machinery reuses t2. Architectural state is still written normally by
    // the producer, so the helper fallback remains fully correct.
    bool useForwardedStore = !decoded.load &&
        forwardedGuestReg == decoded.reg &&
        forwardedCondition == decoded.condition;
    if (useForwardedStore)
        code[words++] = R5900::or_(R5900::R_T9,
            R5900::R_T2, R5900::R_ZERO);

    // Increment-after: effective address is the original base register.
    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);

    // Direct word access is intentionally aligned in this dynarec subset.
    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 3);
    size_t unalignedBranch = words;
    code[words++] = R5900::bne(R5900::R_T4, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    code[words++] = R5900::srl(R5900::R_T1, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T1, R5900::R_T1, 1);

    size_t cacheMissBranch = words;
    size_t nullPageBranch = static_cast<size_t>(-1);
    size_t journalFullBranch = static_cast<size_t>(-1);

    if (decoded.load)
    {
        code[words++] = R5900::lw(R5900::R_T2, 88, R5900::R_A0);
        cacheMissBranch = words;
        code[words++] = R5900::bne(R5900::R_T1, R5900::R_T2, 0);
        code[words++] = R5900::nop();
        code[words++] = R5900::lw(R5900::R_T3, 92, R5900::R_A0);
        nullPageBranch = words;
        code[words++] = R5900::beq(R5900::R_T3, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
        code[words++] = R5900::lw(R5900::R_T2, 0, R5900::R_T3);
        code[words++] = R5900::sw(R5900::R_T2,
            static_cast<int16_t>(decoded.reg * 4), R5900::R_A0);
    }
    else
    {
        code[words++] = R5900::lw(R5900::R_T2, 104, R5900::R_A0);
        cacheMissBranch = words;
        code[words++] = R5900::bne(R5900::R_T1, R5900::R_T2, 0);
        code[words++] = R5900::nop();
        code[words++] = R5900::lw(R5900::R_T3, 108, R5900::R_A0);
        nullPageBranch = words;
        code[words++] = R5900::beq(R5900::R_T3, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        code[words++] = R5900::lw(R5900::R_T5, 80, R5900::R_A0);
        code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T5, 16);
        journalFullBranch = words;
        code[words++] = R5900::beq(R5900::R_T6, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        code[words++] = R5900::addu(R5900::R_T3, R5900::R_T3, R5900::R_T4);
        if (useForwardedStore)
            code[words++] = R5900::or_(R5900::R_T1,
                R5900::R_T9, R5900::R_ZERO);
        else
            code[words++] = R5900::lw(R5900::R_T1,
                static_cast<int16_t>(decoded.reg * 4), R5900::R_A0);

        // ArmMemoryWrite is 16 bytes and starts at state+112.
        code[words++] = R5900::sll(R5900::R_T6, R5900::R_T5, 4);
        code[words++] = R5900::addiu(R5900::R_V0, R5900::R_A0, 112);
        code[words++] = R5900::addu(R5900::R_V0, R5900::R_V0, R5900::R_T6);
        code[words++] = R5900::lw(R5900::R_T6, 0, R5900::R_T3);
        code[words++] = R5900::sw(R5900::R_T0, 0, R5900::R_V0);
        code[words++] = R5900::sw(R5900::R_T6, 4, R5900::R_V0);
        code[words++] = R5900::sw(R5900::R_T1, 8, R5900::R_V0);
        code[words++] = R5900::addiu(R5900::R_T6, R5900::R_ZERO, 4);
        code[words++] = R5900::sw(R5900::R_T6, 12, R5900::R_V0);
        code[words++] = R5900::sw(R5900::R_T1, 0, R5900::R_T3);
        code[words++] = R5900::addiu(R5900::R_T5, R5900::R_T5, 1);
        code[words++] = R5900::sw(R5900::R_T5, 80, R5900::R_A0);
    }

    if (decoded.writeBack)
    {
        // Preserve t2 across LDM writeback so the loaded guest value remains
        // available to an immediately following generated consumer.
        int writebackReg = decoded.load ? R5900::R_T6 : R5900::R_T2;
        code[words++] = R5900::addiu(writebackReg, R5900::R_T0, 4);
        code[words++] = R5900::sw(writebackReg,
            static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
    }

    size_t fastDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    // Cold/unsafe path seeds the same persistent read/write page cache.
    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(packed >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(packed));
    uintptr_t helper =
        reinterpret_cast<uintptr_t>(&applyArmSingleBlockTransferFast);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);

    // The helper fallback writes the loaded guest register to ArmAluState but
    // may clobber caller-saved t2/t7. Reconstruct the forwarding value and
    // cached condition before rejoining generated code.
    if (decoded.load)
        code[words++] = R5900::lw(R5900::R_T2,
            static_cast<int16_t>(decoded.reg * 4), R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);
    if (decoded.condition != 0xEu)
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);

    size_t done = words;

    auto patchBne = [&](size_t branch, int rs, int rt, size_t target)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::bne(rs, rt, static_cast<int16_t>(distance));
        return true;
    };
    auto patchBeq = [&](size_t branch, int rs, int rt, size_t target)
    {
        if (branch == static_cast<size_t>(-1))
            return true;
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::beq(rs, rt, static_cast<int16_t>(distance));
        return true;
    };

    if (!patchBne(unalignedBranch, R5900::R_T4, R5900::R_ZERO, slowPath) ||
        !patchBne(cacheMissBranch, R5900::R_T1, R5900::R_T2, slowPath) ||
        !patchBeq(nullPageBranch, R5900::R_T3, R5900::R_ZERO, slowPath) ||
        !patchBeq(journalFullBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBeq(fastDoneBranch, R5900::R_ZERO, R5900::R_ZERO, done))
        return 0;

    if (conditionBranch != static_cast<size_t>(-1) &&
        !patchBeq(conditionBranch, R5900::R_T7, R5900::R_ZERO, done))
        return 0;

    return words;
}
size_t emitArmSingleBlockTransferInstruction(uint32_t opcode,
    uint32_t *code)
{
    Ps2ArmAlu::DecodedSingleBlockTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &decoded))
        return 0;

    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmSingleBlockTransfer);
    size_t words = 0;
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(opcode));
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    return words;
}

size_t emitArmBranchExchangeDirectInstruction(uint32_t opcode,
    uint32_t pc, uint32_t *code, bool registerCycles, bool registerCpsr,
    uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedBranchExchange decoded;
    if (!code || !Ps2ArmAlu::decodeBranchExchange(opcode, &decoded) ||
        (decoded.link && targetCpuId))
        return 0;

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    int cpsrReg = registerCpsr ? R5900::R_V1 : R5900::R_T5;
    if (!registerCpsr)
        code[words++] = R5900::lw(cpsrReg, 64, R5900::R_A0);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    // Taken BX costs three cycles total.
    words += emitArmCycleAdd(2, code + words, registerCycles);

    // Read the branch target before updating LR so BLX lr uses the old LR.
    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(decoded.rm * 4), R5900::R_A0);
    if (decoded.link)
    {
        const uint32_t returnPc = pc + 4u;
        code[words++] = R5900::lui(R5900::R_T2,
            static_cast<uint16_t>(returnPc >> 16));
        code[words++] = R5900::ori(R5900::R_T2, R5900::R_T2,
            static_cast<uint16_t>(returnPc));
        code[words++] = R5900::sw(R5900::R_T2, 14 * 4, R5900::R_A0);
    }
    code[words++] = R5900::andi(R5900::R_T1, R5900::R_T0, 1);
    code[words++] = R5900::srl(R5900::R_T2, R5900::R_T0, 1);
    code[words++] = R5900::sll(R5900::R_T2, R5900::R_T2, 1);
    code[words++] = R5900::sw(R5900::R_T2, 68, R5900::R_A0);

    // CPSR.T follows target bit 0; privileged mode and NZCV are untouched.
    code[words++] = R5900::lui(R5900::R_T3, 0xFFFFu);
    code[words++] = R5900::ori(R5900::R_T3, R5900::R_T3, 0xFFDFu);
    code[words++] = R5900::and_(cpsrReg, cpsrReg, R5900::R_T3);
    code[words++] = R5900::sll(R5900::R_T1, R5900::R_T1, 5);
    code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T1);

    if (!registerCpsr)
        code[words++] = R5900::sw(cpsrReg, 64, R5900::R_A0);

    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = words - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }

    return words;
}

size_t emitArmBranchExchangeInstruction(uint32_t opcode, uint32_t *code)
{
    Ps2ArmAlu::DecodedBranchExchange decoded;
    if (!code || !Ps2ArmAlu::decodeBranchExchange(opcode, &decoded) ||
        decoded.link)
        return 0;

    uintptr_t helper = reinterpret_cast<uintptr_t>(&applyArmBranchExchange);
    size_t words = 0;
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(opcode));
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    return words;
}

size_t emitArmMultiBlockTransferInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedMultiBlockTransfer decoded;
    if (!code || !Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &decoded))
        return 0;

    size_t words = 0;

    // Every ARM instruction costs one cycle even when its condition fails.
    words += emitArmCycleAdd(1u, code + words, registerCycles);
    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    uint32_t takenCycles = targetCpuId
        ? decoded.count + (decoded.load ? 2u : 1u)
         : std::max<uint32_t>(2u, decoded.count);
    words += emitArmCycleAdd(takenCycles - 1u,
        code + words, registerCycles);

    // t0 = first transfer address. IA starts at Rn; DB starts at
    // Rn-count*4. The decoder excludes Rn from Rlist, so writeback is simple.
    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
    if (decoded.firstOffset)
        code[words++] = R5900::addiu(R5900::R_T0, R5900::R_T0,
            decoded.firstOffset);

    // The inline path requires aligned contiguous words wholly inside one
    // direct page. Everything else falls through the portable direct helper.
    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 3u);
    size_t unalignedBranch = words;
    code[words++] = R5900::bne(R5900::R_T4, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::andi(R5900::R_T4, R5900::R_T0, 0x0FFFu);
    uint16_t endLimit = static_cast<uint16_t>(
        0x1000u - static_cast<uint32_t>(decoded.count) * 4u + 1u);
    code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T4, endLimit);
    size_t crossPageBranch = words;
    code[words++] = R5900::beq(R5900::R_T6, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    code[words++] = R5900::srl(R5900::R_T1, R5900::R_T0, 12);
    code[words++] = R5900::addiu(R5900::R_T1, R5900::R_T1, 1);

    size_t cacheMissBranch = words;
    size_t nullPageBranch = static_cast<size_t>(-1);
    size_t journalFullBranch = static_cast<size_t>(-1);

    if (decoded.load)
    {
        code[words++] = R5900::lw(R5900::R_T2, 88, R5900::R_A0);
        cacheMissBranch = words;
        code[words++] = R5900::bne(R5900::R_T1, R5900::R_T2, 0);
        code[words++] = R5900::nop();
        code[words++] = R5900::lw(R5900::R_T3, 92, R5900::R_A0);
        nullPageBranch = words;
        code[words++] = R5900::beq(R5900::R_T3, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
        code[words++] = R5900::addu(R5900::R_T3,
            R5900::R_T3, R5900::R_T4);

        uint16_t mask = decoded.registerMask;
        uint32_t slot = 0;
        while (mask)
        {
            uint8_t reg = static_cast<uint8_t>(__builtin_ctz(mask));
            code[words++] = R5900::lw(R5900::R_T2,
                static_cast<int16_t>(slot * 4u), R5900::R_T3);
            code[words++] = R5900::sw(R5900::R_T2,
                static_cast<int16_t>(reg * 4u), R5900::R_A0);
            slot++;
            mask = static_cast<uint16_t>(mask & (mask - 1u));
        }
    }
    else
    {
        code[words++] = R5900::lw(R5900::R_T2, 104, R5900::R_A0);
        cacheMissBranch = words;
        code[words++] = R5900::bne(R5900::R_T1, R5900::R_T2, 0);
        code[words++] = R5900::nop();
        code[words++] = R5900::lw(R5900::R_T3, 108, R5900::R_A0);
        nullPageBranch = words;
        code[words++] = R5900::beq(R5900::R_T3, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        code[words++] = R5900::lw(R5900::R_T5, 80, R5900::R_A0);
        code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T5,
            static_cast<uint16_t>(17u - decoded.count));
        journalFullBranch = words;
        code[words++] = R5900::beq(R5900::R_T6, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        code[words++] = R5900::addu(R5900::R_T3,
            R5900::R_T3, R5900::R_T4);

        uint16_t mask = decoded.registerMask;
        uint32_t slot = 0;
        while (mask)
        {
            uint8_t reg = static_cast<uint8_t>(__builtin_ctz(mask));
            code[words++] = R5900::lw(R5900::R_T1,
                static_cast<int16_t>(reg * 4u), R5900::R_A0);
            code[words++] = R5900::sll(R5900::R_T6, R5900::R_T5, 4);
            code[words++] = R5900::addiu(R5900::R_V0,
                R5900::R_A0, 112);
            code[words++] = R5900::addu(R5900::R_V0,
                R5900::R_V0, R5900::R_T6);
            code[words++] = R5900::lw(R5900::R_T2,
                static_cast<int16_t>(slot * 4u), R5900::R_T3);

            if (slot)
            {
                code[words++] = R5900::addiu(R5900::R_T6,
                    R5900::R_T0, static_cast<int16_t>(slot * 4u));
                code[words++] = R5900::sw(R5900::R_T6, 0, R5900::R_V0);
            }
            else
            {
                code[words++] = R5900::sw(R5900::R_T0, 0, R5900::R_V0);
            }

            code[words++] = R5900::sw(R5900::R_T2, 4, R5900::R_V0);
            code[words++] = R5900::sw(R5900::R_T1, 8, R5900::R_V0);
            code[words++] = R5900::addiu(R5900::R_T6,
                R5900::R_ZERO, 4);
            code[words++] = R5900::sw(R5900::R_T6, 12, R5900::R_V0);
            code[words++] = R5900::sw(R5900::R_T1,
                static_cast<int16_t>(slot * 4u), R5900::R_T3);
            code[words++] = R5900::addiu(R5900::R_T5, R5900::R_T5, 1);

            slot++;
            mask = static_cast<uint16_t>(mask & (mask - 1u));
        }

        code[words++] = R5900::sw(R5900::R_T5, 80, R5900::R_A0);
    }

    if (decoded.writeBack)
    {
        int16_t delta = decoded.writeBackDelta - decoded.firstOffset;
        int reg = R5900::R_T0;
        if (delta)
        {
            code[words++] = R5900::addiu(R5900::R_T2, R5900::R_T0, delta);
            reg = R5900::R_T2;
        }
        code[words++] = R5900::sw(reg,
            static_cast<int16_t>(decoded.rn * 4u), R5900::R_A0);
    }

    size_t fastDoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t slowPath = words;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(opcode));
    uintptr_t helper =
        reinterpret_cast<uintptr_t>(&applyArmMultiBlockTransferFast);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);

    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    size_t done = words;

    auto patchBeq = [&](size_t branch, int rs, int rt, size_t target)
    {
        if (branch == static_cast<size_t>(-1))
            return true;
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::beq(rs, rt, static_cast<int16_t>(distance));
        return true;
    };
    auto patchBne = [&](size_t branch, int rs, int rt, size_t target)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = R5900::bne(rs, rt, static_cast<int16_t>(distance));
        return true;
    };

    if (!patchBne(unalignedBranch, R5900::R_T4, R5900::R_ZERO, slowPath) ||
        !patchBeq(crossPageBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBne(cacheMissBranch, R5900::R_T1, R5900::R_T2, slowPath) ||
        !patchBeq(nullPageBranch, R5900::R_T3, R5900::R_ZERO, slowPath) ||
        !patchBeq(journalFullBranch, R5900::R_T6, R5900::R_ZERO, slowPath) ||
        !patchBeq(fastDoneBranch, R5900::R_ZERO, R5900::R_ZERO, done) ||
        !patchBeq(conditionBranch, R5900::R_T7, R5900::R_ZERO, done))
        return 0;

    return words;
}

size_t emitArm7VariableMultiplyTiming(uint32_t *code,
    bool registerCycles, uint32_t constantExtra)
{
    if (!code)
        return 0;

    size_t words = 0;

    // ARM7TDMI multiplier early termination is based on the upper bits of Rs,
    // not on a conventional signed 8/16/24-bit range. For m=1, bits [31:8]
    // must all equal the sign bit; m=2 checks [31:16], and m=3 checks [31:24].
    // Build a full sign mask once, then compare each logical upper slice with
    // the corresponding slice of that mask. This correctly includes negative
    // boundaries such as -256, -65536 and -2^24 in m=1/2/3 respectively.
    code[words++] = R5900::sra(R5900::R_T5, R5900::R_T1, 31);

    code[words++] = R5900::srl(R5900::R_T6, R5900::R_T1, 8);
    code[words++] = R5900::srl(R5900::R_T4, R5900::R_T5, 8);
    size_t notM1Branch = words;
    code[words++] = R5900::bne(R5900::R_T6, R5900::R_T4, 0);
    code[words++] = R5900::nop();
    words += emitArmCycleAdd(1u + constantExtra,
        code + words, registerCycles);
    size_t m1DoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t checkM2 = words;
    code[words++] = R5900::srl(R5900::R_T6, R5900::R_T1, 16);
    code[words++] = R5900::srl(R5900::R_T4, R5900::R_T5, 16);
    size_t notM2Branch = words;
    code[words++] = R5900::bne(R5900::R_T6, R5900::R_T4, 0);
    code[words++] = R5900::nop();
    words += emitArmCycleAdd(2u + constantExtra,
        code + words, registerCycles);
    size_t m2DoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t checkM3 = words;
    code[words++] = R5900::srl(R5900::R_T6, R5900::R_T1, 24);
    code[words++] = R5900::srl(R5900::R_T4, R5900::R_T5, 24);
    size_t notM3Branch = words;
    code[words++] = R5900::bne(R5900::R_T6, R5900::R_T4, 0);
    code[words++] = R5900::nop();
    words += emitArmCycleAdd(3u + constantExtra,
        code + words, registerCycles);
    size_t m3DoneBranch = words;
    code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
    code[words++] = R5900::nop();

    size_t useM4 = words;
    words += emitArmCycleAdd(4u + constantExtra,
        code + words, registerCycles);
    size_t timingDone = words;

    auto patchTimingBranch = [&](size_t branch, size_t target, bool equal)
    {
        size_t distance = target - (branch + 1);
        if (distance > 0x7FFFu)
            return false;
        code[branch] = equal
            ? R5900::beq(R5900::R_ZERO, R5900::R_ZERO,
                static_cast<int16_t>(distance))
            : R5900::bne(R5900::R_T6, R5900::R_T4,
                static_cast<int16_t>(distance));
        return true;
    };

    if (!patchTimingBranch(notM1Branch, checkM2, false) ||
        !patchTimingBranch(m1DoneBranch, timingDone, true) ||
        !patchTimingBranch(notM2Branch, checkM3, false) ||
        !patchTimingBranch(m2DoneBranch, timingDone, true) ||
        !patchTimingBranch(notM3Branch, useM4, false) ||
        !patchTimingBranch(m3DoneBranch, timingDone, true))
        return 0;

    return words;
}

size_t emitArmMultiplyInstruction(uint32_t opcode, uint32_t *code,
    bool registerCycles, bool registerCpsr, bool suppressResultStore = false,
    uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedMultiply decoded;
    if (!code || !Ps2ArmAlu::decodeMultiply(opcode, &decoded))
        return 0;

    size_t words = 0;

    // Every ARM instruction consumes one cycle even when its condition fails.
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    code[words++] = R5900::lw(R5900::R_T1,
        static_cast<int16_t>(decoded.rs * 4), R5900::R_A0);

    if (targetCpuId)
    {
        // One base cycle is already charged; ARM7 adds m (+1 for MLA).
        size_t timingWords = emitArm7VariableMultiplyTiming(code + words,
            registerCycles, decoded.accumulate ? 1u : 0u);
        if (!timingWords)
            return 0;
        words += timingWords;
    }
    else
    {
        // Successful ARM9 MUL/MLA = 2 cycles; S variants = 4 cycles.
        words += emitArmCycleAdd(decoded.setFlags ? 3u : 1u,
            code + words, registerCycles);
    }

    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(decoded.rm * 4), R5900::R_A0);
    code[words++] = R5900::multu(R5900::R_T2,
        R5900::R_T0, R5900::R_T1);

    if (decoded.accumulate)
    {
        code[words++] = R5900::lw(R5900::R_T3,
            static_cast<int16_t>(decoded.rn * 4), R5900::R_A0);
        code[words++] = R5900::addu(R5900::R_T2,
            R5900::R_T2, R5900::R_T3);
    }

    if (!suppressResultStore)
        code[words++] = R5900::sw(R5900::R_T2,
            static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);

    if (decoded.setFlags)
    {
        int cpsrReg = registerCpsr ? R5900::R_V1 : R5900::R_T5;
        if (!registerCpsr)
            code[words++] = R5900::lw(cpsrReg, 64, R5900::R_A0);

        // MULS/MLAS update N/Z and preserve C/V + low CPSR bits.
        code[words++] = R5900::lui(R5900::R_T6, 0x3FFFu);
        code[words++] = R5900::ori(R5900::R_T6, R5900::R_T6, 0xFFFFu);
        code[words++] = R5900::and_(cpsrReg, cpsrReg, R5900::R_T6);
        code[words++] = R5900::srl(R5900::R_T6, R5900::R_T2, 31);
        code[words++] = R5900::sll(R5900::R_T6, R5900::R_T6, 31);
        code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T6);
        code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T2, 1);
        code[words++] = R5900::sll(R5900::R_T6, R5900::R_T6, 30);
        code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T6);

        if (!registerCpsr)
            code[words++] = R5900::sw(cpsrReg, 64, R5900::R_A0);
    }

    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = words - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }

    return words;
}

size_t emitArmLongMultiplyInstruction(uint32_t opcode,
    uint32_t *code, bool registerCycles, bool registerCpsr,
    uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedLongMultiply decoded;
    if (!code || !Ps2ArmAlu::decodeLongMultiply(opcode, &decoded))
        return 0;

    size_t words = 0;
    words += emitArmCycleAdd(1, code + words, registerCycles);

    size_t conditionBranch = static_cast<size_t>(-1);
    if (decoded.condition != 0xEu)
    {
        words += emitArmCondition(decoded.condition, code + words,
            registerCpsr);
        conditionBranch = words;
        code[words++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    code[words++] = R5900::lw(R5900::R_T1,
        static_cast<int16_t>(decoded.rs * 4), R5900::R_A0);

    if (targetCpuId)
    {
        // Long multiply totals m+2, or m+3 for accumulate. One base cycle is
        // already charged, so the variable tail is m+1(+1 accumulate).
        size_t timingWords = emitArm7VariableMultiplyTiming(code + words,
            registerCycles, 1u + (decoded.accumulate ? 1u : 0u));
        if (!timingWords)
            return 0;
        words += timingWords;
    }
    else
    {
        words += emitArmCycleAdd(decoded.setFlags ? 4u : 2u,
            code + words, registerCycles);
    }

    code[words++] = R5900::lw(R5900::R_T0,
        static_cast<int16_t>(decoded.rm * 4), R5900::R_A0);
    code[words++] = decoded.signedMultiply
        ? R5900::multHiLo(R5900::R_T0, R5900::R_T1)
        : R5900::multuHiLo(R5900::R_T0, R5900::R_T1);
    code[words++] = R5900::mflo(R5900::R_T2);
    code[words++] = R5900::mfhi(R5900::R_T3);

    if (decoded.accumulate)
    {
        code[words++] = R5900::lw(R5900::R_T4,
            static_cast<int16_t>(decoded.rdLo * 4), R5900::R_A0);
        code[words++] = R5900::lw(R5900::R_T5,
            static_cast<int16_t>(decoded.rdHi * 4), R5900::R_A0);
        code[words++] = R5900::addu(R5900::R_T6,
            R5900::R_T2, R5900::R_T4);
        code[words++] = R5900::sltu(R5900::R_T7,
            R5900::R_T6, R5900::R_T2);
        code[words++] = R5900::addu(R5900::R_T3,
            R5900::R_T3, R5900::R_T5);
        code[words++] = R5900::addu(R5900::R_T3,
            R5900::R_T3, R5900::R_T7);
        code[words++] = R5900::or_(R5900::R_T2,
            R5900::R_T6, R5900::R_ZERO);
    }

    code[words++] = R5900::sw(R5900::R_T2,
        static_cast<int16_t>(decoded.rdLo * 4), R5900::R_A0);
    code[words++] = R5900::sw(R5900::R_T3,
        static_cast<int16_t>(decoded.rdHi * 4), R5900::R_A0);

    if (decoded.setFlags)
    {
        int cpsrReg = registerCpsr ? R5900::R_V1 : R5900::R_T5;
        if (!registerCpsr)
            code[words++] = R5900::lw(cpsrReg, 64, R5900::R_A0);

        // Match NooDS: long multiply S derives N/Z from RdHi only.
        code[words++] = R5900::lui(R5900::R_T6, 0x3FFFu);
        code[words++] = R5900::ori(R5900::R_T6, R5900::R_T6, 0xFFFFu);
        code[words++] = R5900::and_(cpsrReg, cpsrReg, R5900::R_T6);
        code[words++] = R5900::srl(R5900::R_T6, R5900::R_T3, 31);
        code[words++] = R5900::sll(R5900::R_T6, R5900::R_T6, 31);
        code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T6);
        code[words++] = R5900::sltiu(R5900::R_T6, R5900::R_T3, 1);
        code[words++] = R5900::sll(R5900::R_T6, R5900::R_T6, 30);
        code[words++] = R5900::or_(cpsrReg, cpsrReg, R5900::R_T6);
        if (!registerCpsr)
            code[words++] = R5900::sw(cpsrReg, 64, R5900::R_A0);
    }

    if (conditionBranch != static_cast<size_t>(-1))
    {
        size_t distance = words - (conditionBranch + 1);
        if (distance > 0x7FFFu)
            return 0;
        code[conditionBranch] = R5900::beq(R5900::R_T7,
            R5900::R_ZERO, static_cast<int16_t>(distance));
    }
    return words;
}

bool applyArm9Dsp(ArmAluState *state, uint32_t opcode)
{
    if (!state || state->cpuId) return false;
    unsigned cycles = Arm9Dsp::execute(Arm9Dsp::decode(opcode), state->r, state->cpsr);
    state->cycles += cycles;
    if (!cycles) state->memoryFault = 1;
    return cycles != 0;
}

bool applyArm9MemoryOp(ArmAluState *state, uint32_t opcode)
{
    if (!state) return false;
    unsigned cycles = Arm9MemoryOps::executeBatched(Arm9MemoryOps::decode(opcode, state->cpuId != 0),
        state->r, state->cpsr, state, readDirectArm9Word,
        writeDirectArm9Word, readDirectArm9Byte, writeDirectArm9Byte, state->cpuId != 0,
        [&](uint32_t addr,unsigned count,uint32_t *values) {
            return readDirectWordBatch(state,addr,count,values);
        }, [&](uint32_t addr,unsigned count,const uint32_t *values) {
            return writeDirectWordBatch(state,addr,count,values);
        });
    state->cycles += cycles;
    if (!cycles) state->memoryFault = 1;
    return cycles != 0;
}

bool applyArmPcOp(ArmAluState *state, uint32_t opcode, uint32_t pc)
{
    unsigned cycles = ArmPcOps::execute(ArmPcOps::decode(opcode), pc,
        state->r, state->cpsr, state->nextPc, state->cpuId != 0,
        [&](uint32_t addr, uint32_t *value) { return readDirectArm9Word(state, addr, value); });
    state->cycles += cycles;
    if (!cycles) state->memoryFault = 1;
    return cycles != 0;
}

bool applyArmExtraMem(ArmAluState *state, uint32_t opcode, uint32_t pc)
{
    unsigned cycles = ArmExtraMem::executeBatched(ArmExtraMem::decode(opcode), pc,
        state->r, state->cpsr, state->nextPc, state->cpuId != 0,
        [&](uint32_t addr, unsigned width, uint32_t *value) {
            if (width == 4) return readDirectArm9Word(state, addr, value);
            if (width == 2) { uint16_t v; if (!readDirectArm9Halfword(state,addr,&v)) return false; *value=v; return true; }
            uint8_t v; if (!readDirectArm9Byte(state,addr,&v)) return false; *value=v; return true;
        }, [&](uint32_t addr, unsigned width, uint32_t value) {
            if (width == 4) return writeDirectArm9Word(state,addr,value);
            if (width == 2) return writeDirectArm9Halfword(state,addr,static_cast<uint16_t>(value));
            return writeDirectArm9Byte(state,addr,static_cast<uint8_t>(value));
        }, [&](uint32_t addr,unsigned count,uint32_t *values) {
            return readDirectWordBatch(state,addr,count,values);
        }, [&](uint32_t addr,unsigned count,const uint32_t *values) {
            return writeDirectWordBatch(state,addr,count,values);
        });
    state->cycles += cycles;
    if (!cycles) state->memoryFault = 1;
    return cycles != 0;
}

bool applyArmSystemOp(ArmAluState *state, uint32_t op)
{
    unsigned cycles = ArmSystemOps::execute(ArmSystemOps::decode(op,state->cpuId != 0),
        state->r,state->cpsr,state->spsr,state->spsrValid,state->cpuId != 0,
        [&](int cn,int cm,int cp,uint32_t *value) {
            if (!state->cp15) return false;
            *value=state->cp15->read(cn,cm,cp); return true;
        });
    state->cycles += cycles;
    if (!cycles) state->memoryFault=1;
    return cycles != 0;
}

template<typename Helper>
size_t emitArmStateHelper(uint32_t opcode, uint32_t *code,
    bool registerCycles, bool registerCpsr,
    Helper helperFunction, uint32_t pc = 0, bool passPc = false)
{
    size_t words = 0;
    if (registerCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (registerCycles)
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);

    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
    code[words++] = R5900::sw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::sw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lui(R5900::R_A1,
        static_cast<uint16_t>(opcode >> 16));
    code[words++] = R5900::ori(R5900::R_A1, R5900::R_A1,
        static_cast<uint16_t>(opcode));
    if (passPc)
    {
        code[words++] = R5900::lui(R5900::R_A2, static_cast<uint16_t>(pc >> 16));
        code[words++] = R5900::ori(R5900::R_A2, R5900::R_A2, static_cast<uint16_t>(pc));
    }
    uintptr_t helper = reinterpret_cast<uintptr_t>(helperFunction);
    code[words++] = R5900::lui(R5900::R_T9,
        static_cast<uint16_t>(helper >> 16));
    code[words++] = R5900::ori(R5900::R_T9, R5900::R_T9,
        static_cast<uint16_t>(helper));
    code[words++] = R5900::jalr(R5900::R_RA, R5900::R_T9);
    code[words++] = R5900::nop();
    code[words++] = R5900::lw(R5900::R_A0, 24, R5900::R_SP);
    code[words++] = R5900::lw(R5900::R_RA, 28, R5900::R_SP);
    code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);

    if (registerCycles)
        code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);
    return words;
}

size_t emitArmPsrTransferInstruction(uint32_t opcode, uint32_t *code,
    bool registerCycles, bool registerCpsr, uint8_t targetCpuId = 0)
{
    Ps2ArmAlu::DecodedPsrTransfer decoded;
    if (!code || !Ps2ArmAlu::decodePsrTransfer(opcode, &decoded)) return 0;
    if (!decoded.write)
    {
        size_t n = emitArmCycleAdd(1, code, registerCycles);
        size_t skip = 0;
        if (decoded.condition != 14)
        {
            n += emitArmCondition(decoded.condition, code + n, registerCpsr);
            skip = n;
            code[n++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
            code[n++] = R5900::nop();
        }
        if (!targetCpuId) n += emitArmCycleAdd(1, code + n, registerCycles);
        int src = registerCpsr ? R5900::R_V1 : R5900::R_T2;
        if (!registerCpsr) code[n++] = R5900::lw(src,64,R5900::R_A0);
        code[n++] = R5900::sw(src,decoded.rd*4,R5900::R_A0);
        if (skip) code[skip] = R5900::beq(R5900::R_T7,R5900::R_ZERO,n-skip-1);
        return n;
    }
    return emitArmStateHelper(opcode, code, registerCycles, registerCpsr,
        &applyArmPsrTransfer);
}

size_t emitArm9BlxImmediate(uint32_t opcode, uint32_t pc, uint32_t *code,
    bool registerCycles, bool registerCpsr)
{
    size_t n = emitArmCycleAdd(3, code, registerCycles);
    const uint32_t target = Arm9Branch::blxTarget(opcode, pc);
    const uint32_t lr = pc + 4;
    code[n++] = R5900::lui(R5900::R_T2, static_cast<uint16_t>(lr >> 16));
    code[n++] = R5900::ori(R5900::R_T2, R5900::R_T2, static_cast<uint16_t>(lr));
    code[n++] = R5900::sw(R5900::R_T2, 14*4, R5900::R_A0);
    code[n++] = R5900::lui(R5900::R_T2, static_cast<uint16_t>(target >> 16));
    code[n++] = R5900::ori(R5900::R_T2, R5900::R_T2, static_cast<uint16_t>(target));
    code[n++] = R5900::sw(R5900::R_T2, 68, R5900::R_A0);
    int reg = registerCpsr ? R5900::R_V1 : R5900::R_T5;
    if (!registerCpsr) code[n++] = R5900::lw(reg, 64, R5900::R_A0);
    code[n++] = R5900::ori(reg, reg, 32);
    if (!registerCpsr) code[n++] = R5900::sw(reg, 64, R5900::R_A0);
    return n;
}

size_t emitArmInstruction(uint32_t opcode, uint32_t pc, uint32_t *code,
    bool registerCycles = false, bool registerCpsr = false,
    Memory *directMemory = nullptr, int forwardedGuestReg = -1,
    bool suppressResultStore = false, uint8_t forwardedCondition = 0xEu,
    bool reuseCondition = false, uint8_t targetCpuId = 0)
{
    const auto system=ArmSystemOps::decode(opcode,targetCpuId != 0);
    if (system.kind==ArmSystemOps::CACHE_NOOP)
        return emitArmCycleAdd(1,code,registerCycles);
    if (system.kind)
        return emitArmStateHelper(opcode,code,registerCycles,registerCpsr,&applyArmSystemOp);
    if (ArmExtraMem::decode(opcode).kind)
        return emitArmStateHelper(opcode, code, registerCycles, registerCpsr,
            &applyArmExtraMem, pc, true);
    auto pcOp = ArmPcOps::decode(opcode);
    if (pcOp.kind == ArmPcOps::ADR || pcOp.kind == ArmPcOps::MOV_FROM_PC)
    {
        const uint32_t value = pcOp.kind == ArmPcOps::MOV_FROM_PC ? pc + 8u :
            (pcOp.add ? pc + 8u + pcOp.offset : pc + 8u - pcOp.offset);
        size_t n = emitArmCycleAdd(1, code, registerCycles);
        size_t skip = 0;
        if (pcOp.cond != 14)
        {
            n += emitArmCondition(pcOp.cond, code + n, registerCpsr);
            skip = n;
            code[n++] = R5900::beq(R5900::R_T7, R5900::R_ZERO, 0);
            code[n++] = R5900::nop();
        }
        code[n++] = R5900::lui(R5900::R_T2, static_cast<uint16_t>(value >> 16));
        code[n++] = R5900::ori(R5900::R_T2, R5900::R_T2, static_cast<uint16_t>(value));
        code[n++] = R5900::sw(R5900::R_T2, pcOp.rd * 4, R5900::R_A0);
        if (skip) code[skip] = R5900::beq(R5900::R_T7, R5900::R_ZERO,
            static_cast<int16_t>(n - skip - 1));
        return n;
    }
    if (pcOp.kind)
        return emitArmStateHelper(opcode, code, registerCycles, registerCpsr,
            &applyArmPcOp, pc, true);
    if (!targetCpuId && Arm9Branch::isBlxImmediate(opcode))
        return emitArm9BlxImmediate(opcode, pc, code, registerCycles, registerCpsr);
    if (Arm9MemoryOps::decode(opcode, targetCpuId != 0).kind != Arm9MemoryOps::NONE)
        return emitArmStateHelper(opcode, code, registerCycles, registerCpsr, &applyArm9MemoryOp);
    if (!targetCpuId && Arm9Dsp::decode(opcode).kind != Arm9Dsp::NONE)
        return emitArmStateHelper(opcode, code, registerCycles, registerCpsr, &applyArm9Dsp);

    Ps2ArmAlu::Decoded decoded;
    if (Ps2ArmAlu::decode(opcode, &decoded))
    {
        int usableForward = (decoded.condition == 0xEu &&
            forwardedCondition == 0xEu) ? forwardedGuestReg : -1;
        return emitArmAluInstruction(opcode, code, registerCycles,
            registerCpsr, usableForward, suppressResultStore);
    }

    Ps2ArmAlu::DecodedMultiply multiply;
    if (Ps2ArmAlu::decodeMultiply(opcode, &multiply))
        return emitArmMultiplyInstruction(opcode, code,
            registerCycles, registerCpsr, suppressResultStore, targetCpuId);

    Ps2ArmAlu::DecodedLongMultiply longMultiply;
    if (Ps2ArmAlu::decodeLongMultiply(opcode, &longMultiply))
        return emitArmLongMultiplyInstruction(opcode, code,
            registerCycles, registerCpsr, targetCpuId);

    Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
    if (Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &multiBlockTransfer))
        return emitArmMultiBlockTransferInstruction(opcode, code,
            registerCycles, registerCpsr, targetCpuId);

    Ps2ArmAlu::DecodedHalfwordTransfer halfwordTransfer;
    if (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &halfwordTransfer))
    {
        if (halfwordTransfer.load)
            return emitArmHalfwordLoadCachedInstruction(opcode, code,
                registerCycles, registerCpsr, suppressResultStore,
                targetCpuId);
        return halfwordTransfer.immediate
            ? emitArmImmediateStoreFastInstruction(opcode, code,
                registerCycles, registerCpsr, targetCpuId)
            : emitArmHalfwordRegisterStoreFastInstruction(opcode, code,
                registerCycles, registerCpsr, targetCpuId);
    }

    Ps2ArmAlu::DecodedByteTransfer byteTransfer;
    if (Ps2ArmAlu::decodeByteTransfer(opcode, &byteTransfer))
    {
        if (byteTransfer.load)
            return emitArmByteLoadCachedInstruction(opcode, code,
                registerCycles, registerCpsr, suppressResultStore,
                targetCpuId);
        return byteTransfer.registerOffset
            ? emitArmRegisterStoreFastInstruction(opcode, code,
                registerCycles, registerCpsr, targetCpuId)
            : emitArmImmediateStoreFastInstruction(opcode, code,
                registerCycles, registerCpsr, targetCpuId);
    }

    Ps2ArmAlu::DecodedLiteralLoad literalLoad;
    if (Ps2ArmAlu::decodeLiteralLoad(opcode, &literalLoad))
    {
        if (directMemory)
        {
            size_t direct = emitArmLiteralLoadDirectInstruction(opcode,
                pc, code, directMemory, registerCycles, registerCpsr,
                suppressResultStore, targetCpuId);
            if (direct)
                return direct;
        }

        // A literal that does not resolve to a direct page is deliberately
        // left to the interpreter instead of embedding a C++ helper in a hot
        // compiled block. Normal ROM/RAM literals take the direct path above.
        return 0;
    }

    Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
    if (Ps2ArmAlu::decodeSingleTransfer(opcode, &singleTransfer))
    {
        if (singleTransfer.load)
            return emitArmWordLoadCachedInstruction(opcode, code,
                registerCycles, registerCpsr, suppressResultStore,
                targetCpuId);
        return singleTransfer.registerOffset
            ? emitArmRegisterStoreFastInstruction(opcode, code,
                registerCycles, registerCpsr, targetCpuId)
            : emitArmImmediateStoreFastInstruction(opcode, code,
                registerCycles, registerCpsr, targetCpuId);
    }

    Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
    if (Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &blockTransfer))
    {
        return emitArmSingleBlockTransferFastInstruction(opcode,
            code, registerCycles, registerCpsr,
            forwardedGuestReg, forwardedCondition,
            reuseCondition, targetCpuId);
    }

    Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
    if (Ps2ArmAlu::decodePsrTransfer(opcode, &psrTransfer))
        return emitArmPsrTransferInstruction(opcode, code,
            registerCycles, registerCpsr, targetCpuId);

    Ps2ArmAlu::DecodedBranchExchange branchExchange;
    if (Ps2ArmAlu::decodeBranchExchange(opcode, &branchExchange))
        return emitArmBranchExchangeDirectInstruction(opcode, pc,
            code, registerCycles, registerCpsr, targetCpuId);

    return emitArmBranchInstruction(opcode, pc, code,
        registerCycles, registerCpsr, reuseCondition);
}
}

bool DynarecR5900::emitArmAluBlock(uint32_t opcode, uint32_t **entry, uint8_t *rdOut)
{
    if (!entry || !rdOut)
        return false;

    Ps2ArmAlu::Decoded decoded;
    if (!Ps2ArmAlu::decode(opcode, &decoded))
        return false;

    // Direct register-shift flag paths are larger than the original ALU
    // subset. Reserve enough headroom for the largest admitted single op.
    uint32_t *code = cache.reserveWords(96);
    if (!code)
        return false;

    size_t words = emitArmAluInstruction(opcode, code);
    if (!words)
        return false;
    code[words++] = R5900::jr(R5900::R_RA);
    code[words++] = R5900::nop();

    cache.commitWords(words);
    cache.syncExecutable(code, code + words);

    *entry = code;
    *rdOut = decoded.rd;
    return true;
}

uint32_t maxArmInstructionCycles(uint32_t opcode, uint8_t targetCpuId = 0)
{
    auto sys = ArmSystemOps::decode(opcode,targetCpuId != 0);
    if (sys.kind) return ArmSystemOps::cycles(sys,targetCpuId != 0);
    auto extra = ArmExtraMem::decode(opcode);
    if (extra.kind) return ArmExtraMem::cycles(extra,targetCpuId != 0);
    auto pcOp = ArmPcOps::decode(opcode);
    if (pcOp.kind) return pcOp.cycles;
    if (!targetCpuId && Arm9Branch::isBlxImmediate(opcode)) return 3;
    auto memOp = Arm9MemoryOps::decode(opcode, targetCpuId != 0);
    if (memOp.kind != Arm9MemoryOps::NONE)
        return targetCpuId ? 4 : 2;
    auto dsp = Arm9Dsp::decode(opcode);
    if (!targetCpuId && dsp.kind != Arm9Dsp::NONE)
        return dsp.cycles;
    Ps2ArmAlu::Decoded decoded;
    if (Ps2ArmAlu::decode(opcode, &decoded))
        return decoded.registerShift ? 2u : 1u;

    Ps2ArmAlu::DecodedMultiply multiply;
    if (Ps2ArmAlu::decodeMultiply(opcode, &multiply))
    {
        if (targetCpuId)
            return multiply.accumulate ? 6u : 5u;
        return multiply.setFlags ? 4u : 2u;
    }

    Ps2ArmAlu::DecodedLongMultiply longMultiply;
    if (Ps2ArmAlu::decodeLongMultiply(opcode, &longMultiply))
    {
        if (targetCpuId)
            return longMultiply.accumulate ? 7u : 6u;
        return longMultiply.setFlags ? 5u : 3u;
    }

    Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
    if (Ps2ArmAlu::decodePsrTransfer(opcode, &psrTransfer))
        return psrTransfer.write ? 1u : (targetCpuId ? 1u : 2u);

    Ps2ArmAlu::DecodedLiteralLoad literalLoad;
    if (Ps2ArmAlu::decodeLiteralLoad(opcode, &literalLoad) && targetCpuId)
        return 3u;

    Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
    if (Ps2ArmAlu::decodeSingleTransfer(opcode, &singleTransfer) &&
        targetCpuId)
        return singleTransfer.load ? 3u : 2u;

    Ps2ArmAlu::DecodedByteTransfer byteTransfer;
    if (Ps2ArmAlu::decodeByteTransfer(opcode, &byteTransfer) &&
        targetCpuId)
        return byteTransfer.load ? 3u : 2u;

    Ps2ArmAlu::DecodedHalfwordTransfer halfwordTransfer;
    if (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &halfwordTransfer) &&
        targetCpuId)
        return halfwordTransfer.load ? 3u : 2u;

    Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
    if (Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &multiBlockTransfer))
    {
        if (targetCpuId)
            return multiBlockTransfer.count +
                (multiBlockTransfer.load ? 2u : 1u);
        return std::max<uint32_t>(2u, multiBlockTransfer.count);
    }

    Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
    if (Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &blockTransfer))
        return targetCpuId && blockTransfer.load ? 3u : 2u;

    Ps2ArmAlu::DecodedBranch branch;
    Ps2ArmAlu::DecodedBranchExchange branchExchange;
    if (Ps2ArmAlu::decodeBranch(opcode, &branch) ||
        Ps2ArmAlu::decodeBranchExchange(opcode, &branchExchange))
        return 3u;

    return 1u;
}

uint32_t minArmInstructionCycles(uint32_t opcode, uint8_t targetCpuId = 0)
{
    auto sys = ArmSystemOps::decode(opcode,targetCpuId != 0);
    if (sys.kind) return sys.cond == 14 ? ArmSystemOps::cycles(sys,targetCpuId != 0) : 1;
    auto extra = ArmExtraMem::decode(opcode);
    if (extra.kind) return extra.cond == 14 ? ArmExtraMem::cycles(extra,targetCpuId != 0) : 1;
    auto pcOp = ArmPcOps::decode(opcode);
    if (pcOp.kind) return pcOp.cond == 14 ? pcOp.cycles : 1;
    if (!targetCpuId && Arm9Branch::isBlxImmediate(opcode)) return 3;
    auto memOp = Arm9MemoryOps::decode(opcode, targetCpuId != 0);
    if (memOp.kind != Arm9MemoryOps::NONE)
        return memOp.condition == 14 ? (targetCpuId ? 4 : 2) : 1;
    auto dsp = Arm9Dsp::decode(opcode);
    if (!targetCpuId && dsp.kind != Arm9Dsp::NONE)
        return dsp.condition == 14 ? dsp.cycles : 1;
    Ps2ArmAlu::Decoded decoded;
    if (Ps2ArmAlu::decode(opcode, &decoded))
        return (decoded.registerShift && decoded.condition == 0xEu) ? 2u : 1u;

    Ps2ArmAlu::DecodedMultiply multiply;
    if (Ps2ArmAlu::decodeMultiply(opcode, &multiply))
    {
        if (multiply.condition != 0xEu)
            return 1u;
        if (targetCpuId)
            return multiply.accumulate ? 3u : 2u;
        return multiply.setFlags ? 4u : 2u;
    }

    Ps2ArmAlu::DecodedLongMultiply longMultiply;
    if (Ps2ArmAlu::decodeLongMultiply(opcode, &longMultiply))
    {
        if (longMultiply.condition != 0xEu)
            return 1u;
        if (targetCpuId)
            return longMultiply.accumulate ? 4u : 3u;
        return longMultiply.setFlags ? 5u : 3u;
    }

    Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
    if (Ps2ArmAlu::decodePsrTransfer(opcode, &psrTransfer))
    {
        if (psrTransfer.condition != 0xEu)
            return 1u;
        return psrTransfer.write ? 1u : (targetCpuId ? 1u : 2u);
    }

    Ps2ArmAlu::DecodedLiteralLoad literalLoad;
    if (Ps2ArmAlu::decodeLiteralLoad(opcode, &literalLoad) && targetCpuId)
        return literalLoad.condition == 0xEu ? 3u : 1u;

    Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
    if (Ps2ArmAlu::decodeSingleTransfer(opcode, &singleTransfer) &&
        targetCpuId)
    {
        if (singleTransfer.condition != 0xEu)
            return 1u;
        return singleTransfer.load ? 3u : 2u;
    }

    Ps2ArmAlu::DecodedByteTransfer byteTransfer;
    if (Ps2ArmAlu::decodeByteTransfer(opcode, &byteTransfer) &&
        targetCpuId)
    {
        if (byteTransfer.condition != 0xEu)
            return 1u;
        return byteTransfer.load ? 3u : 2u;
    }

    Ps2ArmAlu::DecodedHalfwordTransfer halfwordTransfer;
    if (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &halfwordTransfer) &&
        targetCpuId)
    {
        if (halfwordTransfer.condition != 0xEu)
            return 1u;
        return halfwordTransfer.load ? 3u : 2u;
    }

    Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
    if (Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &multiBlockTransfer))
    {
        if (multiBlockTransfer.condition != 0xEu)
            return 1u;
        if (targetCpuId)
            return multiBlockTransfer.count +
                (multiBlockTransfer.load ? 2u : 1u);
        return std::max<uint32_t>(2u, multiBlockTransfer.count);
    }

    Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
    if (Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &blockTransfer))
    {
        if (blockTransfer.condition != 0xEu)
            return 1u;
        return targetCpuId && blockTransfer.load ? 3u : 2u;
    }

    Ps2ArmAlu::DecodedBranch branch;
    if (Ps2ArmAlu::decodeBranch(opcode, &branch))
        return branch.condition == 0xEu ? 3u : 1u;

    Ps2ArmAlu::DecodedBranchExchange branchExchange;
    if (Ps2ArmAlu::decodeBranchExchange(opcode, &branchExchange))
        return branchExchange.condition == 0xEu ? 3u : 1u;

    return 1u;
}

bool armSequenceIsReadOnlySelfLoop(const uint32_t *opcodes, size_t count,
    uint32_t guestPc)
{
    if (!opcodes || !count)
        return false;

    for (size_t i = 0; i < count; i++)
    {
        if (ArmExtraMem::decode(opcodes[i]).stores) return false;
        if (Arm9MemoryOps::decode(opcodes[i]).stores) return false;
        Ps2ArmAlu::DecodedHalfwordTransfer half;
        Ps2ArmAlu::DecodedByteTransfer byte;
        Ps2ArmAlu::DecodedSingleTransfer single;
        Ps2ArmAlu::DecodedSingleBlockTransfer block;
        Ps2ArmAlu::DecodedMultiBlockTransfer multi;
        Ps2ArmAlu::DecodedPsrTransfer psr;
        if ((Ps2ArmAlu::decodePsrTransfer(opcodes[i], &psr) && psr.write) ||
            (Ps2ArmAlu::decodeHalfwordTransfer(opcodes[i], &half) && !half.load) ||
            (Ps2ArmAlu::decodeByteTransfer(opcodes[i], &byte) && !byte.load) ||
            (Ps2ArmAlu::decodeSingleTransfer(opcodes[i], &single) && !single.load) ||
            (Ps2ArmAlu::decodeSingleBlockTransfer(opcodes[i], &block) && !block.load) ||
            (Ps2ArmAlu::decodeMultiBlockTransfer(opcodes[i], &multi) && !multi.load))
            return false;
    }

    Ps2ArmAlu::DecodedBranch branch;
    if (!Ps2ArmAlu::decodeBranch(opcodes[count - 1], &branch) || branch.link)
        return false;

    uint32_t branchPc = guestPc + static_cast<uint32_t>((count - 1) * 4);
    uint32_t target = branchPc + 8u + static_cast<uint32_t>(branch.offset);
    return target == guestPc;
}

bool DynarecR5900::emitArmAluSequence(const uint32_t *opcodes, size_t count,
    uint32_t guestPc, uint32_t **entry, uint32_t *hostWords)
{
    if (!opcodes || !count || !entry || !hostWords)
        return false;

    uint32_t sequenceMinCycles = 0;
    uint32_t sequenceMaxCycles = 0;
    for (size_t i = 0; i < count; i++)
    {
        sequenceMinCycles += minArmInstructionCycles(opcodes[i], targetCpuId);
        sequenceMaxCycles += maxArmInstructionCycles(opcodes[i], targetCpuId);
    }
    bool internalSelfLoop = sequenceMaxCycles &&
        armSequenceIsReadOnlySelfLoop(opcodes, count, guestPc);

    // Conditions plus exact NZCV generation are deliberately explicit for the
    // correctness gate. Keep cycles in t8 and, when direct generated
    // instructions consume/produce flags, keep CPSR in v1 too.
    bool registerCpsr = false;
    bool writesRegisterCpsr = false;
    for (size_t i = 0; i < count; i++)
    {
        if (ArmSystemOps::decode(opcodes[i],targetCpuId != 0).kind)
        {
            registerCpsr = true;
            continue;
        }
        if (ArmExtraMem::decode(opcodes[i]).kind)
        {
            registerCpsr = writesRegisterCpsr = true;
            continue;
        }
        if (ArmPcOps::decode(opcodes[i]).kind)
        {
            registerCpsr = writesRegisterCpsr = true;
            continue;
        }
        if (!targetCpuId && Arm9Branch::isBlxImmediate(opcodes[i]))
        {
            registerCpsr = writesRegisterCpsr = true;
            continue;
        }
        if (Arm9MemoryOps::decode(opcodes[i], targetCpuId != 0).kind != Arm9MemoryOps::NONE)
        {
            registerCpsr = true; // helper reads condition flags
            continue;
        }
        auto dsp = Arm9Dsp::decode(opcodes[i]);
        if (!targetCpuId && dsp.kind != Arm9Dsp::NONE)
        {
            registerCpsr = true;
            writesRegisterCpsr |= dsp.writesQ;
            continue;
        }
        Ps2ArmAlu::Decoded decoded;
        if (Ps2ArmAlu::decode(opcodes[i], &decoded))
        {
            const bool rrx = !decoded.immediate &&
                !decoded.registerShift && decoded.shiftType == 3 &&
                decoded.shiftAmount == 0;
            if (decoded.condition != 0xEu || decoded.setFlags ||
                decoded.operation == 5 || decoded.operation == 6 ||
                decoded.operation == 7 || rrx)
                registerCpsr = true;
            if (decoded.setFlags)
                writesRegisterCpsr = true;
            continue;
        }

        Ps2ArmAlu::DecodedMultiply multiply;
        if (Ps2ArmAlu::decodeMultiply(opcodes[i], &multiply))
        {
            if (multiply.condition != 0xEu || multiply.setFlags)
                registerCpsr = true;
            if (multiply.setFlags)
                writesRegisterCpsr = true;
            continue;
        }

        Ps2ArmAlu::DecodedLongMultiply longMultiply;
        if (Ps2ArmAlu::decodeLongMultiply(opcodes[i], &longMultiply))
        {
            if (longMultiply.condition != 0xEu || longMultiply.setFlags)
                registerCpsr = true;
            if (longMultiply.setFlags)
                writesRegisterCpsr = true;
            continue;
        }

        Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
        if (Ps2ArmAlu::decodePsrTransfer(opcodes[i], &psrTransfer))
        {
            registerCpsr = true;
            if (psrTransfer.write)
                writesRegisterCpsr = true;
            continue;
        }

        Ps2ArmAlu::DecodedBranch branch;
        if (Ps2ArmAlu::decodeBranch(opcodes[i], &branch) &&
            branch.condition != 0xEu)
        {
            registerCpsr = true;
            continue;
        }

        Ps2ArmAlu::DecodedBranchExchange branchExchange;
        if (Ps2ArmAlu::decodeBranchExchange(opcodes[i], &branchExchange))
        {
            registerCpsr = true;
            writesRegisterCpsr = true;
        }
    }

    // Store fast paths include cache checks, transaction journaling and a
    // cold helper fallback, so the old 70-word/instruction reservation is no
    // longer a safe upper bound. This is reservation headroom only; commitWords
    // still advances by the exact emitted size.
    // A single 14-register STM expands into journal bookkeeping for every
    // word. Keep enough headroom for that worst admitted instruction while
    // commitWords still advances by the exact generated size.
    NativeAluTrace::Plan nativePlan;
    for (size_t i = 0; nativeTraceEnabled && i < count; ++i)
        if (!NativeAluTrace::append(nativePlan, opcodes[i],targetCpuId != 0)) break;
    const bool nativeAlu = count >= 2 && nativePlan.count == count;
    const size_t maxWords = nativeAlu ? NativeAluTrace::reserveWords(count) : count * 384 + (internalSelfLoop ? 128 : 16);
    uint32_t *code = cache.reserveWords(maxWords);
    if (!code)
        return false;
    size_t words = 0;
    if (nativeAlu)
        words = NativeAluTrace::emit(nativePlan, guestPc, 4, code);
    else
    {
    if (registerCpsr)
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);

    // Every generated block reports a cycle delta, not a chain-global total.
    // The active executor supplies the remaining budget through cycleLimit and
    // accumulates deltas between blocks. Starting t8 at zero avoids reloading
    // state.cycles on every internal-chain entry.
    code[words++] = R5900::or_(R5900::R_T8, R5900::R_ZERO, R5900::R_ZERO);

    // Self-loops may execute dozens of iterations inside one scheduler slot.
    // Keep guestExecuted, cycleLimit and the constant loop target in
    // callee-saved registers instead of reconstructing/reloading them after
    // every guest iteration. Nested C++ memory helpers preserve s0-s2 by ABI.
    if (internalSelfLoop)
    {
        code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, -32);
        code[words++] = R5900::sw(R5900::R_S0, 20, R5900::R_SP);
        code[words++] = R5900::sw(R5900::R_S1, 24, R5900::R_SP);
        code[words++] = R5900::sw(R5900::R_S2, 28, R5900::R_SP);
        code[words++] = R5900::lw(R5900::R_S0, 100, R5900::R_A0);
        code[words++] = R5900::lw(R5900::R_S1, 96, R5900::R_A0);
        code[words++] = R5900::lui(R5900::R_S2,
            static_cast<uint16_t>(guestPc >> 16));
        code[words++] = R5900::ori(R5900::R_S2,
            R5900::R_S2, static_cast<uint16_t>(guestPc));
    }

    size_t bodyStart = words;
    int forwardedGuestReg = -1;
    uint8_t forwardedCondition = 0xFFu;
    int reusableCondition = -1;
    for (size_t i = 0; i < count; i++)
    {
        Ps2ArmAlu::Decoded currentAlu;
        bool currentDirectAlu = Ps2ArmAlu::decode(opcodes[i], &currentAlu) &&
            currentAlu.condition == 0xEu;

        int producedGuestReg = -1;
        uint8_t producedCondition = 0xFFu;
        if (currentDirectAlu && currentAlu.writesResult)
        {
            producedGuestReg = currentAlu.rd;
            producedCondition = currentAlu.condition;
        }
        else
        {
            Ps2ArmAlu::DecodedMultiply multiply;
            if (Ps2ArmAlu::decodeMultiply(opcodes[i], &multiply) &&
                multiply.condition == 0xEu)
            {
                // The direct R5900 multiply emitter leaves its low-32 result
                // in t2, matching the existing ALU/load forwarding ABI.
                producedGuestReg = multiply.rd;
                producedCondition = multiply.condition;
            }
            else
            {
            Ps2ArmAlu::DecodedHalfwordTransfer half;
            Ps2ArmAlu::DecodedByteTransfer byte;
            Ps2ArmAlu::DecodedSingleTransfer word;
            if (Ps2ArmAlu::decodeHalfwordTransfer(opcodes[i], &half) &&
                half.condition == 0xEu && half.load)
            {
                producedGuestReg = half.rd;
                producedCondition = half.condition;
            }
            else if (Ps2ArmAlu::decodeByteTransfer(opcodes[i], &byte) &&
                byte.condition == 0xEu && byte.load)
            {
                producedGuestReg = byte.rd;
                producedCondition = byte.condition;
            }
            else if (Ps2ArmAlu::decodeSingleTransfer(opcodes[i], &word) &&
                word.condition == 0xEu && word.load)
            {
                producedGuestReg = word.rd;
                producedCondition = word.condition;
            }
            else
            {
                Ps2ArmAlu::DecodedLiteralLoad literal;
                if (Ps2ArmAlu::decodeLiteralLoad(opcodes[i], &literal) &&
                    literal.condition == 0xEu)
                {
                    uint32_t literalPc =
                        guestPc + static_cast<uint32_t>(i * 4);
                    uint32_t base = literalPc + 8u;
                    uint32_t address = literal.addOffset
                        ? base + literal.immediateOffset
                        : base - literal.immediateOffset;
                    if (!(address & 3u) && memory &&
                        memory->getDirectReadPage(targetCpuId != 0, address))
                    {
                        producedGuestReg = literal.rd;
                        producedCondition = literal.condition;
                    }
                }
            }
            }

            Ps2ArmAlu::DecodedSingleBlockTransfer blockTransferProducer;
            if (producedGuestReg < 0 &&
                Ps2ArmAlu::decodeSingleBlockTransfer(opcodes[i],
                    &blockTransferProducer) &&
                blockTransferProducer.load)
            {
                producedGuestReg = blockTransferProducer.reg;
                producedCondition = blockTransferProducer.condition;
            }
        }

        bool suppressCurrentStore = false;
        if (producedGuestReg >= 0 && i + 1 < count)
        {
            Ps2ArmAlu::Decoded nextAlu;
            if (Ps2ArmAlu::decode(opcodes[i + 1], &nextAlu) &&
                nextAlu.condition == 0xEu &&
                nextAlu.writesResult &&
                nextAlu.rd == static_cast<uint8_t>(producedGuestReg))
            {
                suppressCurrentStore = true;
            }
        }

        Ps2ArmAlu::DecodedSingleBlockTransfer conditionTransfer;
        Ps2ArmAlu::DecodedBranch conditionBranchDecoded;
        bool isConditionalTransfer =
            Ps2ArmAlu::decodeSingleBlockTransfer(opcodes[i],
                &conditionTransfer) &&
            conditionTransfer.condition != 0xEu;
        bool isConditionalBranch =
            Ps2ArmAlu::decodeBranch(opcodes[i], &conditionBranchDecoded) &&
            conditionBranchDecoded.condition != 0xEu;
        uint8_t currentCondition = isConditionalTransfer
            ? conditionTransfer.condition
            : (isConditionalBranch ? conditionBranchDecoded.condition : 0xFFu);
        bool reuseCurrentCondition = reusableCondition >= 0 &&
            currentCondition == static_cast<uint8_t>(reusableCondition);

        size_t emitted = emitArmInstruction(opcodes[i],
            guestPc + static_cast<uint32_t>(i * 4), code + words, true,
            registerCpsr, memory, forwardedGuestReg, suppressCurrentStore,
            forwardedCondition, reuseCurrentCondition, targetCpuId);
        if (!emitted)
            return false;
        words += emitted;

        if (isConditionalTransfer)
            reusableCondition = currentCondition;
        else
            reusableCondition = -1;

        forwardedGuestReg = producedGuestReg;
        forwardedCondition = producedCondition;

        // Fuse common flag-producing ALU/compare + branch pairs while still
        // committing the exact architectural NZCV above. EQ/NE can use the
        // arithmetic result directly; CMP + CS/CC can use the still-live
        // unsigned operands instead of decoding CPSR.C again.
        if (i + 1 < count)
        {
            Ps2ArmAlu::Decoded alu;
            Ps2ArmAlu::DecodedBranch branch;
            if (Ps2ArmAlu::decode(opcodes[i], &alu) &&
                alu.condition == 0xEu && alu.setFlags &&
                Ps2ArmAlu::decodeBranch(opcodes[i + 1], &branch) &&
                !branch.link)
            {
                size_t fused = 0;
                if (branch.condition == 0x0u || branch.condition == 0x1u)
                {
                    fused = emitArmEqNeBranchFromResult(opcodes[i + 1],
                        guestPc + static_cast<uint32_t>((i + 1) * 4),
                        code + words, true);
                }
                else if (alu.operation == 10u &&
                    (branch.condition == 0x2u ||
                     branch.condition == 0x3u))
                {
                    fused = emitArmCcCsBranchFromCompare(opcodes[i + 1],
                        guestPc + static_cast<uint32_t>((i + 1) * 4),
                        code + words, true);
                }

                if (fused)
                {
                    words += fused;
                    i++;
                    forwardedGuestReg = -1;
                    forwardedCondition = 0xFFu;
                }
            }
        }

        // Instructions that did not leave a known architectural value in t2
        // terminate host-register forwarding. Fast direct loads are producers
        // just like ALU writes.
        if (producedGuestReg < 0)
        {
            forwardedGuestReg = -1;
            forwardedCondition = 0xFFu;
        }
    }

    size_t loopExitBranches[4] = {};
    size_t loopExitCount = 0;
    size_t loopBackBranch = static_cast<size_t>(-1);

    if (internalSelfLoop)
    {
        // Count one completed guest block iteration in resident s0.
        code[words++] = R5900::addiu(R5900::R_S0, R5900::R_S0,
            static_cast<int16_t>(count));

        // Shadow/differential states leave cycleLimit=0, so they execute
        // exactly one iteration. Live states may repeat at most 64 times.
        // s1 was loaded once in the prologue and survives nested helpers.
        loopExitBranches[loopExitCount++] = words;
        code[words++] = R5900::beq(R5900::R_S1, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        code[words++] = R5900::sltiu(R5900::R_T2, R5900::R_S0,
            static_cast<uint16_t>(count * 64u));
        loopExitBranches[loopExitCount++] = words;
        code[words++] = R5900::beq(R5900::R_T2, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        // Only a taken terminal branch back to this exact block may repeat.
        // s2 holds guestPc for the lifetime of the generated function.
        code[words++] = R5900::lw(R5900::R_T2, 68, R5900::R_A0);
        loopExitBranches[loopExitCount++] = words;
        code[words++] = R5900::bne(R5900::R_T2, R5900::R_S2, 0);
        code[words++] = R5900::nop();

        // Require room for the entire worst-case next iteration.
        code[words++] = R5900::addiu(R5900::R_T2, R5900::R_T8,
            static_cast<int16_t>(sequenceMaxCycles));
        code[words++] = R5900::sltu(R5900::R_T2, R5900::R_S1, R5900::R_T2);
        loopExitBranches[loopExitCount++] = words;
        code[words++] = R5900::bne(R5900::R_T2, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();

        loopBackBranch = words;
        code[words++] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO, 0);
        code[words++] = R5900::nop();
    }

    size_t epilogue = words;
    code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);
    // Conditional/flag-reading blocks may keep CPSR in v1 without changing
    // it. Only write it back when this sequence can actually modify NZCV/T.
    if (writesRegisterCpsr)
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    if (internalSelfLoop)
    {
        code[words++] = R5900::sw(R5900::R_S0, 100, R5900::R_A0);
        code[words++] = R5900::lw(R5900::R_S0, 20, R5900::R_SP);
        code[words++] = R5900::lw(R5900::R_S1, 24, R5900::R_SP);
        code[words++] = R5900::lw(R5900::R_S2, 28, R5900::R_SP);
        code[words++] = R5900::addiu(R5900::R_SP, R5900::R_SP, 32);
    }
    code[words++] = R5900::jr(R5900::R_RA);
    code[words++] = R5900::nop();

    for (size_t i = 0; i < loopExitCount; i++)
    {
        size_t branch = loopExitBranches[i];
        size_t distance = epilogue - (branch + 1);
        if (distance > 0x7FFFu)
            return false;

        uint32_t original = code[branch];
        uint32_t opcode = original >> 26;
        int rs = (original >> 21) & 31;
        int rt = (original >> 16) & 31;
        code[branch] = (opcode == 0x04)
            ? R5900::beq(rs, rt, static_cast<int16_t>(distance))
            : R5900::bne(rs, rt, static_cast<int16_t>(distance));
    }

    if (loopBackBranch != static_cast<size_t>(-1))
    {
        int32_t distance = static_cast<int32_t>(bodyStart) -
            static_cast<int32_t>(loopBackBranch + 1);
        if (distance < -32768 || distance > 32767)
            return false;
        code[loopBackBranch] = R5900::beq(R5900::R_ZERO, R5900::R_ZERO,
            static_cast<int16_t>(distance));
    }

    }
    if (!words) return false;
    cache.commitWords(words);
    cache.syncExecutable(code, code + words);

    R5900CompiledBlock block = {};
    block.nativeAlu = nativeAlu;
    block.nativePrefixLength = static_cast<uint8_t>(nativePlan.count);
    block.nativeExtraCycles = nativePlan.extraCycles;
    block.nativeUsesFlags = nativePlan.readsCpsr;
    block.guestPc = guestPc;
    block.guestEndPc = guestPc + static_cast<uint32_t>(count * 4);
    block.mapGeneration = mappedGeneration;
    block.lastUseFrame = usageFrame;
    block.guestInstructions = static_cast<uint32_t>(count);
    block.minCycles = sequenceMinCycles;
    // Conservative per-iteration upper bound, shared with the generated
    // scheduler-budget loop guard.
    block.cycles = sequenceMaxCycles;
    block.entryOpcode0 = opcodes[0];
    block.entryOpcode1 = (count > 1) ? opcodes[1] : 0;
    for (size_t i = 0; i < count && i < R5900_ANALYSIS_MAX_INSTRUCTIONS; ++i)
    {
        std::memcpy(block.codeOpcodes + i * sizeof(opcodes[i]), &opcodes[i], sizeof(opcodes[i]));
        const uint32_t pc = guestPc + static_cast<uint32_t>(i * 4);
        block.usesVramMap |= Memory::isVramMapAddress(pc);
        Ps2ArmAlu::DecodedLiteralLoad literal;
        if (Ps2ArmAlu::decodeLiteralLoad(opcodes[i], &literal))
        {
            const uint32_t address = literal.addOffset
                ? pc + 8u + literal.immediateOffset : pc + 8u - literal.immediateOffset;
            block.usesVramMap |= Memory::isVramMapAddress(address);
        }
    }
    if (!targetCpuId)
    {
        block.copyLoop = Arm9CopyLoop::decode(opcodes, count, guestPc);
        block.pollLoop = Arm9PollLoop::decode(opcodes, count, guestPc);
        if (block.pollLoop.loadSize != 2) block.pollLoop.valid = false;
    }
    block.counterLoop = CounterLoop::decode(opcodes, count, guestPc);
    block.thumb = false;
    block.internalSelfLoop = internalSelfLoop;
    block.hostCode = code;
    block.hostWords = static_cast<uint32_t>(words);

    for (size_t i = 0; i < count; i++)
    {
        auto sys = ArmSystemOps::decode(opcodes[i],targetCpuId != 0);
        if (sys.kind)
        {
            block.readMask |= sys.reads;
            block.writeMask |= sys.writes;
            block.readsFlags |= sys.cond != 14;
            continue;
        }
        auto extra = ArmExtraMem::decode(opcodes[i]);
        if (extra.kind)
        {
            if (extra.terminal && i + 1 != count) return false;
            block.readMask |= extra.reads;
            block.writeMask |= extra.writes;
            block.readsFlags = true;
            block.writesFlags |= extra.terminal;
            if (extra.stores) {
                block.writesMemory = true;
                block.maxMemoryWrites += extra.stores;
            }
            continue;
        }
        auto pcOp = ArmPcOps::decode(opcodes[i]);
        if (pcOp.kind)
        {
            if (pcOp.terminal && i + 1 != count) return false;
            block.readMask |= pcOp.reads;
            block.writeMask |= pcOp.writes;
            block.readsFlags |= pcOp.cond != 14;
            block.writesFlags |= pcOp.terminal;
            continue;
        }
        if (!targetCpuId && Arm9Branch::isBlxImmediate(opcodes[i]))
        {
            if (i+1 != count) return false;
            block.writeMask |= 1u << 14;
            block.writesFlags = true;
            continue;
        }
        auto memOp = Arm9MemoryOps::decode(opcodes[i], targetCpuId != 0);
        if (memOp.kind != Arm9MemoryOps::NONE)
        {
            block.readMask |= memOp.reads;
            block.writeMask |= memOp.writes;
            block.readsFlags |= memOp.condition != 14;
            if (memOp.stores)
            {
                block.writesMemory = true;
                block.maxMemoryWrites = static_cast<uint8_t>(
                    std::min<unsigned>(255u, block.maxMemoryWrites + memOp.stores));
            }
            continue;
        }
        auto dsp = Arm9Dsp::decode(opcodes[i]);
        if (!targetCpuId && dsp.kind != Arm9Dsp::NONE)
        {
            block.readMask |= dsp.reads;
            block.writeMask |= dsp.writes;
            block.readsFlags |= dsp.condition != 14 || dsp.writesQ;
            block.writesFlags |= dsp.writesQ;
            continue;
        }
        Ps2ArmAlu::Decoded decoded;
        if (Ps2ArmAlu::decode(opcodes[i], &decoded))
        {
            if (decoded.operation != 13 && decoded.operation != 15)
                block.readMask |= static_cast<uint16_t>(1u << decoded.rn);
            if (!decoded.immediate)
                block.readMask |= static_cast<uint16_t>(1u << decoded.rm);
            if (decoded.registerShift)
                block.readMask |= static_cast<uint16_t>(1u << decoded.rs);
            if (decoded.writesResult)
                block.writeMask |= static_cast<uint16_t>(1u << decoded.rd);
            block.readsFlags |= decoded.condition != 0xEu ||
                decoded.operation == 5 || decoded.operation == 6 ||
                decoded.operation == 7;
            block.writesFlags |= decoded.setFlags;
            continue;
        }

        Ps2ArmAlu::DecodedMultiply multiply;
        if (Ps2ArmAlu::decodeMultiply(opcodes[i], &multiply))
        {
            block.readMask |= static_cast<uint16_t>(
                (1u << multiply.rm) | (1u << multiply.rs));
            if (multiply.accumulate)
                block.readMask |= static_cast<uint16_t>(1u << multiply.rn);
            block.writeMask |= static_cast<uint16_t>(1u << multiply.rd);
            block.readsFlags |= multiply.condition != 0xEu;
            block.writesFlags |= multiply.setFlags;
            continue;
        }

        Ps2ArmAlu::DecodedHalfwordTransfer transfer;
        if (Ps2ArmAlu::decodeHalfwordTransfer(opcodes[i], &transfer))
        {
            block.readMask |= static_cast<uint16_t>(1u << transfer.rn);
            if (!transfer.immediate)
                block.readMask |= static_cast<uint16_t>(1u << transfer.rm);
            if (transfer.load)
                block.writeMask |= static_cast<uint16_t>(1u << transfer.rd);
            else
            {
                block.readMask |= static_cast<uint16_t>(1u << transfer.rd);
                block.writesMemory = true;
                if (block.maxMemoryWrites != 0xFFu)
                    block.maxMemoryWrites++;
            }
            if (transfer.writeBack)
                block.writeMask |= static_cast<uint16_t>(1u << transfer.rn);
            block.readsFlags |= transfer.condition != 0xEu;
            continue;
        }

        Ps2ArmAlu::DecodedByteTransfer byteTransfer;
        if (Ps2ArmAlu::decodeByteTransfer(opcodes[i], &byteTransfer))
        {
            block.readMask |= static_cast<uint16_t>(1u << byteTransfer.rn);
            if (byteTransfer.registerOffset)
                block.readMask |= static_cast<uint16_t>(1u << byteTransfer.rm);
            if (byteTransfer.load)
                block.writeMask |= static_cast<uint16_t>(1u << byteTransfer.rd);
            else
            {
                block.readMask |= static_cast<uint16_t>(1u << byteTransfer.rd);
                block.writesMemory = true;
                if (block.maxMemoryWrites != 0xFFu)
                    block.maxMemoryWrites++;
            }
            if (byteTransfer.writeBack)
                block.writeMask |= static_cast<uint16_t>(1u << byteTransfer.rn);
            block.readsFlags |= byteTransfer.condition != 0xEu;
            continue;
        }

        Ps2ArmAlu::DecodedLiteralLoad literalLoad;
        if (Ps2ArmAlu::decodeLiteralLoad(opcodes[i], &literalLoad))
        {
            block.writeMask |= static_cast<uint16_t>(1u << literalLoad.rd);
            block.readsFlags |= literalLoad.condition != 0xEu;
            continue;
        }

        Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
        if (Ps2ArmAlu::decodeSingleTransfer(opcodes[i], &singleTransfer))
        {
            block.readMask |= static_cast<uint16_t>(1u << singleTransfer.rn);
            if (singleTransfer.registerOffset)
                block.readMask |= static_cast<uint16_t>(1u << singleTransfer.rm);
            if (singleTransfer.load)
                block.writeMask |= static_cast<uint16_t>(1u << singleTransfer.rd);
            else
            {
                block.readMask |= static_cast<uint16_t>(1u << singleTransfer.rd);
                block.writesMemory = true;
                if (block.maxMemoryWrites != 0xFFu)
                    block.maxMemoryWrites++;
            }
            if (singleTransfer.writeBack)
                block.writeMask |= static_cast<uint16_t>(1u << singleTransfer.rn);
            block.readsFlags |= singleTransfer.condition != 0xEu;
            continue;
        }

        Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
        if (Ps2ArmAlu::decodeMultiBlockTransfer(opcodes[i], &multiBlockTransfer))
        {
            block.readMask |= static_cast<uint16_t>(
                1u << multiBlockTransfer.rn);
            if (multiBlockTransfer.load)
                block.writeMask |= multiBlockTransfer.registerMask;
            else
            {
                block.readMask |= multiBlockTransfer.registerMask;
                block.writesMemory = true;
                uint32_t maxWrites = static_cast<uint32_t>(
                    block.maxMemoryWrites) + multiBlockTransfer.count;
                block.maxMemoryWrites = static_cast<uint8_t>(
                    std::min<uint32_t>(maxWrites, 0xFFu));
            }
            if (multiBlockTransfer.writeBack)
                block.writeMask |= static_cast<uint16_t>(
                    1u << multiBlockTransfer.rn);
            block.readsFlags |= multiBlockTransfer.condition != 0xEu;
            continue;
        }

        Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
        if (Ps2ArmAlu::decodeSingleBlockTransfer(opcodes[i], &blockTransfer))
        {
            block.readMask |= static_cast<uint16_t>(1u << blockTransfer.rn);
            if (blockTransfer.load)
                block.writeMask |= static_cast<uint16_t>(1u << blockTransfer.reg);
            else
            {
                block.readMask |= static_cast<uint16_t>(1u << blockTransfer.reg);
                block.writesMemory = true;
                if (block.maxMemoryWrites != 0xFFu)
                    block.maxMemoryWrites++;
            }
            if (blockTransfer.writeBack)
                block.writeMask |= static_cast<uint16_t>(1u << blockTransfer.rn);
            block.readsFlags |= blockTransfer.condition != 0xEu;
            continue;
        }

        Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
        if (Ps2ArmAlu::decodePsrTransfer(opcodes[i], &psrTransfer))
        {
            block.readsFlags = true;
            if (psrTransfer.write)
            {
                if ((psrTransfer.fieldMask&1u) && i + 1 != count)
                    return false;
                if (!psrTransfer.immediate)
                    block.readMask |= static_cast<uint16_t>(
                        1u << psrTransfer.rm);
                block.writesFlags = true;
            }
            else
            {
                block.writeMask |= static_cast<uint16_t>(
                    1u << psrTransfer.rd);
            }
            continue;
        }

        Ps2ArmAlu::DecodedBranchExchange branchExchange;
        if (Ps2ArmAlu::decodeBranchExchange(opcodes[i], &branchExchange))
        {
            if (i + 1 != count)
                return false;
            block.readMask |= static_cast<uint16_t>(1u << branchExchange.rm);
            if (branchExchange.link)
                block.writeMask |= static_cast<uint16_t>(1u << 14);
            block.readsFlags |= branchExchange.condition != 0xEu;
            continue;
        }

        Ps2ArmAlu::DecodedBranch branch;
        if (!Ps2ArmAlu::decodeBranch(opcodes[i], &branch) || i + 1 != count)
            return false;
        if (branch.link)
            block.writeMask |= static_cast<uint16_t>(1u << 14);
        block.readsFlags |= branch.condition != 0xEu;
    }

    // Precompute compact register lists for the live executor. Derive the
    // true block-entry inputs with a backwards liveness pass: an unconditional
    // write kills the need for the older value, while a conditional write does
    // not. Starting from writeMask also models the commit boundary, where every
    // architectural destination must contain its final value.
    uint16_t writeMask = static_cast<uint16_t>(block.writeMask & 0x7FFFu);
    uint16_t inputMask = writeMask;
    for (size_t i = count; i-- > 0;)
    {
        Ps2ArmAlu::InstructionInfo info;
        Ps2ArmAlu::inspect(opcodes[i],
            guestPc + static_cast<uint32_t>(i * 4), &info);
        uint16_t reads = static_cast<uint16_t>(info.readMask & 0x7FFFu);
        uint16_t writes = static_cast<uint16_t>(info.writeMask & 0x7FFFu);

        if (info.condition == 0xEu)
            inputMask = static_cast<uint16_t>(
                reads | (inputMask & ~writes));
        else
            inputMask = static_cast<uint16_t>(reads | inputMask);
    }
    block.inputMask = inputMask;

    for (uint8_t reg = 0; reg < 15; reg++)
    {
        uint16_t bit = static_cast<uint16_t>(1u << reg);
        if (inputMask & bit)
            block.inputRegs[block.inputRegCount++] = reg;
        if (writeMask & bit)
            block.writeRegs[block.writeRegCount++] = reg;
    }

    blocks.push_back(block);
    rememberCompiledCodePages(blocks.back(), static_cast<uint32_t>(blocks.size() - 1));

    // Prefer the newest compilation for active dispatch. A PC may have been
    // compiled earlier as a shorter shadow/gate sequence; publishing the new
    // vector index here prevents that stale partial block from winning the
    // direct lookup forever.
    if (blocks.size() <= 0xFFFFu)
    {
        size_t slot = activeLookupSlot(guestPc);
        cacheActiveBlock(guestPc, static_cast<uint16_t>(blocks.size()));
        if (activeRejectedPc[slot] == guestPc)
        {
            activeRejectedPc[slot] = 0;
            activeRejectedKind[slot] = ACTIVE_REJECT_NONE;
        }
    }

    *entry = code;
    *hostWords = static_cast<uint32_t>(words);
    return true;
}

void thumbInstructionCycleRange(const Ps2Thumb::Decoded &decoded,
    uint8_t targetCpuId, uint32_t *minCycles, uint32_t *maxCycles)
{
    uint32_t minValue = decoded.minCycles;
    uint32_t maxValue = decoded.maxCycles;

    auto extra = ArmExtraMem::decode(decoded.armOpcode);
    if ((decoded.kind == Ps2Thumb::ARM_LOAD || decoded.kind == Ps2Thumb::ARM_STORE) && extra.kind)
    {
        minValue = maxValue = ArmExtraMem::cycles(extra,targetCpuId != 0);
        if (minCycles) *minCycles = minValue;
        if (maxCycles) *maxCycles = maxValue;
        return;
    }
    if (targetCpuId == 0)
    {
        switch (decoded.kind)
        {
            case Ps2Thumb::ARM_MULTIPLY:
                // Interpreter::mulDpT is a fixed four cycles on ARM9.
                minValue = maxValue = 4;
                break;

            case Ps2Thumb::LITERAL_LOAD:
                // ARM9 Thumb scalar loads are one cycle in NooDS.
                minValue = maxValue = 1;
                break;

            case Ps2Thumb::ARM_STORE:
            {
                Ps2ArmAlu::DecodedMultiBlockTransfer multi;
                Ps2ArmAlu::DecodedSingleBlockTransfer singleBlock;
                Ps2ArmAlu::DecodedSingleTransfer single;
                if (Ps2ArmAlu::decodeMultiBlockTransfer(
                    decoded.armOpcode, &multi))
                {
                    // ARM9 Thumb STMIA/PUSH with multiple registers costs
                    // exactly one cycle per transferred register.
                    minValue = maxValue = multi.count;
                }
                else if (Ps2ArmAlu::decodeSingleBlockTransfer(
                    decoded.armOpcode, &singleBlock))
                {
                    // One-register STMIA is two cycles in both the Thumb
                    // interpreter and the existing ARM block emitter.
                    minValue = maxValue = 2;
                }
                else if (Ps2ArmAlu::decodeSingleTransfer(
                    decoded.armOpcode, &single) && single.writeBack)
                {
                    // A one-register PUSH is represented as STR [sp,#-4]!
                    // and needs Thumb's extra cycle over scalar ARM STR.
                    minValue = maxValue = 2;
                }
                else
                {
                    minValue = maxValue = 1;
                }
                break;
            }

            case Ps2Thumb::ARM_LOAD:
            {
                Ps2ArmAlu::DecodedMultiBlockTransfer multi;
                Ps2ArmAlu::DecodedSingleBlockTransfer singleBlock;
                if (Ps2ArmAlu::decodeMultiBlockTransfer(
                    decoded.armOpcode, &multi))
                {
                    // ARM9 Thumb LDMIA/POP costs one cycle per register for
                    // multi-register forms.
                    minValue = maxValue = multi.count;
                }
                else if (Ps2ArmAlu::decodeSingleBlockTransfer(
                    decoded.armOpcode, &singleBlock))
                {
                    // One-register LDMIA/POP is the special two-cycle form.
                    minValue = maxValue = 2;
                }
                else
                {
                    minValue = maxValue = 1;
                }
                break;
            }

            default:
                break;
        }
    }

    if (minCycles)
        *minCycles = minValue;
    if (maxCycles)
        *maxCycles = maxValue;
}

bool DynarecR5900::emitThumbSequence(const uint16_t *opcodes,
    size_t count, uint32_t guestPc, uint32_t **entry, uint32_t *hostWords)
{
    if (!opcodes || !count || !entry || !hostWords || !memory)
        return false;

    uint32_t minCycles = 0;
    uint32_t maxCycles = 0;
    bool internalSelfLoop = false;
    for (size_t i = 0; i < count; i++)
    {
        Ps2Thumb::Decoded decoded;
        const uint32_t pc = guestPc + static_cast<uint32_t>(i * 2);
        if (!Ps2Thumb::decode(opcodes[i], pc, &decoded))
            return false;
        if (decoded.terminal && i + 1 != count)
            return false;
        uint32_t instructionMinCycles = 0;
        uint32_t instructionMaxCycles = 0;
        thumbInstructionCycleRange(decoded, targetCpuId,
            &instructionMinCycles, &instructionMaxCycles);
        minCycles += instructionMinCycles;
        maxCycles += instructionMaxCycles;
        if (i + 1 == count && decoded.terminal &&
            decoded.target == guestPc)
            internalSelfLoop = true;
    }

    NativeAluTrace::Plan nativePlan;
    for (size_t i = 0; nativeTraceEnabled && i < count; ++i)
        if (!NativeAluTrace::appendThumb(nativePlan, opcodes[i], guestPc + i * 2)) break;
    const bool nativeAlu = count >= 2 && nativePlan.count == count;
    const size_t maxWords = nativeAlu ? NativeAluTrace::reserveWords(count) : count * 384 + 16;
    uint32_t *code = cache.reserveWords(maxWords);
    if (!code)
        return false;
    size_t words = 0;
    if (nativeAlu)
        words = NativeAluTrace::emit(nativePlan, guestPc, 2, code);
    else
    {
    // The initial subset either writes NZCV or branches on it, so keep the
    // live CPSR resident exactly like an ARM flag-dependent block.
    code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);
    code[words++] = R5900::or_(R5900::R_T8,
        R5900::R_ZERO, R5900::R_ZERO);

    for (size_t i = 0; i < count; i++)
    {
        const uint32_t pc = guestPc + static_cast<uint32_t>(i * 2);
        Ps2Thumb::Decoded decoded;
        if (!Ps2Thumb::decode(opcodes[i], pc, &decoded))
            return false;

        if (decoded.kind == Ps2Thumb::ARM_ALU)
        {
            size_t emitted = emitArmAluInstruction(decoded.armOpcode,
                code + words, true, true, -1, false,
                decoded.oneCycleRegisterShift);
            if (!emitted)
                return false;
            words += emitted;
            continue;
        }

        if (decoded.kind == Ps2Thumb::ARM_MULTIPLY)
        {
            size_t emitted = emitArmMultiplyInstruction(decoded.armOpcode,
                code + words, true, true, false, targetCpuId);
            if (!emitted)
                return false;
            words += emitted;
            continue;
        }

        if (decoded.kind == Ps2Thumb::ARM_LOAD ||
            decoded.kind == Ps2Thumb::ARM_STORE)
        {
            size_t emitted = emitArmInstruction(decoded.armOpcode, pc,
                code + words, true, true, memory, -1, false, 0xEu,
                false, targetCpuId);
            if (!emitted)
                return false;
            words += emitted;

            // Multi-register PUSH/STMIA timing already matches the ARM9 ARM
            // emitter, as does one-register STMIA. Only the synthetic
            // pre-decrement STR used for a one-register PUSH needs one extra
            // Thumb cycle.
            if (decoded.kind == Ps2Thumb::ARM_STORE && targetCpuId == 0)
            {
                Ps2ArmAlu::DecodedSingleTransfer single;
                if (Ps2ArmAlu::decodeSingleTransfer(
                    decoded.armOpcode, &single) && single.writeBack)
                {
                    words += emitArmCycleAdd(1, code + words, true);
                }
            }
            continue;
        }

        if (decoded.kind == Ps2Thumb::POP_PC)
        {
            // Load low registers first with the already gated ARM7 LDMIA
            // emitter. Then consume the stacked PC with a post-index word load
            // whose guest destination store is suppressed; the loaded value
            // remains in host t2 and becomes ArmAluState::nextPc.
            if (decoded.armOpcode)
            {
                // Route through the generic ARM selector so one-low-register
                // POP {...,pc} uses the single-block emitter while larger
                // lists use the multi-block emitter. Passing ARM7 timing here
                // is intentional: low-register loads plus the final PC load
                // then sum exactly to NooDS' n+4 POP-PC timing on ARM9 too.
                size_t emitted = emitArmInstruction(decoded.armOpcode, pc,
                    code + words, true, true, memory, -1, false, 0xEu,
                    false, 1);
                if (!emitted)
                    return false;
                words += emitted;
            }
            else
            {
                // POP {pc} has no preceding LDM, but NooDS still charges
                // n+4 == 5 cycles. The post-index ARM7 LDR below contributes 3.
                words += emitArmCycleAdd(2, code + words, true);
            }

            constexpr uint32_t popPcLoad = 0xE49D0004u; // LDR r0,[sp],#4
            size_t emitted = emitArmWordLoadCachedInstruction(popPcLoad,
                code + words, true, true, true, 1);
            if (!emitted)
                return false;
            words += emitted;

            if (targetCpuId == 0)
            {
                // ARM9 POP {...,pc}: an odd target stays in Thumb and aligns
                // to two bytes; an even target clears CPSR.T and refills the
                // ARM pipeline from a four-byte-aligned address.
                code[words++] = R5900::andi(R5900::R_T4,
                    R5900::R_T2, 1u);
                size_t thumbTargetBranch = words;
                code[words++] = R5900::bne(R5900::R_T4,
                    R5900::R_ZERO, 0);
                code[words++] = R5900::nop();

                code[words++] = R5900::srl(R5900::R_T2,
                    R5900::R_T2, 2);
                code[words++] = R5900::sll(R5900::R_T2,
                    R5900::R_T2, 2);
                code[words++] = R5900::sw(R5900::R_T2, 68,
                    R5900::R_A0);
                code[words++] = R5900::addiu(R5900::R_T3,
                    R5900::R_ZERO, -33);
                code[words++] = R5900::and_(R5900::R_V1,
                    R5900::R_V1, R5900::R_T3);
                size_t doneBranch = words;
                code[words++] = R5900::beq(R5900::R_ZERO,
                    R5900::R_ZERO, 0);
                code[words++] = R5900::nop();

                const size_t thumbTarget = words;
                code[words++] = R5900::srl(R5900::R_T2,
                    R5900::R_T2, 1);
                code[words++] = R5900::sll(R5900::R_T2,
                    R5900::R_T2, 1);
                code[words++] = R5900::sw(R5900::R_T2, 68,
                    R5900::R_A0);
                const size_t done = words;

                size_t thumbDistance =
                    thumbTarget - (thumbTargetBranch + 1);
                size_t doneDistance = done - (doneBranch + 1);
                if (thumbDistance > 0x7FFFu || doneDistance > 0x7FFFu)
                    return false;
                code[thumbTargetBranch] = R5900::bne(R5900::R_T4,
                    R5900::R_ZERO, static_cast<int16_t>(thumbDistance));
                code[doneBranch] = R5900::beq(R5900::R_ZERO,
                    R5900::R_ZERO, static_cast<int16_t>(doneDistance));
            }
            else
            {
                code[words++] = R5900::sw(R5900::R_T2, 68,
                    R5900::R_A0);
            }
            continue;
        }

        if (decoded.kind == Ps2Thumb::ADDRESS_ADD)
        {
            words += emitArmCycleAdd(1, code + words, true);
            if (decoded.baseReg == 0xFFu)
            {
                code[words++] = R5900::lui(R5900::R_T2,
                    static_cast<uint16_t>(decoded.target >> 16));
                code[words++] = R5900::ori(R5900::R_T2,
                    R5900::R_T2, static_cast<uint16_t>(decoded.target));
            }
            else
            {
                code[words++] = R5900::lw(R5900::R_T2,
                    static_cast<int16_t>(decoded.baseReg * 4),
                    R5900::R_A0);
                if (decoded.addend)
                {
                    code[words++] = R5900::addiu(R5900::R_T2,
                        R5900::R_T2, decoded.addend);
                }
            }
            code[words++] = R5900::sw(R5900::R_T2,
                static_cast<int16_t>(decoded.rd * 4), R5900::R_A0);
            continue;
        }

        if (decoded.kind == Ps2Thumb::LITERAL_LOAD)
        {
            // Reuse the direct ARM literal-load emitter by choosing a synthetic
            // ARM PC whose architectural PC+8 is exactly the Thumb literal
            // address. No guest PC state leaks into the generated operation.
            const uint32_t synthetic =
                0xE59F0000u |
                (static_cast<uint32_t>(decoded.rd) << 12);
            const uint32_t syntheticPc = decoded.target - 8u;
            size_t emitted = emitArmLiteralLoadDirectInstruction(
                synthetic, syntheticPc, code + words, memory,
                true, true, false, targetCpuId);
            if (!emitted)
                return false;
            words += emitted;
            continue;
        }

        if (decoded.kind == Ps2Thumb::CONDITIONAL_BRANCH)
        {
            words += emitArmCycleAdd(1, code + words, true);
            words += emitArmCondition(decoded.condition,
                code + words, true);
            size_t notTakenBranch = words;
            code[words++] = R5900::beq(R5900::R_T7,
                R5900::R_ZERO, 0);
            code[words++] = R5900::nop();

            words += emitArmCycleAdd(2, code + words, true);
            code[words++] = R5900::lui(R5900::R_T2,
                static_cast<uint16_t>(decoded.target >> 16));
            code[words++] = R5900::ori(R5900::R_T2,
                R5900::R_T2, static_cast<uint16_t>(decoded.target));
            code[words++] = R5900::sw(R5900::R_T2,
                68, R5900::R_A0);

            size_t distance = words - (notTakenBranch + 1);
            if (distance > 0x7FFFu)
                return false;
            code[notTakenBranch] = R5900::beq(R5900::R_T7,
                R5900::R_ZERO, static_cast<int16_t>(distance));
            continue;
        }

        if (decoded.kind == Ps2Thumb::BRANCH)
        {
            words += emitArmCycleAdd(3, code + words, true);
            code[words++] = R5900::lui(R5900::R_T2,
                static_cast<uint16_t>(decoded.target >> 16));
            code[words++] = R5900::ori(R5900::R_T2,
                R5900::R_T2, static_cast<uint16_t>(decoded.target));
            code[words++] = R5900::sw(R5900::R_T2,
                68, R5900::R_A0);
            continue;
        }

        if (decoded.kind == Ps2Thumb::BRANCH_EXCHANGE ||
            decoded.kind == Ps2Thumb::BRANCH_LINK_EXCHANGE)
        {
            const bool link =
                decoded.kind == Ps2Thumb::BRANCH_LINK_EXCHANGE;
            if (link && targetCpuId != 0)
                return false;

            uint32_t branchPc =
                guestPc + static_cast<uint32_t>(i * 2);
            // ARM BLX stores pc+4 in LR; Thumb BLX-register stores
            // architectural next-PC|1 == thumbPc+3.
            if (link)
                branchPc -= 1u;

            size_t emitted = emitArmBranchExchangeDirectInstruction(
                decoded.armOpcode, branchPc, code + words,
                true, true, targetCpuId);
            if (!emitted)
                return false;
            words += emitted;
            continue;
        }

        if (decoded.kind == Ps2Thumb::LONG_BRANCH_SETUP)
        {
            words += emitArmCycleAdd(1, code + words, true);
            code[words++] = R5900::lui(R5900::R_T2,
                static_cast<uint16_t>(decoded.target >> 16));
            code[words++] = R5900::ori(R5900::R_T2,
                R5900::R_T2, static_cast<uint16_t>(decoded.target));
            code[words++] = R5900::sw(R5900::R_T2, 14 * 4,
                R5900::R_A0);
            continue;
        }

        if (decoded.kind == Ps2Thumb::LONG_BRANCH_LINK)
        {
            words += emitArmCycleAdd(3, code + words, true);
            code[words++] = R5900::lw(R5900::R_T2, 14 * 4,
                R5900::R_A0);
            if (decoded.addend)
            {
                code[words++] = R5900::addiu(R5900::R_T2,
                    R5900::R_T2, decoded.addend);
            }
            code[words++] = R5900::sw(R5900::R_T2, 68,
                R5900::R_A0);

            // LR becomes the Thumb return address (next instruction | 1).
            code[words++] = R5900::lui(R5900::R_T2,
                static_cast<uint16_t>(decoded.target >> 16));
            code[words++] = R5900::ori(R5900::R_T2,
                R5900::R_T2, static_cast<uint16_t>(decoded.target));
            code[words++] = R5900::sw(R5900::R_T2, 14 * 4,
                R5900::R_A0);
            continue;
        }

        if (decoded.kind == Ps2Thumb::LONG_BRANCH_LINK_EXCHANGE)
        {
            if (targetCpuId != 0)
                return false;

            words += emitArmCycleAdd(3, code + words, true);

            // NooDS' BLX suffix forms the target from the LR prepared by the
            // preceding long-branch prefix, then ARM pipeline refill aligns
            // the address to a four-byte boundary.
            code[words++] = R5900::lw(R5900::R_T2, 14 * 4,
                R5900::R_A0);
            if (decoded.addend)
            {
                code[words++] = R5900::addiu(R5900::R_T2,
                    R5900::R_T2, decoded.addend);
            }
            code[words++] = R5900::srl(R5900::R_T2, R5900::R_T2, 2);
            code[words++] = R5900::sll(R5900::R_T2, R5900::R_T2, 2);
            code[words++] = R5900::sw(R5900::R_T2, 68,
                R5900::R_A0);

            // Return to Thumb after the ARM callee: suffix pc+2 with bit 0.
            code[words++] = R5900::lui(R5900::R_T2,
                static_cast<uint16_t>(decoded.target >> 16));
            code[words++] = R5900::ori(R5900::R_T2,
                R5900::R_T2, static_cast<uint16_t>(decoded.target));
            code[words++] = R5900::sw(R5900::R_T2, 14 * 4,
                R5900::R_A0);

            // Clear CPSR.T without disturbing the upper CPSR bits.
            code[words++] = R5900::addiu(R5900::R_T3,
                R5900::R_ZERO, -33);
            code[words++] = R5900::and_(R5900::R_V1,
                R5900::R_V1, R5900::R_T3);
            continue;
        }

        return false;
    }

    code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);
    code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
    code[words++] = R5900::jr(R5900::R_RA);
    code[words++] = R5900::nop();

    }
    if (!words) return false;
    cache.commitWords(words);
    cache.syncExecutable(code, code + words);

    R5900CompiledBlock block = {};
    block.nativeAlu = nativeAlu;
    block.nativePrefixLength = static_cast<uint8_t>(nativePlan.count);
    block.nativeExtraCycles = nativePlan.extraCycles;
    block.nativeUsesFlags = nativePlan.readsCpsr;
    block.guestPc = guestPc;
    block.guestEndPc = guestPc + static_cast<uint32_t>(count * 2);
    block.mapGeneration = mappedGeneration;
    block.lastUseFrame = usageFrame;
    block.guestInstructions = static_cast<uint32_t>(count);
    block.minCycles = minCycles;
    block.cycles = maxCycles;
    block.entryOpcode0 = opcodes[0];
    block.entryOpcode1 = count > 1 ? opcodes[1] : 0;
    for (size_t i = 0; i < count && i < R5900_ANALYSIS_MAX_INSTRUCTIONS; ++i)
    {
        std::memcpy(block.codeOpcodes + i * sizeof(opcodes[i]), &opcodes[i], sizeof(opcodes[i]));
        const uint32_t pc = guestPc + static_cast<uint32_t>(i * 2);
        block.usesVramMap |= Memory::isVramMapAddress(pc);
        Ps2Thumb::Decoded d;
        if (Ps2Thumb::decode(opcodes[i], pc, &d) && d.kind == Ps2Thumb::LITERAL_LOAD)
            block.usesVramMap |= Memory::isVramMapAddress(d.target);
    }
    block.counterLoop = CounterLoop::decode(opcodes, count, guestPc);
    block.thumb = true;
    block.internalSelfLoop = internalSelfLoop;
    block.hostCode = code;
    block.hostWords = static_cast<uint32_t>(words);

    for (size_t i = 0; i < count; i++)
    {
        Ps2Thumb::Decoded decoded;
        if (!Ps2Thumb::decode(opcodes[i],
            guestPc + static_cast<uint32_t>(i * 2), &decoded))
            return false;
        block.readMask |= decoded.readMask;
        block.writeMask |= decoded.writeMask;
        block.readsFlags |= decoded.readsFlags;
        block.writesFlags |= decoded.writesFlags;
        if (decoded.kind == Ps2Thumb::ARM_STORE)
        {
            block.writesMemory = true;

            uint32_t writes = 1;
            auto extra = ArmExtraMem::decode(decoded.armOpcode);
            if (extra.stores) writes = extra.stores;
            Ps2ArmAlu::DecodedMultiBlockTransfer multi;
            if (Ps2ArmAlu::decodeMultiBlockTransfer(
                decoded.armOpcode, &multi))
                writes = multi.count;

            uint32_t maxWrites =
                static_cast<uint32_t>(block.maxMemoryWrites) + writes;
            block.maxMemoryWrites = static_cast<uint8_t>(
                std::min<uint32_t>(maxWrites, 0xFFu));
        }
    }

    uint16_t writeMask =
        static_cast<uint16_t>(block.writeMask & 0x7FFFu);
    uint16_t inputMask = writeMask;
    for (size_t i = count; i-- > 0;)
    {
        Ps2Thumb::Decoded decoded;
        if (!Ps2Thumb::decode(opcodes[i],
            guestPc + static_cast<uint32_t>(i * 2), &decoded))
            return false;
        const uint16_t reads =
            static_cast<uint16_t>(decoded.readMask & 0x7FFFu);
        const uint16_t writes =
            static_cast<uint16_t>(decoded.writeMask & 0x7FFFu);
        inputMask = static_cast<uint16_t>(
            reads | (inputMask & ~writes));
    }
    block.inputMask = inputMask;

    for (uint8_t reg = 0; reg < 15; reg++)
    {
        const uint16_t bit = static_cast<uint16_t>(1u << reg);
        if (inputMask & bit)
            block.inputRegs[block.inputRegCount++] = reg;
        if (writeMask & bit)
            block.writeRegs[block.writeRegCount++] = reg;
    }

    blocks.push_back(block);
    rememberCompiledCodePages(blocks.back(), static_cast<uint32_t>(blocks.size() - 1));

    // Publish Thumb blocks to the same live direct lookup as ARM. The mode bit
    // in the key prevents an ARM block at the same aligned PC from aliasing it.
    if (blocks.size() <= 0xFFFFu)
    {
        const uint32_t key = guestPc | 1u;
        size_t slot = activeLookupSlot(key);
        cacheActiveBlock(key, static_cast<uint16_t>(blocks.size()));
        if (activeRejectedPc[slot] == key)
        {
            activeRejectedPc[slot] = 0;
            activeRejectedKind[slot] = ACTIVE_REJECT_NONE;
        }
    }

    *entry = code;
    *hostWords = static_cast<uint32_t>(words);
    return true;
}


bool DynarecR5900::runNativeAluTraceSelfTest()
{
    // Verify the extended leaf on the actual EE, not only the host test
    // simulator. A failure disables the leaf optimizer, NOT either CPU's
    // existing transactional generic dynarec.
    nativeTraceEnabled=false;
    NativeAluTrace::Plan plan;
    for (unsigned r=0;r<15;++r)
    {
        // EOR r,r,r+1: deliberately touch more than ten guest registers.
        uint32_t op=0xE0200000u | (r<<16) | (r<<12) | ((r+1)%15);
        if (!NativeAluTrace::append(plan,op,targetCpuId != 0)) return false;
    }
    const uint32_t tail[]={
        0xE2B77001u, // ADCS r7,r7,#1
        0x23D88002u, // BICSCS r8,r8,#2
        0xE3510000u, // CMP r1,#0
        0x02822001u, // ADDEQ r2,r2,#1
        0x12933001u, // ADDSNE r3,r3,#1
        0xE0D44065u, // SBCS r4,r4,r5,RRX
        0xE1B0C066u, // MOVS r12,r6,RRX
        0xE1140002u, // TST r4,r2
        0xE1B08211u, // MOVS r8,r1,LSL r2
        0x11B09331u, // MOVSNE r9,r1,LSR r3
        0xE1B0A451u, // MOVS r10,r1,ASR r4
        0xE1B0B571u, // MOVS r11,r1,ROR r5
        0xE10F6000u, // MRS r6,CPSR
        0xE128F006u, // MSR CPSR_f,r6
        0x010F5000u, // MRSEQ r5,CPSR
        0xE16FF006u, // MSR SPSR_fsxc,r6
        0xE14F5000u  // MRS r5,SPSR
    };
    for (uint32_t op:tail)
        if (!NativeAluTrace::append(plan,op,targetCpuId != 0)) return false;
    uint32_t *code=cache.reserveWords(NativeAluTrace::reserveWords(plan.count));
    if (!code) return false;
    const uint32_t pc=0x02000100u;
    const unsigned words=NativeAluTrace::emit(plan,pc,4,code);
    if (!words || words>NativeAluTrace::reserveWords(plan.count)) return false;
    cache.commitWords(words);
    cache.syncExecutable(code,code+words);
    const uint32_t edges[]={0,1,0xFFFFFFFFu,0x7FFFFFFFu,0x80000000u,0x80000001u};
    for (unsigned trial=0;trial<32;++trial)
    {
        ArmAluState state={};
        uint32_t expected[16];
        uint32_t cpsr=(trial<<27)|0x1Fu;
        state.cpsr=cpsr;
        for (unsigned r=0;r<16;++r)
            state.r[r]=expected[r]=edges[(trial*3+r)%6];
        state.spsr=0xA00000D3u; state.spsrValid=trial&1;
        uint32_t saved=state.spsr;
        unsigned cycles=0;
        for (unsigned i=0;i<plan.count;++i)
        {
            unsigned step=NativeAluTrace::referenceStep(plan,i,expected,&cpsr,&saved,state.spsrValid);
            if (!step) return false;
            cycles+=step;
        }
        reinterpret_cast<void (*)(ArmAluState*)>(code)(&state);
        if (std::memcmp(state.r,expected,sizeof(expected)) || state.cpsr!=cpsr ||
            state.nextPc!=pc+plan.count*4 || state.cycles!=cycles ||
            state.guestExecuted!=plan.count || state.spsr!=saved) return false;
    }
    nativeTraceEnabled=true;
    return true;
}


bool DynarecR5900::runArmAluSelfTest()
{
    // A failed gate disables the entire ARM9 JIT. Name the failing group so
    // an emulator log can distinguish an emitter regression from a missing
    // memory mapping without weakening any of the safety checks.
    const char *stage = "base ARM ALU";
    unsigned int caseNumber = 0;
    bool passed = false;
    struct FailureReport
    {
        const char *&stage;
        unsigned int &caseNumber;
        bool &passed;
        ~FailureReport()
        {
            if (!passed)
                std::printf("[PS2][JIT-SELFTEST] failed stage=%s case=%u\n",
                    stage, caseNumber);
        }
    } report = { stage, caseNumber, passed };

    struct Test
    {
        uint32_t opcode;
        uint8_t rd;
        uint32_t expected;
    };

    const Test tests[] =
    {
        { 0xE0098E18u,  8, 0x0000AB00u }, // AND r8,r9,r8,LSL r14
        { 0xE1A08E58u,  8, 0x000000ABu }, // MOV r8,r8,ASR r14
        { 0xE1A0424Bu,  4, 0xFF234567u }, // MOV r4,r11,ASR #4
        { 0xE1A0704Bu,  7, 0xFFFFFFFFu }, // MOV r7,r11,ASR #32
        { 0xE1A02001u,  2, 0x01020304u }, // MOV r2,r1
        { 0xE0803001u,  3, 0x1336597Cu }, // ADD r3,r0,r1
        { 0xE0404001u,  4, 0x11325374u }, // SUB r4,r0,r1
        { 0xE0005001u,  5, 0x00000200u }, // AND r5,r0,r1
        { 0xE0206001u,  6, 0x1336557Cu }, // EOR r6,r0,r1
        { 0xE1807001u,  7, 0x1336577Cu }, // ORR r7,r0,r1
        { 0xE3A08012u,  8, 0x00000012u }, // MOV r8,#0x12
        { 0xE2809034u,  9, 0x123456ACu }, // ADD r9,r0,#0x34
        { 0xE240A034u, 10, 0x12345644u }, // SUB r10,r0,#0x34
        { 0xE200B0FFu, 11, 0x00000078u }, // AND r11,r0,#0xFF
        { 0xE220C001u, 12, 0x12345679u }, // EOR r12,r0,#1
        { 0xE380D080u, 13, 0x123456F8u }, // ORR r13,r0,#0x80
        { 0xE060E001u, 14, 0xEECDAC8Cu }, // RSB r14,r0,r1
        { 0xE1C0E001u, 14, 0x12345478u }, // BIC r14,r0,r1
        { 0xE1E0E001u, 14, 0xFEFDFCFBu }, // MVN r14,r1
        { 0xE1A02181u,  2, 0x08101820u }, // MOV r2,r1,LSL #3
        { 0xE1A03220u,  3, 0x01234567u }, // MOV r3,r0,LSR #4
        { 0xE1A05460u,  5, 0x78123456u }, // MOV r5,r0,ROR #8
        { 0xE1A06020u,  6, 0x00000000u }  // MOV r6,r0,LSR #32
    };

    ArmAluState state = {};
    state.r[0] = 0x12345678u;
    state.r[1] = 0x01020304u;
    state.r[8] = 0x000000FFu;
    state.r[9] = 0x0000ABCDu;
    state.r[11] = 0xF2345678u;
    state.r[14] = 8u;

    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
    {
        caseNumber = static_cast<unsigned int>(i);
        uint32_t *entry = nullptr;
        uint8_t rd = 0;
        if (!emitArmAluBlock(tests[i].opcode, &entry, &rd) || rd != tests[i].rd)
            return false;

        typedef void (*ArmAluFunction)(ArmAluState *);
        ArmAluFunction function = reinterpret_cast<ArmAluFunction>(entry);
        function(&state);

        if (state.r[rd] != tests[i].expected)
        {
            std::printf("[PS2][JIT-SELFTEST] opcode=%08lX r%u expected=%08lX actual=%08lX\n",
                static_cast<unsigned long>(tests[i].opcode), static_cast<unsigned int>(rd),
                static_cast<unsigned long>(tests[i].expected), static_cast<unsigned long>(state.r[rd]));
            return false;
        }
    }

    // Deterministically gate the ARM register-shift timing too. This exact
    // form appears in real hot blocks (MOV Rd,Rm,LSL Rs) and must match the
    // interpreter's +1 cycle before such blocks can pass the differential gate.
    stage = "ARM register shift timing";
    caseNumber = 0;
    {
        const uint32_t opcode = 0xE1A02013u; // MOV r2,r3,LSL r0
        ArmAluState expected = {};
        expected.r[0] = 2u;
        expected.r[3] = 0x11u;
        if (!applyArmAlu(opcode, &expected) || expected.cycles != 2u)
            return false;

        uint32_t *entry = nullptr;
        uint8_t rd = 0;
        if (!emitArmAluBlock(opcode, &entry, &rd) || rd != 2)
            return false;
        ArmAluState actual = {};
        actual.r[0] = 2u;
        actual.r[3] = 0x11u;
        typedef void (*ArmShiftCycleFunction)(ArmAluState *);
        ArmShiftCycleFunction function =
            reinterpret_cast<ArmShiftCycleFunction>(entry);
        function(&actual);
        if (actual.r[2] != expected.r[2] || actual.cycles != expected.cycles)
            return false;
    }

    stage = "Thumb register shift timing";
    caseNumber = 0;
    // Thumb register shifts reuse the ARM data path but are one-cycle
    // operations on ARM7. Gate the cycle override in generated R5900 code,
    // not only in the portable decoder.
    {
        const uint32_t opcode = 0xE1B00110u; // MOVS r0,r0,LSL r1
        ArmAluState expected = {};
        expected.r[0] = 0x80000001u;
        expected.r[1] = 1u;
        expected.cpsr = 0x10000092u;
        if (!applyArmAlu(opcode, &expected))
            return false;
        expected.cycles = 1u;

        // This emitter form is used inside a Thumb block: CPSR is resident
        // in v1 and the cycle delta in t8. Match the real block prologue and
        // epilogue instead of calling its body with uninitialized host regs.
        uint32_t *code = cache.reserveWords(104);
        if (!code)
            return false;
        size_t words = 0;
        code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);
        code[words++] = R5900::or_(R5900::R_T8,
            R5900::R_ZERO, R5900::R_ZERO);
        size_t emitted = emitArmAluInstruction(opcode, code + words,
            true, true, -1, false, true);
        if (!emitted)
            return false;
        words += emitted;
        code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);
        code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState actual = {};
        actual.r[0] = 0x80000001u;
        actual.r[1] = 1u;
        actual.cpsr = 0x10000092u;
        typedef void (*ThumbShiftFunction)(ArmAluState *);
        ThumbShiftFunction function =
            reinterpret_cast<ThumbShiftFunction>(code);
        function(&actual);

        if (actual.r[0] != expected.r[0] ||
            actual.cpsr != expected.cpsr ||
            actual.cycles != expected.cycles)
        {
            std::printf("[PS2][JIT-SELFTEST] Thumb shift r0=%08lX/%08lX cpsr=%08lX/%08lX cycles=%lu/%lu (actual/expected)\n",
                static_cast<unsigned long>(actual.r[0]),
                static_cast<unsigned long>(expected.r[0]),
                static_cast<unsigned long>(actual.cpsr),
                static_cast<unsigned long>(expected.cpsr),
                static_cast<unsigned long>(actual.cycles),
                static_cast<unsigned long>(expected.cycles));
            return false;
        }
    }

    stage = "Thumb ARM7 multiply timing";
    caseNumber = 0;
    // Thumb MUL maps old Rd onto ARM Rs so ARM7's variable multiplier timing
    // is identical to Interpreter::mulDpT(). Exercise all four timing buckets.
    {
        const uint32_t opcode = 0xE0100091u; // MULS r0,r1,r0
        const uint32_t multipliers[] =
            { 0x0000007Fu, 0x00000100u, 0x00010000u, 0x01000000u };
        const uint32_t expectedCycles[] = { 2u, 3u, 4u, 5u };

        for (size_t i = 0;
            i < sizeof(multipliers) / sizeof(multipliers[0]); i++)
        {
            caseNumber = static_cast<unsigned int>(i);
            ArmAluState expected = {};
            expected.r[0] = multipliers[i];
            expected.r[1] = 3u;
            expected.cpsr = 0x30000092u;
            expected.cpuId = 1;
            if (!applyArmMultiply(opcode, &expected) ||
                expected.cycles != expectedCycles[i])
                return false;

            // Exercise the same resident CPSR/cycle ABI as a Thumb sequence.
            uint32_t *code = cache.reserveWords(104);
            if (!code)
                return false;
            size_t words = 0;
            code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);
            code[words++] = R5900::or_(R5900::R_T8,
                R5900::R_ZERO, R5900::R_ZERO);
            size_t emitted = emitArmMultiplyInstruction(opcode, code + words,
                true, true, false, 1);
            if (!emitted)
                return false;
            words += emitted;
            code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);
            code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
            code[words++] = R5900::jr(R5900::R_RA);
            code[words++] = R5900::nop();
            cache.commitWords(words);
            cache.syncExecutable(code, code + words);

            ArmAluState actual = {};
            actual.r[0] = multipliers[i];
            actual.r[1] = 3u;
            actual.cpsr = 0x30000092u;
            actual.cpuId = 1;
            typedef void (*ThumbMulFunction)(ArmAluState *);
            ThumbMulFunction function =
                reinterpret_cast<ThumbMulFunction>(code);
            function(&actual);

            if (actual.r[0] != expected.r[0] ||
                actual.cpsr != expected.cpsr ||
                actual.cycles != expected.cycles)
            {
                std::printf("[PS2][JIT-SELFTEST] Thumb MUL case=%lu r0=%08lX/%08lX cpsr=%08lX/%08lX cycles=%lu/%lu (actual/expected)\n",
                    static_cast<unsigned long>(i),
                    static_cast<unsigned long>(actual.r[0]),
                    static_cast<unsigned long>(expected.r[0]),
                    static_cast<unsigned long>(actual.cpsr),
                    static_cast<unsigned long>(expected.cpsr),
                    static_cast<unsigned long>(actual.cycles),
                    static_cast<unsigned long>(expected.cycles));
                return false;
            }
        }
    }

    stage = "Thumb ARM9 multiply and LDM";
    caseNumber = 0;
    // Gate the first ARM9 Thumb timing differences in generated R5900
    // code. MULS is fixed at four cycles on ARM9, while a one-register LDMIA
    // costs two cycles even though the equivalent ARM LDM costs one.
    {
        const uint16_t mulOpcode = 0x4348u; // MUL r0,r1
        uint32_t *mulEntry = nullptr;
        uint32_t mulHostWords = 0;
        if (!emitThumbSequence(&mulOpcode, 1, 0x0E000000u,
            &mulEntry, &mulHostWords) || !mulEntry || !mulHostWords)
            return false;

        ArmAluState mulState = {};
        mulState.r[0] = 0x01000000u;
        mulState.r[1] = 3u;
        mulState.cpsr = 0x30000032u;
        mulState.cpuId = 0;
        typedef void (*Arm9ThumbMulFunction)(ArmAluState *);
        Arm9ThumbMulFunction mulFunction =
            reinterpret_cast<Arm9ThumbMulFunction>(mulEntry);
        mulFunction(&mulState);
        if (mulState.r[0] != 0x03000000u ||
            mulState.cycles != 4u ||
            (mulState.cpsr & 0x30000000u) != 0x30000000u)
            return false;

        const uint32_t loadBase = 0x02000000u;
        uint8_t *arm9Page = memory
            ? memory->getDirectReadPage(0, loadBase) : nullptr;
        if (!arm9Page)
            return false;
        const uint32_t at = loadBase & 0xFFFu;
        const uint32_t expectedWord =
            static_cast<uint32_t>(arm9Page[at]) |
            (static_cast<uint32_t>(arm9Page[at + 1]) << 8) |
            (static_cast<uint32_t>(arm9Page[at + 2]) << 16) |
            (static_cast<uint32_t>(arm9Page[at + 3]) << 24);

        const uint16_t ldmOpcode = 0xC901u; // LDMIA r1!,{r0}
        uint32_t *ldmEntry = nullptr;
        uint32_t ldmHostWords = 0;
        if (!emitThumbSequence(&ldmOpcode, 1, 0x0E000100u,
            &ldmEntry, &ldmHostWords) || !ldmEntry || !ldmHostWords)
            return false;

        ArmAluState ldmState = {};
        ldmState.r[1] = loadBase;
        ldmState.cpsr = 0x00000032u;
        ldmState.memory = memory;
        ldmState.cpuId = 0;
        typedef void (*Arm9ThumbLdmFunction)(ArmAluState *);
        Arm9ThumbLdmFunction ldmFunction =
            reinterpret_cast<Arm9ThumbLdmFunction>(ldmEntry);
        ldmFunction(&ldmState);
        if (ldmState.memoryFault ||
            ldmState.r[0] != expectedWord ||
            ldmState.r[1] != loadBase + 4u ||
            ldmState.cycles != 2u)
            return false;
    }

    stage = "Thumb ARM9 POP PC";
    caseNumber = 0;
    // This ARM9 dynarec must be checked against ARM9 POP semantics: an even
    // target switches to ARM, whereas an odd target stays in Thumb. Use the
    // existing mapped RAM contents without changing guest memory.
    {
        const uint32_t stackBase = 0x02000000u;
        uint8_t *page = memory ? memory->getDirectReadPage(0, stackBase) :
            nullptr;
        if (!page)
            return false;
        const uint32_t offset = stackBase & 0xFFFu;
        auto readWord = [&](uint32_t byteOffset) -> uint32_t
        {
            const uint32_t at = offset + byteOffset;
            return static_cast<uint32_t>(page[at]) |
                (static_cast<uint32_t>(page[at + 1]) << 8) |
                (static_cast<uint32_t>(page[at + 2]) << 16) |
                (static_cast<uint32_t>(page[at + 3]) << 24);
        };
        const uint32_t expectedR0 = readWord(0);
        const uint32_t expectedR2 = readWord(4);
        const uint32_t loadedPc = readWord(8);
        const uint32_t expectedPc = loadedPc &
            ((loadedPc & 1u) ? ~1u : ~3u);
        const uint32_t expectedCpsr = (loadedPc & 1u)
            ? 0x00000032u : 0x00000012u;

        const uint16_t thumbOpcode = 0xBD05u; // POP {r0,r2,pc}
        uint32_t *entry = nullptr;
        uint32_t hostWords = 0;
        if (!emitThumbSequence(&thumbOpcode, 1, 0x0F000000u,
            &entry, &hostWords) || !entry || !hostWords)
            return false;

        ArmAluState state = {};
        state.r[0] = 0xAAAAAAAAu;
        state.r[2] = 0xBBBBBBBBu;
        state.r[13] = stackBase;
        state.cpsr = 0x00000032u; // Thumb, IRQ mode
        state.nextPc = 0x0F000002u;
        state.memory = memory;
        state.cpuId = 0;
        typedef void (*ThumbPopPcFunction)(ArmAluState *);
        ThumbPopPcFunction function =
            reinterpret_cast<ThumbPopPcFunction>(entry);
        function(&state);

        if (state.memoryFault ||
            state.r[0] != expectedR0 ||
            state.r[2] != expectedR2 ||
            state.r[13] != stackBase + 12u ||
            state.nextPc != expectedPc ||
            state.cpsr != expectedCpsr ||
            state.cycles != 7u)
        {
            std::printf("[PS2][JIT-SELFTEST] POP PC fault=%u r0=%08lX/%08lX r2=%08lX/%08lX sp=%08lX/%08lX pc=%08lX/%08lX (loaded=%08lX) cpsr=%08lX/%08lX cycles=%lu/7 (actual/expected)\n",
                state.memoryFault ? 1u : 0u,
                static_cast<unsigned long>(state.r[0]),
                static_cast<unsigned long>(expectedR0),
                static_cast<unsigned long>(state.r[2]),
                static_cast<unsigned long>(expectedR2),
                static_cast<unsigned long>(state.r[13]),
                static_cast<unsigned long>(stackBase + 12u),
                static_cast<unsigned long>(state.nextPc),
                static_cast<unsigned long>(expectedPc),
                static_cast<unsigned long>(loadedPc),
                static_cast<unsigned long>(state.cpsr),
                static_cast<unsigned long>(expectedCpsr),
                static_cast<unsigned long>(state.cycles));
            return false;
        }
    }

    stage = "conditional ARM register shift";
    caseNumber = 0;
    // A failed ARM condition is resolved before operand2/register-shift
    // decoding in Interpreter::runOpcode(), so the extra shift cycle must not
    // be charged on the not-taken path.
    {
        const uint32_t opcode = 0x01A02013u; // MOV.EQ r2,r3,LSL r0
        uint32_t *entry = nullptr;
        uint8_t rd = 0;
        if (!emitArmAluBlock(opcode, &entry, &rd) || rd != 2)
            return false;

        typedef void (*ArmConditionalShiftFunction)(ArmAluState *);
        ArmConditionalShiftFunction function =
            reinterpret_cast<ArmConditionalShiftFunction>(entry);

        ArmAluState notTaken = {};
        notTaken.r[0] = 2u;
        notTaken.r[2] = 0xCAFEBABEu;
        notTaken.r[3] = 0x11u;
        notTaken.cpsr = 0x00000013u; // Z clear => EQ fails
        function(&notTaken);
        if (notTaken.r[2] != 0xCAFEBABEu || notTaken.cycles != 1u)
            return false;

        ArmAluState taken = {};
        taken.r[0] = 2u;
        taken.r[2] = 0xCAFEBABEu;
        taken.r[3] = 0x11u;
        taken.cpsr = 0x40000013u; // Z set => EQ passes
        function(&taken);
        if (taken.r[2] != 0x44u || taken.cycles != 2u)
            return false;

        ArmAluState portableNotTaken = {};
        portableNotTaken.r[0] = 2u;
        portableNotTaken.r[2] = 0xCAFEBABEu;
        portableNotTaken.r[3] = 0x11u;
        portableNotTaken.cpsr = 0x00000013u;
        if (!applyArmAlu(opcode, &portableNotTaken) ||
            portableNotTaken.r[2] != 0xCAFEBABEu ||
            portableNotTaken.cycles != 1u)
            return false;
    }

    stage = "ARM PSR transfer";
    caseNumber = 0;
    // Gate the hot ARM7 CPSR MRS/MSR pair in generated R5900 code.
    // Mode/T changes or IRQ-enabling control MSR fault before commit.
    // Same-mode IRQ-masked writes, flag-only writes and MRS are safe.
    {
        struct PsrCase
        {
            uint32_t opcode;
            uint8_t cpuId;
            uint32_t cpsr;
            uint32_t r2;
            uint32_t expectedCpsr;
            uint32_t expectedR1;
            uint32_t expectedCycles;
            uint32_t expectedFault;
        };
        const PsrCase cases[] =
        {
            { 0xE10F1000u, 1u, 0x60000092u, 0u,
              0x60000092u, 0x60000092u, 1u, 0u }, // ARM7 MRS
            { 0xE10F1000u, 0u, 0x60000013u, 0u,
              0x60000013u, 0x60000013u, 2u, 0u }, // ARM9 MRS
            { 0xE121F002u, 1u, 0x60000092u, 0xA5A50092u,
              0x60000092u, 0u, 1u, 0u }, // same-mode masked IRQ write
            { 0xE121F002u, 1u, 0x60000092u, 0x00000013u,
              0x60000092u, 0u, 1u, 1u }, // mode change -> fallback
            { 0xE321F092u, 1u, 0x60000092u, 0u,
              0x60000092u, 0u, 1u, 0u }, // immediate same-mode masked IRQ write
            { 0xE321F013u, 1u, 0x60000092u, 0u,
              0x60000092u, 0u, 1u, 1u }, // immediate mode change -> fallback
            { 0xE328F4A5u, 1u, 0x00000013u, 0u,
              0xA5000013u, 0u, 1u, 0u }, // rotated CPSR_f immediate
            { 0x0121F002u, 1u, 0x00000092u, 0x00000092u,
              0x00000092u, 0u, 1u, 0u }  // EQ fails (Z clear)
        };

        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        for (unsigned int abi = 0; abi < 4; abi++)
        {
            caseNumber = static_cast<unsigned int>(i * 4 + abi);
            const bool registerCycles = (abi & 1u) != 0;
            const bool registerCpsr = (abi & 2u) != 0;
            uint32_t *code = cache.reserveWords(96);
            if (!code)
                return false;
            size_t words = 0;
            if (registerCycles)
                code[words++] = R5900::lw(R5900::R_T8, 84, R5900::R_A0);
            if (registerCpsr)
                code[words++] = R5900::lw(R5900::R_V1, 64, R5900::R_A0);
            size_t bodyWords = emitArmPsrTransferInstruction(
                cases[i].opcode, code + words, registerCycles, registerCpsr, cases[i].cpuId);
            if (!bodyWords)
                return false;
            words += bodyWords;
            if (registerCycles)
                code[words++] = R5900::sw(R5900::R_T8, 84, R5900::R_A0);
            if (registerCpsr)
                code[words++] = R5900::sw(R5900::R_V1, 64, R5900::R_A0);
            code[words++] = R5900::jr(R5900::R_RA);
            code[words++] = R5900::nop();
            cache.commitWords(words);
            cache.syncExecutable(code, code + words);

            ArmAluState state = {};
            state.cpsr = cases[i].cpsr;
            state.r[1] = 0u;
            state.r[2] = cases[i].r2;
            state.cpuId = cases[i].cpuId;
            // Nonzero initial cycles catch accidental resets at the helper
            // boundary, as well as a wrong ARM7/ARM9 MRS timing increment.
            state.cycles = 7u;
            typedef void (*PsrFunction)(ArmAluState *);
            PsrFunction function = reinterpret_cast<PsrFunction>(code);
            function(&state);

            if (state.cpsr != cases[i].expectedCpsr ||
                state.r[1] != cases[i].expectedR1 ||
                state.cycles != 7u + cases[i].expectedCycles ||
                state.memoryFault != cases[i].expectedFault)
            {
                std::printf("[PS2][JIT-SELFTEST] PSR opcode=%08lX cpu=%u abi=%u "
                    "cpsr=%08lX/%08lX r1=%08lX/%08lX cycles=%lu/%lu fault=%lu/%lu\n",
                    static_cast<unsigned long>(cases[i].opcode),
                    static_cast<unsigned int>(cases[i].cpuId), abi,
                    static_cast<unsigned long>(state.cpsr),
                    static_cast<unsigned long>(cases[i].expectedCpsr),
                    static_cast<unsigned long>(state.r[1]),
                    static_cast<unsigned long>(cases[i].expectedR1),
                    static_cast<unsigned long>(state.cycles),
                    static_cast<unsigned long>(7u + cases[i].expectedCycles),
                    static_cast<unsigned long>(state.memoryFault),
                    static_cast<unsigned long>(cases[i].expectedFault));
                return false;
            }
        }
    }

    stage = "ARM ADC SBC RSC";
    caseNumber = 0;
    // Gate ADC/SBC/RSC directly in emitted R5900 code. Include carry-in,
    // signed overflow, no-S CPSR preservation and a failed condition.
    {
        struct CarryAluCase
        {
            uint32_t opcode;
            uint32_t left;
            uint32_t right;
            uint32_t cpsr;
        };
        const CarryAluCase cases[] =
        {
            { 0xE0B02001u, 0xFFFFFFFFu, 0x00000000u,
              0x20000013u }, // ADCS: carry + zero
            { 0xE0B02001u, 0x7FFFFFFFu, 0x00000000u,
              0x20000013u }, // ADCS: signed overflow
            { 0xE0D02001u, 0x00000000u, 0x00000000u,
              0x00000013u }, // SBCS: borrow-in
            { 0xE0D02001u, 0x80000000u, 0x00000000u,
              0x00000013u }, // SBCS: signed overflow
            { 0xE0F02001u, 0x80000000u, 0x00000000u,
              0x00000013u }, // RSCS reversed subtraction
            { 0xE0B02001u, 0x80000000u, 0xFFFFFFFFu,
              0x20000013u }, // ADCS intermediate overflow cancels
            { 0xE0D02001u, 0x00000000u, 0x80000000u,
              0x00000013u }, // SBCS intermediate overflow cancels
            { 0xE0F02001u, 0x00000000u, 0x80000000u,
              0x00000013u }, // RSCS borrow produces overflow
            { 0xE0A02001u, 0xFFFFFFFFu, 0x00000000u,
              0x20000013u }, // ADC S=0 preserves flags
            { 0x00B02001u, 0x12345678u, 0x9ABCDEF0u,
              0x00000013u }  // ADCS.EQ fails
        };

        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        {
            caseNumber = static_cast<unsigned int>(i);
            ArmAluState expected = {};
            expected.r[0] = cases[i].left;
            expected.r[1] = cases[i].right;
            expected.r[2] = 0xCAFEBABEu;
            expected.cpsr = cases[i].cpsr;
            if (!applyArmAlu(cases[i].opcode, &expected))
                return false;

            uint32_t *entry = nullptr;
            uint8_t rd = 0;
            if (!emitArmAluBlock(cases[i].opcode, &entry, &rd) ||
                rd != 2)
                return false;

            ArmAluState actual = {};
            actual.r[0] = cases[i].left;
            actual.r[1] = cases[i].right;
            actual.r[2] = 0xCAFEBABEu;
            actual.cpsr = cases[i].cpsr;
            typedef void (*CarryAluFunction)(ArmAluState *);
            CarryAluFunction function =
                reinterpret_cast<CarryAluFunction>(entry);
            function(&actual);

            if (actual.r[2] != expected.r[2] ||
                actual.cpsr != expected.cpsr ||
                actual.cycles != expected.cycles)
            {
                std::printf("[PS2][JIT-SELFTEST] ALU opcode=%08lX "
                    "result=%08lX/%08lX cpsr=%08lX/%08lX cycles=%lu/%lu\n",
                    static_cast<unsigned long>(cases[i].opcode),
                    static_cast<unsigned long>(actual.r[2]),
                    static_cast<unsigned long>(expected.r[2]),
                    static_cast<unsigned long>(actual.cpsr),
                    static_cast<unsigned long>(expected.cpsr),
                    static_cast<unsigned long>(actual.cycles),
                    static_cast<unsigned long>(expected.cycles));
                return false;
            }
        }
    }

    struct FlagTest
    {
        uint32_t opcode;
        uint32_t cpsr;
        uint8_t sourceRegister;
        uint32_t sourceValue;
    };
    const FlagTest flagTests[] =
    {
        { 0x01A02001u, 0x00000013u, 1, 0xA5A55A5Au }, // MOV.EQ not taken
        { 0x01A02001u, 0x40000013u, 1, 0xA5A55A5Au }, // MOV.EQ taken
        { 0xC1A02001u, 0x00000013u, 1, 0xA5A55A5Au }, // MOV.GT taken
        { 0xE2322008u, 0x30000013u, 2, 0x00000008u }, // EORS -> Z, preserve C/V
        { 0xE2555001u, 0xF0000013u, 5, 0x00000000u }, // SUBS -> N
        { 0xE2555001u, 0x00000013u, 5, 0x80000000u }, // SUBS overflow
        { 0xE2910001u, 0xF0000013u, 1, 0xFFFFFFFFu }, // ADDS carry + zero
        { 0xE1100001u, 0x30000013u, 0, 0xFFFFFFFFu }, // TST preserves registers
        { 0xE1300001u, 0x30000013u, 0, 0x01020304u }, // TEQ preserves registers
        { 0xE15C0002u, 0xF0000013u, 12, 0x00000010u }, // hot CMP r12,r2
        { 0xE15C0002u, 0x00000013u, 12, 0xFFFFFFFFu }, // CMP high unsigned, C=1
        { 0xE15C0002u, 0xF0000013u, 12, 0x80000000u }, // CMP sign boundary, C=1
        { 0xE15C0002u, 0x20000013u, 12, 0x00000001u }, // CMP borrow, C=0
        { 0xE2121102u, 0x30000013u, 2, 0x80000000u }, // hot ANDS rotated immediate
        { 0xE1B01081u, 0x10000013u, 1, 0x80000001u }, // MOVS r1,r1,LSL #1 carry
        { 0xE1B01821u, 0x30000013u, 1, 0x00018000u }, // hot MOVS LSR #16
        { 0xE1B01041u, 0x10000013u, 1, 0x80000001u }, // MOVS r1,r1,ASR #32
        { 0xE1B01461u, 0x10000013u, 1, 0x80000001u }, // MOVS r1,r1,ROR #8
        { 0xE1B02061u, 0x30000013u, 1, 0x00000002u }, // MOVS r2,r1,RRX C=1
        { 0xE1B02061u, 0x10000013u, 1, 0x00000001u }, // MOVS r2,r1,RRX C=0
        { 0xE1700001u, 0xF0000013u, 0, 0xFEFDFCFCu }  // CMN preserves registers
    };

    for (size_t i = 0; i < sizeof(flagTests) / sizeof(flagTests[0]); i++)
    {
        ArmAluState source = {};
        source.r[1] = 0x01020304u;
        source.r[2] = 0x11223344u;
        source.r[flagTests[i].sourceRegister] = flagTests[i].sourceValue;
        source.cpsr = flagTests[i].cpsr;
        ArmAluState expected = source;
        if (!applyArmAlu(flagTests[i].opcode, &expected))
            return false;

        uint32_t *entry = nullptr;
        uint8_t rd = 0;
        if (!emitArmAluBlock(flagTests[i].opcode, &entry, &rd))
            return false;
        ArmAluState actual = source;
        typedef void (*ArmAluFunction)(ArmAluState *);
        ArmAluFunction function = reinterpret_cast<ArmAluFunction>(entry);
        function(&actual);
        if (std::memcmp(&actual, &expected, sizeof(actual)) != 0)
            return false;
    }

    // RRX also consumes CPSR.C when S=0 while preserving every flag.
    {
        const uint32_t opcode = 0xE1A02061u; // MOV r2,r1,RRX
        ArmAluState expected = {};
        expected.r[1] = 0x00000002u;
        expected.r[2] = 0xDEADBEEFu;
        expected.cpsr = 0x30000013u;
        if (!applyArmAlu(opcode, &expected))
            return false;

        uint32_t *entry = nullptr;
        uint8_t rd = 0;
        if (!emitArmAluBlock(opcode, &entry, &rd) || rd != 2)
            return false;

        ArmAluState actual = {};
        actual.r[1] = 0x00000002u;
        actual.r[2] = 0xDEADBEEFu;
        actual.cpsr = 0x30000013u;
        typedef void (*ArmRrxFunction)(ArmAluState *);
        ArmRrxFunction function =
            reinterpret_cast<ArmRrxFunction>(entry);
        function(&actual);
        if (actual.r[2] != expected.r[2] ||
            actual.cpsr != expected.cpsr ||
            actual.cycles != expected.cycles)
            return false;
    }

    stage = "ARM register shift carry";
    caseNumber = 0;
    // Gate register-shift carry boundaries directly in generated R5900 code.
    struct RegShiftFlagTest
    {
        uint32_t opcode;
        uint32_t amount;
        uint32_t value;
        uint32_t cpsr;
    };
    const RegShiftFlagTest regShiftFlagTests[] =
    {
        { 0xE1B02013u,  0u, 0x80000001u, 0x20000013u }, // LSL Rs: preserve C
        { 0xE1B02013u, 32u, 0x80000001u, 0x00000013u }, // LSL #32: C=bit0
        { 0xE1B02013u, 33u, 0x80000001u, 0x20000013u }, // LSL >32: C=0
        { 0xE1B02033u, 32u, 0x80000001u, 0x00000013u }, // LSR #32: C=bit31
        { 0xE1B02033u, 33u, 0x80000001u, 0x20000013u }, // LSR >32: C=0
        { 0xE1B02053u, 33u, 0x80000001u, 0x00000013u }, // ASR >=32: C=sign
        { 0xE1B02073u, 32u, 0x80000001u, 0x00000013u }, // ROR #32: C=bit31
        { 0xE1B02073u, 33u, 0x80000001u, 0x00000013u }  // ROR #33: C=bit0
    };
    for (size_t i = 0;
        i < sizeof(regShiftFlagTests) / sizeof(regShiftFlagTests[0]); i++)
    {
        ArmAluState source = {};
        source.r[0] = regShiftFlagTests[i].amount;
        source.r[3] = regShiftFlagTests[i].value;
        source.cpsr = regShiftFlagTests[i].cpsr;
        ArmAluState expected = source;
        if (!applyArmAlu(regShiftFlagTests[i].opcode, &expected))
            return false;

        uint32_t *entry = nullptr;
        uint8_t rd = 0;
        if (!emitArmAluBlock(regShiftFlagTests[i].opcode, &entry, &rd) ||
            rd != 2)
            return false;

        ArmAluState actual = source;
        typedef void (*ArmRegShiftFlagFunction)(ArmAluState *);
        ArmRegShiftFlagFunction function =
            reinterpret_cast<ArmRegShiftFlagFunction>(entry);
        function(&actual);
        if (std::memcmp(&actual, &expected, sizeof(actual)) != 0)
            return false;
    }

    stage = "ARM short multiply";
    caseNumber = 0;
    // Gate short ARM MUL/MLA directly in generated R5900 code. Expected
    // state and timing come from the portable implementation above.
    {
        const uint32_t multiplyOpcodes[] =
        {
            0xE0040291u, // MUL r4,r1,r2
            0xE0253291u, // MLA r5,r1,r2,r3
            0xE0140291u, // MULS r4,r1,r2
            0x00040291u  // MUL.EQ r4,r1,r2 (failed condition below)
        };
        for (size_t i = 0;
            i < sizeof(multiplyOpcodes) / sizeof(multiplyOpcodes[0]); i++)
        {
            ArmAluState source = {};
            source.r[1] = (i == 2) ? 0u : 0xFFFFFFFEu;
            source.r[2] = 3u;
            source.r[3] = 10u;
            source.r[4] = 0x11223344u;
            source.cpsr = (i == 3) ? 0x00000013u : 0x30000013u;

            ArmAluState expected = source;
            if (!applyArmMultiply(multiplyOpcodes[i], &expected))
                return false;

            uint32_t *multiplyCode = cache.reserveWords(96);
            if (!multiplyCode)
                return false;
            size_t multiplyWords = emitArmMultiplyInstruction(
                multiplyOpcodes[i], multiplyCode, false, false, false);
            if (!multiplyWords)
                return false;
            multiplyCode[multiplyWords++] = R5900::jr(R5900::R_RA);
            multiplyCode[multiplyWords++] = R5900::nop();
            cache.commitWords(multiplyWords);
            cache.syncExecutable(multiplyCode, multiplyCode + multiplyWords);

            ArmAluState actual = source;
            typedef void (*ArmMultiplyFunction)(ArmAluState *);
            ArmMultiplyFunction multiplyFunction =
                reinterpret_cast<ArmMultiplyFunction>(multiplyCode);
            multiplyFunction(&actual);
            if (std::memcmp(&actual, &expected, sizeof(actual)) != 0)
                return false;
        }
    }

    stage = "ARM7 multiply timing";
    caseNumber = 0;
    // Gate ARM7 data-dependent MUL/MLA timing against known cycle counts,
    // not only against the portable helper. Include the exact negative
    // early-termination boundaries (-256, -65536 and -2^24).
    {
        struct Arm7MultiplyTimingCase
        {
            uint32_t opcode;
            uint32_t rsValue;
            uint32_t cpsr;
            uint32_t expectedCycles;
        };
        const Arm7MultiplyTimingCase cases[] =
        {
            { 0xE0040291u, 0x0000007Fu, 0x00000013u, 2u }, // MUL m=1
            { 0xE0040291u, 0xFFFFFF00u, 0x00000013u, 2u }, // MUL m=1 (-256)
            { 0xE0040291u, 0x00000100u, 0x00000013u, 3u }, // MUL m=2
            { 0xE0040291u, 0xFFFF0000u, 0x00000013u, 3u }, // MUL m=2 (-65536)
            { 0xE0040291u, 0x00010000u, 0x00000013u, 4u }, // MUL m=3
            { 0xE0040291u, 0xFF000000u, 0x00000013u, 4u }, // MUL m=3 (-2^24)
            { 0xE0040291u, 0x01000000u, 0x00000013u, 5u }, // MUL m=4
            { 0xE0253291u, 0x01000000u, 0x00000013u, 6u }, // MLA m=4
            { 0xE0140291u, 0x00000100u, 0x00000013u, 3u }, // MULS m=2
            { 0x00040291u, 0x01000000u, 0x00000013u, 1u }  // MUL.EQ fails
        };

        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        {
            ArmAluState source = {};
            source.r[1] = 7u;
            source.r[2] = cases[i].rsValue;
            source.r[3] = 11u;
            source.r[4] = 0x11223344u;
            source.r[5] = 0x55667788u;
            source.cpsr = cases[i].cpsr;
            source.cpuId = 1;

            ArmAluState expected = source;
            if (!applyArmMultiply(cases[i].opcode, &expected) ||
                expected.cycles != cases[i].expectedCycles)
                return false;

            uint32_t *multiplyCode = cache.reserveWords(160);
            if (!multiplyCode)
                return false;
            size_t multiplyWords = emitArmMultiplyInstruction(
                cases[i].opcode, multiplyCode, false, false, false, 1);
            if (!multiplyWords)
                return false;
            multiplyCode[multiplyWords++] = R5900::jr(R5900::R_RA);
            multiplyCode[multiplyWords++] = R5900::nop();
            cache.commitWords(multiplyWords);
            cache.syncExecutable(multiplyCode,
                multiplyCode + multiplyWords);

            ArmAluState actual = source;
            typedef void (*Arm7MultiplyTimingFunction)(ArmAluState *);
            Arm7MultiplyTimingFunction function =
                reinterpret_cast<Arm7MultiplyTimingFunction>(multiplyCode);
            function(&actual);

            if (actual.cycles != cases[i].expectedCycles ||
                actual.r[4] != expected.r[4] ||
                actual.r[5] != expected.r[5] ||
                actual.cpsr != expected.cpsr)
                return false;
        }
    }

    stage = "ARM long multiply";
    caseNumber = 0;
    // Gate ARM long multiplies directly in generated R5900 code. Cover
    // unsigned/signed, accumulate, S flags, failed condition and ARM7's
    // data-dependent m timing independently of live game code.
    {
        struct LongMultiplyCase
        {
            uint32_t opcode;
            uint32_t rmValue;
            uint32_t rsValue;
            uint32_t loValue;
            uint32_t hiValue;
            uint32_t cpsr;
            uint8_t cpuId;
            uint32_t expectedCycles;
        };

        const LongMultiplyCase cases[] =
        {
            { 0xE0810392u, 0xFFFFFFFFu, 2u, 0u, 0u,
              0x30000013u, 0u, 3u }, // ARM9 UMULL
            { 0xE0C10392u, 0xFFFFFFFFu, 2u, 0u, 0u,
              0x30000013u, 0u, 3u }, // ARM9 SMULL
            { 0xE0A10392u, 0xFFFFFFFFu, 2u, 5u, 1u,
              0x30000013u, 0u, 3u }, // ARM9 UMLAL
            { 0xE0910392u, 0u, 7u, 0xFFFFFFFFu, 0xFFFFFFFFu,
              0x30000013u, 0u, 5u }, // ARM9 UMULLS
            { 0x00810392u, 3u, 4u, 0xA5A55A5Au, 0x11223344u,
              0x00000013u, 0u, 1u }, // ARM9 UMULL.EQ fails
            { 0xE0810392u, 7u, 0x0000007Fu, 0u, 0u,
              0x00000013u, 1u, 3u }, // ARM7 UMULL m=1
            { 0xE0810392u, 7u, 0x01000000u, 0u, 0u,
              0x00000013u, 1u, 6u }, // ARM7 UMULL m=4
            { 0xE0A10392u, 7u, 0x01000000u, 9u, 3u,
              0x00000013u, 1u, 7u }, // ARM7 UMLAL m=4
            { 0xE0D10392u, 0xFFFFFFFFu, 0x00000100u, 0u, 0u,
              0x30000013u, 1u, 4u }  // ARM7 SMULLS m=2
        };

        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        {
            ArmAluState source = {};
            source.r[2] = cases[i].rmValue;
            source.r[3] = cases[i].rsValue;
            source.r[0] = cases[i].loValue;
            source.r[1] = cases[i].hiValue;
            source.cpsr = cases[i].cpsr;
            source.cpuId = cases[i].cpuId;

            ArmAluState expected = source;
            if (!applyArmLongMultiply(cases[i].opcode, &expected) ||
                expected.cycles != cases[i].expectedCycles)
                return false;

            uint32_t *longCode = cache.reserveWords(224);
            if (!longCode)
                return false;
            size_t longWords = emitArmLongMultiplyInstruction(
                cases[i].opcode, longCode, false, false, cases[i].cpuId);
            if (!longWords)
                return false;
            longCode[longWords++] = R5900::jr(R5900::R_RA);
            longCode[longWords++] = R5900::nop();
            cache.commitWords(longWords);
            cache.syncExecutable(longCode, longCode + longWords);

            ArmAluState actual = source;
            typedef void (*ArmLongMultiplyFunction)(ArmAluState *);
            ArmLongMultiplyFunction function =
                reinterpret_cast<ArmLongMultiplyFunction>(longCode);
            function(&actual);

            if (actual.r[0] != expected.r[0] ||
                actual.r[1] != expected.r[1] ||
                actual.cpsr != expected.cpsr ||
                actual.cycles != cases[i].expectedCycles)
                return false;
        }
    }

    stage = "LDR ALU forwarding";
    caseNumber = 0;
    // Gate writeback-load -> ALU forwarding with dead intermediate-store
    // elimination. The LDR result is deliberately not committed to state.r1;
    // ADD must consume the still-live t2 value while LDR also updates r0.
    {
        const uint32_t forwardLoadAddress = 0x02000000u;
        uint8_t *forwardLoadPage = memory
            ? memory->getDirectReadPage(targetCpuId != 0, forwardLoadAddress)
            : nullptr;
        if (!forwardLoadPage)
            return false;
        uint32_t forwardOffset = forwardLoadAddress & 0xFFFu;
        uint32_t loaded =
            static_cast<uint32_t>(forwardLoadPage[forwardOffset]) |
            (static_cast<uint32_t>(forwardLoadPage[forwardOffset + 1]) << 8) |
            (static_cast<uint32_t>(forwardLoadPage[forwardOffset + 2]) << 16) |
            (static_cast<uint32_t>(forwardLoadPage[forwardOffset + 3]) << 24);

        const uint32_t opcodes[] =
        {
            0xE4901004u, // LDR r1,[r0],#4
            0xE2811001u  // ADD r1,r1,#1
        };
        uint32_t *entry = nullptr;
        uint32_t hostWords = 0;
        if (!emitArmAluSequence(opcodes, 2, 0x02001000u,
            &entry, &hostWords))
            return false;

        ArmAluState state = {};
        state.r[0] = forwardLoadAddress;
        state.r[1] = 0xDEADBEEFu;
        state.memory = memory;
        state.cpuId = targetCpuId;
        state.readCacheTag = (forwardLoadAddress >> 12) + 1u;
        state.readCachePage = forwardLoadPage;

        typedef void (*ArmLoadForwardFunction)(ArmAluState *);
        ArmLoadForwardFunction function =
            reinterpret_cast<ArmLoadForwardFunction>(entry);
        function(&state);

        uint32_t expectedCycles = targetCpuId ? 4u : 2u;
        if (state.memoryFault ||
            state.r[0] != forwardLoadAddress + 4u ||
            state.r[1] != loaded + 1u ||
            state.cycles != expectedCycles)
            return false;
    }

    stage = "MUL ALU forwarding";
    // Gate MUL -> ALU host-register forwarding and dead intermediate store
    // elimination. ADD consumes the multiply result directly from t2.
    {
        const uint32_t forwardPc = 0x02002000u;
        const uint32_t forwardOpcodes[] =
        {
            0xE0040291u, // MUL r4,r1,r2
            0xE2844001u  // ADD r4,r4,#1
        };
        ArmAluState expected = {};
        expected.r[1] = 2u;
        expected.r[2] = 3u;
        expected.nextPc = forwardPc + 8u;
        if (!applyArmMultiply(forwardOpcodes[0], &expected) ||
            !applyArmAlu(forwardOpcodes[1], &expected))
            return false;

        size_t blockCountBefore = blocks.size();
        uint32_t *forwardEntry = nullptr;
        uint32_t forwardHostWords = 0;
        if (!emitArmAluSequence(forwardOpcodes, 2, forwardPc,
            &forwardEntry, &forwardHostWords) ||
            !forwardEntry || !forwardHostWords)
            return false;

        ArmAluState actual = {};
        actual.r[1] = 2u;
        actual.r[2] = 3u;
        actual.nextPc = forwardPc + 8u;
        typedef void (*ArmMultiplyForwardFunction)(ArmAluState *);
        ArmMultiplyForwardFunction forwardFunction =
            reinterpret_cast<ArmMultiplyForwardFunction>(forwardEntry);
        forwardFunction(&actual);

        bool forwardOk = actual.r[4] == expected.r[4] &&
            actual.cycles == expected.cycles &&
            actual.cpsr == expected.cpsr;

        if (blocks.size() > blockCountBefore)
            blocks.resize(blockCountBefore);
        clearActiveLookups();

        if (!forwardOk)
            return false;
    }

    stage = "self-loop budget";
    // Gate the resident self-loop guest counter and scheduler budget.
    // MOV + B back to the block start costs 4 cycles per iteration, so a
    // 12-cycle budget must execute exactly three iterations (6 guest ops).
    {
        const uint32_t loopPc = 0x02001000u;
        const uint32_t loopOpcodes[] =
        {
            0xE1A00000u, // MOV r0,r0
            0xEAFFFFFDu  // B loopPc
        };
        size_t loopBlockCountBefore = blocks.size();
        uint32_t *loopEntry = nullptr;
        uint32_t loopHostWords = 0;
        if (!emitArmAluSequence(loopOpcodes, 2, loopPc,
            &loopEntry, &loopHostWords) || !loopEntry || !loopHostWords)
            return false;

        ArmAluState loopState = {};
        loopState.r[0] = 0x12345678u;
        loopState.nextPc = loopPc + 8u;
        loopState.memory = memory;
        loopState.cycleLimit = 12u;
        typedef void (*ArmSelfLoopFunction)(ArmAluState *);
        ArmSelfLoopFunction loopFunction =
            reinterpret_cast<ArmSelfLoopFunction>(loopEntry);
        loopFunction(&loopState);

        bool loopOk = loopState.r[0] == 0x12345678u &&
            loopState.nextPc == loopPc &&
            loopState.cycles == 12u &&
            loopState.guestExecuted == 6u;

        // emitArmAluSequence publishes normal runtime metadata. This sequence
        // is synthetic, so remove that metadata before the emulator can ever
        // dispatch a real guest PC through it. Generated test bytes may remain
        // in the code cache just like the other startup gates.
        if (blocks.size() > loopBlockCountBefore)
            blocks.resize(loopBlockCountBefore);
        clearActiveLookups();

        if (!loopOk)
            return false;
    }

    stage = "CMP branch fusion";
    // Gate CMP -> B.CS/B.CC fusion with both taken and not-taken paths.
    // This is the pattern used by bounded copy/scan loops: CMP's T0/T1 remain
    // live after exact NZCV generation, so the fused branch may test borrow
    // directly without changing any architectural result.
    {
        struct CompareCarryBranchTest
        {
            uint32_t branchOpcode;
            uint32_t lhs;
            uint32_t rhs;
        };
        const CompareCarryBranchTest tests[] =
        {
            { 0x3A000001u, 1u, 2u }, // B.CC taken (borrow)
            { 0x3A000001u, 2u, 1u }, // B.CC not taken
            { 0x2A000001u, 2u, 1u }, // B.CS taken (no borrow)
            { 0x2A000001u, 1u, 2u }  // B.CS not taken
        };
        const uint32_t pairPc = 0x02001100u;
        const uint32_t cmpOpcode = 0xE1500001u; // CMP r0,r1

        for (const CompareCarryBranchTest &test : tests)
        {
            const uint32_t opcodes[] = { cmpOpcode, test.branchOpcode };
            ArmAluState expected = {};
            expected.r[0] = test.lhs;
            expected.r[1] = test.rhs;
            expected.cpsr = 0x00000013u;
            expected.nextPc = pairPc + 8u;
            if (!applyArmAlu(cmpOpcode, &expected) ||
                !applyArmBranch(&expected, test.branchOpcode, pairPc + 4u))
                return false;

            size_t blockCountBefore = blocks.size();
            uint32_t *entry = nullptr;
            uint32_t hostWords = 0;
            if (!emitArmAluSequence(opcodes, 2, pairPc,
                &entry, &hostWords) || !entry || !hostWords)
                return false;

            ArmAluState actual = {};
            actual.r[0] = test.lhs;
            actual.r[1] = test.rhs;
            actual.cpsr = 0x00000013u;
            actual.nextPc = pairPc + 8u;
            typedef void (*CompareCarryBranchFunction)(ArmAluState *);
            CompareCarryBranchFunction function =
                reinterpret_cast<CompareCarryBranchFunction>(entry);
            function(&actual);

            if (blocks.size() > blockCountBefore)
                blocks.resize(blockCountBefore);
            clearActiveLookups();

            if (actual.r[0] != expected.r[0] ||
                actual.r[1] != expected.r[1] ||
                actual.cpsr != expected.cpsr ||
                actual.nextPc != expected.nextPc ||
                actual.cycles != expected.cycles)
                return false;
        }
    }

    struct BranchTest
    {
        uint32_t opcode;
        uint32_t pc;
        uint32_t cpsr;
    };
    const BranchTest branchTests[] =
    {
        { 0xBAFFFFFAu, 0x02066E90u, 0x80000013u }, // B.LT taken
        { 0xBAFFFFFAu, 0x02066E90u, 0x00000013u }, // B.LT not taken
        { 0xEA000006u, 0x0206094Cu, 0xF0000013u }, // B.AL taken
        { 0xEBFFFFFAu, 0x02066E90u, 0x00000013u }, // BL.AL taken + LR
        { 0x0BFFFFFAu, 0x02066E90u, 0x00000013u }  // BL.EQ not taken
    };

    for (size_t i = 0; i < sizeof(branchTests) / sizeof(branchTests[0]); i++)
    {
        ArmAluState expected = {};
        expected.cpsr = branchTests[i].cpsr;
        expected.nextPc = branchTests[i].pc + 4u;
        if (!applyArmBranch(&expected, branchTests[i].opcode,
            branchTests[i].pc))
            return false;

        uint32_t *code = cache.reserveWords(32);
        if (!code)
            return false;
        size_t words = emitArmBranchInstruction(branchTests[i].opcode,
            branchTests[i].pc, code);
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState actual = {};
        actual.cpsr = branchTests[i].cpsr;
        actual.nextPc = branchTests[i].pc + 4u;
        typedef void (*ArmBranchFunction)(ArmAluState *);
        ArmBranchFunction function = reinterpret_cast<ArmBranchFunction>(code);
        function(&actual);
        if (std::memcmp(&actual, &expected, sizeof(actual)) != 0)
            return false;
    }

    stage = "direct stores and rollback";
    // Gate direct STRB post-index with transactional rollback.
    const uint32_t byteAddress = 0x02000010u;
    uint8_t *bytePage = memory->getDirectWritePage(0, byteAddress);
    if (!bytePage)
        return false;
    uint8_t byteBefore = bytePage[byteAddress & 0xFFFu];
    uint32_t *byteCode = cache.reserveWords(32);
    if (!byteCode)
        return false;
    size_t byteWords = emitArmByteTransferInstruction(0xE4C01001u,
        byteCode); // STRB r1,[r0],#1
    if (!byteWords)
        return false;
    byteCode[byteWords++] = R5900::jr(R5900::R_RA);
    byteCode[byteWords++] = R5900::nop();
    cache.commitWords(byteWords);
    cache.syncExecutable(byteCode, byteCode + byteWords);
    {
        ArmAluState byteState = {};
        byteState.r[0] = byteAddress;
        byteState.r[1] = 0xABu;
        byteState.memory = memory;
        ArmMemoryWriteGuard byteWrites(&byteState);
        typedef void (*ArmByteFunction)(ArmAluState *);
        ArmByteFunction byteFunction = reinterpret_cast<ArmByteFunction>(byteCode);
        byteFunction(&byteState);
        if (byteState.memoryFault || byteState.writeCount != 1 ||
            byteState.r[0] != byteAddress + 1u ||
            bytePage[byteAddress & 0xFFFu] != 0xABu)
            return false;
    }
    if (bytePage[byteAddress & 0xFFFu] != byteBefore)
        return false;

    // Gate cache-hit register-offset STRB directly in generated R5900 code.
    const uint32_t regByteTarget = byteAddress + 4u;
    uint8_t regByteBefore = bytePage[regByteTarget & 0xFFFu];
    uint32_t *regByteCode = cache.reserveWords(160);
    if (!regByteCode)
        return false;
    size_t regByteWords = emitArmRegisterStoreFastInstruction(
        0xE7C01002u, regByteCode, false, false); // STRB r1,[r0,r2]
    if (!regByteWords)
        return false;
    regByteCode[regByteWords++] = R5900::jr(R5900::R_RA);
    regByteCode[regByteWords++] = R5900::nop();
    cache.commitWords(regByteWords);
    cache.syncExecutable(regByteCode, regByteCode + regByteWords);
    {
        ArmAluState regByteState = {};
        regByteState.r[0] = byteAddress;
        regByteState.r[1] = 0x5Au;
        regByteState.r[2] = 4u;
        regByteState.memory = memory;
        regByteState.writeCacheTag = (regByteTarget >> 12) + 1u;
        regByteState.writeCachePage = bytePage;
        ArmMemoryWriteGuard regByteWrites(&regByteState);
        typedef void (*ArmRegByteStoreFunction)(ArmAluState *);
        ArmRegByteStoreFunction regByteFunction =
            reinterpret_cast<ArmRegByteStoreFunction>(regByteCode);
        regByteFunction(&regByteState);
        if (regByteState.memoryFault || regByteState.writeCount != 1 ||
            regByteState.cycles != 1u ||
            bytePage[regByteTarget & 0xFFFu] != 0x5Au)
            return false;
    }
    if (bytePage[regByteTarget & 0xFFFu] != regByteBefore)
        return false;

    // Gate shifted register-offset STR and its transactional rollback.
    const uint32_t regWordBase = 0x02000020u;
    const uint32_t regWordTarget = regWordBase + 4u;
    uint8_t *regWordPage = memory->getDirectWritePage(0, regWordTarget);
    if (!regWordPage)
        return false;
    uint32_t regWordOffset = regWordTarget & 0xFFFu;
    uint32_t regWordBefore =
        static_cast<uint32_t>(regWordPage[regWordOffset]) |
        (static_cast<uint32_t>(regWordPage[regWordOffset + 1]) << 8) |
        (static_cast<uint32_t>(regWordPage[regWordOffset + 2]) << 16) |
        (static_cast<uint32_t>(regWordPage[regWordOffset + 3]) << 24);
    uint32_t *regWordCode = cache.reserveWords(160);
    if (!regWordCode)
        return false;
    size_t regWordWords = emitArmRegisterStoreFastInstruction(
        0xE7801102u, regWordCode, false, false); // STR r1,[r0,r2,LSL #2]
    if (!regWordWords)
        return false;
    regWordCode[regWordWords++] = R5900::jr(R5900::R_RA);
    regWordCode[regWordWords++] = R5900::nop();
    cache.commitWords(regWordWords);
    cache.syncExecutable(regWordCode, regWordCode + regWordWords);
    {
        ArmAluState regWordState = {};
        regWordState.r[0] = regWordBase;
        regWordState.r[1] = 0x89ABCDEFu;
        regWordState.r[2] = 1u;
        regWordState.memory = memory;
        regWordState.writeCacheTag = (regWordTarget >> 12) + 1u;
        regWordState.writeCachePage = regWordPage;
        ArmMemoryWriteGuard regWordWrites(&regWordState);
        typedef void (*ArmRegWordStoreFunction)(ArmAluState *);
        ArmRegWordStoreFunction regWordFunction =
            reinterpret_cast<ArmRegWordStoreFunction>(regWordCode);
        regWordFunction(&regWordState);
        uint32_t stored =
            static_cast<uint32_t>(regWordPage[regWordOffset]) |
            (static_cast<uint32_t>(regWordPage[regWordOffset + 1]) << 8) |
            (static_cast<uint32_t>(regWordPage[regWordOffset + 2]) << 16) |
            (static_cast<uint32_t>(regWordPage[regWordOffset + 3]) << 24);
        if (regWordState.memoryFault || regWordState.writeCount != 1 ||
            regWordState.cycles != 1u || stored != 0x89ABCDEFu)
            return false;
    }
    uint32_t regWordRestored =
        static_cast<uint32_t>(regWordPage[regWordOffset]) |
        (static_cast<uint32_t>(regWordPage[regWordOffset + 1]) << 8) |
        (static_cast<uint32_t>(regWordPage[regWordOffset + 2]) << 16) |
        (static_cast<uint32_t>(regWordPage[regWordOffset + 3]) << 24);
    if (regWordRestored != regWordBefore)
        return false;

    // Gate post-index register STRB: store uses the old base, then Rn updates.
    const uint32_t postByteBase = byteAddress + 8u;
    uint8_t postByteBefore = bytePage[postByteBase & 0xFFFu];
    uint32_t *postByteCode = cache.reserveWords(160);
    if (!postByteCode)
        return false;
    size_t postByteWords = emitArmRegisterStoreFastInstruction(
        0xE6C01002u, postByteCode, false, false); // STRB r1,[r0],r2
    if (!postByteWords)
        return false;
    postByteCode[postByteWords++] = R5900::jr(R5900::R_RA);
    postByteCode[postByteWords++] = R5900::nop();
    cache.commitWords(postByteWords);
    cache.syncExecutable(postByteCode, postByteCode + postByteWords);
    {
        ArmAluState postByteState = {};
        postByteState.r[0] = postByteBase;
        postByteState.r[1] = 0xC3u;
        postByteState.r[2] = 4u;
        postByteState.memory = memory;
        postByteState.writeCacheTag = (postByteBase >> 12) + 1u;
        postByteState.writeCachePage = bytePage;
        ArmMemoryWriteGuard postByteWrites(&postByteState);
        typedef void (*ArmPostByteStoreFunction)(ArmAluState *);
        ArmPostByteStoreFunction postByteFunction =
            reinterpret_cast<ArmPostByteStoreFunction>(postByteCode);
        postByteFunction(&postByteState);
        if (postByteState.memoryFault || postByteState.writeCount != 1 ||
            postByteState.cycles != 1u ||
            postByteState.r[0] != postByteBase + 4u ||
            bytePage[postByteBase & 0xFFFu] != 0xC3u)
            return false;
    }
    if (bytePage[postByteBase & 0xFFFu] != postByteBefore)
        return false;

    // Gate post-index ROR addressing specifically: the address emitter uses
    // t2/t3 internally, so the original base must survive in a separate host
    // register until the store address/writeback split is complete.
    const uint32_t postRorBase = byteAddress + 12u;
    uint8_t postRorBefore = bytePage[postRorBase & 0xFFFu];
    uint32_t *postRorCode = cache.reserveWords(160);
    if (!postRorCode)
        return false;
    size_t postRorWords = emitArmRegisterStoreFastInstruction(
        0xE6C01462u, postRorCode, false, false); // STRB r1,[r0],r2,ROR #8
    if (!postRorWords)
        return false;
    postRorCode[postRorWords++] = R5900::jr(R5900::R_RA);
    postRorCode[postRorWords++] = R5900::nop();
    cache.commitWords(postRorWords);
    cache.syncExecutable(postRorCode, postRorCode + postRorWords);
    {
        ArmAluState postRorState = {};
        postRorState.r[0] = postRorBase;
        postRorState.r[1] = 0xD7u;
        postRorState.r[2] = 0x00000400u; // ROR #8 -> 4
        postRorState.memory = memory;
        postRorState.writeCacheTag = (postRorBase >> 12) + 1u;
        postRorState.writeCachePage = bytePage;
        ArmMemoryWriteGuard postRorWrites(&postRorState);
        typedef void (*ArmPostRorStoreFunction)(ArmAluState *);
        ArmPostRorStoreFunction postRorFunction =
            reinterpret_cast<ArmPostRorStoreFunction>(postRorCode);
        postRorFunction(&postRorState);
        if (postRorState.memoryFault || postRorState.writeCount != 1 ||
            postRorState.cycles != 1u ||
            postRorState.r[0] != postRorBase + 4u ||
            bytePage[postRorBase & 0xFFFu] != 0xD7u)
            return false;
    }
    if (bytePage[postRorBase & 0xFFFu] != postRorBefore)
        return false;

    stage = "literal load";
    // Gate LDR literal with an explicit guest PC+8 base.
    const uint32_t literalPc = 0x02000000u;
    uint8_t *literalPage = memory->getDirectReadPage(0, literalPc + 8u);
    if (!literalPage)
        return false;
    uint32_t literalOffset = (literalPc + 8u) & 0xFFFu;
    uint32_t literalExpected = static_cast<uint32_t>(literalPage[literalOffset]) |
        (static_cast<uint32_t>(literalPage[literalOffset + 1]) << 8) |
        (static_cast<uint32_t>(literalPage[literalOffset + 2]) << 16) |
        (static_cast<uint32_t>(literalPage[literalOffset + 3]) << 24);
    uint32_t *literalCode = cache.reserveWords(32);
    if (!literalCode)
        return false;
    size_t literalWords = emitArmLiteralLoadInstruction(0xE59F1000u,
        literalPc, literalCode);
    if (!literalWords)
        return false;
    literalCode[literalWords++] = R5900::jr(R5900::R_RA);
    literalCode[literalWords++] = R5900::nop();
    cache.commitWords(literalWords);
    cache.syncExecutable(literalCode, literalCode + literalWords);
    ArmAluState literalState = {};
    literalState.r[1] = 0xFFFFFFFFu;
    literalState.memory = memory;
    typedef void (*ArmLiteralFunction)(ArmAluState *);
    ArmLiteralFunction literalFunction =
        reinterpret_cast<ArmLiteralFunction>(literalCode);
    literalFunction(&literalState);
    if (literalState.memoryFault || literalState.r[1] != literalExpected)
        return false;

    // Gate the direct ARM7 literal path with native load timing.
    uint8_t *arm7LiteralPage =
        memory->getDirectReadPage(1, literalPc + 8u);
    if (!arm7LiteralPage)
        return false;
    uint32_t arm7LiteralExpected =
        static_cast<uint32_t>(arm7LiteralPage[literalOffset]) |
        (static_cast<uint32_t>(arm7LiteralPage[literalOffset + 1]) << 8) |
        (static_cast<uint32_t>(arm7LiteralPage[literalOffset + 2]) << 16) |
        (static_cast<uint32_t>(arm7LiteralPage[literalOffset + 3]) << 24);
    uint32_t *arm7LiteralCode = cache.reserveWords(64);
    if (!arm7LiteralCode)
        return false;
    size_t arm7LiteralWords = emitArmLiteralLoadDirectInstruction(
        0x059F1000u, literalPc, arm7LiteralCode, memory,
        false, false, false, 1); // LDR.EQ r1,[pc]
    if (!arm7LiteralWords)
        return false;
    arm7LiteralCode[arm7LiteralWords++] = R5900::jr(R5900::R_RA);
    arm7LiteralCode[arm7LiteralWords++] = R5900::nop();
    cache.commitWords(arm7LiteralWords);
    cache.syncExecutable(arm7LiteralCode,
        arm7LiteralCode + arm7LiteralWords);
    ArmLiteralFunction arm7LiteralFunction =
        reinterpret_cast<ArmLiteralFunction>(arm7LiteralCode);
    {
        ArmAluState notTaken = {};
        notTaken.r[1] = 0xCAFEBABEu;
        notTaken.cpsr = 0x00000013u;
        notTaken.memory = memory;
        notTaken.cpuId = 1;
        arm7LiteralFunction(&notTaken);
        if (notTaken.memoryFault ||
            notTaken.r[1] != 0xCAFEBABEu ||
            notTaken.cycles != 1u)
            return false;
    }
    {
        ArmAluState taken = {};
        taken.r[1] = 0xCAFEBABEu;
        taken.cpsr = 0x40000013u;
        taken.memory = memory;
        taken.cpuId = 1;
        arm7LiteralFunction(&taken);
        if (taken.memoryFault ||
            taken.r[1] != arm7LiteralExpected ||
            taken.cycles != 3u)
            return false;
    }

    // Gate the hot single-register LDMIA/STMIA form on a direct ARM9 page.
    uint32_t *blockLoadCode = cache.reserveWords(32);
    if (!blockLoadCode)
        return false;
    size_t blockLoadWords = emitArmSingleBlockTransferInstruction(
        0xE8B00002u, blockLoadCode); // LDMIA r0!,{r1}
    if (!blockLoadWords)
        return false;
    blockLoadCode[blockLoadWords++] = R5900::jr(R5900::R_RA);
    blockLoadCode[blockLoadWords++] = R5900::nop();
    cache.commitWords(blockLoadWords);
    cache.syncExecutable(blockLoadCode, blockLoadCode + blockLoadWords);

    ArmAluState blockLoadState = {};
    blockLoadState.r[0] = 0x02000000u;
    blockLoadState.r[1] = 0xFFFFFFFFu;
    blockLoadState.memory = memory;
    typedef void (*ArmBlockTransferFunction)(ArmAluState *);
    ArmBlockTransferFunction blockLoadFunction =
        reinterpret_cast<ArmBlockTransferFunction>(blockLoadCode);
    blockLoadFunction(&blockLoadState);
    uint8_t *blockLoadPage = memory->getDirectReadPage(0, 0x02000000u);
    if (!blockLoadPage)
        return false;
    uint32_t blockExpected = static_cast<uint32_t>(blockLoadPage[0]) |
        (static_cast<uint32_t>(blockLoadPage[1]) << 8) |
        (static_cast<uint32_t>(blockLoadPage[2]) << 16) |
        (static_cast<uint32_t>(blockLoadPage[3]) << 24);
    if (blockLoadState.memoryFault || blockLoadState.r[1] != blockExpected ||
        blockLoadState.r[0] != 0x02000004u)
        return false;

    // Gate the same safe one-register IA subset with ARM7-native timing:
    // LDMIA=3 cycles, STMIA=2 cycles, including +4 writeback.
    const uint32_t arm7BlockLoadAddress = 0x02000000u;
    const uint32_t arm7BlockStoreAddress = 0x02000020u;
    uint8_t *arm7BlockLoadPage =
        memory->getDirectReadPage(1, arm7BlockLoadAddress);
    uint8_t *arm7BlockStorePage =
        memory->getDirectWritePage(1, arm7BlockStoreAddress);
    if (!arm7BlockLoadPage || !arm7BlockStorePage)
        return false;

    uint32_t arm7BlockExpected =
        static_cast<uint32_t>(arm7BlockLoadPage[0]) |
        (static_cast<uint32_t>(arm7BlockLoadPage[1]) << 8) |
        (static_cast<uint32_t>(arm7BlockLoadPage[2]) << 16) |
        (static_cast<uint32_t>(arm7BlockLoadPage[3]) << 24);

    uint32_t *arm7BlockLoadCode = cache.reserveWords(160);
    if (!arm7BlockLoadCode)
        return false;
    size_t arm7BlockLoadWords = emitArmSingleBlockTransferFastInstruction(
        0xE8B00002u, arm7BlockLoadCode, false, false,
        -1, 0xEu, false, 1); // LDMIA r0!,{r1}
    if (!arm7BlockLoadWords)
        return false;
    arm7BlockLoadCode[arm7BlockLoadWords++] = R5900::jr(R5900::R_RA);
    arm7BlockLoadCode[arm7BlockLoadWords++] = R5900::nop();
    cache.commitWords(arm7BlockLoadWords);
    cache.syncExecutable(arm7BlockLoadCode,
        arm7BlockLoadCode + arm7BlockLoadWords);

    ArmBlockTransferFunction arm7BlockLoadFunction =
        reinterpret_cast<ArmBlockTransferFunction>(arm7BlockLoadCode);
    {
        ArmAluState state = {};
        state.r[0] = arm7BlockLoadAddress;
        state.r[1] = 0xFFFFFFFFu;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (arm7BlockLoadAddress >> 12) + 1u;
        state.readCachePage = arm7BlockLoadPage;
        arm7BlockLoadFunction(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != arm7BlockLoadAddress + 4u ||
            state.r[1] != arm7BlockExpected)
            return false;
    }

    uint32_t arm7BlockStoreOffset = arm7BlockStoreAddress & 0xFFFu;
    uint32_t arm7BlockStoreBefore =
        static_cast<uint32_t>(arm7BlockStorePage[arm7BlockStoreOffset]) |
        (static_cast<uint32_t>(
            arm7BlockStorePage[arm7BlockStoreOffset + 1]) << 8) |
        (static_cast<uint32_t>(
            arm7BlockStorePage[arm7BlockStoreOffset + 2]) << 16) |
        (static_cast<uint32_t>(
            arm7BlockStorePage[arm7BlockStoreOffset + 3]) << 24);

    uint32_t *arm7BlockStoreCode = cache.reserveWords(192);
    if (!arm7BlockStoreCode)
        return false;
    size_t arm7BlockStoreWords = emitArmSingleBlockTransferFastInstruction(
        0xE8A00002u, arm7BlockStoreCode, false, false,
        -1, 0xEu, false, 1); // STMIA r0!,{r1}
    if (!arm7BlockStoreWords)
        return false;
    arm7BlockStoreCode[arm7BlockStoreWords++] = R5900::jr(R5900::R_RA);
    arm7BlockStoreCode[arm7BlockStoreWords++] = R5900::nop();
    cache.commitWords(arm7BlockStoreWords);
    cache.syncExecutable(arm7BlockStoreCode,
        arm7BlockStoreCode + arm7BlockStoreWords);

    ArmBlockTransferFunction arm7BlockStoreFunction =
        reinterpret_cast<ArmBlockTransferFunction>(arm7BlockStoreCode);
    {
        ArmAluState state = {};
        state.r[0] = arm7BlockStoreAddress;
        state.r[1] = 0x2468ACE0u;
        state.memory = memory;
        state.cpuId = 1;
        state.writeCacheTag = (arm7BlockStoreAddress >> 12) + 1u;
        state.writeCachePage = arm7BlockStorePage;
        ArmMemoryWriteGuard writes(&state);
        arm7BlockStoreFunction(&state);

        uint32_t stored =
            static_cast<uint32_t>(
                arm7BlockStorePage[arm7BlockStoreOffset]) |
            (static_cast<uint32_t>(
                arm7BlockStorePage[arm7BlockStoreOffset + 1]) << 8) |
            (static_cast<uint32_t>(
                arm7BlockStorePage[arm7BlockStoreOffset + 2]) << 16) |
            (static_cast<uint32_t>(
                arm7BlockStorePage[arm7BlockStoreOffset + 3]) << 24);
        if (state.memoryFault || state.writeCount != 1 ||
            state.cycles != 2u ||
            state.r[0] != arm7BlockStoreAddress + 4u ||
            stored != 0x2468ACE0u)
            return false;
    }

    uint32_t arm7BlockStoreRestored =
        static_cast<uint32_t>(arm7BlockStorePage[arm7BlockStoreOffset]) |
        (static_cast<uint32_t>(
            arm7BlockStorePage[arm7BlockStoreOffset + 1]) << 8) |
        (static_cast<uint32_t>(
            arm7BlockStorePage[arm7BlockStoreOffset + 2]) << 16) |
        (static_cast<uint32_t>(
            arm7BlockStorePage[arm7BlockStoreOffset + 3]) << 24);
    if (arm7BlockStoreRestored != arm7BlockStoreBefore)
        return false;

    stage = "inline multi-register transfer";
    // Gate the new 2-4 register inline block-transfer path independently of
    // the portable helper. LDMIA {r1,r2} checks ascending register order and
    // IA writeback; STMDB {r1-r4} checks DB address order, native ARM9/ARM7
    // timing and transactional rollback.
    const uint32_t multiLoadAddress = 0x02000040u;
    uint8_t *multiLoadPage = memory->getDirectReadPage(0, multiLoadAddress);
    uint8_t *arm7MultiLoadPage =
        memory->getDirectReadPage(1, multiLoadAddress);
    if (!multiLoadPage || !arm7MultiLoadPage)
        return false;

    auto readWordAt = [](uint8_t *page, uint32_t address)
    {
        uint32_t offset = address & 0xFFFu;
        return static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);
    };

    uint32_t expectedLoad0 = readWordAt(multiLoadPage, multiLoadAddress);
    uint32_t expectedLoad1 = readWordAt(multiLoadPage, multiLoadAddress + 4u);
    uint32_t arm7ExpectedLoad0 =
        readWordAt(arm7MultiLoadPage, multiLoadAddress);
    uint32_t arm7ExpectedLoad1 =
        readWordAt(arm7MultiLoadPage, multiLoadAddress + 4u);

    uint32_t *multiLoadCode = cache.reserveWords(192);
    if (!multiLoadCode)
        return false;
    size_t multiLoadWords = emitArmMultiBlockTransferInstruction(
        0xE8B00006u, multiLoadCode, false, false, 0);
        // LDMIA r0!,{r1,r2}
    if (!multiLoadWords)
        return false;
    multiLoadCode[multiLoadWords++] = R5900::jr(R5900::R_RA);
    multiLoadCode[multiLoadWords++] = R5900::nop();
    cache.commitWords(multiLoadWords);
    cache.syncExecutable(multiLoadCode, multiLoadCode + multiLoadWords);
    ArmBlockTransferFunction multiLoadFunction =
        reinterpret_cast<ArmBlockTransferFunction>(multiLoadCode);

    {
        ArmAluState state = {};
        state.r[0] = multiLoadAddress;
        state.memory = memory;
        state.readCacheTag = (multiLoadAddress >> 12) + 1u;
        state.readCachePage = multiLoadPage;
        multiLoadFunction(&state);
        if (state.memoryFault || state.cycles != 2u ||
            state.r[0] != multiLoadAddress + 8u ||
            state.r[1] != expectedLoad0 || state.r[2] != expectedLoad1)
            return false;
    }

    uint32_t *arm7MultiLoadCode = cache.reserveWords(192);
    if (!arm7MultiLoadCode)
        return false;
    size_t arm7MultiLoadWords = emitArmMultiBlockTransferInstruction(
        0xE8B00006u, arm7MultiLoadCode, false, false, 1);
    if (!arm7MultiLoadWords)
        return false;
    arm7MultiLoadCode[arm7MultiLoadWords++] = R5900::jr(R5900::R_RA);
    arm7MultiLoadCode[arm7MultiLoadWords++] = R5900::nop();
    cache.commitWords(arm7MultiLoadWords);
    cache.syncExecutable(arm7MultiLoadCode,
        arm7MultiLoadCode + arm7MultiLoadWords);
    ArmBlockTransferFunction arm7MultiLoadFunction =
        reinterpret_cast<ArmBlockTransferFunction>(arm7MultiLoadCode);

    {
        ArmAluState state = {};
        state.r[0] = multiLoadAddress;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (multiLoadAddress >> 12) + 1u;
        state.readCachePage = arm7MultiLoadPage;
        arm7MultiLoadFunction(&state);
        if (state.memoryFault || state.cycles != 4u ||
            state.r[0] != multiLoadAddress + 8u ||
            state.r[1] != arm7ExpectedLoad0 ||
            state.r[2] != arm7ExpectedLoad1)
            return false;
    }

    const uint32_t multiStoreStart = 0x02000080u;
    const uint32_t multiStoreBase = multiStoreStart + 16u;
    uint8_t *multiStorePage =
        memory->getDirectWritePage(0, multiStoreStart);
    uint8_t *arm7MultiStorePage =
        memory->getDirectWritePage(1, multiStoreStart);
    if (!multiStorePage || !arm7MultiStorePage)
        return false;

    uint32_t multiStoreBefore[4] = {};
    uint32_t arm7MultiStoreBefore[4] = {};
    for (uint32_t i = 0; i < 4; i++)
    {
        multiStoreBefore[i] =
            readWordAt(multiStorePage, multiStoreStart + i * 4u);
        arm7MultiStoreBefore[i] =
            readWordAt(arm7MultiStorePage, multiStoreStart + i * 4u);
    }

    uint32_t *multiStoreCode = cache.reserveWords(320);
    if (!multiStoreCode)
        return false;
    size_t multiStoreWords = emitArmMultiBlockTransferInstruction(
        0xE920001Eu, multiStoreCode, false, false, 0);
        // STMDB r0!,{r1-r4}
    if (!multiStoreWords)
        return false;
    multiStoreCode[multiStoreWords++] = R5900::jr(R5900::R_RA);
    multiStoreCode[multiStoreWords++] = R5900::nop();
    cache.commitWords(multiStoreWords);
    cache.syncExecutable(multiStoreCode, multiStoreCode + multiStoreWords);
    ArmBlockTransferFunction multiStoreFunction =
        reinterpret_cast<ArmBlockTransferFunction>(multiStoreCode);

    {
        ArmAluState state = {};
        state.r[0] = multiStoreBase;
        state.r[1] = 0x11111111u;
        state.r[2] = 0x22222222u;
        state.r[3] = 0x33333333u;
        state.r[4] = 0x44444444u;
        state.memory = memory;
        state.writeCacheTag = (multiStoreStart >> 12) + 1u;
        state.writeCachePage = multiStorePage;
        ArmMemoryWriteGuard writes(&state);
        multiStoreFunction(&state);
        if (state.memoryFault || state.writeCount != 4 ||
            state.cycles != 4u || state.r[0] != multiStoreStart)
            return false;
        for (uint32_t i = 0; i < 4; i++)
        {
            if (readWordAt(multiStorePage, multiStoreStart + i * 4u) !=
                0x11111111u * (i + 1u))
                return false;
        }
    }
    for (uint32_t i = 0; i < 4; i++)
    {
        if (readWordAt(multiStorePage, multiStoreStart + i * 4u) !=
            multiStoreBefore[i])
            return false;
    }

    uint32_t *arm7MultiStoreCode = cache.reserveWords(320);
    if (!arm7MultiStoreCode)
        return false;
    size_t arm7MultiStoreWords = emitArmMultiBlockTransferInstruction(
        0xE920001Eu, arm7MultiStoreCode, false, false, 1);
    if (!arm7MultiStoreWords)
        return false;
    arm7MultiStoreCode[arm7MultiStoreWords++] = R5900::jr(R5900::R_RA);
    arm7MultiStoreCode[arm7MultiStoreWords++] = R5900::nop();
    cache.commitWords(arm7MultiStoreWords);
    cache.syncExecutable(arm7MultiStoreCode,
        arm7MultiStoreCode + arm7MultiStoreWords);
    ArmBlockTransferFunction arm7MultiStoreFunction =
        reinterpret_cast<ArmBlockTransferFunction>(arm7MultiStoreCode);

    {
        ArmAluState state = {};
        state.r[0] = multiStoreBase;
        state.r[1] = 0x11111111u;
        state.r[2] = 0x22222222u;
        state.r[3] = 0x33333333u;
        state.r[4] = 0x44444444u;
        state.memory = memory;
        state.cpuId = 1;
        state.writeCacheTag = (multiStoreStart >> 12) + 1u;
        state.writeCachePage = arm7MultiStorePage;
        ArmMemoryWriteGuard writes(&state);
        arm7MultiStoreFunction(&state);
        if (state.memoryFault || state.writeCount != 4 ||
            state.cycles != 5u || state.r[0] != multiStoreStart)
            return false;
        for (uint32_t i = 0; i < 4; i++)
        {
            if (readWordAt(arm7MultiStorePage,
                multiStoreStart + i * 4u) != 0x11111111u * (i + 1u))
                return false;
        }
    }
    for (uint32_t i = 0; i < 4; i++)
    {
        if (readWordAt(arm7MultiStorePage, multiStoreStart + i * 4u) !=
            arm7MultiStoreBefore[i])
            return false;
    }

    // Gate the real hot prologue observed in PROFILE:
    // STMDB sp!,{r4-r10,lr} (E92D47F0). This proves the widened 2-14 register
    // subset, journal capacity, DB ordering and native ARM9/ARM7 timing.
    const uint32_t largeStoreBase = 0x02000100u;
    const uint32_t largeStoreStart = largeStoreBase - 32u;
    uint8_t *largeStorePage =
        memory->getDirectWritePage(0, largeStoreStart);
    uint8_t *arm7LargeStorePage =
        memory->getDirectWritePage(1, largeStoreStart);
    if (!largeStorePage || !arm7LargeStorePage)
        return false;

    uint32_t largeBefore[8] = {};
    uint32_t arm7LargeBefore[8] = {};
    for (uint32_t i = 0; i < 8; i++)
    {
        largeBefore[i] =
            readWordAt(largeStorePage, largeStoreStart + i * 4u);
        arm7LargeBefore[i] =
            readWordAt(arm7LargeStorePage, largeStoreStart + i * 4u);
    }

    auto seedLargeStoreState = [&](ArmAluState &state, bool arm7)
    {
        state.r[13] = largeStoreBase;
        for (uint32_t reg = 4; reg <= 10; reg++)
            state.r[reg] = 0xA0000000u | reg;
        state.r[14] = 0xEEEEEEEEu;
        state.memory = memory;
        state.cpuId = arm7 ? 1u : 0u;
        state.writeCacheTag = (largeStoreStart >> 12) + 1u;
        state.writeCachePage = arm7 ? arm7LargeStorePage : largeStorePage;
    };

    uint32_t *largeStoreCode = cache.reserveWords(512);
    if (!largeStoreCode)
        return false;
    size_t largeStoreWords = emitArmMultiBlockTransferInstruction(
        0xE92D47F0u, largeStoreCode, false, false, 0);
    if (!largeStoreWords)
        return false;
    largeStoreCode[largeStoreWords++] = R5900::jr(R5900::R_RA);
    largeStoreCode[largeStoreWords++] = R5900::nop();
    cache.commitWords(largeStoreWords);
    cache.syncExecutable(largeStoreCode,
        largeStoreCode + largeStoreWords);
    ArmBlockTransferFunction largeStoreFunction =
        reinterpret_cast<ArmBlockTransferFunction>(largeStoreCode);

    {
        ArmAluState state = {};
        seedLargeStoreState(state, false);
        ArmMemoryWriteGuard writes(&state);
        largeStoreFunction(&state);
        if (state.memoryFault || state.writeCount != 8 ||
            state.cycles != 8u || state.r[13] != largeStoreStart)
            return false;
        for (uint32_t i = 0; i < 7; i++)
        {
            if (readWordAt(largeStorePage,
                largeStoreStart + i * 4u) != (0xA0000000u | (i + 4u)))
                return false;
        }
        if (readWordAt(largeStorePage, largeStoreStart + 28u) !=
            0xEEEEEEEEu)
            return false;
    }
    for (uint32_t i = 0; i < 8; i++)
    {
        if (readWordAt(largeStorePage, largeStoreStart + i * 4u) !=
            largeBefore[i])
            return false;
    }

    uint32_t *arm7LargeStoreCode = cache.reserveWords(512);
    if (!arm7LargeStoreCode)
        return false;
    size_t arm7LargeStoreWords = emitArmMultiBlockTransferInstruction(
        0xE92D47F0u, arm7LargeStoreCode, false, false, 1);
    if (!arm7LargeStoreWords)
        return false;
    arm7LargeStoreCode[arm7LargeStoreWords++] = R5900::jr(R5900::R_RA);
    arm7LargeStoreCode[arm7LargeStoreWords++] = R5900::nop();
    cache.commitWords(arm7LargeStoreWords);
    cache.syncExecutable(arm7LargeStoreCode,
        arm7LargeStoreCode + arm7LargeStoreWords);
    ArmBlockTransferFunction arm7LargeStoreFunction =
        reinterpret_cast<ArmBlockTransferFunction>(arm7LargeStoreCode);

    {
        ArmAluState state = {};
        seedLargeStoreState(state, true);
        ArmMemoryWriteGuard writes(&state);
        arm7LargeStoreFunction(&state);
        if (state.memoryFault || state.writeCount != 8 ||
            state.cycles != 9u || state.r[13] != largeStoreStart)
            return false;
        for (uint32_t i = 0; i < 7; i++)
        {
            if (readWordAt(arm7LargeStorePage,
                largeStoreStart + i * 4u) != (0xA0000000u | (i + 4u)))
                return false;
        }
        if (readWordAt(arm7LargeStorePage, largeStoreStart + 28u) !=
            0xEEEEEEEEu)
            return false;
    }
    for (uint32_t i = 0; i < 8; i++)
    {
        if (readWordAt(arm7LargeStorePage, largeStoreStart + i * 4u) !=
            arm7LargeBefore[i])
            return false;
    }

    // Gate the real hot copy-loop pair seen in PROFILE logs:
    //   LDMIA.LT r0!,{r2}
    //   STMIA.LT r1!,{r2}
    // The second instruction reuses both the first instruction's LT result in
    // t7 and its loaded value in t2. Test taken and not-taken paths, including
    // transactional rollback of the destination word.
    const uint32_t conditionalLoadAddress = 0x02000000u;
    const uint32_t conditionalStoreAddress = 0x02000020u;
    uint8_t *conditionalPage =
        memory->getDirectWritePage(0, conditionalStoreAddress);
    if (!conditionalPage ||
        memory->getDirectReadPage(0, conditionalLoadAddress) != conditionalPage)
        return false;

    uint32_t conditionalLoadOffset = conditionalLoadAddress & 0xFFFu;
    uint32_t conditionalStoreOffset = conditionalStoreAddress & 0xFFFu;
    uint32_t conditionalExpected =
        static_cast<uint32_t>(conditionalPage[conditionalLoadOffset]) |
        (static_cast<uint32_t>(conditionalPage[conditionalLoadOffset + 1]) << 8) |
        (static_cast<uint32_t>(conditionalPage[conditionalLoadOffset + 2]) << 16) |
        (static_cast<uint32_t>(conditionalPage[conditionalLoadOffset + 3]) << 24);
    uint32_t conditionalBefore =
        static_cast<uint32_t>(conditionalPage[conditionalStoreOffset]) |
        (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 1]) << 8) |
        (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 2]) << 16) |
        (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 3]) << 24);

    uint32_t *conditionalBlockCode = cache.reserveWords(320);
    if (!conditionalBlockCode)
        return false;
    size_t conditionalBlockWords = emitArmSingleBlockTransferFastInstruction(
        0xB8B00004u, conditionalBlockCode, false, false);
    if (!conditionalBlockWords)
        return false;
    size_t conditionalStoreWords = emitArmSingleBlockTransferFastInstruction(
        0xB8A10004u, conditionalBlockCode + conditionalBlockWords,
        false, false, 2, 0xBu, true);
    if (!conditionalStoreWords)
        return false;
    conditionalBlockWords += conditionalStoreWords;
    conditionalBlockCode[conditionalBlockWords++] = R5900::jr(R5900::R_RA);
    conditionalBlockCode[conditionalBlockWords++] = R5900::nop();
    cache.commitWords(conditionalBlockWords);
    cache.syncExecutable(conditionalBlockCode,
        conditionalBlockCode + conditionalBlockWords);

    typedef void (*ArmConditionalBlockFunction)(ArmAluState *);
    ArmConditionalBlockFunction conditionalBlockFunction =
        reinterpret_cast<ArmConditionalBlockFunction>(conditionalBlockCode);

    {
        ArmAluState conditionalState = {};
        conditionalState.r[0] = conditionalLoadAddress;
        conditionalState.r[1] = conditionalStoreAddress;
        conditionalState.r[2] = 0xDEADBEEFu;
        conditionalState.cpsr = 0x80000013u; // LT: N != V
        conditionalState.memory = memory;
        conditionalState.readCacheTag = (conditionalLoadAddress >> 12) + 1u;
        conditionalState.readCachePage = conditionalPage;
        conditionalState.writeCacheTag = (conditionalStoreAddress >> 12) + 1u;
        conditionalState.writeCachePage = conditionalPage;

        ArmMemoryWriteGuard conditionalWrites(&conditionalState);
        conditionalBlockFunction(&conditionalState);

        uint32_t stored =
            static_cast<uint32_t>(conditionalPage[conditionalStoreOffset]) |
            (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 1]) << 8) |
            (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 2]) << 16) |
            (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 3]) << 24);
        if (conditionalState.memoryFault || conditionalState.writeCount != 1 ||
            conditionalState.cycles != 4u ||
            conditionalState.r[0] != conditionalLoadAddress + 4u ||
            conditionalState.r[1] != conditionalStoreAddress + 4u ||
            conditionalState.r[2] != conditionalExpected ||
            stored != conditionalExpected)
            return false;
    }

    uint32_t conditionalRestored =
        static_cast<uint32_t>(conditionalPage[conditionalStoreOffset]) |
        (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 1]) << 8) |
        (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 2]) << 16) |
        (static_cast<uint32_t>(conditionalPage[conditionalStoreOffset + 3]) << 24);
    if (conditionalRestored != conditionalBefore)
        return false;

    {
        ArmAluState conditionalState = {};
        conditionalState.r[0] = conditionalLoadAddress;
        conditionalState.r[1] = conditionalStoreAddress;
        conditionalState.r[2] = 0xCAFEBABEu;
        conditionalState.cpsr = 0x00000013u; // GE: LT condition fails
        conditionalState.memory = memory;
        conditionalState.readCacheTag = (conditionalLoadAddress >> 12) + 1u;
        conditionalState.readCachePage = conditionalPage;
        conditionalState.writeCacheTag = (conditionalStoreAddress >> 12) + 1u;
        conditionalState.writeCachePage = conditionalPage;

        conditionalBlockFunction(&conditionalState);
        if (conditionalState.memoryFault || conditionalState.writeCount != 0 ||
            conditionalState.cycles != 2u ||
            conditionalState.r[0] != conditionalLoadAddress ||
            conditionalState.r[1] != conditionalStoreAddress ||
            conditionalState.r[2] != 0xCAFEBABEu)
            return false;
    }

    stage = "ARM BX and BLX";
    // Gate BX, including ARM<->THUMB state selection, through generated code.
    uint32_t *bxCode = cache.reserveWords(32);
    if (!bxCode)
        return false;
    size_t bxWords = emitArmBranchExchangeInstruction(0xE12FFF1Eu,
        bxCode); // BX lr
    if (!bxWords)
        return false;
    bxCode[bxWords++] = R5900::jr(R5900::R_RA);
    bxCode[bxWords++] = R5900::nop();
    cache.commitWords(bxWords);
    cache.syncExecutable(bxCode, bxCode + bxWords);

    ArmAluState bxState = {};
    bxState.r[14] = 0x02000101u;
    bxState.cpsr = 0x00000013u;
    bxState.nextPc = 0x02000004u;
    typedef void (*ArmBxFunction)(ArmAluState *);
    ArmBxFunction bxFunction = reinterpret_cast<ArmBxFunction>(bxCode);
    bxFunction(&bxState);
    if (bxState.nextPc != 0x02000100u || !(bxState.cpsr & BIT(5)))
        return false;

    // Gate ARM9 BLX register through the direct emitter too. Use BLX lr so
    // target capture must happen before the generated code overwrites LR.
    {
        constexpr uint32_t blxPc = 0x02001000u;
        uint32_t *blxCode = cache.reserveWords(48);
        if (!blxCode)
            return false;
        size_t blxWords = emitArmBranchExchangeDirectInstruction(
            0xE12FFF3Eu, blxPc, blxCode, false, false, 0);
        if (!blxWords)
            return false;
        blxCode[blxWords++] = R5900::jr(R5900::R_RA);
        blxCode[blxWords++] = R5900::nop();
        cache.commitWords(blxWords);
        cache.syncExecutable(blxCode, blxCode + blxWords);

        ArmAluState blxState = {};
        blxState.r[14] = 0x02002001u;
        blxState.cpsr = 0x00000013u;
        blxState.nextPc = blxPc + 4u;
        typedef void (*ArmBlxFunction)(ArmAluState *);
        ArmBlxFunction blxFunction =
            reinterpret_cast<ArmBlxFunction>(blxCode);
        blxFunction(&blxState);
        if (blxState.r[14] != blxPc + 4u ||
            blxState.nextPc != 0x02002000u ||
            !(blxState.cpsr & BIT(5)) ||
            blxState.cycles != 3u)
            return false;

        // The ARM7 target rejects BLX register even though BX shares the
        // common decoder/emitter.
        uint32_t rejected[16] = {};
        if (emitArmBranchExchangeDirectInstruction(
            0xE12FFF34u, blxPc, rejected, false, false, 1) != 0)
            return false;
    }

    // Exercise the non-leaf helper ABI and a real direct ARM9 page before any
    // live block may contain LDRH. This is read-only and therefore invisible
    // to the emulated guest.
    const uint32_t loadAddress = 0x02000000u;
    uint8_t *loadPage = memory->getDirectReadPage(0, loadAddress);
    if (!loadPage)
        return false;
    uint16_t expectedHalfword = static_cast<uint16_t>(loadPage[0] |
        (static_cast<uint16_t>(loadPage[1]) << 8));

    uint32_t *loadCode = cache.reserveWords(32);
    if (!loadCode)
        return false;
    size_t loadWords = emitArmHalfwordTransferInstruction(0xE1D010B0u,
        loadCode); // LDRH r1,[r0]
    if (!loadWords)
        return false;
    loadCode[loadWords++] = R5900::jr(R5900::R_RA);
    loadCode[loadWords++] = R5900::nop();
    cache.commitWords(loadWords);
    cache.syncExecutable(loadCode, loadCode + loadWords);

    ArmAluState loadState = {};
    loadState.r[0] = loadAddress;
    loadState.r[1] = 0xFFFFFFFFu;
    loadState.memory = memory;
    typedef void (*ArmLoadFunction)(ArmAluState *);
    ArmLoadFunction loadFunction = reinterpret_cast<ArmLoadFunction>(loadCode);
    loadFunction(&loadState);
    if (loadState.memoryFault || loadState.r[1] != expectedHalfword)
        return false;

    const uint32_t storeAddress = loadAddress + 2u;
    uint16_t beforeStore = static_cast<uint16_t>(loadPage[2] |
        (static_cast<uint16_t>(loadPage[3]) << 8));
    uint32_t *storeCode = cache.reserveWords(32);
    if (!storeCode)
        return false;
    size_t storeWords = emitArmHalfwordTransferInstruction(0xE1C010B0u,
        storeCode); // STRH r1,[r0]
    if (!storeWords)
        return false;
    storeCode[storeWords++] = R5900::jr(R5900::R_RA);
    storeCode[storeWords++] = R5900::nop();
    cache.commitWords(storeWords);
    cache.syncExecutable(storeCode, storeCode + storeWords);

    {
        ArmAluState storeState = {};
        storeState.r[0] = storeAddress;
        storeState.r[1] = 0xA55Au;
        storeState.memory = memory;
        ArmMemoryWriteGuard storeWrites(&storeState);
        ArmLoadFunction storeFunction =
            reinterpret_cast<ArmLoadFunction>(storeCode);
        storeFunction(&storeState);
        if (storeState.memoryFault || storeState.writeCount != 1 ||
            loadPage[2] != 0x5Au || loadPage[3] != 0xA5u)
            return false;
    }
    if (loadPage[2] != static_cast<uint8_t>(beforeStore) ||
        loadPage[3] != static_cast<uint8_t>(beforeStore >> 8))
        return false;

    stage = "direct word transfer";
    // Gate ordinary 32-bit LDR/STR through the same direct-page helper ABI.
    uint32_t expectedWord = static_cast<uint32_t>(loadPage[0]) |
        (static_cast<uint32_t>(loadPage[1]) << 8) |
        (static_cast<uint32_t>(loadPage[2]) << 16) |
        (static_cast<uint32_t>(loadPage[3]) << 24);
    uint32_t *wordLoadCode = cache.reserveWords(32);
    if (!wordLoadCode)
        return false;
    size_t wordLoadWords = emitArmSingleTransferInstruction(0xE5901000u,
        wordLoadCode); // LDR r1,[r0]
    if (!wordLoadWords)
        return false;
    wordLoadCode[wordLoadWords++] = R5900::jr(R5900::R_RA);
    wordLoadCode[wordLoadWords++] = R5900::nop();
    cache.commitWords(wordLoadWords);
    cache.syncExecutable(wordLoadCode, wordLoadCode + wordLoadWords);

    ArmAluState wordLoadState = {};
    wordLoadState.r[0] = loadAddress;
    wordLoadState.r[1] = 0xFFFFFFFFu;
    wordLoadState.memory = memory;
    ArmLoadFunction wordLoadFunction =
        reinterpret_cast<ArmLoadFunction>(wordLoadCode);
    wordLoadFunction(&wordLoadState);
    if (wordLoadState.memoryFault || wordLoadState.r[1] != expectedWord)
        return false;

    // Gate ARM7-native timing on the exact cached LDR emitter used by the
    // guarded backend. Conditional failure costs one cycle; a taken aligned
    // direct word load costs three.
    uint8_t *arm7LoadPage = memory->getDirectReadPage(1, loadAddress);
    if (!arm7LoadPage)
        return false;
    uint32_t arm7ExpectedWord = static_cast<uint32_t>(arm7LoadPage[0]) |
        (static_cast<uint32_t>(arm7LoadPage[1]) << 8) |
        (static_cast<uint32_t>(arm7LoadPage[2]) << 16) |
        (static_cast<uint32_t>(arm7LoadPage[3]) << 24);

    uint32_t *arm7WordLoadCode = cache.reserveWords(96);
    if (!arm7WordLoadCode)
        return false;
    size_t arm7WordLoadWords = emitArmWordLoadCachedInstruction(
        0x05901000u, arm7WordLoadCode, false, false, false, 1);
        // LDR.EQ r1,[r0]
    if (!arm7WordLoadWords)
        return false;
    arm7WordLoadCode[arm7WordLoadWords++] = R5900::jr(R5900::R_RA);
    arm7WordLoadCode[arm7WordLoadWords++] = R5900::nop();
    cache.commitWords(arm7WordLoadWords);
    cache.syncExecutable(arm7WordLoadCode,
        arm7WordLoadCode + arm7WordLoadWords);

    ArmLoadFunction arm7WordLoadFunction =
        reinterpret_cast<ArmLoadFunction>(arm7WordLoadCode);
    {
        ArmAluState arm7NotTaken = {};
        arm7NotTaken.r[0] = loadAddress;
        arm7NotTaken.r[1] = 0xCAFEBABEu;
        arm7NotTaken.cpsr = 0x00000013u; // Z clear
        arm7NotTaken.memory = memory;
        arm7NotTaken.cpuId = 1;
        arm7NotTaken.readCacheTag = (loadAddress >> 12) + 1u;
        arm7NotTaken.readCachePage = arm7LoadPage;
        arm7WordLoadFunction(&arm7NotTaken);
        if (arm7NotTaken.memoryFault ||
            arm7NotTaken.r[1] != 0xCAFEBABEu ||
            arm7NotTaken.cycles != 1u)
            return false;
    }
    {
        ArmAluState arm7Taken = {};
        arm7Taken.r[0] = loadAddress;
        arm7Taken.r[1] = 0xCAFEBABEu;
        arm7Taken.cpsr = 0x40000013u; // Z set
        arm7Taken.memory = memory;
        arm7Taken.cpuId = 1;
        arm7Taken.readCacheTag = (loadAddress >> 12) + 1u;
        arm7Taken.readCachePage = arm7LoadPage;
        arm7WordLoadFunction(&arm7Taken);
        if (arm7Taken.memoryFault ||
            arm7Taken.r[1] != arm7ExpectedWord ||
            arm7Taken.cycles != 3u)
            return false;
    }

    uint32_t beforeWordStore = expectedWord;
    uint32_t *wordStoreCode = cache.reserveWords(32);
    if (!wordStoreCode)
        return false;
    size_t wordStoreWords = emitArmSingleTransferInstruction(0xE5801000u,
        wordStoreCode); // STR r1,[r0]
    if (!wordStoreWords)
        return false;
    wordStoreCode[wordStoreWords++] = R5900::jr(R5900::R_RA);
    wordStoreCode[wordStoreWords++] = R5900::nop();
    cache.commitWords(wordStoreWords);
    cache.syncExecutable(wordStoreCode, wordStoreCode + wordStoreWords);

    {
        ArmAluState wordStoreState = {};
        wordStoreState.r[0] = loadAddress;
        wordStoreState.r[1] = 0x89ABCDEFu;
        wordStoreState.memory = memory;
        ArmMemoryWriteGuard wordStoreWrites(&wordStoreState);
        ArmLoadFunction wordStoreFunction =
            reinterpret_cast<ArmLoadFunction>(wordStoreCode);
        wordStoreFunction(&wordStoreState);
        if (wordStoreState.memoryFault || wordStoreState.writeCount != 1 ||
            loadPage[0] != 0xEFu || loadPage[1] != 0xCDu ||
            loadPage[2] != 0xABu || loadPage[3] != 0x89u)
            return false;
    }
    uint32_t restoredWord = static_cast<uint32_t>(loadPage[0]) |
        (static_cast<uint32_t>(loadPage[1]) << 8) |
        (static_cast<uint32_t>(loadPage[2]) << 16) |
        (static_cast<uint32_t>(loadPage[3]) << 24);
    if (restoredWord != beforeWordStore)
        return false;

    uint8_t *arm7StorePage = memory->getDirectWritePage(1, loadAddress);
    if (!arm7StorePage)
        return false;
    uint32_t arm7StoreBefore = static_cast<uint32_t>(arm7StorePage[0]) |
        (static_cast<uint32_t>(arm7StorePage[1]) << 8) |
        (static_cast<uint32_t>(arm7StorePage[2]) << 16) |
        (static_cast<uint32_t>(arm7StorePage[3]) << 24);

    uint32_t *arm7StoreCode = cache.reserveWords(128);
    if (!arm7StoreCode)
        return false;
    size_t arm7StoreWords = emitArmImmediateStoreFastInstruction(
        0x05801000u, arm7StoreCode, false, false, 1);
        // STR.EQ r1,[r0]
    if (!arm7StoreWords)
        return false;
    arm7StoreCode[arm7StoreWords++] = R5900::jr(R5900::R_RA);
    arm7StoreCode[arm7StoreWords++] = R5900::nop();
    cache.commitWords(arm7StoreWords);
    cache.syncExecutable(arm7StoreCode, arm7StoreCode + arm7StoreWords);

    ArmLoadFunction arm7StoreFunction =
        reinterpret_cast<ArmLoadFunction>(arm7StoreCode);
    {
        ArmAluState notTaken = {};
        notTaken.r[0] = loadAddress;
        notTaken.r[1] = 0x13579BDFu;
        notTaken.cpsr = 0x00000013u; // Z clear
        notTaken.memory = memory;
        notTaken.cpuId = 1;
        notTaken.writeCacheTag = (loadAddress >> 12) + 1u;
        notTaken.writeCachePage = arm7StorePage;
        arm7StoreFunction(&notTaken);
        if (notTaken.memoryFault || notTaken.writeCount != 0 ||
            notTaken.cycles != 1u)
            return false;
    }
    {
        ArmAluState taken = {};
        taken.r[0] = loadAddress;
        taken.r[1] = 0x13579BDFu;
        taken.cpsr = 0x40000013u; // Z set
        taken.memory = memory;
        taken.cpuId = 1;
        taken.writeCacheTag = (loadAddress >> 12) + 1u;
        taken.writeCachePage = arm7StorePage;
        ArmMemoryWriteGuard writes(&taken);
        arm7StoreFunction(&taken);
        if (taken.memoryFault || taken.writeCount != 1 ||
            taken.cycles != 2u ||
            arm7StorePage[0] != 0xDFu || arm7StorePage[1] != 0x9Bu ||
            arm7StorePage[2] != 0x57u || arm7StorePage[3] != 0x13u)
            return false;
    }
    uint32_t arm7StoreRestored =
        static_cast<uint32_t>(arm7StorePage[0]) |
        (static_cast<uint32_t>(arm7StorePage[1]) << 8) |
        (static_cast<uint32_t>(arm7StorePage[2]) << 16) |
        (static_cast<uint32_t>(arm7StorePage[3]) << 24);
    if (arm7StoreRestored != arm7StoreBefore)
        return false;

    // Gate the ARM7 byte-transfer fast paths too. Byte accesses have no
    // alignment ambiguity: taken LDRB=3 cycles, taken STRB=2, failed
    // conditions=1, and stores must roll back exactly.
    const uint32_t arm7ByteAddress = loadAddress + 7u;
    uint8_t *arm7ByteReadPage =
        memory->getDirectReadPage(1, arm7ByteAddress);
    uint8_t *arm7ByteWritePage =
        memory->getDirectWritePage(1, arm7ByteAddress);
    if (!arm7ByteReadPage || !arm7ByteWritePage)
        return false;
    uint32_t arm7ByteOffset = arm7ByteAddress & 0xFFFu;
    uint8_t arm7ExpectedByte = arm7ByteReadPage[arm7ByteOffset];
    uint8_t arm7BeforeByte = arm7ByteWritePage[arm7ByteOffset];

    uint32_t *arm7ByteLoadCode = cache.reserveWords(96);
    if (!arm7ByteLoadCode)
        return false;
    size_t arm7ByteLoadWords = emitArmByteLoadCachedInstruction(
        0x05D01000u, arm7ByteLoadCode, false, false, false, 1);
        // LDRB.EQ r1,[r0]
    if (!arm7ByteLoadWords)
        return false;
    arm7ByteLoadCode[arm7ByteLoadWords++] = R5900::jr(R5900::R_RA);
    arm7ByteLoadCode[arm7ByteLoadWords++] = R5900::nop();
    cache.commitWords(arm7ByteLoadWords);
    cache.syncExecutable(arm7ByteLoadCode,
        arm7ByteLoadCode + arm7ByteLoadWords);

    ArmLoadFunction arm7ByteLoadFunction =
        reinterpret_cast<ArmLoadFunction>(arm7ByteLoadCode);
    {
        ArmAluState notTaken = {};
        notTaken.r[0] = arm7ByteAddress;
        notTaken.r[1] = 0xCAFEBABEu;
        notTaken.cpsr = 0x00000013u;
        notTaken.memory = memory;
        notTaken.cpuId = 1;
        notTaken.readCacheTag = (arm7ByteAddress >> 12) + 1u;
        notTaken.readCachePage = arm7ByteReadPage;
        arm7ByteLoadFunction(&notTaken);
        if (notTaken.memoryFault ||
            notTaken.r[1] != 0xCAFEBABEu ||
            notTaken.cycles != 1u)
            return false;
    }
    {
        ArmAluState taken = {};
        taken.r[0] = arm7ByteAddress;
        taken.r[1] = 0xCAFEBABEu;
        taken.cpsr = 0x40000013u;
        taken.memory = memory;
        taken.cpuId = 1;
        taken.readCacheTag = (arm7ByteAddress >> 12) + 1u;
        taken.readCachePage = arm7ByteReadPage;
        arm7ByteLoadFunction(&taken);
        if (taken.memoryFault ||
            taken.r[1] != arm7ExpectedByte ||
            taken.cycles != 3u)
            return false;
    }

    uint32_t *arm7ByteStoreCode = cache.reserveWords(128);
    if (!arm7ByteStoreCode)
        return false;
    size_t arm7ByteStoreWords = emitArmImmediateStoreFastInstruction(
        0x05C01000u, arm7ByteStoreCode, false, false, 1);
        // STRB.EQ r1,[r0]
    if (!arm7ByteStoreWords)
        return false;
    arm7ByteStoreCode[arm7ByteStoreWords++] = R5900::jr(R5900::R_RA);
    arm7ByteStoreCode[arm7ByteStoreWords++] = R5900::nop();
    cache.commitWords(arm7ByteStoreWords);
    cache.syncExecutable(arm7ByteStoreCode,
        arm7ByteStoreCode + arm7ByteStoreWords);

    ArmLoadFunction arm7ByteStoreFunction =
        reinterpret_cast<ArmLoadFunction>(arm7ByteStoreCode);
    {
        ArmAluState notTaken = {};
        notTaken.r[0] = arm7ByteAddress;
        notTaken.r[1] = 0xA5u;
        notTaken.cpsr = 0x00000013u;
        notTaken.memory = memory;
        notTaken.cpuId = 1;
        notTaken.writeCacheTag = (arm7ByteAddress >> 12) + 1u;
        notTaken.writeCachePage = arm7ByteWritePage;
        arm7ByteStoreFunction(&notTaken);
        if (notTaken.memoryFault || notTaken.writeCount != 0 ||
            notTaken.cycles != 1u)
            return false;
    }
    {
        ArmAluState taken = {};
        taken.r[0] = arm7ByteAddress;
        taken.r[1] = 0xA5u;
        taken.cpsr = 0x40000013u;
        taken.memory = memory;
        taken.cpuId = 1;
        taken.writeCacheTag = (arm7ByteAddress >> 12) + 1u;
        taken.writeCachePage = arm7ByteWritePage;
        ArmMemoryWriteGuard writes(&taken);
        arm7ByteStoreFunction(&taken);
        if (taken.memoryFault || taken.writeCount != 1 ||
            taken.cycles != 2u ||
            arm7ByteWritePage[arm7ByteOffset] != 0xA5u)
            return false;
    }
    if (arm7ByteWritePage[arm7ByteOffset] != arm7BeforeByte)
        return false;

    const uint32_t arm7HalfAddress = (loadAddress + 10u) & ~1u;
    uint8_t *arm7HalfReadPage =
        memory->getDirectReadPage(1, arm7HalfAddress);
    uint8_t *arm7HalfWritePage =
        memory->getDirectWritePage(1, arm7HalfAddress);
    if (!arm7HalfReadPage || !arm7HalfWritePage)
        return false;
    uint32_t arm7HalfOffset = arm7HalfAddress & 0xFFFu;
    if (arm7HalfOffset > 0xFFEu)
        return false;
    uint16_t arm7ExpectedHalf =
        static_cast<uint16_t>(arm7HalfReadPage[arm7HalfOffset]) |
        (static_cast<uint16_t>(arm7HalfReadPage[arm7HalfOffset + 1]) << 8);
    uint16_t arm7BeforeHalf =
        static_cast<uint16_t>(arm7HalfWritePage[arm7HalfOffset]) |
        (static_cast<uint16_t>(arm7HalfWritePage[arm7HalfOffset + 1]) << 8);

    uint32_t *arm7HalfLoadCode = cache.reserveWords(128);
    if (!arm7HalfLoadCode)
        return false;
    size_t arm7HalfLoadWords = emitArmHalfwordLoadCachedInstruction(
        0x01D010B0u, arm7HalfLoadCode, false, false, false, 1);
        // LDRH.EQ r1,[r0]
    if (!arm7HalfLoadWords)
        return false;
    arm7HalfLoadCode[arm7HalfLoadWords++] = R5900::jr(R5900::R_RA);
    arm7HalfLoadCode[arm7HalfLoadWords++] = R5900::nop();
    cache.commitWords(arm7HalfLoadWords);
    cache.syncExecutable(arm7HalfLoadCode,
        arm7HalfLoadCode + arm7HalfLoadWords);

    ArmLoadFunction arm7HalfLoadFunction =
        reinterpret_cast<ArmLoadFunction>(arm7HalfLoadCode);
    {
        ArmAluState notTaken = {};
        notTaken.r[0] = arm7HalfAddress;
        notTaken.r[1] = 0xCAFEBABEu;
        notTaken.cpsr = 0x00000013u;
        notTaken.memory = memory;
        notTaken.cpuId = 1;
        notTaken.readCacheTag = (arm7HalfAddress >> 12) + 1u;
        notTaken.readCachePage = arm7HalfReadPage;
        arm7HalfLoadFunction(&notTaken);
        if (notTaken.memoryFault ||
            notTaken.r[1] != 0xCAFEBABEu ||
            notTaken.cycles != 1u)
            return false;
    }
    {
        ArmAluState taken = {};
        taken.r[0] = arm7HalfAddress;
        taken.r[1] = 0xCAFEBABEu;
        taken.cpsr = 0x40000013u;
        taken.memory = memory;
        taken.cpuId = 1;
        taken.readCacheTag = (arm7HalfAddress >> 12) + 1u;
        taken.readCachePage = arm7HalfReadPage;
        arm7HalfLoadFunction(&taken);
        if (taken.memoryFault ||
            taken.r[1] != arm7ExpectedHalf ||
            taken.cycles != 3u)
            return false;
    }

    uint32_t *arm7HalfStoreCode = cache.reserveWords(160);
    if (!arm7HalfStoreCode)
        return false;
    size_t arm7HalfStoreWords = emitArmImmediateStoreFastInstruction(
        0x01C010B0u, arm7HalfStoreCode, false, false, 1);
        // STRH.EQ r1,[r0]
    if (!arm7HalfStoreWords)
        return false;
    arm7HalfStoreCode[arm7HalfStoreWords++] = R5900::jr(R5900::R_RA);
    arm7HalfStoreCode[arm7HalfStoreWords++] = R5900::nop();
    cache.commitWords(arm7HalfStoreWords);
    cache.syncExecutable(arm7HalfStoreCode,
        arm7HalfStoreCode + arm7HalfStoreWords);

    ArmLoadFunction arm7HalfStoreFunction =
        reinterpret_cast<ArmLoadFunction>(arm7HalfStoreCode);
    {
        ArmAluState notTaken = {};
        notTaken.r[0] = arm7HalfAddress;
        notTaken.r[1] = 0xA55Au;
        notTaken.cpsr = 0x00000013u;
        notTaken.memory = memory;
        notTaken.cpuId = 1;
        notTaken.writeCacheTag = (arm7HalfAddress >> 12) + 1u;
        notTaken.writeCachePage = arm7HalfWritePage;
        arm7HalfStoreFunction(&notTaken);
        if (notTaken.memoryFault || notTaken.writeCount != 0 ||
            notTaken.cycles != 1u)
            return false;
    }
    {
        ArmAluState taken = {};
        taken.r[0] = arm7HalfAddress;
        taken.r[1] = 0xA55Au;
        taken.cpsr = 0x40000013u;
        taken.memory = memory;
        taken.cpuId = 1;
        taken.writeCacheTag = (arm7HalfAddress >> 12) + 1u;
        taken.writeCachePage = arm7HalfWritePage;
        ArmMemoryWriteGuard writes(&taken);
        arm7HalfStoreFunction(&taken);
        uint16_t stored =
            static_cast<uint16_t>(arm7HalfWritePage[arm7HalfOffset]) |
            (static_cast<uint16_t>(
                arm7HalfWritePage[arm7HalfOffset + 1]) << 8);
        if (taken.memoryFault || taken.writeCount != 1 ||
            taken.cycles != 2u || stored != 0xA55Au)
            return false;
    }
    uint16_t arm7HalfRestored =
        static_cast<uint16_t>(arm7HalfWritePage[arm7HalfOffset]) |
        (static_cast<uint16_t>(
            arm7HalfWritePage[arm7HalfOffset + 1]) << 8);
    if (arm7HalfRestored != arm7BeforeHalf)
        return false;

    stage = "signed halfword load";
    // Gate signed extra loads with known negative values. The hot aligned path
    // must use EE LB/LH directly; ARM7 odd LDRSH deliberately faults out of the
    // JIT so the Interpreter keeps its special misaligned semantics.
    {
        const uint32_t signedAddress = (loadAddress + 0x150u) & ~1u;
        ArmAluState seed = {};
        seed.memory = memory;
        seed.cpuId = 1;
        ArmMemoryWriteGuard restoreSignedBytes(&seed);
        if (!writeDirectArm9Byte(&seed, signedAddress + 0u, 0x80u) ||
            !writeDirectArm9Byte(&seed, signedAddress + 1u, 0xFFu) ||
            !writeDirectArm9Byte(&seed, signedAddress + 2u, 0x80u))
            return false;

        uint8_t *page = memory->getDirectReadPage(1, signedAddress);
        if (!page)
            return false;

        uint32_t *signedByteCode = cache.reserveWords(160);
        if (!signedByteCode)
            return false;
        size_t signedByteWords = emitArmHalfwordLoadCachedInstruction(
            0x01D010D0u, signedByteCode, false, false, false, 1);
            // LDRSB.EQ r1,[r0]
        if (!signedByteWords)
            return false;
        signedByteCode[signedByteWords++] = R5900::jr(R5900::R_RA);
        signedByteCode[signedByteWords++] = R5900::nop();
        cache.commitWords(signedByteWords);
        cache.syncExecutable(signedByteCode,
            signedByteCode + signedByteWords);
        ArmLoadFunction signedByteFunction =
            reinterpret_cast<ArmLoadFunction>(signedByteCode);

        {
            ArmAluState notTaken = {};
            notTaken.r[0] = signedAddress;
            notTaken.r[1] = 0xCAFEBABEu;
            notTaken.cpsr = 0x00000013u; // Z clear
            notTaken.memory = memory;
            notTaken.cpuId = 1;
            notTaken.readCacheTag = (signedAddress >> 12) + 1u;
            notTaken.readCachePage = page;
            signedByteFunction(&notTaken);
            if (notTaken.memoryFault ||
                notTaken.r[1] != 0xCAFEBABEu ||
                notTaken.cycles != 1u)
                return false;
        }
        {
            ArmAluState taken = {};
            taken.r[0] = signedAddress;
            taken.r[1] = 0;
            taken.cpsr = 0x40000013u; // Z set
            taken.memory = memory;
            taken.cpuId = 1;
            taken.readCacheTag = (signedAddress >> 12) + 1u;
            taken.readCachePage = page;
            signedByteFunction(&taken);
            if (taken.memoryFault ||
                taken.r[1] != 0xFFFFFF80u ||
                taken.cycles != 3u)
                return false;
        }

        uint32_t *signedHalfCode = cache.reserveWords(176);
        if (!signedHalfCode)
            return false;
        size_t signedHalfWords = emitArmHalfwordLoadCachedInstruction(
            0xE1D010F0u, signedHalfCode, false, false, false, 1);
            // LDRSH r1,[r0]
        if (!signedHalfWords)
            return false;
        signedHalfCode[signedHalfWords++] = R5900::jr(R5900::R_RA);
        signedHalfCode[signedHalfWords++] = R5900::nop();
        cache.commitWords(signedHalfWords);
        cache.syncExecutable(signedHalfCode,
            signedHalfCode + signedHalfWords);
        ArmLoadFunction signedHalfFunction =
            reinterpret_cast<ArmLoadFunction>(signedHalfCode);

        {
            ArmAluState taken = {};
            taken.r[0] = signedAddress;
            taken.memory = memory;
            taken.cpuId = 1;
            taken.readCacheTag = (signedAddress >> 12) + 1u;
            taken.readCachePage = page;
            signedHalfFunction(&taken);
            if (taken.memoryFault ||
                taken.r[1] != 0xFFFFFF80u ||
                taken.cycles != 3u)
                return false;
        }
        {
            ArmAluState odd = {};
            odd.r[0] = signedAddress + 1u;
            odd.memory = memory;
            odd.cpuId = 1;
            odd.readCacheTag = ((signedAddress + 1u) >> 12) + 1u;
            odd.readCachePage = page;
            signedHalfFunction(&odd);
            if (!odd.memoryFault)
                return false;

            ArmAluState portable = {};
            portable.r[0] = signedAddress + 1u;
            portable.memory = memory;
            portable.cpuId = 1;
            if (!applyArmHalfwordTransfer(&portable, 0xE1D010F0u) ||
                portable.r[1] != 0xFFFFFFFFu ||
                portable.cycles != 3u)
                return false;
        }
    }

    stage = "ARM7 register-offset load";
    // Gate ARM7 register-offset loads. The decoder already excludes PC/RRX;
    // these cases verify shifted word addressing plus byte/halfword Rm forms
    // and their native 3-cycle load timing.
    {
        const uint32_t base = loadAddress;
        const uint32_t target = base + 4u;
        uint8_t *page = memory->getDirectReadPage(1, target);
        if (!page)
            return false;
        uint32_t offset = target & 0xFFFu;
        uint32_t expected =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);

        uint32_t *code = cache.reserveWords(128);
        if (!code)
            return false;
        size_t words = emitArmWordLoadCachedInstruction(
            0xE7901102u, code, false, false, false, 1);
            // LDR r1,[r0,r2,LSL #2]
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.r[2] = 1u;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (target >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[1] != expected)
            return false;
    }

    {
        const uint32_t base = loadAddress;
        const uint32_t target = base + 7u;
        uint8_t *page = memory->getDirectReadPage(1, target);
        if (!page)
            return false;
        uint8_t expected = page[target & 0xFFFu];

        uint32_t *code = cache.reserveWords(128);
        if (!code)
            return false;
        size_t words = emitArmByteLoadCachedInstruction(
            0xE7D01002u, code, false, false, false, 1);
            // LDRB r1,[r0,r2]
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.r[2] = 7u;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (target >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[1] != expected)
            return false;
    }

    {
        const uint32_t base = loadAddress;
        const uint32_t target = base + 2u;
        uint8_t *page = memory->getDirectReadPage(1, target);
        if (!page)
            return false;
        uint32_t offset = target & 0xFFFu;
        uint16_t expected =
            static_cast<uint16_t>(page[offset]) |
            (static_cast<uint16_t>(page[offset + 1]) << 8);

        uint32_t *code = cache.reserveWords(128);
        if (!code)
            return false;
        size_t words = emitArmHalfwordLoadCachedInstruction(
            0xE19010B2u, code, false, false, false, 1);
            // LDRH r1,[r0,r2]
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.r[2] = 2u;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (target >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[1] != expected)
            return false;
    }

    stage = "ARM7 register-offset store";
    // Gate ARM7 register-offset stores with native timing and exact
    // transactional rollback. The word case also proves failed-condition
    // timing stays at one cycle.
    {
        const uint32_t base = loadAddress + 0x20u;
        const uint32_t target = base + 4u;
        uint8_t *page = memory->getDirectWritePage(1, target);
        if (!page)
            return false;
        uint32_t offset = target & 0xFFFu;
        uint32_t before =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);

        uint32_t *code = cache.reserveWords(192);
        if (!code)
            return false;
        size_t words = emitArmRegisterStoreFastInstruction(
            0x07801102u, code, false, false, 1);
            // STR.EQ r1,[r0,r2,LSL #2]
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);
        typedef void (*Arm7RegStoreFunction)(ArmAluState *);
        Arm7RegStoreFunction function =
            reinterpret_cast<Arm7RegStoreFunction>(code);

        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0x89ABCDEFu;
            state.r[2] = 1u;
            state.cpsr = 0x00000013u; // Z clear => EQ fails
            state.memory = memory;
            state.cpuId = 1;
            state.writeCacheTag = (target >> 12) + 1u;
            state.writeCachePage = page;
            function(&state);
            if (state.memoryFault || state.writeCount != 0 ||
                state.cycles != 1u)
                return false;
        }
        uint32_t untouched =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);
        if (untouched != before)
            return false;

        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0x89ABCDEFu;
            state.r[2] = 1u;
            state.cpsr = 0x40000013u; // Z set => EQ executes
            state.memory = memory;
            state.cpuId = 1;
            state.writeCacheTag = (target >> 12) + 1u;
            state.writeCachePage = page;
            ArmMemoryWriteGuard writes(&state);
            function(&state);
            uint32_t stored =
                static_cast<uint32_t>(page[offset]) |
                (static_cast<uint32_t>(page[offset + 1]) << 8) |
                (static_cast<uint32_t>(page[offset + 2]) << 16) |
                (static_cast<uint32_t>(page[offset + 3]) << 24);
            if (state.memoryFault || state.writeCount != 1 ||
                state.cycles != 2u || stored != 0x89ABCDEFu)
                return false;
        }
        uint32_t restored =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);
        if (restored != before)
            return false;
    }

    {
        const uint32_t base = loadAddress + 0x30u;
        const uint32_t target = base + 4u;
        uint8_t *page = memory->getDirectWritePage(1, target);
        if (!page)
            return false;
        uint32_t offset = target & 0xFFFu;
        uint8_t before = page[offset];

        uint32_t *code = cache.reserveWords(192);
        if (!code)
            return false;
        size_t words = emitArmRegisterStoreFastInstruction(
            0xE7C01002u, code, false, false, 1);
            // STRB r1,[r0,r2]
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);
        typedef void (*Arm7RegByteStoreFunction)(ArmAluState *);
        Arm7RegByteStoreFunction function =
            reinterpret_cast<Arm7RegByteStoreFunction>(code);

        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0x5Au;
            state.r[2] = 4u;
            state.memory = memory;
            state.cpuId = 1;
            state.writeCacheTag = (target >> 12) + 1u;
            state.writeCachePage = page;
            ArmMemoryWriteGuard writes(&state);
            function(&state);
            if (state.memoryFault || state.writeCount != 1 ||
                state.cycles != 2u || page[offset] != 0x5Au)
                return false;
        }
        if (page[offset] != before)
            return false;
    }

    {
        const uint32_t base = (loadAddress + 0x40u) & ~1u;
        const uint32_t target = base + 2u;
        uint8_t *page = memory->getDirectWritePage(1, target);
        if (!page)
            return false;
        uint32_t offset = target & 0xFFFu;
        if (offset > 0xFFEu)
            return false;
        uint16_t before =
            static_cast<uint16_t>(page[offset]) |
            (static_cast<uint16_t>(page[offset + 1]) << 8);

        uint32_t *code = cache.reserveWords(192);
        if (!code)
            return false;
        size_t words = emitArmHalfwordRegisterStoreFastInstruction(
            0xE18010B2u, code, false, false, 1);
            // STRH r1,[r0,r2]
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);
        typedef void (*Arm7RegHalfStoreFunction)(ArmAluState *);
        Arm7RegHalfStoreFunction function =
            reinterpret_cast<Arm7RegHalfStoreFunction>(code);

        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0xA55Au;
            state.r[2] = 2u;
            state.memory = memory;
            state.cpuId = 1;
            state.writeCacheTag = (target >> 12) + 1u;
            state.writeCachePage = page;
            ArmMemoryWriteGuard writes(&state);
            function(&state);
            uint16_t stored =
                static_cast<uint16_t>(page[offset]) |
                (static_cast<uint16_t>(page[offset + 1]) << 8);
            if (state.memoryFault || state.writeCount != 1 ||
                state.cycles != 2u || stored != 0xA55Au)
                return false;
        }

        uint16_t restored =
            static_cast<uint16_t>(page[offset]) |
            (static_cast<uint16_t>(page[offset + 1]) << 8);
        if (restored != before)
            return false;
    }

    // Gate ARM7 post-index store/writeback forms. These paths share the
    // same transactional journal as pre-index stores but must use the original
    // base as the memory address and commit the adjusted base afterwards.
    {
        const uint32_t base = loadAddress + 0x60u;
        uint8_t *page = memory->getDirectWritePage(1, base);
        if (!page)
            return false;
        uint32_t offset = base & 0xFFFu;
        uint32_t before =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);

        uint32_t *code = cache.reserveWords(192);
        if (!code)
            return false;
        size_t words = emitArmImmediateStoreFastInstruction(
            0xE4801004u, code, false, false, 1);
            // STR r1,[r0],#4
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);
        typedef void (*Arm7PostWordStoreFunction)(ArmAluState *);
        Arm7PostWordStoreFunction function =
            reinterpret_cast<Arm7PostWordStoreFunction>(code);

        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0x10203040u;
            state.memory = memory;
            state.cpuId = 1;
            state.writeCacheTag = (base >> 12) + 1u;
            state.writeCachePage = page;
            ArmMemoryWriteGuard writes(&state);
            function(&state);
            uint32_t stored =
                static_cast<uint32_t>(page[offset]) |
                (static_cast<uint32_t>(page[offset + 1]) << 8) |
                (static_cast<uint32_t>(page[offset + 2]) << 16) |
                (static_cast<uint32_t>(page[offset + 3]) << 24);
            if (state.memoryFault || state.writeCount != 1 ||
                state.cycles != 2u || state.r[0] != base + 4u ||
                stored != 0x10203040u)
                return false;
        }

        uint32_t restored =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);
        if (restored != before)
            return false;
    }

    {
        const uint32_t base = loadAddress + 0x70u;
        uint8_t *page = memory->getDirectWritePage(1, base);
        if (!page)
            return false;
        uint32_t offset = base & 0xFFFu;
        uint8_t before = page[offset];

        uint32_t *code = cache.reserveWords(192);
        if (!code)
            return false;
        size_t words = emitArmRegisterStoreFastInstruction(
            0xE6C01002u, code, false, false, 1);
            // STRB r1,[r0],r2
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);
        typedef void (*Arm7PostByteStoreFunction)(ArmAluState *);
        Arm7PostByteStoreFunction function =
            reinterpret_cast<Arm7PostByteStoreFunction>(code);

        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0xD7u;
            state.r[2] = 4u;
            state.memory = memory;
            state.cpuId = 1;
            state.writeCacheTag = (base >> 12) + 1u;
            state.writeCachePage = page;
            ArmMemoryWriteGuard writes(&state);
            function(&state);
            if (state.memoryFault || state.writeCount != 1 ||
                state.cycles != 2u || state.r[0] != base + 4u ||
                page[offset] != 0xD7u)
                return false;
        }
        if (page[offset] != before)
            return false;
    }

    stage = "load writeback";
    // Gate pre-index load writeback. Word exercises cache hit, cache miss
    // (including t0 preservation across the refill helper) and a failed ARM
    // condition. Byte/halfword verify the same CPU1 timing and Rn update.
    {
        const uint32_t base = (loadAddress + 0x90u) & ~3u;
        const uint32_t target = base + 4u;
        uint8_t *page = memory->getDirectReadPage(1, target);
        if (!page)
            return false;
        uint32_t offset = target & 0xFFFu;
        uint32_t expected =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);

        uint32_t *code = cache.reserveWords(160);
        if (!code)
            return false;
        size_t words = emitArmWordLoadCachedInstruction(
            0xE5B01004u, code, false, false, false, 1);
            // LDR r1,[r0,#4]!
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);

        // Cache hit.
        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0xCAFEBABEu;
            state.memory = memory;
            state.cpuId = 1;
            state.readCacheTag = (target >> 12) + 1u;
            state.readCachePage = page;
            function(&state);
            if (state.memoryFault || state.cycles != 3u ||
                state.r[0] != target || state.r[1] != expected)
                return false;
        }

        // Cache miss/refill must preserve the computed writeback address.
        {
            ArmAluState state = {};
            state.r[0] = base;
            state.r[1] = 0xCAFEBABEu;
            state.memory = memory;
            state.cpuId = 1;
            function(&state);
            if (state.memoryFault || state.cycles != 3u ||
                state.r[0] != target || state.r[1] != expected ||
                !state.readCacheTag || !state.readCachePage)
                return false;
        }

        // Failed condition: no load and no writeback.
        uint32_t *condCode = cache.reserveWords(160);
        if (!condCode)
            return false;
        size_t condWords = emitArmWordLoadCachedInstruction(
            0x05B01004u, condCode, false, false, false, 1);
            // LDR.EQ r1,[r0,#4]!
        if (!condWords)
            return false;
        condCode[condWords++] = R5900::jr(R5900::R_RA);
        condCode[condWords++] = R5900::nop();
        cache.commitWords(condWords);
        cache.syncExecutable(condCode, condCode + condWords);
        ArmLoadFunction condFunction =
            reinterpret_cast<ArmLoadFunction>(condCode);

        ArmAluState notTaken = {};
        notTaken.r[0] = base;
        notTaken.r[1] = 0xCAFEBABEu;
        notTaken.cpsr = 0x00000013u;
        notTaken.memory = memory;
        notTaken.cpuId = 1;
        notTaken.readCacheTag = (target >> 12) + 1u;
        notTaken.readCachePage = page;
        condFunction(&notTaken);
        if (notTaken.memoryFault || notTaken.cycles != 1u ||
            notTaken.r[0] != base || notTaken.r[1] != 0xCAFEBABEu)
            return false;
    }

    {
        const uint32_t base = loadAddress + 0xA0u;
        const uint32_t target = base + 1u;
        uint8_t *page = memory->getDirectReadPage(1, target);
        if (!page)
            return false;
        uint8_t expected = page[target & 0xFFFu];

        uint32_t *code = cache.reserveWords(144);
        if (!code)
            return false;
        size_t words = emitArmByteLoadCachedInstruction(
            0xE5F01001u, code, false, false, false, 1);
            // LDRB r1,[r0,#1]!
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (target >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != target || state.r[1] != expected)
            return false;
    }

    {
        const uint32_t base = (loadAddress + 0xB0u) & ~1u;
        const uint32_t target = base + 2u;
        uint8_t *page = memory->getDirectReadPage(1, target);
        if (!page)
            return false;
        uint32_t offset = target & 0xFFFu;
        uint16_t expected =
            static_cast<uint16_t>(page[offset]) |
            (static_cast<uint16_t>(page[offset + 1]) << 8);

        uint32_t *code = cache.reserveWords(160);
        if (!code)
            return false;
        size_t words = emitArmHalfwordLoadCachedInstruction(
            0xE1F010B2u, code, false, false, false, 1);
            // LDRH r1,[r0,#2]!
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (target >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != target || state.r[1] != expected)
            return false;
    }

    // Gate immediate post-index loads. The memory access uses the original
    // base; writeback happens only after the load path completes. Word uses a
    // forced cache miss to prove the base survives the refill helper.
    {
        const uint32_t base = (loadAddress + 0xC0u) & ~3u;
        uint8_t *page = memory->getDirectReadPage(1, base);
        if (!page)
            return false;
        uint32_t offset = base & 0xFFFu;
        uint32_t expected =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);

        uint32_t *code = cache.reserveWords(176);
        if (!code)
            return false;
        size_t words = emitArmWordLoadCachedInstruction(
            0xE4901004u, code, false, false, false, 1);
            // LDR r1,[r0],#4
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.memory = memory;
        state.cpuId = 1; // leave cache empty -> refill path
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != base + 4u || state.r[1] != expected ||
            !state.readCacheTag || !state.readCachePage)
            return false;
    }

    {
        const uint32_t base = loadAddress + 0xD0u;
        uint8_t *page = memory->getDirectReadPage(1, base);
        if (!page)
            return false;
        uint8_t expected = page[base & 0xFFFu];

        uint32_t *code = cache.reserveWords(160);
        if (!code)
            return false;
        size_t words = emitArmByteLoadCachedInstruction(
            0xE4D01001u, code, false, false, false, 1);
            // LDRB r1,[r0],#1
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (base >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != base + 1u || state.r[1] != expected)
            return false;
    }

    {
        const uint32_t base = (loadAddress + 0xE0u) & ~1u;
        uint8_t *page = memory->getDirectReadPage(1, base);
        if (!page)
            return false;
        uint32_t offset = base & 0xFFFu;
        uint16_t expected =
            static_cast<uint16_t>(page[offset]) |
            (static_cast<uint16_t>(page[offset + 1]) << 8);

        uint32_t *code = cache.reserveWords(176);
        if (!code)
            return false;
        size_t words = emitArmHalfwordLoadCachedInstruction(
            0xE0D010B2u, code, false, false, false, 1);
            // LDRH r1,[r0],#2
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (base >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != base + 2u || state.r[1] != expected)
            return false;
    }

    // Gate register-offset post-index loads. Word forces the refill path
    // so both the original memory address and adjusted writeback value must
    // survive the nested C++ helper.
    {
        const uint32_t base = (loadAddress + 0x100u) & ~3u;
        uint8_t *page = memory->getDirectReadPage(1, base);
        if (!page)
            return false;
        uint32_t offset = base & 0xFFFu;
        uint32_t expected =
            static_cast<uint32_t>(page[offset]) |
            (static_cast<uint32_t>(page[offset + 1]) << 8) |
            (static_cast<uint32_t>(page[offset + 2]) << 16) |
            (static_cast<uint32_t>(page[offset + 3]) << 24);

        uint32_t *code = cache.reserveWords(192);
        if (!code)
            return false;
        size_t words = emitArmWordLoadCachedInstruction(
            0xE6901102u, code, false, false, false, 1);
            // LDR r1,[r0],r2,LSL #2
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.r[2] = 1u;
        state.memory = memory;
        state.cpuId = 1; // cache miss
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != base + 4u || state.r[1] != expected ||
            !state.readCacheTag || !state.readCachePage)
            return false;
    }

    {
        const uint32_t base = loadAddress + 0x110u;
        uint8_t *page = memory->getDirectReadPage(1, base);
        if (!page)
            return false;
        uint8_t expected = page[base & 0xFFFu];

        uint32_t *code = cache.reserveWords(176);
        if (!code)
            return false;
        size_t words = emitArmByteLoadCachedInstruction(
            0xE6D01002u, code, false, false, false, 1);
            // LDRB r1,[r0],r2
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.r[2] = 4u;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (base >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != base + 4u || state.r[1] != expected)
            return false;
    }

    {
        const uint32_t base = (loadAddress + 0x120u) & ~1u;
        uint8_t *page = memory->getDirectReadPage(1, base);
        if (!page)
            return false;
        uint32_t offset = base & 0xFFFu;
        uint16_t expected =
            static_cast<uint16_t>(page[offset]) |
            (static_cast<uint16_t>(page[offset + 1]) << 8);

        uint32_t *code = cache.reserveWords(192);
        if (!code)
            return false;
        size_t words = emitArmHalfwordLoadCachedInstruction(
            0xE09010B2u, code, false, false, false, 1);
            // LDRH r1,[r0],r2
        if (!words)
            return false;
        code[words++] = R5900::jr(R5900::R_RA);
        code[words++] = R5900::nop();
        cache.commitWords(words);
        cache.syncExecutable(code, code + words);

        ArmAluState state = {};
        state.r[0] = base;
        state.r[1] = 0xCAFEBABEu;
        state.r[2] = 2u;
        state.memory = memory;
        state.cpuId = 1;
        state.readCacheTag = (base >> 12) + 1u;
        state.readCachePage = page;
        ArmLoadFunction function =
            reinterpret_cast<ArmLoadFunction>(code);
        function(&state);
        if (state.memoryFault || state.cycles != 3u ||
            state.r[0] != base + 2u || state.r[1] != expected)
            return false;
    }

    passed = true;
    return true;
}


bool DynarecR5900::runArm9StateSelfTest(const Interpreter &cpu, uint32_t *stateHash)
{
    if (!CpuBackendAccess::isArm9(cpu) || CpuBackendAccess::isThumb(cpu))
        return false;

    ArmAluState source = {};
    uint32_t hash = 2166136261u;
    for (int i = 0; i < 16; i++)
    {
        source.r[i] = CpuBackendAccess::readReg(cpu, i);
        hash ^= source.r[i];
        hash *= 16777619u;
    }
    source.cpsr = CpuBackendAccess::readCpsr(cpu);
    hash ^= CpuBackendAccess::readCpsr(cpu);
    hash *= 16777619u;

    if (stateHash)
        *stateHash = hash;

    struct LiveTest
    {
        uint32_t opcode;
        uint8_t rd;
        uint8_t rn;
        uint8_t rm;
        uint8_t operation;
    };

    const LiveTest tests[] =
    {
        { 0xE1A0000Cu, 0,  0, 12, 13 }, // MOV r0,r12
        { 0xE08C100Du, 1, 12, 13,  4 }, // ADD r1,r12,r13
        { 0xE04D200Cu, 2, 13, 12,  2 }, // SUB r2,r13,r12
        { 0xE00C300Du, 3, 12, 13,  0 }, // AND r3,r12,r13
        { 0xE02C400Du, 4, 12, 13,  1 }, // EOR r4,r12,r13
        { 0xE18C500Du, 5, 12, 13, 12 }  // ORR r5,r12,r13
    };

    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
    {
        ArmAluState state = source;
        uint32_t expected = 0;

        switch (tests[i].operation)
        {
            case 0:  expected = source.r[tests[i].rn] & source.r[tests[i].rm]; break;
            case 1:  expected = source.r[tests[i].rn] ^ source.r[tests[i].rm]; break;
            case 2:  expected = source.r[tests[i].rn] - source.r[tests[i].rm]; break;
            case 4:  expected = source.r[tests[i].rn] + source.r[tests[i].rm]; break;
            case 12: expected = source.r[tests[i].rn] | source.r[tests[i].rm]; break;
            case 13: expected = source.r[tests[i].rm]; break;
            default: return false;
        }

        uint32_t *entry = nullptr;
        uint8_t rd = 0;
        if (!emitArmAluBlock(tests[i].opcode, &entry, &rd) || rd != tests[i].rd)
            return false;

        typedef void (*ArmAluFunction)(ArmAluState *);
        ArmAluFunction function = reinterpret_cast<ArmAluFunction>(entry);
        function(&state);

        if (state.r[rd] != expected)
            return false;
    }

    return true;
}


int DynarecR5900::runArm9PipelineSelfTest(const Interpreter &cpu,
    uint32_t *guestPc, uint32_t *opcodeOut)
{
    if (!CpuBackendAccess::isArm9(cpu) || CpuBackendAccess::isThumb(cpu))
        return 0;

    ArmAluState source = {};
    for (int i = 0; i < 16; i++)
        source.r[i] = CpuBackendAccess::readReg(cpu, i);
    source.cpsr = CpuBackendAccess::readCpsr(cpu);

    uint32_t pc = CpuBackendAccess::nextInstructionAddress(cpu);
    uint32_t opcode = CpuBackendAccess::pipelineOpcode(cpu, 0);
    Ps2ArmAlu::Decoded decoded;
    if (!Ps2ArmAlu::decode(opcode, &decoded))
        return 0;

    ArmAluState expected = source;
    if (!applyArmAlu(opcode, &expected))
        return -1;

    uint32_t *entry = nullptr;
    uint8_t emittedRd = 0;
    if (!emitArmAluBlock(opcode, &entry, &emittedRd) || emittedRd != decoded.rd)
        return -1;

    ArmAluState state = source;
    typedef void (*ArmAluFunction)(ArmAluState *);
    ArmAluFunction function = reinterpret_cast<ArmAluFunction>(entry);
    function(&state);

    if (guestPc)
        *guestPc = pc;
    if (opcodeOut)
        *opcodeOut = opcode;

    return state.r[decoded.rd] == expected.r[decoded.rd] &&
        state.cpsr == expected.cpsr ? 1 : -1;
}


int DynarecR5900::runArm9BlockShadowSelfTest(const Interpreter &cpu,
    uint32_t *guestPcOut, uint32_t *instructionCount, uint32_t *stateHash,
    size_t maxInstructions)
{
    if (!CpuBackendAccess::isArm9(cpu) || CpuBackendAccess::isThumb(cpu))
        return 0;

    synchronizeMemoryMap();

    constexpr size_t MAX_BLOCK_INSTRUCTIONS = 24;
    if (!maxInstructions)
        return 0;
    maxInstructions = std::min(maxInstructions, MAX_BLOCK_INSTRUCTIONS);

    uint32_t opcodes[MAX_BLOCK_INSTRUCTIONS] = {};
    size_t count = 0;
    unsigned journalDemand = 0;

    uint32_t guestPc = CpuBackendAccess::nextInstructionAddress(cpu);

    // pipeline[0] is authoritative for the next instruction. pipeline[1] is
    // authoritative for the following instruction; later words can be fetched
    // directly because this gate accepts only straight-line ALU instructions,
    // side-effect-free halfword loads and an optional terminal branch.
    for (size_t i = 0; i < maxInstructions; i++)
    {
        uint32_t opcode;
        if (i == 0)
            opcode = CpuBackendAccess::pipelineOpcode(cpu, 0);
        else if (i == 1)
            opcode = CpuBackendAccess::pipelineOpcode(cpu, 1);
        else
        {
            uint32_t address = guestPc + static_cast<uint32_t>(i * 4);
            const uint8_t *page = memory->getDirectReadPage(0, address);
            if (!page || (address & 3u)) break;
            std::memcpy(&opcode, page + (address & 0xFFFu), sizeof(opcode));
        }

        if (Arm9Branch::isBlxImmediate(opcode))
        {
            opcodes[count++] = opcode;
            break;
        }
        if (ArmSystemOps::decode(opcode,false).kind)
        {
            opcodes[count++] = opcode;
            continue;
        }
        auto extra = ArmExtraMem::decode(opcode);
        if (extra.kind)
        {
            if (journalDemand + extra.stores > 16) break;
            journalDemand += extra.stores;
            opcodes[count++] = opcode;
            if (extra.terminal) break;
            continue;
        }
        auto pcOp = ArmPcOps::decode(opcode);
        if (pcOp.kind)
        {
            opcodes[count++] = opcode;
            if (pcOp.terminal) break;
            continue;
        }
        unsigned stores = Arm9MemoryOps::decode(opcode).stores;
        Ps2ArmAlu::DecodedMultiBlockTransfer mb;
        Ps2ArmAlu::DecodedSingleBlockTransfer sb;
        Ps2ArmAlu::DecodedSingleTransfer word;
        Ps2ArmAlu::DecodedByteTransfer byte;
        Ps2ArmAlu::DecodedHalfwordTransfer half;
        if (Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &mb) && !mb.load)
            stores = mb.count;
        else if ((Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &sb) && !sb.load) ||
                 (Ps2ArmAlu::decodeSingleTransfer(opcode, &word) && !word.load) ||
                 (Ps2ArmAlu::decodeByteTransfer(opcode, &byte) && !byte.load) ||
                 (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &half) && !half.load))
            stores = 1;
        if (journalDemand + stores > 16) break;
        journalDemand += stores;

        if (Arm9MemoryOps::decode(opcode).kind != Arm9MemoryOps::NONE)
        {
            opcodes[count++] = opcode;
            continue;
        }
        if (Arm9Dsp::decode(opcode).kind != Arm9Dsp::NONE)
        {
            opcodes[count++] = opcode;
            continue;
        }
        Ps2ArmAlu::Decoded decoded;
        if (Ps2ArmAlu::decode(opcode, &decoded))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedMultiply multiply;
        if (Ps2ArmAlu::decodeMultiply(opcode, &multiply))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedLongMultiply longMultiply;
        if (Ps2ArmAlu::decodeLongMultiply(opcode, &longMultiply))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedHalfwordTransfer transfer;
        if (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &transfer))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedByteTransfer byteTransfer;
        if (Ps2ArmAlu::decodeByteTransfer(opcode, &byteTransfer))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedLiteralLoad literalLoad;
        if (Ps2ArmAlu::decodeLiteralLoad(opcode, &literalLoad))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
        if (Ps2ArmAlu::decodeSingleTransfer(opcode, &singleTransfer))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
        if (Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &multiBlockTransfer))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
        if (Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &blockTransfer))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
        if (Ps2ArmAlu::decodePsrTransfer(opcode, &psrTransfer))
        {
            opcodes[count++] = opcode;
            if (psrTransfer.write && (psrTransfer.fieldMask&1u))
                break;
            continue;
        }

        Ps2ArmAlu::DecodedBranchExchange branchExchange;
        if (Ps2ArmAlu::decodeBranchExchange(opcode, &branchExchange))
        {
            opcodes[count++] = opcode;
            break;
        }

        Ps2ArmAlu::DecodedBranch branch;
        if (!Ps2ArmAlu::decodeBranch(opcode, &branch))
            break;
        opcodes[count++] = opcode;
        break;
    }

    if (!count)
        return 0;

    ArmAluState source = {};
    ArmAluState expected = {};
    for (int i = 0; i < 16; i++)
        source.r[i] = expected.r[i] = CpuBackendAccess::readReg(cpu, i);
    source.cpsr = expected.cpsr = CpuBackendAccess::readCpsr(cpu);
    source.nextPc = expected.nextPc = guestPc + static_cast<uint32_t>(count * 4);
    source.memory = expected.memory = memory;
    initArmSystemState(source,cpu);
    initArmSystemState(expected,cpu);
    ArmMemoryWriteGuard expectedWrites(&expected);

    auto retryPrefix = [&](size_t count) -> int {
        expectedWrites.restoreNow();
        if (count < 2) return 0;
        DYNAREC_PROFILE(profile.activePrefixRetries++);
        return runArm9BlockShadowSelfTest(cpu, guestPcOut, instructionCount, stateHash, count);
    };

    for (size_t i = 0; i < count; i++)
    {
        if (ArmSystemOps::decode(opcodes[i],false).kind)
        {
            if (!applyArmSystemOp(&expected,opcodes[i])) return retryPrefix(i);
            continue;
        }
        if (ArmExtraMem::decode(opcodes[i]).kind)
        {
            if (!applyArmExtraMem(&expected, opcodes[i], guestPc + static_cast<uint32_t>(i*4)))
                return retryPrefix(i);
            continue;
        }
        if (ArmPcOps::decode(opcodes[i]).kind)
        {
            if (!applyArmPcOp(&expected, opcodes[i], guestPc + static_cast<uint32_t>(i*4)))
                return retryPrefix(i);
            continue;
        }

        if (Arm9Branch::isBlxImmediate(opcodes[i]))
        {
            uint32_t pc = guestPc + static_cast<uint32_t>(i*4);
            expected.r[14] = pc+4;
            expected.nextPc = Arm9Branch::blxTarget(opcodes[i], pc);
            expected.cpsr |= 32;
            expected.cycles += 3;
            continue;
        }
        if (Arm9MemoryOps::decode(opcodes[i]).kind != Arm9MemoryOps::NONE)
        {
            if (!applyArm9MemoryOp(&expected, opcodes[i])) return retryPrefix(i);
            continue;
        }
        if (Arm9Dsp::decode(opcodes[i]).kind != Arm9Dsp::NONE)
        {
            if (!applyArm9Dsp(&expected, opcodes[i])) return -1;
            continue;
        }
        Ps2ArmAlu::Decoded decoded;
        if (Ps2ArmAlu::decode(opcodes[i], &decoded))
        {
            if (!applyArmAlu(opcodes[i], &expected))
                return -1;
            continue;
        }

        Ps2ArmAlu::DecodedMultiply multiply;
        if (Ps2ArmAlu::decodeMultiply(opcodes[i], &multiply))
        {
            if (!applyArmMultiply(opcodes[i], &expected))
                return -1;
            continue;
        }

        Ps2ArmAlu::DecodedLongMultiply longMultiply;
        if (Ps2ArmAlu::decodeLongMultiply(opcodes[i], &longMultiply))
        {
            if (!applyArmLongMultiply(opcodes[i], &expected))
                return -1;
            continue;
        }

        Ps2ArmAlu::DecodedHalfwordTransfer transfer;
        if (Ps2ArmAlu::decodeHalfwordTransfer(opcodes[i], &transfer))
        {
            if (!applyArmHalfwordTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedByteTransfer byteTransfer;
        if (Ps2ArmAlu::decodeByteTransfer(opcodes[i], &byteTransfer))
        {
            if (!applyArmByteTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedLiteralLoad literalLoad;
        if (Ps2ArmAlu::decodeLiteralLoad(opcodes[i], &literalLoad))
        {
            if (!applyArmLiteralLoad(&expected, opcodes[i],
                guestPc + static_cast<uint32_t>(i * 4)))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
        if (Ps2ArmAlu::decodeSingleTransfer(opcodes[i], &singleTransfer))
        {
            if (!applyArmSingleTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
        if (Ps2ArmAlu::decodeMultiBlockTransfer(opcodes[i], &multiBlockTransfer))
        {
            if (!applyArmMultiBlockTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
        if (Ps2ArmAlu::decodeSingleBlockTransfer(opcodes[i], &blockTransfer))
        {
            if (!applyArmSingleBlockTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
        if (Ps2ArmAlu::decodePsrTransfer(opcodes[i], &psrTransfer))
        {
            if (!applyArmPsrTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedBranchExchange branchExchange;
        if (Ps2ArmAlu::decodeBranchExchange(opcodes[i], &branchExchange))
        {
            if (!applyArmBranchExchangeAt(&expected, opcodes[i],
                guestPc + static_cast<uint32_t>(i * 4)))
                return -1;
            continue;
        }

        if (!applyArmBranch(&expected, opcodes[i],
            guestPc + static_cast<uint32_t>(i * 4)))
            return -1;
    }

    // Generated code must observe the same original bytes as the portable
    // shadow. Keep the journal for comparison, but roll its writes back first.
    expectedWrites.restoreNow();

    uint32_t *entry = nullptr;
    uint32_t hostWords = 0;
    if (!emitArmAluSequence(opcodes, count, guestPc, &entry, &hostWords))
        return -1;

    ArmAluState actual = source;
    ArmMemoryWriteGuard actualWrites(&actual);
    typedef void (*ArmAluBlockFunction)(ArmAluState *);
    ArmAluBlockFunction function = reinterpret_cast<ArmAluBlockFunction>(entry);
    function(&actual);
    if (actual.memoryFault)
        return 0;
    if (actual.spsr != expected.spsr || actual.spsrValid != expected.spsrValid) return -1;

    if (actual.writeCount != expected.writeCount)
        return -1;
    for (uint32_t i = 0; i < actual.writeCount; i++)
    {
        if (actual.writes[i].address != expected.writes[i].address ||
            actual.writes[i].before != expected.writes[i].before ||
            actual.writes[i].after != expected.writes[i].after ||
            actual.writes[i].size != expected.writes[i].size)
            return -1;
    }

    uint32_t hash = 2166136261u;
    for (int i = 0; i < 16; i++)
    {
        if (actual.r[i] != expected.r[i])
            return -1;

        hash ^= actual.r[i];
        hash *= 16777619u;
    }
    if (actual.cpsr != expected.cpsr)
        return -1;
    hash ^= actual.cpsr;
    hash *= 16777619u;
    if (actual.nextPc != expected.nextPc)
        return -1;
    hash ^= actual.nextPc;
    hash *= 16777619u;
    if (actual.cycles != expected.cycles)
        return -1;
    hash ^= actual.cycles;
    hash *= 16777619u;

    hash ^= static_cast<uint32_t>(count);
    hash *= 16777619u;
    hash ^= hostWords;
    hash *= 16777619u;

    if (guestPcOut)
        *guestPcOut = guestPc;
    if (instructionCount)
        *instructionCount = static_cast<uint32_t>(count);
    if (stateHash)
        *stateHash = hash;

    return 1;
}



int DynarecR5900::runArm7AluBranchShadowSelfTest(const Interpreter &cpu,
    uint32_t *guestPcOut, uint32_t *instructionCount, uint32_t *stateHash,
    size_t maxInstructions)
{
    if (CpuBackendAccess::isArm9(cpu) || CpuBackendAccess::isThumb(cpu) ||
        !memory || !maxInstructions)
        return 0;

    synchronizeMemoryMap();

    constexpr size_t MAX_BLOCK_INSTRUCTIONS = 24;
    maxInstructions = std::min(maxInstructions, MAX_BLOCK_INSTRUCTIONS);

    uint32_t opcodes[MAX_BLOCK_INSTRUCTIONS] = {};
    size_t count = 0;
    unsigned journalDemand = 0;
    uint32_t guestPc = CpuBackendAccess::nextInstructionAddress(cpu);

    for (size_t i = 0; i < maxInstructions; i++)
    {
        uint32_t opcode = 0;
        if (i == 0)
        {
            opcode = CpuBackendAccess::pipelineOpcode(cpu, 0);
        }
        else if (i == 1)
        {
            opcode = CpuBackendAccess::pipelineOpcode(cpu, 1);
        }
        else
        {
            uint32_t address =
                guestPc + static_cast<uint32_t>(i * 4);
            uint32_t offset = address & 0xFFFu;
            uint8_t *page = memory->getDirectReadPage(1, address);
            if (!page || offset > 0xFFCu)
                break;
            opcode = static_cast<uint32_t>(page[offset]) |
                (static_cast<uint32_t>(page[offset + 1]) << 8) |
                (static_cast<uint32_t>(page[offset + 2]) << 16) |
                (static_cast<uint32_t>(page[offset + 3]) << 24);
        }

        // Keep all possible stores within the rollback journal, including
        // conditional STM. Stop before a later instruction can overflow it.
        if (ArmSystemOps::decode(opcode,true).kind)
        {
            opcodes[count++] = opcode;
            continue;
        }
        auto extra = ArmExtraMem::decode(opcode);
        if (extra.kind)
        {
            if (journalDemand + extra.stores > 16) break;
            journalDemand += extra.stores;
            opcodes[count++] = opcode;
            if (extra.terminal) break;
            continue;
        }
        auto pcOp = ArmPcOps::decode(opcode);
        if (pcOp.kind)
        {
            opcodes[count++] = opcode;
            if (pcOp.terminal) break;
            continue;
        }
        unsigned stores = Arm9MemoryOps::decode(opcode, true).stores;
        Ps2ArmAlu::DecodedMultiBlockTransfer mb;
        Ps2ArmAlu::DecodedSingleBlockTransfer sb;
        Ps2ArmAlu::DecodedSingleTransfer word;
        Ps2ArmAlu::DecodedByteTransfer byte;
        Ps2ArmAlu::DecodedHalfwordTransfer half;
        if (Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &mb) && !mb.load)
            stores = mb.count;
        else if ((Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &sb) && !sb.load) ||
                 (Ps2ArmAlu::decodeSingleTransfer(opcode, &word) && !word.load) ||
                 (Ps2ArmAlu::decodeByteTransfer(opcode, &byte) && !byte.load) ||
                 (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &half) && !half.load))
            stores = 1;
        if (journalDemand + stores > 16) break;
        journalDemand += stores;

        if (Arm9MemoryOps::decode(opcode, true).kind != Arm9MemoryOps::NONE)
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::Decoded decoded;
        if (Ps2ArmAlu::decode(opcode, &decoded))
        {
            Ps2ArmAlu::InstructionInfo info;
            Ps2ArmAlu::inspect(opcode,
                guestPc + static_cast<uint32_t>(i * 4), &info);

            // Keep the first ARM7 gate independent from the interpreter's
            // pipeline-visible R15 value. Literal/memory forms are not part of
            // this subset either.
            if ((info.readMask | info.writeMask) & 0x8000u)
                break;

            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedMultiply multiply;
        if (Ps2ArmAlu::decodeMultiply(opcode, &multiply))
        {
            if (multiply.rd == 15 || multiply.rm == 15 ||
                multiply.rs == 15 ||
                (multiply.accumulate && multiply.rn == 15))
                break;
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedLongMultiply longMultiply;
        if (Ps2ArmAlu::decodeLongMultiply(opcode, &longMultiply))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedLiteralLoad literalLoad;
        if (Ps2ArmAlu::decodeLiteralLoad(opcode, &literalLoad))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
        if (Ps2ArmAlu::decodeSingleTransfer(opcode, &singleTransfer) &&
            true)
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedByteTransfer byteTransfer;
        if (Ps2ArmAlu::decodeByteTransfer(opcode, &byteTransfer) &&
            true)
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedHalfwordTransfer halfwordTransfer;
        if (Ps2ArmAlu::decodeHalfwordTransfer(opcode, &halfwordTransfer) &&
            true)
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
        if (Ps2ArmAlu::decodeSingleBlockTransfer(opcode, &blockTransfer))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
        if (Ps2ArmAlu::decodeMultiBlockTransfer(opcode, &multiBlockTransfer))
        {
            opcodes[count++] = opcode;
            continue;
        }

        Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
        if (Ps2ArmAlu::decodePsrTransfer(opcode, &psrTransfer))
        {
            opcodes[count++] = opcode;
            if (psrTransfer.write && (psrTransfer.fieldMask&1u))
                break;
            continue;
        }

        Ps2ArmAlu::DecodedBranchExchange branchExchange;
        if (Ps2ArmAlu::decodeBranchExchange(opcode, &branchExchange))
        {
            if (branchExchange.rm == 15 || branchExchange.link)
                break;
            opcodes[count++] = opcode;
            break;
        }

        Ps2ArmAlu::DecodedBranch branch;
        if (Ps2ArmAlu::decodeBranch(opcode, &branch))
        {
            opcodes[count++] = opcode;
            break;
        }

        // Remaining complex/CPU-specific forms stay interpreter-only until
        // their timing/semantics receive a dedicated gate.
        break;
    }

    if (!count)
        return 0;

    ArmAluState source = {};
    for (int i = 0; i < 16; i++)
        source.r[i] = CpuBackendAccess::readReg(cpu, i);
    source.cpsr = CpuBackendAccess::readCpsr(cpu);
    source.nextPc = guestPc + static_cast<uint32_t>(count * 4);
    source.memory = memory;
    source.cpuId = 1;

    initArmSystemState(source,cpu);
    ArmAluState expected = source;
    ArmMemoryWriteGuard expectedWrites(&expected);
    auto retryPrefix = [&](size_t count) -> int {
        expectedWrites.restoreNow();
        if (count < 2) return 0;
        DYNAREC_PROFILE(profile.activePrefixRetries++);
        return runArm7AluBranchShadowSelfTest(cpu, guestPcOut, instructionCount, stateHash, count);
    };

    for (size_t i = 0; i < count; i++)
    {
        if (ArmSystemOps::decode(opcodes[i],true).kind)
        {
            if (!applyArmSystemOp(&expected,opcodes[i])) return retryPrefix(i);
            continue;
        }
        if (ArmExtraMem::decode(opcodes[i]).kind)
        {
            if (!applyArmExtraMem(&expected, opcodes[i], guestPc + static_cast<uint32_t>(i*4)))
                return retryPrefix(i);
            continue;
        }
        if (ArmPcOps::decode(opcodes[i]).kind)
        {
            if (!applyArmPcOp(&expected, opcodes[i], guestPc + static_cast<uint32_t>(i*4)))
                return retryPrefix(i);
            continue;
        }

        if (Arm9MemoryOps::decode(opcodes[i], true).kind != Arm9MemoryOps::NONE)
        {
            if (!applyArm9MemoryOp(&expected, opcodes[i])) return retryPrefix(i);
            continue;
        }
        Ps2ArmAlu::Decoded decoded;
        if (Ps2ArmAlu::decode(opcodes[i], &decoded))
        {
            if (!applyArmAlu(opcodes[i], &expected))
                return -1;
            continue;
        }

        Ps2ArmAlu::DecodedMultiply multiply;
        if (Ps2ArmAlu::decodeMultiply(opcodes[i], &multiply))
        {
            if (!applyArmMultiply(opcodes[i], &expected))
                return -1;
            continue;
        }

        Ps2ArmAlu::DecodedLongMultiply longMultiply;
        if (Ps2ArmAlu::decodeLongMultiply(opcodes[i], &longMultiply))
        {
            if (!applyArmLongMultiply(opcodes[i], &expected))
                return -1;
            continue;
        }

        Ps2ArmAlu::DecodedLiteralLoad literalLoad;
        if (Ps2ArmAlu::decodeLiteralLoad(opcodes[i], &literalLoad))
        {
            if (!applyArmLiteralLoad(&expected, opcodes[i],
                guestPc + static_cast<uint32_t>(i * 4)))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedSingleTransfer singleTransfer;
        if (Ps2ArmAlu::decodeSingleTransfer(opcodes[i], &singleTransfer))
        {

            if (!applyArmSingleTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedByteTransfer byteTransfer;
        if (Ps2ArmAlu::decodeByteTransfer(opcodes[i], &byteTransfer))
        {

            if (!applyArmByteTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedHalfwordTransfer halfwordTransfer;
        if (Ps2ArmAlu::decodeHalfwordTransfer(opcodes[i], &halfwordTransfer))
        {

            if (!applyArmHalfwordTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedSingleBlockTransfer blockTransfer;
        if (Ps2ArmAlu::decodeSingleBlockTransfer(opcodes[i], &blockTransfer))
        {
            if (!applyArmSingleBlockTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedMultiBlockTransfer multiBlockTransfer;
        if (Ps2ArmAlu::decodeMultiBlockTransfer(opcodes[i], &multiBlockTransfer))
        {
            if (!applyArmMultiBlockTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedPsrTransfer psrTransfer;
        if (Ps2ArmAlu::decodePsrTransfer(opcodes[i], &psrTransfer))
        {
            if (!applyArmPsrTransfer(&expected, opcodes[i]))
                return retryPrefix(i);
            continue;
        }

        Ps2ArmAlu::DecodedBranchExchange branchExchange;
        if (Ps2ArmAlu::decodeBranchExchange(opcodes[i], &branchExchange))
        {
            if (!applyArmBranchExchangeAt(&expected, opcodes[i],
                guestPc + static_cast<uint32_t>(i * 4)))
                return -1;
            continue;
        }

        if (!applyArmBranch(&expected, opcodes[i],
            guestPc + static_cast<uint32_t>(i * 4)))
            return -1;
    }

    // Generated code must observe the pre-store bytes too.
    expectedWrites.restoreNow();

    uint32_t *entry = nullptr;
    uint32_t hostWords = 0;
    if (!emitArmAluSequence(opcodes, count, guestPc, &entry, &hostWords))
        return -1;

    R5900CompiledBlock *compiled = findMutableBlock(guestPc, false);
    if (!compiled)
        return -1;

    ArmAluState actual = source;
    ArmMemoryWriteGuard actualWrites(&actual);
    typedef void (*Arm7ShadowFunction)(ArmAluState *);
    Arm7ShadowFunction function =
        reinterpret_cast<Arm7ShadowFunction>(entry);
    function(&actual);

    if (actual.memoryFault)
        return 0;
    if (actual.spsr != expected.spsr || actual.spsrValid != expected.spsrValid) return -1;
    if (actual.writeCount != expected.writeCount)
        return -1;
    for (uint32_t i = 0; i < actual.writeCount; i++)
    {
        if (actual.writes[i].address != expected.writes[i].address ||
            actual.writes[i].before != expected.writes[i].before ||
            actual.writes[i].after != expected.writes[i].after ||
            actual.writes[i].size != expected.writes[i].size)
            return -1;
    }

    uint32_t hash = 2166136261u;
    for (int i = 0; i < 16; i++)
    {
        if (actual.r[i] != expected.r[i])
            return -1;
        hash ^= actual.r[i];
        hash *= 16777619u;
    }
    if (actual.cpsr != expected.cpsr ||
        actual.nextPc != expected.nextPc ||
        actual.cycles != expected.cycles)
        return -1;

    hash ^= actual.cpsr;
    hash *= 16777619u;
    hash ^= actual.nextPc;
    hash *= 16777619u;
    hash ^= actual.cycles;
    hash *= 16777619u;
    hash ^= static_cast<uint32_t>(count);
    hash *= 16777619u;
    hash ^= hostWords;
    hash *= 16777619u;

    compiled->arm7TimingSafe = true;

    if (guestPcOut)
        *guestPcOut = guestPc;
    if (instructionCount)
        *instructionCount = static_cast<uint32_t>(count);
    if (stateHash)
        *stateHash = hash;
    return 1;
}


bool DynarecR5900::compileThumbBlock(const Interpreter &cpu,
    size_t maxInstructions)
{
    const bool arm9 = CpuBackendAccess::isArm9(cpu);
    if (arm9 != (targetCpuId == 0) || !CpuBackendAccess::isThumb(cpu) ||
        !memory || !maxInstructions)
        return false;

    synchronizeMemoryMap();
    constexpr size_t MAX_THUMB_BLOCK_INSTRUCTIONS = 24;
    maxInstructions =
        std::min(maxInstructions, MAX_THUMB_BLOCK_INSTRUCTIONS);

    uint16_t opcodes[MAX_THUMB_BLOCK_INSTRUCTIONS] = {};
    size_t count = 0;
    unsigned journalDemand = 0;
    const uint32_t guestPc =
        CpuBackendAccess::nextInstructionAddress(cpu);

    for (size_t i = 0; i < maxInstructions; i++)
    {
        uint16_t opcode = 0;
        if (i == 0)
            opcode = static_cast<uint16_t>(
                CpuBackendAccess::pipelineOpcode(cpu, 0));
        else if (i == 1)
            opcode = static_cast<uint16_t>(
                CpuBackendAccess::pipelineOpcode(cpu, 1));
        else
        {
            const uint32_t address =
                guestPc + static_cast<uint32_t>(i * 2);
            const uint32_t offset = address & 0xFFFu;
            uint8_t *page = memory->getDirectReadPage(targetCpuId != 0,
                address);
            if (!page || offset > 0xFFEu)
                break;
            opcode = static_cast<uint16_t>(
                page[offset] |
                (static_cast<uint16_t>(page[offset + 1]) << 8));
        }

        Ps2Thumb::Decoded decoded;
        if (!Ps2Thumb::decode(opcode,
            guestPc + static_cast<uint32_t>(i * 2), &decoded))
            break;

        // CPU-specific Thumb control-flow restrictions.
        // ARM7 has no BLX-register. ARM9 POP {...,pc} remains outside the
        // first live subset until its mode-switch commit path is separately
        // differential-gated.
        if (targetCpuId != 0 &&
            (decoded.kind == Ps2Thumb::BRANCH_LINK_EXCHANGE ||
             decoded.kind == Ps2Thumb::LONG_BRANCH_LINK_EXCHANGE))
            break;

        if (decoded.kind == Ps2Thumb::ARM_STORE)
        {
            Ps2ArmAlu::DecodedMultiBlockTransfer multi;
            unsigned stores = Ps2ArmAlu::decodeMultiBlockTransfer(decoded.armOpcode, &multi)
                ? multi.count : 1;
            auto extra = ArmExtraMem::decode(decoded.armOpcode);
            if (extra.stores) stores = extra.stores;
            if (journalDemand + stores > 16) break;
            journalDemand += stores;
        }
        opcodes[count++] = opcode;
        if (decoded.terminal)
            break;
    }

    if (!count)
        return false;

    uint32_t *entry = nullptr;
    uint32_t hostWords = 0;
    return emitThumbSequence(opcodes, count, guestPc,
        &entry, &hostWords) && entry && hostWords;
}

bool DynarecR5900::compileArm7ThumbBlock(const Interpreter &cpu,
    size_t maxInstructions)
{
    if (targetCpuId != 1)
        return false;
    return compileThumbBlock(cpu, maxInstructions);
}

int DynarecR5900::runArm7ThumbDifferentialSelfTest(Interpreter &cpu,
    uint32_t *guestPcOut, uint32_t *instructionCount,
    uint32_t *stateHash, size_t maxInstructions)
{
    if (CpuBackendAccess::isArm9(cpu) || !CpuBackendAccess::isThumb(cpu) ||
        !memory)
        return 0;

    synchronizeMemoryMap();
    const uint32_t guestPc =
        CpuBackendAccess::nextInstructionAddress(cpu);
    R5900CompiledBlock *block = findMutableBlock(guestPc, true);
    if (!block || (!block->differentialVerified && block->guestInstructions > maxInstructions))
    {
        if (!compileArm7ThumbBlock(cpu, maxInstructions))
            return 0;
        block = findMutableBlock(guestPc, true);
    }
    if (!block || !block->hostCode || !block->guestInstructions ||
        block->maxMemoryWrites > 16)
        return 0;

    if (!blockCodeMatches(block) ||
        block->entryOpcode0 != CpuBackendAccess::pipelineOpcode(cpu, 0) ||
        (block->guestInstructions >= 2 &&
         block->entryOpcode1 != CpuBackendAccess::pipelineOpcode(cpu, 1)))
        return 0;

    uint32_t savedRegs[16] = {};
    for (int i = 0; i < 16; i++)
        savedRegs[i] = CpuBackendAccess::readReg(cpu, i);
    const uint32_t savedCpsr = CpuBackendAccess::readCpsr(cpu);
    const uint32_t savedPipeline0 =
        CpuBackendAccess::pipelineOpcode(cpu, 0);
    const uint32_t savedPipeline1 =
        CpuBackendAccess::pipelineOpcode(cpu, 1);

    ArmAluState generated = {};
    for (int i = 0; i < 16; i++)
        generated.r[i] = savedRegs[i];
    const uint16_t deadEntry = static_cast<uint16_t>(
        (block->writeMask & 0x7FFFu) & ~block->inputMask);
    for (uint8_t reg = 0; reg < 15; ++reg)
        if (deadEntry & (1u << reg))
            generated.r[reg] = 0xA5A50000u ^ (reg * 0x11111111u);
    generated.cpsr = savedCpsr;
    initArmSystemState(generated,cpu);
    const uint32_t savedSpsr = generated.spsr;
    generated.nextPc = block->guestEndPc;
    generated.memory = memory;
    generated.cpuId = 1;

    typedef void (*ThumbDifferentialFunction)(ArmAluState *);
    ThumbDifferentialFunction function =
        reinterpret_cast<ThumbDifferentialFunction>(block->hostCode);

    ArmMemoryWrite generatedWrites[16] = {};
    uint32_t generatedWriteCount = 0;
    {
        ArmMemoryWriteGuard generatedGuard(&generated);
        function(&generated);
        if (generated.memoryFault)
        {
            generatedGuard.restoreNow();
            CpuBackendAccess::restoreStraightLineState(cpu, savedRegs,
                savedCpsr, savedPipeline0, savedPipeline1);
            if (block->guestInstructions > 2 && !block->differentialVerified)
            {
                DYNAREC_PROFILE(profile.activePrefixRetries++);
                return runArm7ThumbDifferentialSelfTest(cpu, guestPcOut, instructionCount,
                    stateHash, std::max<size_t>(2, block->guestInstructions / 2));
            }
            return 0;
        }

        generatedWriteCount = generated.writeCount;
        if (generatedWriteCount > 16)
        {
            generatedGuard.restoreNow();
            CpuBackendAccess::restoreStraightLineState(cpu, savedRegs,
                savedCpsr, savedPipeline0, savedPipeline1);
            return -1;
        }
        for (uint32_t i = 0; i < generatedWriteCount; i++)
            generatedWrites[i] = generated.writes[i];
        generatedGuard.restoreNow();
    }

    if (block->writesMemory && !generatedWriteCount) return 0;
    if (generatedWriteCount > block->maxMemoryWrites) return -1;
    for (uint32_t i = 0; i < generatedWriteCount; ++i)
        if (arm7StoreTouchesCode(block, generatedWrites[i].address,
                generatedWrites[i].size))
            return 0;

    MemoryWriteJournal interpreterWrites;
    memory->beginWriteJournal(&interpreterWrites, true);
    bool interpreterOk = true;
    uint32_t interpreterCycles = 0;
    for (uint32_t i = 0; i < block->guestInstructions; i++)
    {
        const int cycles = cpu.runOpcode();
        if (cycles <= 0)
        {
            interpreterOk = false;
            break;
        }
        interpreterCycles += static_cast<uint32_t>(cycles);
    }
    memory->endWriteJournal(&interpreterWrites);

    bool writesMatch = !interpreterWrites.overflow &&
        interpreterWrites.count == generatedWriteCount;
    if (writesMatch)
    {
        for (uint32_t i = 0; i < generatedWriteCount; i++)
        {
            const MemoryWriteJournalEntry &actual =
                interpreterWrites.entries[i];
            const ArmMemoryWrite &expected = generatedWrites[i];
            if (actual.address != expected.address ||
                actual.before != expected.before ||
                actual.after != expected.after ||
                actual.size != expected.size)
            {
                writesMatch = false;
                break;
            }
        }
    }

    bool cyclesMatch = (interpreterCycles >= block->minCycles && interpreterCycles <= block->cycles) &&
                       (generated.cycles >= block->minCycles && generated.cycles <= block->cycles) &&
                       ((interpreterCycles > generated.cycles) ? (interpreterCycles - generated.cycles <= 2) : (generated.cycles - interpreterCycles <= 2));

    if (block->writesMemory) cyclesMatch = cyclesMatch && interpreterCycles == generated.cycles;

    uint32_t actualSpsr=0;
    const bool actualSpsrValid=CpuBackendAccess::readSpsr(cpu,actualSpsr);
    bool savedStatusMatch = actualSpsrValid==generated.spsrValid && actualSpsr==generated.spsr;
    bool match = savedStatusMatch && interpreterOk && writesMatch &&
        CpuBackendAccess::readCpsr(cpu) == generated.cpsr &&
        CpuBackendAccess::nextInstructionAddress(cpu) ==
            generated.nextPc &&
        cyclesMatch;

    uint32_t hash = 2166136261u;
    for (int i = 0; i < 15; i++)
    {
        const uint32_t value = CpuBackendAccess::readReg(cpu, i);
        if (value != generated.r[i])
            match = false;
        hash ^= value;
        hash *= 16777619u;
    }
    hash ^= CpuBackendAccess::readCpsr(cpu);
    hash *= 16777619u;
    hash ^= CpuBackendAccess::nextInstructionAddress(cpu);
    hash *= 16777619u;
    hash ^= interpreterCycles;
    hash *= 16777619u;
    hash ^= block->guestInstructions;
    hash *= 16777619u;
    for (uint32_t i = 0; i < generatedWriteCount; i++)
    {
        hash ^= generatedWrites[i].address;
        hash *= 16777619u;
        hash ^= generatedWrites[i].after;
        hash *= 16777619u;
        hash ^= generatedWrites[i].size;
        hash *= 16777619u;
    }

    memory->rollbackWriteJournal(interpreterWrites);
    CpuBackendAccess::writeSpsr(cpu,savedSpsr);
    CpuBackendAccess::restoreStraightLineState(cpu, savedRegs,
        savedCpsr, savedPipeline0, savedPipeline1);

    block = findMutableBlock(guestPc, true);
    if (block)
    {
        block->differentialVerified = match;
        block->arm7TimingSafe = match;
    }

    if (guestPcOut)
        *guestPcOut = guestPc;
    if (instructionCount)
        *instructionCount = block ? block->guestInstructions : 0;
    if (stateHash)
        *stateHash = hash;
    return match ? 1 : -1;
}


int DynarecR5900::runArm9ThumbDifferentialSelfTest(Interpreter &cpu,
    uint32_t *guestPcOut, uint32_t *instructionCount,
    uint32_t *stateHash, size_t maxInstructions)
{
    if (!CpuBackendAccess::isArm9(cpu) || !CpuBackendAccess::isThumb(cpu) ||
        !memory || targetCpuId != 0)
        return 0;

    synchronizeMemoryMap();
    const uint32_t guestPc =
        CpuBackendAccess::nextInstructionAddress(cpu);
    R5900CompiledBlock *block = findMutableBlock(guestPc, true);
    if (!block || (!block->differentialVerified && block->guestInstructions > maxInstructions))
    {
        if (!compileThumbBlock(cpu, maxInstructions))
            return 0;
        block = findMutableBlock(guestPc, true);
    }

    // Scalar Thumb stores use the same bounded transactional journal as
    // ARM9 ARM blocks. Reject only malformed write metadata; generated and
    // interpreter writes are compared and rolled back below before live
    // admission.
    if (!block || !block->hostCode || !block->guestInstructions ||
        (block->writesMemory && !block->maxMemoryWrites) ||
        block->maxMemoryWrites > 16)
        return 0;

    uint32_t savedRegs[16] = {};
    for (int i = 0; i < 16; i++)
        savedRegs[i] = CpuBackendAccess::readReg(cpu, i);
    const uint32_t savedCpsr = CpuBackendAccess::readCpsr(cpu);
    const uint32_t savedPipeline0 =
        CpuBackendAccess::pipelineOpcode(cpu, 0);
    const uint32_t savedPipeline1 =
        CpuBackendAccess::pipelineOpcode(cpu, 1);

    ArmAluState generated = {};
    for (int i = 0; i < 16; i++)
        generated.r[i] = savedRegs[i];
    const uint16_t deadEntry = static_cast<uint16_t>(
        (block->writeMask & 0x7FFFu) & ~block->inputMask);
    for (uint8_t reg = 0; reg < 15; ++reg)
        if (deadEntry & (1u << reg))
            generated.r[reg] = 0xA5A50000u ^ (reg * 0x11111111u);
    generated.cpsr = savedCpsr;
    initArmSystemState(generated,cpu);
    const uint32_t savedSpsr = generated.spsr;
    generated.nextPc = block->guestEndPc;
    generated.memory = memory;
    generated.cpuId = 0;

    typedef void (*ThumbDifferentialFunction)(ArmAluState *);
    ThumbDifferentialFunction function =
        reinterpret_cast<ThumbDifferentialFunction>(block->hostCode);

    ArmMemoryWrite generatedWrites[16] = {};
    uint32_t generatedWriteCount = 0;
    {
        // Thumb stores must be proven transactionally just like ARM stores.
        // Generated writes are visible while the block executes so dependent
        // loads observe them, then rolled back before the interpreter path.
        ArmMemoryWriteGuard generatedGuard(&generated);
        function(&generated);
        if (generated.memoryFault)
        {
            generatedGuard.restoreNow();
            CpuBackendAccess::restoreStraightLineState(cpu, savedRegs,
                savedCpsr, savedPipeline0, savedPipeline1);
            if (block->guestInstructions > 2 && !block->differentialVerified)
            {
                DYNAREC_PROFILE(profile.activePrefixRetries++);
                return runArm9ThumbDifferentialSelfTest(cpu, guestPcOut, instructionCount,
                    stateHash, std::max<size_t>(2, block->guestInstructions / 2));
            }
            return 0;
        }

        generatedWriteCount = generated.writeCount;
        if (generatedWriteCount > 16)
        {
            generatedGuard.restoreNow();
            CpuBackendAccess::restoreStraightLineState(cpu, savedRegs,
                savedCpsr, savedPipeline0, savedPipeline1);
            return -1;
        }
        for (uint32_t i = 0; i < generatedWriteCount; i++)
            generatedWrites[i] = generated.writes[i];
        generatedGuard.restoreNow();
    }

    MemoryWriteJournal interpreterWrites;
    memory->beginWriteJournal(&interpreterWrites, false);
    bool interpreterOk = true;
    uint32_t interpreterCycles = 0;
    for (uint32_t i = 0; i < block->guestInstructions; i++)
    {
        const int cycles = cpu.runOpcode();
        if (cycles <= 0)
        {
            interpreterOk = false;
            break;
        }
        interpreterCycles += static_cast<uint32_t>(cycles);
    }
    memory->endWriteJournal(&interpreterWrites);

    bool writesMatch = !interpreterWrites.overflow &&
        interpreterWrites.count == generatedWriteCount;
    if (writesMatch)
    {
        for (uint32_t i = 0; i < generatedWriteCount; i++)
        {
            const MemoryWriteJournalEntry &actual =
                interpreterWrites.entries[i];
            const ArmMemoryWrite &expected = generatedWrites[i];
            if (actual.address != expected.address ||
                actual.before != expected.before ||
                actual.after != expected.after ||
                actual.size != expected.size)
            {
                writesMatch = false;
                break;
            }
        }
    }

    uint32_t actualSpsr=0;
    const bool actualSpsrValid=CpuBackendAccess::readSpsr(cpu,actualSpsr);
    bool savedStatusMatch = actualSpsrValid==generated.spsrValid && actualSpsr==generated.spsr;
    bool match = savedStatusMatch && interpreterOk && writesMatch &&
        CpuBackendAccess::readCpsr(cpu) == generated.cpsr &&
        CpuBackendAccess::nextInstructionAddress(cpu) ==
            generated.nextPc &&
        interpreterCycles == generated.cycles;

    uint32_t hash = 2166136261u;
    for (int i = 0; i < 15; i++)
    {
        const uint32_t value = CpuBackendAccess::readReg(cpu, i);
        if (value != generated.r[i])
            match = false;
        hash ^= value;
        hash *= 16777619u;
    }
    hash ^= CpuBackendAccess::readCpsr(cpu);
    hash *= 16777619u;
    hash ^= CpuBackendAccess::nextInstructionAddress(cpu);
    hash *= 16777619u;
    hash ^= interpreterCycles;
    hash *= 16777619u;
    hash ^= block->guestInstructions;
    hash *= 16777619u;
    for (uint32_t i = 0; i < generatedWriteCount; i++)
    {
        hash ^= generatedWrites[i].address;
        hash *= 16777619u;
        hash ^= generatedWrites[i].after;
        hash *= 16777619u;
        hash ^= generatedWrites[i].size;
        hash *= 16777619u;
    }

    memory->rollbackWriteJournal(interpreterWrites);
    CpuBackendAccess::writeSpsr(cpu,savedSpsr);
    CpuBackendAccess::restoreStraightLineState(cpu, savedRegs,
        savedCpsr, savedPipeline0, savedPipeline1);

    block = findMutableBlock(guestPc, true);
    if (block)
        block->differentialVerified = match;

    if (guestPcOut)
        *guestPcOut = guestPc;
    if (instructionCount)
        *instructionCount = block ? block->guestInstructions : 0;
    if (stateHash)
        *stateHash = hash;
    if (match)
        DYNAREC_PROFILE(profile.activeThumbDifferentialPasses++);
    return match ? 1 : -1;
}


int DynarecR5900::runArm7AluBranchDifferentialSelfTest(Interpreter &cpu,
    uint32_t *guestPcOut, uint32_t *instructionCount, uint32_t *stateHash)
{
    if (CpuBackendAccess::isArm9(cpu) || CpuBackendAccess::isThumb(cpu))
        return 0;

    uint32_t guestPc = CpuBackendAccess::nextInstructionAddress(cpu);
    R5900CompiledBlock *block = findMutableBlock(guestPc, false);
    if (!block || !block->hostCode || !block->guestInstructions ||
        block->maxMemoryWrites > 16)
        return 0;

    if (!blockCodeMatches(block) ||
        block->entryOpcode0 != CpuBackendAccess::pipelineOpcode(cpu, 0) ||
        (block->guestInstructions >= 2 &&
         block->entryOpcode1 != CpuBackendAccess::pipelineOpcode(cpu, 1)))
        return 0;

    uint32_t savedRegs[16] = {};
    for (int i = 0; i < 16; i++)
        savedRegs[i] = CpuBackendAccess::readReg(cpu, i);
    uint32_t savedCpsr = CpuBackendAccess::readCpsr(cpu);
    uint32_t savedPipeline0 = CpuBackendAccess::pipelineOpcode(cpu, 0);
    uint32_t savedPipeline1 = CpuBackendAccess::pipelineOpcode(cpu, 1);

    ArmAluState generated = {};
    for (int i = 0; i < 16; i++)
        generated.r[i] = savedRegs[i];
    const uint16_t deadEntry = static_cast<uint16_t>(
        (block->writeMask & 0x7FFFu) & ~block->inputMask);
    for (uint8_t reg = 0; reg < 15; ++reg)
        if (deadEntry & (1u << reg))
            generated.r[reg] = 0xA5A50000u ^ (reg * 0x11111111u);
    generated.cpsr = savedCpsr;
    initArmSystemState(generated,cpu);
    const uint32_t savedSpsr = generated.spsr;
    generated.nextPc = block->guestEndPc;
    generated.memory = memory;
    generated.cpuId = 1;

    typedef void (*Arm7DifferentialFunction)(ArmAluState *);
    Arm7DifferentialFunction function =
        reinterpret_cast<Arm7DifferentialFunction>(block->hostCode);

    ArmMemoryWrite generatedWrites[16] = {};
    uint32_t generatedWriteCount = 0;
    {
        ArmMemoryWriteGuard generatedGuard(&generated);
        function(&generated);
        if (generated.memoryFault)
            return 0;

        generatedWriteCount = generated.writeCount;
        if (generatedWriteCount > 16)
            return -1;
        for (uint32_t i = 0; i < generatedWriteCount; i++)
            generatedWrites[i] = generated.writes[i];
        generatedGuard.restoreNow();
    }

    if (block->writesMemory && !generatedWriteCount) return 0;
    if (generatedWriteCount > block->maxMemoryWrites) return -1;
    for (uint32_t i = 0; i < generatedWriteCount; ++i)
        if (arm7StoreTouchesCode(block, generatedWrites[i].address,
                generatedWrites[i].size))
            return 0;

    MemoryWriteJournal interpreterWrites;
    memory->beginWriteJournal(&interpreterWrites, true);

    bool interpreterOk = true;
    uint32_t interpreterCycles = 0;
    for (uint32_t i = 0; i < block->guestInstructions; i++)
    {
        int cycles = cpu.runOpcode();
        if (cycles <= 0)
        {
            interpreterOk = false;
            break;
        }
        interpreterCycles += static_cast<uint32_t>(cycles);
    }
    memory->endWriteJournal(&interpreterWrites);

    bool writesMatch = !interpreterWrites.overflow &&
        interpreterWrites.count == generatedWriteCount;
    if (writesMatch)
    {
        for (uint32_t i = 0; i < generatedWriteCount; i++)
        {
            const MemoryWriteJournalEntry &actual = interpreterWrites.entries[i];
            const ArmMemoryWrite &expected = generatedWrites[i];
            if (actual.address != expected.address ||
                actual.before != expected.before ||
                actual.after != expected.after ||
                actual.size != expected.size)
            {
                writesMatch = false;
                break;
            }
        }
    }

    bool cyclesMatch = (interpreterCycles >= block->minCycles && interpreterCycles <= block->cycles) &&
                       (generated.cycles >= block->minCycles && generated.cycles <= block->cycles) &&
                       ((interpreterCycles > generated.cycles) ? (interpreterCycles - generated.cycles <= 2) : (generated.cycles - interpreterCycles <= 2));

    if (block->writesMemory) cyclesMatch = cyclesMatch && interpreterCycles == generated.cycles;

    uint32_t actualSpsr=0;
    const bool actualSpsrValid=CpuBackendAccess::readSpsr(cpu,actualSpsr);
    bool savedStatusMatch = actualSpsrValid==generated.spsrValid && actualSpsr==generated.spsr;
    bool match = savedStatusMatch && interpreterOk && writesMatch &&
        CpuBackendAccess::readCpsr(cpu) == generated.cpsr &&
        CpuBackendAccess::nextInstructionAddress(cpu) == generated.nextPc &&
        cyclesMatch;

    uint32_t hash = 2166136261u;
    for (int i = 0; i < 15; i++)
    {
        uint32_t value = CpuBackendAccess::readReg(cpu, i);
        if (value != generated.r[i])
            match = false;
        hash ^= value;
        hash *= 16777619u;
    }
    hash ^= CpuBackendAccess::readCpsr(cpu);
    hash *= 16777619u;
    hash ^= CpuBackendAccess::nextInstructionAddress(cpu);
    hash *= 16777619u;
    hash ^= interpreterCycles;
    hash *= 16777619u;
    hash ^= block->guestInstructions;
    hash *= 16777619u;
    for (uint32_t i = 0; i < generatedWriteCount; i++)
    {
        hash ^= generatedWrites[i].address;
        hash *= 16777619u;
        hash ^= generatedWrites[i].after;
        hash *= 16777619u;
    }

    memory->rollbackWriteJournal(interpreterWrites);
    CpuBackendAccess::writeSpsr(cpu,savedSpsr);
    CpuBackendAccess::restoreStraightLineState(cpu, savedRegs, savedCpsr,
        savedPipeline0, savedPipeline1);

    if (guestPcOut)
        *guestPcOut = guestPc;
    if (instructionCount)
        *instructionCount = block->guestInstructions;
    if (stateHash)
        *stateHash = hash;

    block->differentialVerified = match;
    return match ? 1 : -1;
}



namespace
{
bool usefulActiveGuestBlock(const R5900CompiledBlock *block)
{
    if (!block || !block->guestInstructions) return false;
    if (block->guestInstructions >= 2) return true;
    if (!block->thumb) return ArmPcOps::decode(block->entryOpcode0).terminal ||
        ArmExtraMem::decode(block->entryOpcode0).terminal;
    Ps2Thumb::Decoded d;
    return Ps2Thumb::decode(static_cast<uint16_t>(block->entryOpcode0), block->guestPc, &d) &&
        (d.kind == Ps2Thumb::POP_PC || d.kind == Ps2Thumb::BRANCH_EXCHANGE ||
         d.kind == Ps2Thumb::BRANCH_LINK_EXCHANGE || d.kind == Ps2Thumb::LONG_BRANCH_LINK ||
         d.kind == Ps2Thumb::LONG_BRANCH_LINK_EXCHANGE);
}
}

// Guarded native fusion: both constituent blocks have passed their live
// differential gate and their actual instruction bytes were checked before
// entering the leaf. Live NZCV may change; mode/interrupt state cannot.
// No guest-visible event or memory write can occur inside.
int DynarecR5900::runNativeAluVariant(Interpreter &cpu, R5900CompiledBlock *block,
    uint32_t budget, uint32_t *guestInstructions)
{
    if (!nativeTraceEnabled || !block || block->nativePrefixLength < 2 || !block->activeReady) return 0;
    const unsigned stride = block->thumb ? 2u : 4u;
    R5900NativeVariant *variant = nullptr;
    R5900CompiledBlock *next = nullptr;
    unsigned count = block->guestInstructions;
    unsigned firstCount = count;
    bool budgeted = false;
    const unsigned firstCycles=NativeAluTrace::maxCycles(block->nativeExtraCycles,count);
    if (budget < firstCycles || !block->nativeAlu)
    {
        // Also salvage a pure ALU prefix of a mixed block when its full
        // instruction/cycle count cannot fit. It is separately differential
        // checked below, so no suffix memory/branch side effect is skipped.
        const unsigned fit = NativeAluTrace::fitPrefix(block->nativeExtraCycles,block->nativePrefixLength,budget);
        if (fit < 2 || (fit == count && block->nativeAlu)) return 0;
        // Compile once for the full eligible ALU span, then select the
        // longest safe prefix on every call, without recompiling for a new
        // slice length or losing capacity to fixed tiers.
        budgeted = true;
        firstCount = block->nativePrefixLength;
        count = fit;
        variant = &block->nativePrefix;
    }
    else
    {
        if (!block->nativeAlu || budget - firstCycles < 2) return 0;
        next = findMutableBlock(block->guestEndPc, block->thumb);
        if (!next || !next->activeReady || !next->nativeAlu ||
            (targetCpuId && !next->arm7TimingSafe) ||
            !compileThrottle.canRetry(next->guestPc | (next->thumb ? 1u : 0u)) ||
            NativeAluTrace::maxCycles(next->nativeExtraCycles,next->guestInstructions) > budget - firstCycles ||
            count + next->guestInstructions > NativeAluTrace::MAX_OPS ||
            !blockCodeMatches(next)) return 0;
        count += next->guestInstructions;
        variant = &block->nativeTrace;
    }
    uint32_t *successor = next ? next->hostCode : nullptr;
    const unsigned compiledCount = budgeted ? firstCount : count;
    // Keep the warm-up and rejection state attached to the exact source
    // and successor identity. Cache recycling/invalidation clears it along
    // with the owning block; no stale executable pointer is ever reused.
    if (variant->count != compiledCount || variant->successor != successor)
    {
        *variant=R5900NativeVariant();
        variant->count=compiledCount;
        variant->successor=successor;
    }
    if (variant->rejected) return 0;
    if (!variant->code)
    {
        if (!NativeAluTrace::warmVariant(variant->requests,budgeted))
        {
            DYNAREC_PROFILE(profile.activeNativeColdDefers++);
            return 0;
        }
        const unsigned reserve = budgeted ? NativeAluTrace::reservePrefixWords(compiledCount) :
            NativeAluTrace::reserveWords(compiledCount);
        if (!NativeAluTrace::variantFitsCache(cache.usedBytes(),cache.capacity(),reserve) ||
            reserve > cache.largestFreeBytes()/sizeof(uint32_t))
        {
            DYNAREC_PROFILE(profile.activeNativeCacheDefers++);
            return 0;
        }
        if (!compileThrottle.acquireOptional())
        {
            DYNAREC_PROFILE(profile.activeNativeQuotaDefers++;
                if (compileThrottle.timeLimited()) profile.activeCompileTimeDefers++);
            return 0;
        }
        CompileWorkScope work(compileThrottle, profile);
        NativeAluTrace::Plan plan;
        auto append = [&](const R5900CompiledBlock *candidate, unsigned limit)
        {
            for(unsigned i=0;i<limit;++i)
            {
                if(candidate->thumb)
                {
                    uint16_t op;
                    std::memcpy(&op,candidate->codeOpcodes+i*2,2);
                    if(!NativeAluTrace::appendThumb(plan,op,candidate->guestPc+i*2)) return false;
                }
                else
                {
                    uint32_t op;
                    std::memcpy(&op,candidate->codeOpcodes+i*4,4);
                    if(!NativeAluTrace::append(plan,op,targetCpuId != 0)) return false;
                }
            }
            return true;
        };
        if (!append(block,firstCount) || (next && !append(next,next->guestInstructions)))
        {
            *variant=R5900NativeVariant();
            variant->successor=successor; variant->count=compiledCount; variant->rejected=true;
            return 0;
        }
        uint32_t *code = cache.reserveWords(reserve);
        if (!code) return 0;
        unsigned words = NativeAluTrace::emit(plan,block->guestPc,stride,code,budgeted);
        if (!words || words > reserve) return 0;
        cache.commitWords(words);
        cache.syncExecutable(code,code+words);
        // Extra on-target differential check for the exact fused/prefix
        // sequence, before it is admitted to the live dispatch path.
        ArmAluState initial = {};
        uint32_t expected[16];
        for (unsigned r=0;r<16;++r)
            initial.r[r]=expected[r]=CpuBackendAccess::readReg(cpu,r);
        initial.cpsr=CpuBackendAccess::readCpsr(cpu);
        uint32_t flags=initial.cpsr;
        initial.spsrValid=CpuBackendAccess::readSpsr(cpu,initial.spsr);
        uint32_t saved=initial.spsr;
        bool valid=true;
        unsigned expectedCycles=0;
        uint16_t expectedWrites=0;
        for(unsigned i=0;i<plan.count && valid;++i)
        {
            unsigned step=NativeAluTrace::referenceStep(plan,i,expected,&flags,&saved,initial.spsrValid);
            valid &= step!=0; expectedCycles+=step;
            expectedWrites |= plan.writeMasks[i];
            // Validate every entry length of a budgeted leaf on the target.
            // A fixed fused leaf only has its full-length exit.
            if (!valid || i+1<2 || (!budgeted && i+1!=plan.count)) continue;
            ArmAluState check=initial;
            check.cycleLimit=i+1;
            reinterpret_cast<void (*)(ArmAluState*)>(code)(&check);
            valid &= check.cycles==expectedCycles && check.guestExecuted==i+1 &&
                check.nextPc==block->guestPc+(i+1)*stride && check.cpsr==flags && check.spsr==saved &&
                (!budgeted || check.writeCount==expectedWrites) &&
                !std::memcmp(check.r,expected,sizeof(expected));
        }
        if (!valid)
        {
            *variant=R5900NativeVariant();
            variant->successor=successor; variant->count=compiledCount; variant->rejected=true;
            DYNAREC_PROFILE(profile.activeVerifyFallbacks++);
            return 0;
        }
        variant->rejected=false;
        variant->code=code; variant->successor=successor;
        variant->hostWords=words;
        variant->inputs=plan.inputs; variant->writes=plan.writes;
        variant->usesFlags=plan.readsCpsr;
        variant->usesSpsr=plan.usesSpsr;
        variant->count=compiledCount;
        variant->maxCycles=NativeAluTrace::maxCycles(plan.extraCycles,compiledCount);
        DYNAREC_PROFILE(profile.activeNativeVariants++);
    }
    const unsigned maxCycles = budgeted ?
        NativeAluTrace::maxCycles(block->nativeExtraCycles,count) : variant->maxCycles;
    if (maxCycles>budget) return 0;
    ArmAluState state;
    uint32_t liveCpsr=CpuBackendAccess::readCpsr(cpu);
    uint16_t inputs=variant->inputs;
    while(inputs)
    {
        unsigned reg=__builtin_ctz(static_cast<unsigned>(inputs));
        state.r[reg]=CpuBackendAccess::readReg(cpu,reg);
        inputs &= inputs-1;
    }
    state.cpsr=liveCpsr;
    if (variant->usesSpsr) state.spsrValid=CpuBackendAccess::readSpsr(cpu,state.spsr);
    const uint32_t saved=state.spsr;
    state.cycles=state.guestExecuted=0;
    state.cycleLimit=count;
    state.writeCount=0;
    state.nextPc=0;
    reinterpret_cast<void (*)(ArmAluState*)>(variant->code)(&state);
    if (state.cycles<count || state.cycles>maxCycles || state.guestExecuted!=count ||
        state.nextPc!=block->guestPc+count*stride ||
        ((state.cpsr ^ liveCpsr) & 0xFFu) ||
        (budgeted && (state.writeCount & ~static_cast<uint32_t>(variant->writes)))) return 0;
    uint8_t regs[15], n=0;
    uint16_t writes=budgeted ? static_cast<uint16_t>(state.writeCount) : variant->writes;
    while(writes)
    {
        unsigned reg=__builtin_ctz(static_cast<unsigned>(writes));
        regs[n++]=reg;
        writes &= writes-1;
    }
    // For an in-block prefix, both upcoming opcodes were already checked
    // against the immutable snapshot. No need to fetch the pipeline again.
    const bool knownPipeline = !next && count + 2 <= block->guestInstructions;
    bool committed;
    if (knownPipeline)
    {
        uint32_t op0=0, op1=0;
        std::memcpy(&op0,block->codeOpcodes+count*stride,stride);
        std::memcpy(&op1,block->codeOpcodes+(count+1)*stride,stride);
        committed=CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu,
            state.r,regs,n,state.cpsr,state.nextPc,op0,op1);
    }
    else committed=CpuBackendAccess::commitBlockStateSparse(cpu,
        state.r,regs,n,state.cpsr,state.nextPc);
    if (!committed) return 0;
    if (variant->usesSpsr && state.spsrValid && state.spsr!=saved)
        CpuBackendAccess::writeSpsr(cpu,state.spsr);
    DYNAREC_PROFILE(if (knownPipeline) profile.activePipelineReuses++);
    if(guestInstructions) *guestInstructions=count;
    DYNAREC_PROFILE(profile.activeExecutions += next ? 2 : 1;
        profile.activeGuestInstructions += count;
        profile.activeCycles += state.cycles;
        if (next) { profile.activeNativeTraces++; profile.activeInternalChainBlocks++; }
        else profile.activeNativePrefixes++;
        if (variant->usesFlags) profile.activeFlaggedNativeExecutions++;
        if (block->thumb) { profile.activeThumbExecutions += next ? 2 : 1;
            profile.activeThumbGuestInstructions += count; profile.activeThumbCycles += state.cycles; });
    return static_cast<int>(state.cycles);
}

// Read-only register spins never need an executable-cache allocation,
// write journal or speculative JIT gate. Validate both live pipeline words
// and every instruction of the loop before committing the exact CPU state.
int DynarecR5900::runDirectCounterLoop(Interpreter &cpu, uint32_t guestPc,
    bool thumb, uint32_t op0, uint32_t op1, uint32_t budget, uint32_t *guestInstructions)
{
    if ((guestPc >> 24) != 2 && (guestPc >> 24) != 3) return 0;
    const unsigned entry = CounterLoop::isBackBranch(op0,thumb) ? 1u : 0u;
    if (!entry && !CounterLoop::isBackBranch(op1,thumb)) return 0;
    Core *core = CpuBackendAccess::getCore(cpu);
    if (!core || core->isGbaMode() || core->getSyncQuantum()) return 0;
    const unsigned stride = thumb ? 2u : 4u;
    const uint32_t base = guestPc-entry*stride;
    const unsigned offset = base & 4095u;
    if ((base >> 12) != (guestPc >> 12) || offset > 4096u-4*stride) return 0;
    const uint8_t *page=memory->getDirectReadPageCached(targetCpuId!=0,base);
    if (!page) return 0;

    uint32_t ops[4];
    uint16_t narrow[4];
    if (thumb)
    {
        std::memcpy(narrow,page+offset,sizeof(narrow));
        for (unsigned i=0;i<4;++i) ops[i]=narrow[i];
    }
    else
        std::memcpy(ops,page+offset,sizeof(ops));
    if (ops[entry]!=op0 || ops[entry+1]!=op1) return 0;

    bool reused;
    const auto &d = counterDecode.get(base | (thumb ? 1u : 0u), ops, [&] {
        return thumb ? CounterLoop::decode(narrow,2,base) : CounterLoop::decode(ops,2,base);
    }, reused);
    if (!d.valid) return 0;
    DYNAREC_PROFILE(if (reused) profile.activeCounterDecodeReuses++);
    // A validated, taken suffix may need three cycles. Report that exact
    // minimum rather than allocating a generic block for an impossible slot.
    if (entry && budget < 3u &&
        Ps2ArmAlu::conditionPassed(d.condition,CpuBackendAccess::readCpsr(cpu)))
        return -3;
    uint32_t regs[16];
    // Counted loops mutate one register; comparisons need only the decoded
    // sources (register shifts and PC operands are excluded by the decoder).
    regs[d.rn]=CpuBackendAccess::readReg(cpu,d.rn);
    if (!d.immediate) regs[d.rm]=CpuBackendAccess::readReg(cpu,d.rm);
    uint32_t flags=CpuBackendAccess::readCpsr(cpu),next=guestPc,cycles=0;
    const unsigned n=CounterLoop::runFrom(d,regs,flags,base,entry,next,cycles,budget);
    if (!n) return 0;
    const unsigned index=(next-base)/stride;
    if (index>2 || !CpuBackendAccess::commitBlockStateSparseKnownPipeline(
        cpu,regs,&d.reg,d.counted?1:0,flags,next,ops[index],ops[index+1])) return 0;
    if (guestInstructions) *guestInstructions=n;
    DYNAREC_PROFILE(profile.activeExecutions++; profile.activeGuestInstructions+=n;
        profile.activeCycles+=cycles; profile.activeCounterLoops++;
        profile.activeCounterGuest+=n; if (thumb) {
            profile.activeThumbExecutions++; profile.activeThumbGuestInstructions+=n;
            profile.activeThumbCycles+=cycles;
        });
    return static_cast<int>(cycles);
}

// The immediate disable/enable and saved-mask restore sequences use
// only register operations here. MSR, IRQ scheduling and mode switches
// stay in the interpreter. Both CPUs use the same byte validation.
int DynarecR5900::runDirectIrqPrefix(Interpreter &cpu, uint32_t guestPc,
    uint32_t op0, uint32_t op1, uint32_t budget, uint32_t *guestInstructions)
{
    const int entry = Arm7IrqPrefix::entryIndex(op0,op1);
    if (entry < 0 || budget < 2u) return 0;
    const uint32_t base = guestPc - static_cast<unsigned>(entry)*4u;
    const uint8_t *page = memory->getDirectReadPageCached(targetCpuId != 0, guestPc);
    Core *core = CpuBackendAccess::getCore(cpu);
    if (!page || !core || core->isGbaMode() ||
        (base >> 12) != (guestPc >> 12) || (base & 4095u) > 4076u) return 0;
    uint32_t ops[5];
    std::memcpy(ops,page+(base&4095u),sizeof(ops));
    if (ops[entry]!=op0 || ops[entry+1]!=op1) return 0;
    bool reused;
    const auto &d = irqDecode.get(base, ops, [&] {
        return Arm7IrqPrefix::decode(ops);
    }, reused);
    if (!d.valid) return 0;
    DYNAREC_PROFILE(if (reused) profile.activeIrqDecodeReuses++);
    uint32_t regs[16];
    regs[d.mrs] = CpuBackendAccess::readReg(cpu,d.mrs);
    regs[d.bic] = CpuBackendAccess::readReg(cpu,d.bic);
    if (!d.immediateOnly) regs[d.rm] = CpuBackendAccess::readReg(cpu,d.rm);
    const uint32_t cpsr = CpuBackendAccess::readCpsr(cpu);
    const bool arm9 = CpuBackendAccess::isArm9(cpu);
    const unsigned extra = arm9 && entry == 0 ? 1u : 0u;
    const unsigned n = Arm7IrqPrefix::run(d,regs,cpsr,entry,budget,arm9);
    if (!n) return 0;
    const unsigned next = entry+n;
    const unsigned cycles = n + extra;
    const uint8_t writes[] = {d.mrs,d.bic};
    const unsigned count = (entry == 0 && n > 1) ? 2u : 1u;
    if (!CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu,
        regs,writes+(entry!=0),count,cpsr,base+next*4u,ops[next],ops[next+1])) return 0;
    if (guestInstructions) *guestInstructions = n;
    DYNAREC_PROFILE(profile.activeExecutions++; profile.activeCycles += cycles;
        profile.activeGuestInstructions += n; profile.activeIrqPrefixes++);
    return static_cast<int>(cycles);
}

int DynarecR5900::runArm7ActiveAluBranchBlock(Interpreter &cpu,
    uint32_t cycleBudget, uint32_t *guestInstructions)
{
    if (guestInstructions)
        *guestInstructions = 0;

    DYNAREC_PROFILE(profile.activeAttempts++);
    if (!cycleBudget || CpuBackendAccess::isArm9(cpu))
    {
        DYNAREC_PROFILE(profile.activeStateFallbacks++);
        return 0;
    }

    const bool thumb = CpuBackendAccess::isThumb(cpu);
    uint32_t guestPc = CpuBackendAccess::nextInstructionAddress(cpu);
    if (cycleBudget < 2u)
    {
        DYNAREC_PROFILE(profile.activeBudgetFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
        return -2;
    }
    const uint32_t fastOp0 = CpuBackendAccess::pipelineOpcode(cpu,0);
    const uint32_t fastOp1 = CpuBackendAccess::pipelineOpcode(cpu,1);
    if (CounterLoop::isBackBranch(fastOp0,thumb) || CounterLoop::isBackBranch(fastOp1,thumb))
        if (const int direct = runDirectCounterLoop(cpu,guestPc,thumb,fastOp0,fastOp1,cycleBudget,guestInstructions))
            return direct;

    if (!thumb && Arm7IrqPrefix::entryIndex(fastOp0,fastOp1) >= 0)
        if (const int direct = runDirectIrqPrefix(cpu,guestPc,fastOp0,fastOp1,cycleBudget,guestInstructions))
            return direct;
    // A very common RAM wait loop is only three opcodes. Handle it before
    // allocating/validating a generic JIT block or creating a write journal.
    // Match the live pipeline and direct code page; only mapped RAM reads
    // qualify and the usual scheduler deadline still bounds every iteration.
    // Accept conditional test/branch suffixes only after verifying the
    // complete loop and both live pipeline words in the same RAM page.
    const int directPollEntry = !thumb && ((guestPc >> 24) == 2 || (guestPc >> 24) == 3)
        ? Arm9PollLoop::directEntry(fastOp0,fastOp1) : -1;
    if (directPollEntry >= 0)
    {
        Core *core = CpuBackendAccess::getCore(cpu);
        const uint8_t *page = memory->getDirectReadPageCached(1, guestPc);
        if (page && core && !core->isGbaMode() && !core->getSyncQuantum())
        {
            const unsigned entry = static_cast<unsigned>(directPollEntry);
            const uint32_t basePc = guestPc - entry * 4u;
            const uint32_t offset = basePc & 0xFFFu;
            if ((basePc >> 12) == (guestPc >> 12) && offset <= 0xFE8u)
            {
                uint32_t ops[5];
                std::memcpy(ops, page + offset, sizeof(ops));
                if (ops[entry] == fastOp0 && ops[entry+1] == fastOp1)
                {
                    bool reused;
                    const auto &d = pollDecode.get(basePc, ops, [&] {
                        auto decoded = Arm9PollLoop::decodeSimpleAnd(ops[0], ops[1], ops[2]);
                        return decoded.valid ? decoded : Arm9PollLoop::decode(ops,3,basePc);
                    }, reused);
                    if (d.valid)
                    {
                        DYNAREC_PROFILE(if (reused) profile.activePollDecodeReuses++);
                        const uint32_t cpsr = CpuBackendAccess::readCpsr(cpu);
                        const unsigned minimum = Arm9PollLoop::minimumEntryCycles<true>(d, entry, cpsr);
                        if (cycleBudget < minimum)
                        {
                            DYNAREC_PROFILE(profile.activeBudgetFallbacks++;
                                recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
                            return -static_cast<int>(minimum);
                        }
                        uint32_t regs[16]; // verified minimum above
                        regs[d.result] = CpuBackendAccess::readReg(cpu, d.result);
                        regs[d.base] = CpuBackendAccess::readReg(cpu, d.base);
                        if (!(d.opcode & 0x02000000u))
                            regs[d.opcode & 15u] = CpuBackendAccess::readReg(cpu, d.opcode & 15u);
                        uint32_t flags = cpsr, nextPc = guestPc, cycles = 0;
                        const unsigned n = Arm9PollLoop::runFrom<true>(d, regs, flags, basePc, entry, nextPc,
                            cycles, cycleBudget, [&](uint32_t address, unsigned width, uint32_t *value) {
                                if ((address >> 24) != 2 && (address >> 24) != 3) return false;
                                const uint8_t *data = memory->getDirectReadPageCached(1, address);
                                if (!data) return false;
                                data += address & 0xFFFu;
                                if (width == 4) std::memcpy(value, data, 4);
                                else if (width == 2)
                                {
                                    uint16_t half;
                                    std::memcpy(&half, data, 2);
                                    *value = half;
                                }
                                else *value = *data;
                                return true;
                            });
                        if (n)
                        {
                            const unsigned index = (nextPc - basePc) / 4u;
                            if (index <= 3 && CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu, regs,
                                    &d.result, 1, flags, nextPc, ops[index], ops[index+1]))
                            {
                                if (guestInstructions) *guestInstructions = n;
                                DYNAREC_PROFILE(profile.activeExecutions++;
                                    profile.activeGuestInstructions += n; profile.activeCycles += cycles;
                                    profile.activePollLoops++; profile.activePollGuest += n;
                                    profile.activeDirectPolls++; profile.activeDirectPollGuest += n;
                                    if (d.loadSize == 1) profile.activePollByteBlocks++;
                                    if (d.loadSize == 4) profile.activePollWordBlocks++;
                                    if (entry) profile.activePollResumes++);
                                return static_cast<int>(cycles);
                            }
                        }
                    }
                }
            }
        }
    }

    synchronizeMemoryMap();
    const uint32_t rejectKey = guestPc | (thumb ? 1u : 0u);

    // ARM7 direct-memory stores are eligible only after the exact same
    // transactional differential gate as reads. Never run privileged ops.
    auto conservativeArm7LiveSafe = [](const R5900CompiledBlock *candidate)
    {
        return usefulActiveGuestBlock(candidate) && candidate->arm7TimingSafe &&
            candidate->maxMemoryWrites <= 16;
    };

    if (!compileThrottle.canRetry(rejectKey))
    {
        DYNAREC_PROFILE(profile.activeCompileCooldown++);
        return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
    }
    R5900CompiledBlock *block = findMutableBlock(guestPc, thumb);
    auto entryMatches = [&](const R5900CompiledBlock *candidate) {
        const bool codeMatches = blockCodeMatches(candidate);
        if (!codeMatches) invalidateBlockKey(guestPc, thumb);
        return codeMatches &&
            candidate->entryOpcode0 == CpuBackendAccess::pipelineOpcode(cpu, 0) &&
            (candidate->guestInstructions < 2 ||
             candidate->entryOpcode1 == CpuBackendAccess::pipelineOpcode(cpu, 1));
    };
    if (block && !entryMatches(block)) return 0;
    if (!conservativeArm7LiveSafe(block))
    {
        ActiveRejectKind rejected = findActiveReject(rejectKey);
        if (rejected != ACTIVE_REJECT_NONE)
        {
            DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }

        if (!allowCompileAttempt(rejectKey, 2))
            return ARM9_BLOCK_RUNNER_FRAME_DEFER;
        CompileWorkScope work(compileThrottle, profile);

        if (!prepareCompileSpace())
        {
            DYNAREC_PROFILE(profile.activeCodeReclaimFailures++;
                if (blocks.size() >= 2048) profile.activeMetadataResets++;
                else profile.activeCodeCapacityResets++);
            reset();
        }
        block = nullptr; // cold compaction may invalidate vector pointers

        DYNAREC_PROFILE(profile.activeCompileMisses++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_COMPILE));
        if (thumb)
        {
            const int differential =
                runArm7ThumbDifferentialSelfTest(cpu, nullptr, nullptr,
                    nullptr, std::min<uint32_t>(cycleBudget, cycleBudget < 8 ? 4u : 24u));
            if (differential == 0) { compileThrottle.defer(rejectKey); return ARM9_BLOCK_RUNNER_PERMANENT_REJECT; }
            if (differential < 0)
            {
                cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
                DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
                return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
            }
        }
        else
        {
            int shadow = runArm7AluBranchShadowSelfTest(cpu, nullptr,
                nullptr, nullptr, std::min<uint32_t>(cycleBudget, cycleBudget < 8 ? 4u : 24u));
            if (shadow == 0) { compileThrottle.defer(rejectKey); return ARM9_BLOCK_RUNNER_PERMANENT_REJECT; }
            if (shadow < 0)
            {
                cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
                DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
                return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
            }
        }

        block = findMutableBlock(guestPc, thumb);
        if (!conservativeArm7LiveSafe(block))
        {
            cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
            DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }
    }

    if (!block->activeReady && !entryMatches(block)) return 0;

    if (block->activeReady && block->nativePrefixLength >= 2 &&
        (block->nativeAlu || cycleBudget < block->cycles))
    {
        int native = runNativeAluVariant(cpu, block, cycleBudget, guestInstructions);
        if (native > 0) return native;
    }

    uint32_t minimumCycles = block->minCycles
        ? block->minCycles
        : block->guestInstructions;
    if (block->counterLoop.valid) minimumCycles = 2;
    if (minimumCycles > cycleBudget && (block->nativePrefixLength < 2 || block->activeReady))
    {
        DYNAREC_PROFILE(profile.activeBudgetFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
        return -static_cast<int>(block->nativePrefixLength >= 2 && block->activeReady ? 2u : minimumCycles);
    }

    if (!block->activeReady)
    {
        if (!conservativeArm7LiveSafe(block) ||
            block->maxMemoryWrites > 16 ||
            ((block->readMask | block->writeMask) & 0x8000u))
        {
            cacheActiveReject(rejectKey, ACTIVE_REJECT_STATE);
            DYNAREC_PROFILE(profile.activeRejectedState++; profile.lastStateFaultPc = guestPc);
            DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_STATE));
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }

        if (!block->differentialVerified)
        {
            if (!allowCompileAttempt(rejectKey))
                return ARM9_BLOCK_RUNNER_FRAME_DEFER;
            CompileWorkScope work(compileThrottle, profile);
            int differential = thumb
                ? runArm7ThumbDifferentialSelfTest(cpu)
                : runArm7AluBranchDifferentialSelfTest(cpu);
            if (differential == 0) { compileThrottle.defer(rejectKey); return ARM9_BLOCK_RUNNER_PERMANENT_REJECT; }
            if (differential < 0)
            {
                cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
                DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
                return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
            }

            block = findMutableBlock(guestPc, thumb);
            if (!block || !block->differentialVerified ||
                !block->arm7TimingSafe)
            {
                cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
                DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
                return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
            }
        }

        block->activeReady = true;
        if (block->nativePrefixLength >= 2 && cycleBudget < block->cycles)
        {
            int native=runNativeAluVariant(cpu,block,cycleBudget,guestInstructions);
            if (native>0) return native;
            if (minimumCycles > cycleBudget) return -2;
        }
    }

    // Keep guest state resident across a short chain of already-verified
    // ARM7 read-only blocks, ending at the first actual store.
    ArmAluState state = {};
    uint16_t initializedMask = block->inputMask;
    uint16_t unionWriteMask = static_cast<uint16_t>(block->writeMask & 0x7FFFu);
    for (uint8_t i = 0; i < block->inputRegCount; i++)
    {
        uint8_t reg = block->inputRegs[i];
        state.r[reg] = CpuBackendAccess::readReg(cpu, reg);
    }

    uint32_t liveCpsr = CpuBackendAccess::readCpsr(cpu);
    state.cpsr = liveCpsr;
    initArmSystemState(state,cpu);
    const uint32_t initialSpsr = state.spsr;
    state.memory = memory;
    state.memoryFault = 0;
    state.writeCount = 0;
    state.cycles = 0;
    state.readCacheTag = block->cachedReadTag;
    state.readCachePage = block->cachedReadPage;
    state.writeCacheTag = block->cachedWriteTag;
    state.writeCachePage = block->cachedWritePage;
    state.cycleLimit = cycleBudget;
    state.guestExecuted = 0;
    state.cpuId = 1;

    ArmMemoryWriteGuard liveWrites(&state);
    constexpr uint32_t WRITE_JOURNAL_CAPACITY =
        sizeof(state.writes) / sizeof(state.writes[0]);
    // Keep chains bounded; a store terminates the chain and is committed
    // only after checking the memory journal and compiled-code overlap.
    constexpr uint32_t MAX_ARM7_RESIDENT_BLOCKS = 8;

    uint32_t totalCycles = 0;
    uint32_t executedGuest = 0;
    uint32_t executedBlocks = 0;
    R5900CompiledBlock *current = block;
    uint8_t unionCommitRegs[15] = {};
    uint8_t unionCommitRegCount = 0;
    bool buildingUnionCommit = false;

    while (current && executedBlocks < MAX_ARM7_RESIDENT_BLOCKS)
    {
        uint32_t remainingBudget = cycleBudget - totalCycles;
        uint32_t writesBefore = state.writeCount;
        state.nextPc = current->guestEndPc;
        state.guestExecuted = 0;
        state.cycles = 0;
        state.cycleLimit = remainingBudget;

        typedef void (*Arm7ActiveFunction)(ArmAluState *);
        Arm7ActiveFunction function =
            reinterpret_cast<Arm7ActiveFunction>(current->hostCode);
        if (current->counterLoop.valid)
            state.guestExecuted = CounterLoop::run(current->counterLoop,
                state.r, state.cpsr, current->guestPc, state.nextPc,
                state.cycles, remainingBudget);
        DYNAREC_PROFILE(if (state.guestExecuted) {
            profile.activeCounterLoops++; profile.activeCounterGuest+=state.guestExecuted; });
        if (!state.guestExecuted) {
            function(&state);
            DYNAREC_PROFILE(if (current->nativeAlu && current->nativeUsesFlags)
                profile.activeFlaggedNativeExecutions++);
        }
        uint32_t blockCycles = state.cycles;

        if (state.readCacheTag && state.readCachePage)
        {
            current->cachedReadTag = state.readCacheTag;
            current->cachedReadPage = state.readCachePage;
        }
        if (state.writeCacheTag && state.writeCachePage)
        {
            current->cachedWriteTag = state.writeCacheTag;
            current->cachedWritePage = state.writeCachePage;
        }

        uint32_t blockGuest = state.guestExecuted
            ? state.guestExecuted
            : current->guestInstructions;
        executedGuest += blockGuest;
        executedBlocks++;

        if (state.memoryFault || state.writeCount < writesBefore ||
            state.writeCount > WRITE_JOURNAL_CAPACITY ||
            ((state.cpsr ^ liveCpsr) & 0x1Fu) ||
            !blockCycles || blockCycles > remainingBudget)
        {
            if (blockCycles > remainingBudget)
            {
                DYNAREC_PROFILE(profile.activeBudgetFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
                return -static_cast<int>(minimumCycles);
            }

            // The journal guard restores all writes, and CPU registers have
            // not been committed. Cool down the precise failing successor,
            // not a potentially useful earlier block in the chain.
            const uint32_t faultKey = current->guestPc | (current->thumb ? 1u : 0u);
            compileThrottle.defer(faultKey);
            DYNAREC_PROFILE(
                profile.lastStateFaultPc = current->guestPc;
                if (state.memoryFault) profile.activeMemoryFaults++;
                else if (state.writeCount < writesBefore || state.writeCount > WRITE_JOURNAL_CAPACITY)
                    profile.activeJournalFaults++;
                else if ((state.cpsr ^ liveCpsr) & 0x1Fu) profile.activeModeFaults++;
                else if (!blockCycles) profile.activeZeroCycleFaults++;
            );
            DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, current->guestPc, R5900_ACTIVE_FALLBACK_STATE));
            return faultKey == rejectKey ? ARM9_BLOCK_RUNNER_PERMANENT_REJECT : 0;
        }

        totalCycles += blockCycles;

        uint16_t currentWriteMask = static_cast<uint16_t>(
            current->writeMask & 0x7FFFu);
        if (buildingUnionCommit)
        {
            uint16_t newWrites = static_cast<uint16_t>(
                currentWriteMask & ~unionWriteMask);
            if (newWrites)
                for (uint8_t i = 0; i < current->writeRegCount; i++)
                {
                    uint8_t reg = current->writeRegs[i];
                    if (newWrites & static_cast<uint16_t>(1u << reg))
                        unionCommitRegs[unionCommitRegCount++] = reg;
                }
        }
        initializedMask |= currentWriteMask;
        unionWriteMask |= currentWriteMask;

        bool wroteThisBlock = state.writeCount > writesBefore;
        if (wroteThisBlock)
        {
            // Roll back self-modifying code before the interpreter executes
            // it. Commit ordinary data stores before any later guest block.
            for (uint32_t i = writesBefore; i < state.writeCount; ++i)
                if (state.writes[i].before != state.writes[i].after &&
                    arm7StoreTouchesCode(current, state.writes[i].address,
                        state.writes[i].size))
                {
                    compileThrottle.defer(rejectKey);
                    compileThrottle.defer(current->guestPc | (current->thumb ? 1u : 0u));
                    return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
                }
            if (executedBlocks > 1)
                DYNAREC_PROFILE(profile.activeStoreChainBlocks++);
            break;
        }

        // OPTIMIZATION: Allow THUMB blocks in chains. The differential
        // verification already ensures correctness.
        if (executedBlocks >= MAX_ARM7_RESIDENT_BLOCKS ||
            totalCycles >= cycleBudget)
            break;

        uint32_t remaining = cycleBudget - totalCycles;
        // OPTIMIZATION: Look up next block with correct mode (ARM/Thumb)
        bool nextThumb = (state.cpsr & BIT(5)) != 0;
        if (!compileThrottle.canRetry(state.nextPc | (nextThumb ? 1u : 0u))) break;
        const bool repeat = current->guestPc == state.nextPc && current->thumb == nextThumb;
        R5900CompiledBlock *next = repeat ? current : findMutableBlock(state.nextPc, nextThumb);
        if (!next || !next->activeReady || !next->arm7TimingSafe ||
            !conservativeArm7LiveSafe(next) ||
            !next->cycles || (next->counterLoop.valid ? 2u : next->cycles) > remaining ||
            (!repeat && !blockCodeMatches(next)))
            break;
        if (repeat) DYNAREC_PROFILE(profile.activeSelfLoopReuses++);

        if (next->writesMemory &&
            (!next->maxMemoryWrites ||
             state.writeCount + next->maxMemoryWrites >
                WRITE_JOURNAL_CAPACITY))
            break;

        uint16_t nextInputMask = next->inputMask;
        if (nextInputMask & ~initializedMask)
            for (uint8_t i = 0; i < next->inputRegCount; i++)
            {
                uint8_t reg = next->inputRegs[i];
                uint16_t bit = static_cast<uint16_t>(1u << reg);
                if (!(initializedMask & bit))
                    state.r[reg] = CpuBackendAccess::readReg(cpu, reg);
            }
        initializedMask |= nextInputMask;

        if (!buildingUnionCommit)
        {
            for (uint8_t i = 0; i < block->writeRegCount; i++)
                unionCommitRegs[i] = block->writeRegs[i];
            unionCommitRegCount = block->writeRegCount;
            buildingUnionCommit = true;
        }

        current = next;
        DYNAREC_PROFILE(profile.activeInternalChainBlocks++);
    }

    if (!totalCycles)
    {
        DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_STATE));
        return 0;
    }

    const uint8_t *commitRegs = block->writeRegs;
    uint8_t commitRegCount = block->writeRegCount;
    if (executedBlocks > 1)
    {
        commitRegs = unionCommitRegs;
        commitRegCount = unionCommitRegCount;
    }

    // Only reuse opcodes on read-only chains; store commits keep the
    // ordinary refill path and the existing self-modification guards.
    R5900CompiledBlock *pipelineBlock = nullptr;
    if (!state.writeCount && current &&
        current->guestPc == state.nextPc &&
        current->thumb == ((state.cpsr & BIT(5)) != 0) &&
        current->guestInstructions >= 2)
    {
        // The current block was checked before execution. A read-only
        // self-loop keeps its entry bytes intact without another lookup.
        pipelineBlock = current;
    }
    bool committed = pipelineBlock
        ? CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu, state.r,
            commitRegs, commitRegCount, state.cpsr, state.nextPc,
            pipelineBlock->entryOpcode0, pipelineBlock->entryOpcode1)
        : CpuBackendAccess::commitBlockStateSparse(cpu, state.r,
            commitRegs, commitRegCount, state.cpsr, state.nextPc);
    if (committed && pipelineBlock)
        DYNAREC_PROFILE(profile.activePipelineReuses++);

    if (!committed)
    {
        DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_STATE));
        return 0;
    }

    if (state.spsrValid && state.spsr != initialSpsr) CpuBackendAccess::writeSpsr(cpu,state.spsr);
    liveWrites.dismiss();

    DYNAREC_PROFILE(profile.activeCommittedWrites += state.writeCount);
    DYNAREC_PROFILE(profile.activeExecutions += executedBlocks);
    DYNAREC_PROFILE(profile.activeGuestInstructions += executedGuest);
    DYNAREC_PROFILE(profile.activeCycles += totalCycles);
    if (guestInstructions)
        *guestInstructions = executedGuest;

    return static_cast<int>(totalCycles);
}

int DynarecR5900::runArm9InterpreterDifferentialSelfTest(Interpreter &cpu,
    uint32_t *guestPcOut, uint32_t *instructionCount, uint32_t *stateHash)
{
    if (!CpuBackendAccess::isArm9(cpu) || CpuBackendAccess::isThumb(cpu))
        return 0;

    uint32_t guestPc = CpuBackendAccess::nextInstructionAddress(cpu);
    R5900CompiledBlock *block = findMutableBlock(guestPc, false);
    if (!block || !block->hostCode || block->guestInstructions == 0)
        return 0;

    uint32_t savedRegs[16] = {};
    for (int i = 0; i < 16; i++)
        savedRegs[i] = CpuBackendAccess::readReg(cpu, i);

    uint32_t savedCpsr = CpuBackendAccess::readCpsr(cpu);
    uint32_t savedPipeline0 = CpuBackendAccess::pipelineOpcode(cpu, 0);
    uint32_t savedPipeline1 = CpuBackendAccess::pipelineOpcode(cpu, 1);

    ArmAluState dynarecState = {};
    for (int i = 0; i < 16; i++)
        dynarecState.r[i] = savedRegs[i];

    // Prove the live input-mask optimization instead of merely compiling it.
    // Registers in writeMask but not inputMask are classified as unconditional
    // write-only destinations. Poison their entry values here; any accidental
    // read/preserve dependency will diverge from the Interpreter below and the
    // block will never become activeReady.
    uint16_t deadEntryMask = static_cast<uint16_t>(
        (block->writeMask & 0x7FFFu) & ~block->inputMask);
    for (uint8_t reg = 0; reg < 15; reg++)
    {
        if (deadEntryMask & static_cast<uint16_t>(1u << reg))
            dynarecState.r[reg] = 0xA5A50000u ^
                (static_cast<uint32_t>(reg) * 0x11111111u);
    }

    dynarecState.cpsr = savedCpsr;
    initArmSystemState(dynarecState,cpu);
    const uint32_t savedSpsr = dynarecState.spsr;
    dynarecState.nextPc = block->guestEndPc;
    dynarecState.memory = memory;

    typedef void (*ArmAluBlockFunction)(ArmAluState *);
    ArmAluBlockFunction function =
        reinterpret_cast<ArmAluBlockFunction>(block->hostCode);

    ArmMemoryWrite dynWrites[16] = {};
    uint32_t dynWriteCount = 0;
    {
        ArmMemoryWriteGuard dynarecWrites(&dynarecState);
        if (block->copyLoop.valid)
        {
            // Verify the specialized execution path itself against the real
            // interpreter. A single iteration costs either four or eight.
            dynarecState.guestExecuted = Arm9CopyLoop::run(block->copyLoop,
                dynarecState.r, dynarecState.cpsr, block->guestPc,
                dynarecState.nextPc, dynarecState.cycles, 8, 1,
                [&](uint32_t address, uint32_t *value) {
                    return readDirectArm9Word(&dynarecState, address, value);
                },
                [&](uint32_t address, uint32_t value) {
                    return writeDirectArm9Word(&dynarecState, address, value);
                },
                [](uint32_t) { return false; });
            if (!dynarecState.guestExecuted) return 0;
        }
        else
            function(&dynarecState);
        if (dynarecState.memoryFault)
            return 0;

        dynWriteCount = dynarecState.writeCount;
        if (dynWriteCount > 16)
            return 0;
        for (uint32_t i = 0; i < dynWriteCount; i++)
            dynWrites[i] = dynarecState.writes[i];
        dynarecWrites.restoreNow();
    }

    MemoryWriteJournal interpreterWrites;
    memory->beginWriteJournal(&interpreterWrites, false);

    bool interpreterOk = true;
    uint32_t interpreterCycles = 0;
    for (uint32_t i = 0; i < block->guestInstructions; i++)
    {
        int cycles = cpu.runOpcode();
        if (cycles <= 0)
        {
            interpreterOk = false;
            break;
        }
        interpreterCycles += static_cast<uint32_t>(cycles);
    }
    memory->endWriteJournal(&interpreterWrites);

    bool writesMatch = !interpreterWrites.overflow &&
        interpreterWrites.count == dynWriteCount;
    if (writesMatch)
    {
        for (uint32_t i = 0; i < dynWriteCount; i++)
        {
            const MemoryWriteJournalEntry &actual = interpreterWrites.entries[i];
            const ArmMemoryWrite &expected = dynWrites[i];
            if (actual.address != expected.address ||
                actual.before != expected.before ||
                actual.after != expected.after ||
                actual.size != expected.size)
            {
                writesMatch = false;
                break;
            }
        }
    }

    uint32_t hash = 2166136261u;
    uint32_t actualSpsr=0;
    const bool actualSpsrValid=CpuBackendAccess::readSpsr(cpu,actualSpsr);
    bool savedStatusMatch = actualSpsrValid==dynarecState.spsrValid && actualSpsr==dynarecState.spsr;
    bool match = savedStatusMatch && interpreterOk && writesMatch &&
        CpuBackendAccess::readCpsr(cpu) == dynarecState.cpsr &&
        CpuBackendAccess::nextInstructionAddress(cpu) == dynarecState.nextPc &&
        interpreterCycles == dynarecState.cycles;

    // r15/pipeline naturally advance in the interpreter while the current
    // dynarec block ABI only models architectural GPR results. Compare r0-r14.
    for (int i = 0; i < 15; i++)
    {
        uint32_t interpreterValue = CpuBackendAccess::readReg(cpu, i);
        if (interpreterValue != dynarecState.r[i])
            match = false;

        hash ^= interpreterValue;
        hash *= 16777619u;
    }

    hash ^= CpuBackendAccess::readCpsr(cpu);
    hash *= 16777619u;
    hash ^= CpuBackendAccess::nextInstructionAddress(cpu);
    hash *= 16777619u;
    hash ^= block->guestInstructions;
    hash *= 16777619u;
    hash ^= interpreterCycles;
    hash *= 16777619u;
    for (uint32_t i = 0; i < dynWriteCount; i++)
    {
        hash ^= dynWrites[i].address;
        hash *= 16777619u;
        hash ^= dynWrites[i].after;
        hash *= 16777619u;
    }

    // Restore both temporary memory writes and the architectural CPU snapshot
    // before returning on every differential path.
    memory->rollbackWriteJournal(interpreterWrites);
    CpuBackendAccess::writeSpsr(cpu,savedSpsr);
    CpuBackendAccess::restoreStraightLineState(cpu, savedRegs, savedCpsr,
        savedPipeline0, savedPipeline1);

    if (guestPcOut)
        *guestPcOut = guestPc;
    if (instructionCount)
        *instructionCount = block->guestInstructions;
    if (stateHash)
        *stateHash = hash;

    block->differentialVerified = match;
    return match ? 1 : -1;
}


int DynarecR5900::runArm9ActiveBlock(Interpreter &cpu, uint32_t cycleBudget,
    uint32_t *guestInstructions)
{
    if (guestInstructions)
        *guestInstructions = 0;

    DYNAREC_PROFILE(profile.activeAttempts++);
    if (!cycleBudget || !CpuBackendAccess::isArm9(cpu))
    {
        DYNAREC_PROFILE(profile.activeStateFallbacks++);
        return 0;
    }

    uint32_t guestPc = CpuBackendAccess::nextInstructionAddress(cpu);
    const bool thumb = CpuBackendAccess::isThumb(cpu);
    DYNAREC_PROFILE(if (thumb) profile.activeThumbAttempts++);
    const uint32_t rejectKey = guestPc | (thumb ? 1u : 0u);
    auto activeBlockUseful = [](const R5900CompiledBlock *candidate)
    {
        return usefulActiveGuestBlock(candidate);
    };

    // Do not even touch the block cache when this ARM7/task slot is too short
    // for the smallest useful active block. Two-instruction read-only
    // self-loops are special: generated code repeats them internally, so their
    // dispatch cost is amortized just like a longer block.
    if (cycleBudget < 2u)
    {
        DYNAREC_PROFILE(profile.activeBudgetFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
        return -2;
    }

    // SDK startup RAM initialization. Recognize every live entry in
    // the three-instruction loop, even when only CMP+STR fit this slot.
    const uint32_t fillOp0 = CpuBackendAccess::pipelineOpcode(cpu, 0);
    const uint32_t fillOp1 = CpuBackendAccess::pipelineOpcode(cpu, 1);
    if (CounterLoop::isBackBranch(fillOp0,thumb) || CounterLoop::isBackBranch(fillOp1,thumb))
        if (const int direct = runDirectCounterLoop(cpu,guestPc,thumb,fillOp0,fillOp1,cycleBudget,guestInstructions))
            return direct;
    if (!thumb && Arm7IrqPrefix::entryIndex(fillOp0,fillOp1) >= 0)
        if (const int direct = runDirectIrqPrefix(cpu,guestPc,fillOp0,fillOp1,cycleBudget,guestInstructions))
            return direct;
    const int fillEntry = !thumb && (guestPc >> 24) == 2
        ? Arm9FillLoop::entryIndex(fillOp0, fillOp1) : -1;
    if (fillEntry >= 0)
    {
        Core *core = CpuBackendAccess::getCore(cpu);
        const uint32_t basePc = guestPc - static_cast<unsigned>(fillEntry) * 4u;
        const uint8_t *page = memory->getDirectReadPageCached(0, guestPc);
        if (page && core && !core->isGbaMode() && !core->getSyncQuantum() &&
            (basePc >> 12) == (guestPc >> 12) && (basePc & 4095u) <= 4076u)
        {
            uint32_t ops[5];
            std::memcpy(ops, page + (basePc & 4095u), sizeof(ops));
            if (ops[fillEntry] == fillOp0 && ops[fillEntry+1] == fillOp1)
            {
                bool reused;
                const auto &d = fillDecode.get(basePc, ops, [&] {
                    return Arm9FillLoop::decode(ops);
                }, reused);
                if (d.valid)
                {
                    DYNAREC_PROFILE(if (reused) profile.activeFillDecodeReuses++);
                    uint32_t regs[16];
                    regs[d.address] = CpuBackendAccess::readReg(cpu, d.address);
                    regs[d.limit] = CpuBackendAccess::readReg(cpu, d.limit);
                    regs[d.value] = CpuBackendAccess::readReg(cpu, d.value);
                    uint32_t flags = CpuBackendAccess::readCpsr(cpu), cycles = 0, nextPc = guestPc;
                    unsigned words = 0;
                    const unsigned n = Arm9FillLoop::runFrom(d, regs, flags, basePc,
                        fillEntry, nextPc, cycles, cycleBudget, words,
                        [&](uint32_t address, uint32_t value, unsigned count) {
                            uint8_t *dest = memory->getDirectWritePageCached(0, address);
                            if (!dest || dest == page) return 0u;
                            synchronizeMemoryMap();
                            if (writeRangeOverlapsCode(address, count * 4u, dest)) return 0u;
                            dest += address & 4095u;
                            if (count == 1) std::memcpy(dest, &value, 4);
                            else if (value == (value & 255u) * 0x01010101u)
                                std::memset(dest, value & 255u, count * 4u);
                            else
                                for (unsigned i = 0; i < count; ++i)
                                    std::memcpy(dest + i * 4u, &value, 4);
                            return count;
                        });
                    if (n)
                    {
                        const unsigned next = (nextPc - basePc) / 4u;
                        // The write callback excludes the code page by physical
                        // identity, and the helper changes only NZCV/address.
                        CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu, regs,
                            &d.address, 1, flags, nextPc, ops[next], ops[next+1]);
                        if (guestInstructions) *guestInstructions = n;
                        DYNAREC_PROFILE(profile.activeExecutions++;
                            profile.activeGuestInstructions += n; profile.activeCycles += cycles;
                            profile.activeFillBlocks++; profile.activeFillWords += words;
                            if (fillEntry) profile.activeFillResumes++);
                        return static_cast<int>(cycles);
                    }
                    // Do not compile a full generic loop just because this
                    // scheduler slot ends before the taken branch.
                    if (fillEntry == 2 && !(flags & 0x20000000u) && cycleBudget < 3)
                        return -3;
                }
            }
        }
    }

    // A very common RAM wait loop is only three opcodes. Handle it before
    // allocating/validating a generic JIT block or creating a write journal.
    // Match the live pipeline and direct code page; only main RAM reads
    // qualify and the usual scheduler deadline still bounds every iteration.
    const uint32_t fastOp0 = fillOp0, fastOp1 = fillOp1;
    // Accept conditional test/branch suffixes only after verifying the
    // complete loop and both live pipeline words in the same RAM page.
    const int directPollEntry = !thumb && (guestPc >> 24) == 2
        ? Arm9PollLoop::directEntry(fastOp0,fastOp1) : -1;
    if (directPollEntry >= 0)
    {
        Core *core = CpuBackendAccess::getCore(cpu);
        const uint8_t *page = memory->getDirectReadPageCached(0, guestPc);
        if (page && core && !core->isGbaMode() && !core->getSyncQuantum())
        {
            const unsigned entry = static_cast<unsigned>(directPollEntry);
            const uint32_t basePc = guestPc - entry * 4u;
            const uint32_t offset = basePc & 0xFFFu;
            if ((basePc >> 12) == (guestPc >> 12) && offset <= 0xFE8u)
            {
                uint32_t ops[5];
                std::memcpy(ops, page + offset, sizeof(ops));
                if (ops[entry] == fastOp0 && ops[entry+1] == fastOp1)
                {
                    bool reused;
                    const auto &d = pollDecode.get(basePc, ops, [&] {
                        auto decoded = Arm9PollLoop::decodeSimpleAnd(ops[0], ops[1], ops[2]);
                        return decoded.valid ? decoded : Arm9PollLoop::decode(ops,3,basePc);
                    }, reused);
                    if (d.valid)
                    {
                        DYNAREC_PROFILE(if (reused) profile.activePollDecodeReuses++);
                        const uint32_t cpsr = CpuBackendAccess::readCpsr(cpu);
                        const unsigned minimum = Arm9PollLoop::minimumEntryCycles<false>(d, entry, cpsr);
                        if (cycleBudget < minimum)
                        {
                            DYNAREC_PROFILE(profile.activeBudgetFallbacks++;
                                recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
                            return -static_cast<int>(minimum);
                        }
                        uint32_t regs[16]; // verified minimum above
                        regs[d.result] = CpuBackendAccess::readReg(cpu, d.result);
                        regs[d.base] = CpuBackendAccess::readReg(cpu, d.base);
                        if (!(d.opcode & 0x02000000u))
                            regs[d.opcode & 15u] = CpuBackendAccess::readReg(cpu, d.opcode & 15u);
                        uint32_t flags = cpsr, nextPc = guestPc, cycles = 0;
                        const unsigned n = Arm9PollLoop::runFrom(d, regs, flags, basePc, entry, nextPc,
                            cycles, cycleBudget, [&](uint32_t address, unsigned width, uint32_t *value) {
                                if ((address >> 24) != 2) return false;
                                const uint8_t *data = memory->getDirectReadPageCached(0, address);
                                if (!data) return false;
                                data += address & 0xFFFu;
                                if (width == 4) std::memcpy(value, data, 4);
                                else if (width == 2)
                                {
                                    uint16_t half;
                                    std::memcpy(&half, data, 2);
                                    *value = half;
                                }
                                else *value = *data;
                                return true;
                            });
                        if (n)
                        {
                            const unsigned index = (nextPc - basePc) / 4u;
                            if (index <= 3 && CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu, regs,
                                    &d.result, 1, flags, nextPc, ops[index], ops[index+1]))
                            {
                                if (guestInstructions) *guestInstructions = n;
                                DYNAREC_PROFILE(profile.activeExecutions++;
                                    profile.activeGuestInstructions += n; profile.activeCycles += cycles;
                                    profile.activePollLoops++; profile.activePollGuest += n;
                                    profile.activeDirectPolls++; profile.activeDirectPollGuest += n;
                                    if (d.loadSize == 1) profile.activePollByteBlocks++;
                                    if (d.loadSize == 4) profile.activePollWordBlocks++;
                                    if (entry) profile.activePollResumes++);
                                return static_cast<int>(cycles);
                            }
                        }
                    }
                }
            }
        }
    }

    // Startup mailbox wait: exact call and leaf-function signatures,
    // with direct, aligned RAM reads only. Never skip MMIO or an event.
    if (!thumb && cycleBudget >= 2 && (guestPc >> 24) == 2 &&
        Arm9CallWait::candidate(fastOp0, fastOp1))
    {
        Core *core = CpuBackendAccess::getCore(cpu);
        if (core && !core->isGbaMode() && !core->getSyncQuantum())
        {
            uint32_t lastPage = ~0u;
            const uint8_t *page = nullptr;
            auto readWords = [&](uint32_t address, uint32_t *out, unsigned words) {
                if ((address >> 24) != 2 || (address & 3u)) return false;
                while (words)
                {
                    if ((address >> 24) != 2) return false;
                    if ((address >> 12) != lastPage)
                    {
                        lastPage = address >> 12;
                        page = memory->getDirectReadPageCached(0,address);
                    }
                    if (!page) return false;
                    const unsigned available = (4096u - (address & 4095u))/4u;
                    const unsigned n = std::min(available,words);
                    std::memcpy(out,page+(address&4095u),n*4u);
                    address+=n*4u; out+=n; words-=n;
                }
                return true;
            };
            auto read = [&](uint32_t address,uint32_t &value) {
                return readWords(address,&value,1);
            };
            const uint32_t lr = CpuBackendAccess::readReg(cpu,14);
            // Validate cached expected bytes against the *live* direct
            // mappings. Cross-page spans use the same bounded walk; no
            // pointers survive this call, so remaps and writes stay visible.
            auto equals = [&](uint32_t address, const uint32_t *expected, unsigned words) {
                if ((address & 3u) || (address >> 24) != 2) return false;
                while (words)
                {
                    if ((address >> 24) != 2) return false;
                    if ((address >> 12) != lastPage)
                    {
                        lastPage = address >> 12;
                        page = memory->getDirectReadPageCached(0,address);
                    }
                    if (!page) return false;
                    const unsigned available = (4096u - (address & 4095u))/4u;
                    const unsigned n = std::min(available, words);
                    if (std::memcmp(expected, page + (address & 4095u), n*4u))
                        return false;
                    address += n*4u; expected += n; words -= n;
                }
                return true;
            };
            auto d = bootWait.reuse(guestPc,fastOp0,fastOp1,lr,equals,readWords);
            const bool reused = d.valid;
            if (!d.valid)
            {
                d = Arm9CallWait::decodeSpan(guestPc,fastOp0,fastOp1,lr,readWords);
                if (d.valid) bootWait.remember(d);
            }
            if (d.valid)
            {
                uint32_t regs[16];
                for (unsigned i=0;i<6;++i) regs[i]=CpuBackendAccess::readReg(cpu,i);
                regs[14]=lr;
                uint32_t flags=CpuBackendAccess::readCpsr(cpu),next=guestPc,cycles=0;
                const unsigned n=Arm9CallWait::run(d,regs,flags,next,cycles,cycleBudget,read);
                if (n>=2)
                {
                    uint32_t op0,op1;
                    const uint8_t writes[]={0,1,2,3,14};
                    if ((Arm9CallWait::knownPipeline(d,next,op0,op1) ||
                        (read(next,op0) && read(next+4u,op1))) &&
                        CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu,regs,writes,5,
                            flags,next,op0,op1))
                    {
                        if (guestInstructions) *guestInstructions=n;
                        DYNAREC_PROFILE(profile.activeExecutions++;
                            profile.activeCycles+=cycles; profile.activeGuestInstructions+=n;
                            profile.activeCallWaitBlocks++; profile.activeCallWaitGuest+=n;
                            if (reused) profile.activeCallWaitReuse++);
                        return static_cast<int>(cycles);
                    }
                }
            }
        }
    }

    // Cache maintenance is modeled as a no-op. Recognize the precise
    // cache-line walk before the generic block/JIT verification overhead.
    const int cacheEntry = !thumb ? Arm9CacheLoop::entryIndex(fastOp0, fastOp1) : -1;
    if (cacheEntry >= 0)
    {
        Core *core = CpuBackendAccess::getCore(cpu);
        const uint8_t *page = memory->getDirectReadPageCached(0, guestPc);
        if (page && core && !core->isGbaMode() && !core->getSyncQuantum())
        {
            const unsigned entry = static_cast<unsigned>(cacheEntry);
            const uint32_t basePc = guestPc - entry * 4u;
            if ((basePc >> 12) == (guestPc >> 12) && (basePc & 0xFFFu) <= 0xFE8u)
            {
                uint32_t ops[6];
                std::memcpy(ops, page + (basePc & 0xFFFu), sizeof(ops));
                if (ops[entry] == fastOp0 && ops[entry+1] == fastOp1)
                {
                    bool reused;
                    const auto &d = cacheWalkDecode.get(basePc, ops, [&] {
                        return Arm9CacheLoop::decode(ops);
                    }, reused);
                    if (d.valid)
                    {
                        DYNAREC_PROFILE(if (reused) profile.activeCacheDecodeReuses++);
                        const unsigned minimum = Arm9CacheLoop::minimumEntryCycles(
                            entry, CpuBackendAccess::readCpsr(cpu));
                        if (cycleBudget < minimum)
                        {
                            DYNAREC_PROFILE(profile.activeBudgetFallbacks++;
                                recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
                            return -static_cast<int>(minimum);
                        }
                        uint32_t regs[16];
                        regs[d.counter] = CpuBackendAccess::readReg(cpu, d.counter);
                        regs[d.limit] = CpuBackendAccess::readReg(cpu, d.limit);
                        uint32_t flags = CpuBackendAccess::readCpsr(cpu), nextPc = guestPc, cycles = 0;
                        unsigned n = Arm9CacheLoop::runFrom(d, regs, flags, basePc, entry, nextPc, cycles, cycleBudget);
                        const unsigned index = (nextPc - basePc) / 4u;
                        if (n && index <= 4 && CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu, regs,
                                &d.counter, 1, flags, nextPc, ops[index], ops[index+1]))
                        {
                            if (guestInstructions) *guestInstructions = n;
                            DYNAREC_PROFILE(profile.activeExecutions++;
                                profile.activeGuestInstructions += n; profile.activeCycles += cycles;
                                profile.activeCacheWalks++; profile.activeCacheWalkGuest += n;
                                if (entry) profile.activeCacheWalkResumes++);
                            return static_cast<int>(cycles);
                        }
                    }
                }
            }
        }
    }

    // The card transfer's status register is read-only. A normal JIT
    // memory block rejects MMIO, so recognize this exact guarded polling
    // sequence before the ordinary reject/compilation path. Only the exact
    // event-free copy body can consume ROMDATAIN here; all other reads retain
    // their normal DMA/interrupt behavior.
    if (!thumb &&
        (Arm9RomPoll::isCandidate(CpuBackendAccess::pipelineOpcode(cpu, 0),
            CpuBackendAccess::pipelineOpcode(cpu, 1)) ||
         Arm9RomPoll::isCopyBody(CpuBackendAccess::pipelineOpcode(cpu, 0),
            CpuBackendAccess::pipelineOpcode(cpu, 1))))
    {
        Core *core = CpuBackendAccess::getCore(cpu);
        if (core && !core->isGbaMode() && !core->getSyncQuantum())
        {
            const uint32_t op0 = CpuBackendAccess::pipelineOpcode(cpu, 0);
            const uint32_t op1 = CpuBackendAccess::pipelineOpcode(cpu, 1);
            const bool body = Arm9RomPoll::isCopyBody(op0, op1);
            const uint32_t loopPc = guestPc - (body ? 12u : 0u);
            const uint8_t *page = memory->getDirectReadPageCached(0, guestPc);
            if (page && (loopPc >> 12) == (guestPc >> 12) && (loopPc & 0xFFFu) <= 0xFC0u)
            {
                auto fetch = [&](uint32_t addr, uint32_t &op) {
                    if ((addr >> 12) != (guestPc >> 12)) return false;
                    std::memcpy(&op, page + (addr & 0xFFFu), 4);
                    return true;
                };
                uint32_t a, b, loopOp0, loopOp1;
                if (fetch(guestPc, a) && fetch(guestPc + 4u, b) && a == op0 && b == op1 &&
                    fetch(loopPc, loopOp0) && fetch(loopPc + 4u, loopOp1))
                {
                    uint32_t limit = 512u;
                    uint32_t regs[16];
                    uint32_t flags = CpuBackendAccess::readCpsr(cpu), cycles = 0;
                    const uint32_t status = core->cartridgeNds.readRomCtrl(0);
                    if (cycleBudget >= (body ? 8u : 11u) && (status & 0x80800000u) == 0x80800000u &&
                        Arm9RomPoll::isCopyLoop(loopPc, fetch, &limit))
                    {
                        regs[2] = CpuBackendAccess::readReg(cpu, 2);
                        regs[0] = CpuBackendAccess::readReg(cpu, 0);
                        regs[5] = CpuBackendAccess::readReg(cpu, 5);
                        regs[6] = CpuBackendAccess::readReg(cpu, 6);
                        regs[8] = CpuBackendAccess::readReg(cpu, 8);
                        DYNAREC_PROFILE(profile.activeRomCopyCandidates++);
                        const unsigned copied = Arm9RomPoll::runCopy(status, regs, flags, cycles,
                            cycleBudget, [&](bool store, uint32_t address, unsigned count) {
                                if (!store) return core->cartridgeNds.copyDataWordsNoEvents(0, nullptr, count);
                                if ((address >> 24) != 2 || (address & 3u))
                                {
                                    DYNAREC_PROFILE(profile.activeRomCopyMemoryRejects++);
                                    return 0u;
                                }
                                // EE libc uses unsigned long for uint32_t; constrain the
                                // bounded page word count to the same type as count.
                                count = std::min<unsigned>(count, (4096u - (address & 4095u)) / 4u);
                                uint8_t *to = memory->getDirectWritePageCached(0, address);
                                // Never overwrite the live code page, including physical aliases.
                                if (!to || to == page || !count)
                                {
                                    DYNAREC_PROFILE(profile.activeRomCopyMemoryRejects++);
                                    return 0u;
                                }
                                synchronizeMemoryMap();
                                if (writeRangeOverlapsCode(address, count * 4u, to))
                                {
                                    DYNAREC_PROFILE(profile.activeRomCopyMemoryRejects++);
                                    return 0u;
                                }
                                return core->cartridgeNds.copyDataWordsNoEvents(0,
                                    to + (address & 4095u), count);
                            }, limit, body);
                        if (copied)
                        {
                            const uint8_t writes[] = {0, 1, 2};
                            // All register indices and the CPSR mode are known; this
                            // commit cannot fail after the irreversible card read.
                            CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu,
                                regs, writes, 3, flags, loopPc, loopOp0, loopOp1);
                            if (guestInstructions) *guestInstructions = copied;
                            DYNAREC_PROFILE(profile.activeExecutions++;
                                profile.activeGuestInstructions += copied; profile.activeCycles += cycles;
                                profile.activeRomCopyBlocks++; profile.activeRomCopyWords += (copied + (body ? 3u : 0u)) / 9u;
                                if (body) profile.activeRomCopyBodyBlocks++);
                            return static_cast<int>(cycles);
                        }
                    }
                    if (!body)
                    {
                        auto d = Arm9RomPoll::decode(guestPc, op0, op1, fetch);
                        if (d.valid && Arm9RomPoll::address(d,
                                CpuBackendAccess::readReg(cpu, d.base)) == Arm9RomPoll::ROMCTRL)
                        {
                            regs[d.status] = CpuBackendAccess::readReg(cpu, d.status);
                            regs[d.ready] = CpuBackendAccess::readReg(cpu, d.ready);
                            regs[d.busy] = CpuBackendAccess::readReg(cpu, d.busy);
                            uint32_t nextPc = guestPc;
                            const unsigned n = Arm9RomPoll::run(d, status,
                                regs, flags, guestPc, nextPc, cycles, cycleBudget);
                            const uint8_t writes[] = {d.status, d.ready, d.busy};
                            // This path performs no writes to guest memory.
                            // Reuse the validated direct page for pipeline refill.
                            uint32_t p0, p1;
                            if (n && fetch(nextPc, p0) && fetch(nextPc + 4u, p1) &&
                                CpuBackendAccess::commitBlockStateSparseKnownPipeline(cpu,
                                    regs, writes, 3, flags, nextPc, p0, p1))
                            {
                                if (guestInstructions) *guestInstructions = n;
                                DYNAREC_PROFILE(profile.activeExecutions++;
                                    profile.activeGuestInstructions += n; profile.activeCycles += cycles;
                                    profile.activeRomPolls++; profile.activeRomPollGuest += n);
                                return static_cast<int>(cycles);
                            }
                        }
                    }
                }
            }
        }
    }

    synchronizeMemoryMap();

    if (!compileThrottle.canRetry(rejectKey))
    {
        DYNAREC_PROFILE(profile.activeCompileCooldown++);
        return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
    }
    R5900CompiledBlock *block = findMutableBlock(guestPc, thumb);

    auto entryMatches = [&](const R5900CompiledBlock *candidate) {
        const bool codeMatches = blockCodeMatches(candidate);
        if (!codeMatches) invalidateBlockKey(guestPc, thumb);
        return codeMatches &&
            candidate->entryOpcode0 == CpuBackendAccess::pipelineOpcode(cpu, 0) &&
            (candidate->guestInstructions < 2 ||
             candidate->entryOpcode1 == CpuBackendAccess::pipelineOpcode(cpu, 1));
    };
    // CPU, DMA and aliases may change code without changing the map.
    if (block && !entryMatches(block)) return 0;

    // Once a block has passed every live-execution gate, successful hot-path
    // dispatches no longer need the reject-table lookup or repeated
    // writes/R15/differential checks. Map remaps clear the block cache, so the
    // ready bit cannot outlive the code/memory mapping it validated against.
    if (!block || !block->activeReady)
    {
        ActiveRejectKind rejected = findActiveReject(rejectKey);
        if (rejected != ACTIVE_REJECT_NONE)
        {
            if (rejected == ACTIVE_REJECT_WRITE)
                DYNAREC_PROFILE(profile.activeWriteFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_WRITE));
            else if (rejected == ACTIVE_REJECT_STATE)
                DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_STATE));
            else
                DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }
    }

    if (!activeBlockUseful(block))
    {
        if (!allowCompileAttempt(rejectKey, 2))
            return ARM9_BLOCK_RUNNER_FRAME_DEFER;
        CompileWorkScope work(compileThrottle, profile);
        if (!prepareCompileSpace())
        {
            DYNAREC_PROFILE(profile.activeCodeReclaimFailures++;
                if (blocks.size() >= 2048) profile.activeMetadataResets++;
                else profile.activeCodeCapacityResets++);
            reset();
        }
        block = nullptr; // cold compaction may invalidate vector pointers

        DYNAREC_PROFILE(profile.activeCompileMisses++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_COMPILE));

        // Never produce a straight-line block longer than the current slot's
        // cycle budget. Three ops are retained for the ARM polling-loop
        // recognizer, which can safely execute a two-op prefix.
        size_t activeCompileLimit =
            (cycleBudget < 8u) ? 4u :
            ((cache.usedBytes() * 4u < cache.capacity() * 3u) ? 24u : 16u);
        activeCompileLimit = std::min<size_t>(activeCompileLimit,
            std::max<uint32_t>(thumb ? 2u : 3u, cycleBudget));
        int shadow = thumb
            ? runArm9ThumbDifferentialSelfTest(cpu, nullptr, nullptr,
                nullptr, activeCompileLimit)
            : runArm9BlockShadowSelfTest(cpu, nullptr, nullptr, nullptr,
                activeCompileLimit);
        if (shadow == 0)
        {
            compileThrottle.defer(rejectKey);
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }
        if (shadow < 0)
        {
            cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
            DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }

        block = findMutableBlock(guestPc, thumb);
        if (!activeBlockUseful(block))
        {
            cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
            DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }
    }

    if (!block->activeReady && !entryMatches(block)) return 0;

    // Skip generated execution when even the block's exact minimum timing
    // cannot fit before the next ARM7/task deadline. The Core learns this
    // value from the negative return and avoids subsequent backend calls in
    // equally short slots.
    if (block->activeReady && block->nativePrefixLength >= 2 &&
        (block->nativeAlu || cycleBudget < block->cycles))
    {
        int native = runNativeAluVariant(cpu, block, cycleBudget, guestInstructions);
        if (native > 0) return native;
    }

    uint32_t minimumCycles = block->minCycles
        ? block->minCycles
        : block->guestInstructions;
    if (block->counterLoop.valid || block->pollLoop.valid || block->copyLoop.valid) minimumCycles = 2;
    if (minimumCycles > cycleBudget && (block->nativePrefixLength < 2 || block->activeReady))
    {
        DYNAREC_PROFILE(profile.activeBudgetFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
        return -static_cast<int>(block->nativePrefixLength >= 2 && block->activeReady ? 2u : minimumCycles);
    }

    if (!block->activeReady)
    {
        // Direct-memory stores are admitted only after the transactional
        // interpreter differential below has validated their exact journal.

        // Generated blocks that explicitly read/write architectural R15 are
        // kept out of live execution. Literal LDR has its own PC+8 helper.
        if ((block->readMask | block->writeMask) & 0x8000u)
        {
            cacheActiveReject(rejectKey, ACTIVE_REJECT_STATE);
            DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_STATE));
            return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
        }

        if (!block->differentialVerified)
        {
            if (!allowCompileAttempt(rejectKey))
                return ARM9_BLOCK_RUNNER_FRAME_DEFER;
            CompileWorkScope work(compileThrottle, profile);
            int differential = thumb
                ? runArm9ThumbDifferentialSelfTest(cpu)
                : runArm9InterpreterDifferentialSelfTest(cpu);
            if (differential == 0)
                return 0;
            if (differential < 0)
            {
                cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
                DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
                return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
            }

            block = findMutableBlock(guestPc, thumb);
            if (!block || !block->differentialVerified)
            {
                cacheActiveReject(rejectKey, ACTIVE_REJECT_VERIFY);
                DYNAREC_PROFILE(profile.activeVerifyFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_VERIFY));
                return ARM9_BLOCK_RUNNER_PERMANENT_REJECT;
            }
        }

        block->activeReady = true;
        if (block->nativePrefixLength >= 2 && cycleBudget < block->cycles)
        {
            int native=runNativeAluVariant(cpu,block,cycleBudget,guestInstructions);
            if (native>0) return native;
            if (minimumCycles > cycleBudget) return -2;
        }
    }

    // Initialize only the first block's live registers. When an already-safe
    // read-only successor is chained, lazily import any additional registers
    // it needs from the still-unmodified Interpreter state. Registers written
    // by earlier blocks are already resident in state.r and never reloaded.
    ArmAluState state;
    uint16_t initializedMask = block->inputMask;
    uint16_t unionWriteMask = static_cast<uint16_t>(block->writeMask & 0x7FFFu);
    for (uint8_t i = 0; i < block->inputRegCount; i++)
    {
        uint8_t reg = block->inputRegs[i];
        state.r[reg] = CpuBackendAccess::readReg(cpu, reg);
    }

    uint32_t liveCpsr = CpuBackendAccess::readCpsr(cpu);
    state.cpsr = liveCpsr;
    initArmSystemState(state,cpu);
    const uint32_t initialSpsr = state.spsr;
    state.memory = memory;
    state.memoryFault = 0;
    state.writeCount = 0;
    state.cycles = 0;
    state.readCacheTag = block->cachedReadTag;
    state.readCachePage = block->cachedReadPage;
    state.writeCacheTag = block->cachedWriteTag;
    state.writeCachePage = block->cachedWritePage;
    state.cpuId = 0;
    state.cycleLimit = cycleBudget;
    state.guestExecuted = 0;

    ArmMemoryWriteGuard liveWrites(&state);
    uint32_t executedGuestInstructions = 0;
    uint32_t executedBlocks = 0;
    uint32_t totalCycles = 0;
    uint8_t unionCommitRegs[15] = {};
    uint8_t unionCommitRegCount = 0;
    bool buildingUnionCommit = false;
    R5900CompiledBlock *pipelineHint = nullptr;
    constexpr uint32_t WRITE_JOURNAL_CAPACITY =
        sizeof(state.writes) / sizeof(state.writes[0]);

    // Already-verified blocks may stay internal while the scheduler budget and
    // transactional write journal both have room. Direct RAM stores can chain
    // too: writes are visible to later ARM9 blocks exactly as in the
    // interpreter, but remain rollback-capable until the final CPU-state
    // commit. Thumb read-only chains stay within the same instruction mode.
    // A one-store copy loop can consume the full 16-entry transactional
    // journal before returning to Core. Multi-store blocks are still bounded by
    // maxMemoryWrites below, and cycleBudget remains the hard scheduler fence.
    constexpr uint32_t MAX_INTERNAL_CHAIN_BLOCKS = 16;
    R5900CompiledBlock *current = block;

    bool invalidatesCompiledCode = false;

    while (current && executedBlocks < MAX_INTERNAL_CHAIN_BLOCKS)
    {
        uint32_t remainingBudget = cycleBudget - totalCycles;
        uint32_t writesBefore = state.writeCount;
        state.nextPc = current->guestEndPc;
        state.guestExecuted = 0;
        state.cycles = 0;
        state.cycleLimit = remainingBudget;

        typedef void (*ArmAluBlockFunction)(ArmAluState *);
        ArmAluBlockFunction function =
            reinterpret_cast<ArmAluBlockFunction>(current->hostCode);
        if (current->counterLoop.valid)
            state.guestExecuted = CounterLoop::run(current->counterLoop,
                state.r, state.cpsr, current->guestPc, state.nextPc,
                state.cycles, remainingBudget);
        DYNAREC_PROFILE(if (state.guestExecuted) {
            profile.activeCounterLoops++; profile.activeCounterGuest+=state.guestExecuted; });
        if (!state.guestExecuted && current->pollLoop.valid)
        {
            state.guestExecuted = Arm9PollLoop::run(current->pollLoop,
                state.r, state.cpsr, current->guestPc, state.nextPc,
                state.cycles, remainingBudget,
                [&](uint32_t address, unsigned width, uint32_t *value) {
                    // Existing generic halfword helper. New byte/word
                    // polling is restricted to the exact direct RAM path.
                    uint16_t half;
                    if (width != 2 || !readDirectArm9Halfword(&state, address, &half))
                        return false;
                    *value = half;
                    return true;
                });
            DYNAREC_PROFILE(if (state.guestExecuted) {
                profile.activePollLoops++; profile.activePollGuest+=state.guestExecuted; });
        }
        bool copyExecuted = false;
        if (!state.guestExecuted && current->copyLoop.valid)
        {
            // The journal and deadline bound real iterations. Never batch
            // writes into code, including RAM mirror aliases.
            state.guestExecuted = Arm9CopyLoop::run(current->copyLoop,
                state.r, state.cpsr, current->guestPc, state.nextPc,
                state.cycles, remainingBudget, WRITE_JOURNAL_CAPACITY - state.writeCount,
                [&](uint32_t address, uint32_t *value) {
                    return readDirectArm9Word(&state, address, value);
                },
                [&](uint32_t address, uint32_t value) {
                    return writeDirectArm9Word(&state, address, value);
                },
                [&](uint32_t address) {
                    return writeOverlapsCompiledCode(address, 4);
                }, true);
            copyExecuted = state.guestExecuted != 0;
            if (copyExecuted && (state.nextPc > current->guestPc &&
                state.nextPc < current->guestEndPc))
                DYNAREC_PROFILE(profile.activeCopyPrefixes++);
        }
        if (!state.guestExecuted)
        {
            function(&state);
            DYNAREC_PROFILE(if (current->nativeAlu && current->nativeUsesFlags)
                profile.activeFlaggedNativeExecutions++);
        }
        uint32_t blockCycles = state.cycles;

        if (state.readCacheTag && state.readCachePage)
        {
            current->cachedReadTag = state.readCacheTag;
            current->cachedReadPage = state.readCachePage;
        }
        if (state.writeCacheTag && state.writeCachePage)
        {
            current->cachedWriteTag = state.writeCacheTag;
            current->cachedWritePage = state.writeCachePage;
        }

        uint32_t blockGuest = state.guestExecuted
            ? state.guestExecuted
            : current->guestInstructions;
        executedGuestInstructions += blockGuest;
        executedBlocks++;

        // No architectural CPU state has been committed yet. Any generated
        // failure discards the whole internal chain and the write guard rolls
        // memory back to the exact entry state. blockCycles is local to this
        // generated block; totalCycles tracks the complete internal chain.
        if (state.memoryFault || state.writeCount < writesBefore ||
            state.writeCount > WRITE_JOURNAL_CAPACITY ||
            ((state.cpsr ^ liveCpsr) & 0x1Fu) ||
            !blockCycles || blockCycles > remainingBudget)
        {
            if (blockCycles > remainingBudget)
                DYNAREC_PROFILE(profile.activeBudgetFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_BUDGET));
            else
            {
                const uint32_t faultKey = current->guestPc | (current->thumb ? 1u : 0u);
                compileThrottle.defer(faultKey);
                DYNAREC_PROFILE(profile.activeStateFallbacks++;
                    profile.lastStateFaultPc = current->guestPc;
                    if (state.memoryFault) profile.activeMemoryFaults++;
                    else if (state.writeCount < writesBefore || state.writeCount > WRITE_JOURNAL_CAPACITY) profile.activeJournalFaults++;
                    else if ((state.cpsr ^ liveCpsr) & 0x1Fu) profile.activeModeFaults++;
                    else if (!blockCycles) profile.activeZeroCycleFaults++;
                    recordActiveFallback(profile, current->guestPc, R5900_ACTIVE_FALLBACK_STATE));
                return faultKey == rejectKey ? ARM9_BLOCK_RUNNER_PERMANENT_REJECT : 0;
            }
            // A conditional path can cost more than the block's static
            // minimum (for example a taken LDM/STM or branch). Do not teach
            // Core that this one observed path is the permanent minimum for
            // the hot PC; doing so starves later cheap condition-failed paths.
            // The negative return contract carries the compile-time minimum.
            return blockCycles > remainingBudget
                ? -static_cast<int>(minimumCycles)
                : 0;
        }

        totalCycles += blockCycles;

        uint16_t currentWriteMask = static_cast<uint16_t>(
            current->writeMask & 0x7FFFu);
        if (buildingUnionCommit)
        {
            uint16_t newWrites = static_cast<uint16_t>(
                currentWriteMask & ~unionWriteMask);
            if (newWrites)
                for (uint8_t i = 0; i < current->writeRegCount; i++)
                {
                    uint8_t reg = current->writeRegs[i];
                    if (newWrites & static_cast<uint16_t>(1u << reg))
                        unionCommitRegs[unionCommitRegCount++] = reg;
                }
        }
        initializedMask |= currentWriteMask;
        unionWriteMask |= currentWriteMask;

        // Copy-loop stores have already passed this exact check before
        // writing. For ordinary generated blocks inspect only new journal
        // entries. Never chain across a write into any compiled code.
        if (!copyExecuted)
        {
            for (uint32_t i = writesBefore; i < state.writeCount; ++i)
                if (state.writes[i].before != state.writes[i].after &&
                    writeOverlapsCompiledCode(state.writes[i].address,
                    state.writes[i].size))
                {
                    invalidatesCompiledCode = true;
                    break;
                }
        }
        if (invalidatesCompiledCode)
        {
            DYNAREC_PROFILE(profile.activeCodeChainStops++);
            // A block that has changed its own instruction bytes may have
            // executed a stale instruction. Roll back instead of committing.
            if (!blockCodeMatches(current)) return 0;
            break;
        }

        const bool nextThumb = (state.cpsr & BIT(5)) != 0;
        if (current->thumb != nextThumb || (nextThumb && state.writeCount))
            break;

        // Stop before looking up/importing a successor when this dispatch has
        // already reached the internal chain ceiling.
        if (executedBlocks >= MAX_INTERNAL_CHAIN_BLOCKS || totalCycles >= cycleBudget)
            break;

        uint32_t remaining = cycleBudget - totalCycles;
        if (!compileThrottle.canRetry(state.nextPc | (nextThumb ? 1u : 0u))) break;
        const bool repeat = current->guestPc == state.nextPc && current->thumb == nextThumb;
        R5900CompiledBlock *next = repeat ? current : findMutableBlock(state.nextPc, nextThumb);
        if (next && !repeat && !blockCodeMatches(next)) next = nullptr;
        if (repeat) DYNAREC_PROFILE(profile.activeSelfLoopReuses++);
        if (next && next->guestInstructions >= 2)
            pipelineHint = next;
        if (!next || !next->activeReady || !activeBlockUseful(next) ||
            !next->cycles || (next->counterLoop.valid ? 2u : next->cycles) > remaining)
            break;

        // A block that may store can only be chained when its worst-case
        // journal demand fits. Unknown write demand stays at the old safe
        // boundary. Also never execute compiled bytes after an earlier store
        // in this transaction has overwritten that guest-code range.
        if ((nextThumb && next->writesMemory) ||
            (next->writesMemory &&
             (!next->maxMemoryWrites ||
              state.writeCount + next->maxMemoryWrites >
                  WRITE_JOURNAL_CAPACITY)))
            break;

        pipelineHint = nullptr;

        uint16_t nextInputMask = next->inputMask;
        if (nextInputMask & ~initializedMask)
            for (uint8_t i = 0; i < next->inputRegCount; i++)
            {
                uint8_t reg = next->inputRegs[i];
                uint16_t bit = static_cast<uint16_t>(1u << reg);
                if (!(initializedMask & bit))
                    state.r[reg] = CpuBackendAccess::readReg(cpu, reg);
            }
        initializedMask |= nextInputMask;
        if (!buildingUnionCommit)
        {
            for (uint8_t i = 0; i < block->writeRegCount; i++)
                unionCommitRegs[i] = block->writeRegs[i];
            unionCommitRegCount = block->writeRegCount;
            buildingUnionCommit = true;
        }
        if (state.writeCount > writesBefore)
            DYNAREC_PROFILE(profile.activeStoreChainBlocks++);
        current = next;
        DYNAREC_PROFILE(profile.activeInternalChainBlocks++);
    }

    if (!totalCycles)
    {
        DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_STATE));
        return 0;
    }

    bool wroteMemory = state.writeCount != 0;
    // The common single-block case reuses its compile-time sparse write list.
    // Multi-block chains build the union incrementally from each compact
    // writeRegs[] list, avoiding a final r0-r14 mask scan.
    const uint8_t *commitRegs = block->writeRegs;
    uint8_t commitRegCount = block->writeRegCount;
    if (executedBlocks > 1)
    {
        commitRegs = unionCommitRegs;
        commitRegCount = unionCommitRegCount;
    }

    bool committed = false;
    R5900CompiledBlock *pipelineBlock = nullptr;
    if (block->thumb == ((state.cpsr & BIT(5)) != 0) &&
        (!block->thumb || !wroteMemory) && !invalidatesCompiledCode)
    {
        pipelineBlock = pipelineHint;
        if (!pipelineBlock)
        {
            R5900CompiledBlock *next = findMutableBlock(state.nextPc, block->thumb);
            if (next && next->guestInstructions >= 2 &&
                (next == current || blockCodeMatches(next)))
                pipelineBlock = next;
        }

        // Every store was checked before reaching this boundary. Any
        // code overlap has already stopped the chain and disabled reuse.
    }

    if (pipelineBlock)
    {
        committed = CpuBackendAccess::commitBlockStateSparseKnownPipeline(
            cpu, state.r, commitRegs, commitRegCount, state.cpsr,
            state.nextPc, pipelineBlock->entryOpcode0,
            pipelineBlock->entryOpcode1);
        if (committed)
            DYNAREC_PROFILE(profile.activePipelineReuses++);
    }
    else
    {
        committed = CpuBackendAccess::commitBlockStateSparse(cpu, state.r,
            commitRegs, commitRegCount, state.cpsr, state.nextPc);
    }

    if (!committed)
    {
        DYNAREC_PROFILE(profile.activeStateFallbacks++; recordActiveFallback(profile, guestPc, R5900_ACTIVE_FALLBACK_STATE));
        return 0;
    }

    if (state.spsrValid && state.spsr != initialSpsr) CpuBackendAccess::writeSpsr(cpu,state.spsr);
    liveWrites.dismiss();

    DYNAREC_PROFILE(profile.activeCommittedWrites += state.writeCount);
    DYNAREC_PROFILE(profile.activeExecutions += executedBlocks);
    DYNAREC_PROFILE(profile.activeGuestInstructions += executedGuestInstructions);
    DYNAREC_PROFILE(profile.activeCycles += totalCycles);
    DYNAREC_PROFILE(if (thumb) profile.activeThumbExecutions += executedBlocks);
    DYNAREC_PROFILE(if (thumb) profile.activeThumbGuestInstructions +=
        executedGuestInstructions);
    DYNAREC_PROFILE(if (thumb) profile.activeThumbCycles += totalCycles);
    if (guestInstructions)
        *guestInstructions = executedGuestInstructions;

    int committedCycles = static_cast<int>(totalCycles);
    if (invalidatesCompiledCode)
    {
        DYNAREC_PROFILE(profile.activeCodeWriteInvalidations++);
        // The already committed journal identifies exact guest and mirrored
        // physical code intervals. Only those blocks need to be retired.
        for (uint32_t i=0;i<state.writeCount;++i)
            if (state.writes[i].before != state.writes[i].after)
                retireWrittenCode(state.writes[i].address,state.writes[i].size);
    }
    return committedCycles;
}
