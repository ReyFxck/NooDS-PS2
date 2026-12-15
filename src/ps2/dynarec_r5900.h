#ifndef PS2_DYNAREC_R5900_H
#define PS2_DYNAREC_R5900_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "arm_alu.h"
#include "arm9_copy_loop.h"
#include "arm9_fill_loop.h"
#include "arm9_cache_loop.h"
#include "arm7_irq_prefix.h"
#include "arm9_poll_loop.h"
#include "arm9_call_wait.h"
#include "counter_loop.h"
#include "live_decode_cache.h"
#include "jit_compile_throttle.h"
#include "jit_code_index.h"
#include "r5900_code_cache.h"

constexpr size_t R5900_ANALYSIS_MAX_INSTRUCTIONS = 32;

struct R5900AnalyzedInstruction
{
    uint32_t pc = 0;
    uint32_t opcode = 0;
    Ps2ArmAlu::InstructionInfo info;
    Ps2ArmAlu::RejectReason reason = Ps2ArmAlu::REJECT_OTHER;
};

struct R5900BlockAnalysis
{
    uint32_t startPc = 0;
    uint32_t endPc = 0;
    uint32_t branchTarget = 0xFFFFFFFFu;
    uint16_t readMask = 0;
    uint16_t writeMask = 0;
    uint8_t instructionCount = 0;
    uint8_t supportedInstructions = 0;
    uint8_t firstUnsupported = 0xFFu;
    bool backEdge = false;
    bool writesMemory = false;
    R5900AnalyzedInstruction instructions[R5900_ANALYSIS_MAX_INSTRUCTIONS] = {};
};

struct R5900FallbackProfile
{
    uint32_t pc = 0;
    uint32_t opcode = 0;
    uint32_t count = 0;
};

enum R5900ActiveFallbackReason : uint8_t
{
    R5900_ACTIVE_FALLBACK_COMPILE = 0,
    R5900_ACTIVE_FALLBACK_BUDGET,
    R5900_ACTIVE_FALLBACK_WRITE,
    R5900_ACTIVE_FALLBACK_VERIFY,
    R5900_ACTIVE_FALLBACK_STATE,
    R5900_ACTIVE_FALLBACK_REASON_COUNT
};

struct R5900ActiveFallbackProfile
{
    uint32_t pc = 0;
    uint32_t count = 0;
    uint8_t reason = R5900_ACTIVE_FALLBACK_COMPILE;
};

struct R5900DynarecProfile
{
    uint64_t compileAttempts = 0;
    uint64_t compileSuccess = 0;
    uint64_t compileRejected = 0;
    uint64_t lookupHits = 0;
    uint64_t lookupMisses = 0;
    uint64_t guestInstructions = 0;
    uint64_t supportedInstructions = 0;
    uint64_t fallbackCount = 0;
    uint64_t mapInvalidations = 0;
    uint64_t activeVramRefreshes = 0;
    uint64_t activeVramBlockInvalidations = 0;
    uint64_t activeEntryInvalidations = 0;
    uint64_t activeCacheResets = 0;
    uint64_t activeCodeWriteChecks = 0;
    uint64_t activeCodeWriteProbes = 0;
    uint64_t activeCodeWriteHits = 0;
    uint64_t activeSelfLoopReuses = 0;
    uint64_t activeCodeChainStops = 0;
    uint64_t activeCopyPrefixes = 0;
    uint64_t activeCounterLoops = 0, activeCounterGuest = 0;
    uint64_t activePollLoops = 0, activePollGuest = 0;
    uint64_t activeCallWaitBlocks = 0, activeCallWaitGuest = 0, activeCallWaitReuse = 0;
    uint64_t activeRomPolls = 0, activeRomPollGuest = 0;
    uint64_t activeRomCopyBlocks = 0, activeRomCopyWords = 0;
    uint64_t activeRomCopyBodyBlocks = 0;
    uint64_t activeRomCopyCandidates = 0, activeRomCopyMemoryRejects = 0;
    uint64_t activeCacheWalks = 0, activeCacheWalkGuest = 0;
    uint64_t activePollResumes = 0, activeCacheWalkResumes = 0;
    uint64_t activePollDecodeReuses = 0, activeCounterDecodeReuses = 0;
    uint64_t activeIrqDecodeReuses = 0, activeFillDecodeReuses = 0, activeCacheDecodeReuses = 0;
    uint64_t activeFillBlocks = 0, activeFillWords = 0, activeFillResumes = 0;
    uint64_t activeSmallRegionWriteChecks = 0, activeIrqPrefixes = 0;
    uint64_t activeDirectPolls = 0, activeDirectPollGuest = 0;
    uint64_t activePollByteBlocks = 0, activePollWordBlocks = 0;
    uint64_t activeNativeTraces = 0;
    uint64_t activeNativePrefixes = 0;
    uint64_t activeNativeVariants = 0;
    uint64_t activeNativeColdDefers = 0;
    uint64_t activeNativeQuotaDefers = 0;
    uint64_t activeNativeCacheDefers = 0;
    uint64_t activeFlaggedNativeExecutions = 0;
    uint64_t activeSelectiveRetired = 0;
    uint64_t activeMetadataCompactions = 0;
    uint64_t activeMetadataReclaimed = 0;
    uint64_t activeMetadataColdEvictions = 0;
    uint64_t activeMetadataResets = 0, activeCodeCapacityResets = 0;
    uint64_t activeCodeReclaims = 0, activeCodeReclaimedBytes = 0;
    uint64_t activeCodeReclaimTicks = 0, activeCodeMaxReclaimTicks = 0;
    uint64_t activeCodeWindowRetires = 0;
    uint64_t activeCodeRetiredBlocks = 0, activeCodeRetiredVariants = 0;
    uint64_t activeCodeReclaimFailures = 0, activeMetadataPressureEvictions = 0;
    uint64_t longMultiplyRejects = 0;
    uint64_t signedLoadRejects = 0;

    // Guarded live-execution counters. These are separate from shadow compile
    // coverage so PROFILE builds can show whether the JIT actually replaced
    // interpreter work in the scheduler.
    uint64_t activeAttempts = 0;
    uint64_t activePrefixRetries = 0;
    uint64_t activeExecutions = 0;
    uint64_t activeGuestInstructions = 0;
    uint64_t activeCycles = 0;
    uint64_t activePipelineReuses = 0;
    uint64_t activeInternalChainBlocks = 0;
    uint64_t activeStoreChainBlocks = 0;
    uint64_t activeCommittedWrites = 0;
    uint64_t activeCodeWriteInvalidations = 0;
    uint64_t activeCompileMisses = 0;
    uint64_t activeCompileThrottled = 0;
    uint64_t activeCompileCooldown = 0;
    uint64_t activeCompileTicks = 0;
    uint64_t activeCompileTimeDefers = 0;
    uint64_t activeBudgetFallbacks = 0;
    uint64_t activeWriteFallbacks = 0;
    uint64_t activeVerifyFallbacks = 0;
    uint64_t activeStateFallbacks = 0;
    uint64_t activeMemoryFaults = 0;
    uint64_t activeModeFaults = 0;
    uint64_t activeJournalFaults = 0;
    uint64_t activeZeroCycleFaults = 0;
    uint64_t activeRejectedState = 0;
    uint32_t lastStateFaultPc = 0;

    // Mode split for the new CPU0 Thumb live path. Keep these aggregated so
    // PROFILE L2 can measure coverage without tracing individual opcodes.
    uint64_t activeThumbAttempts = 0;
    uint64_t activeThumbExecutions = 0;
    uint64_t activeThumbGuestInstructions = 0;
    uint64_t activeThumbCycles = 0;
    uint64_t activeThumbDifferentialPasses = 0;

    uint64_t rejectReason[Ps2ArmAlu::REJECT_REASON_COUNT] = {};
    uint32_t largestBlock = 0;
    R5900FallbackProfile topFallback[16] = {};
    uint32_t activeFallbackSampleCounter = 0;
    R5900ActiveFallbackProfile topActiveFallback[16] = {};
};

class Memory;
class Interpreter;

struct R5900NativeVariant
{
    uint32_t *code = nullptr;
    uint32_t *successor = nullptr;
    uint32_t hostWords = 0;
    uint16_t inputs = 0, writes = 0;
    uint8_t count = 0;
    uint8_t maxCycles = 0;
    uint8_t requests = 0; // saturating, per variant identity
    bool rejected = false;
    bool usesFlags = false;
    bool usesSpsr = false;
};

struct R5900CompiledBlock
{
    uint32_t guestPc = 0;
    uint32_t guestEndPc = 0;
    uint32_t mapGeneration = 0;
    uint32_t lastUseFrame = 0;
    uint32_t guestInstructions = 0;
    uint32_t minCycles = 0;
    uint32_t cycles = 0;
    uint32_t entryOpcode0 = 0;
    uint32_t entryOpcode1 = 0;
    // Store ARM words or packed Thumb halfwords in the same byte array.
    uint8_t codeOpcodes[R5900_ANALYSIS_MAX_INSTRUCTIONS * sizeof(uint32_t)] = {};
    Arm9CopyLoop::Decoded copyLoop;
    Arm9PollLoop::Decoded pollLoop;
    CounterLoop::Decoded counterLoop;
    uint32_t cachedReadTag = 0;
    uint8_t *cachedReadPage = nullptr;
    uint32_t cachedWriteTag = 0;
    uint8_t *cachedWritePage = nullptr;
    uint16_t readMask = 0;
    uint16_t writeMask = 0;
    uint16_t inputMask = 0;
    uint8_t inputRegCount = 0;
    uint8_t writeRegCount = 0;
    uint8_t maxMemoryWrites = 0;
    uint8_t inputRegs[15] = {};
    uint8_t writeRegs[15] = {};
    bool readsFlags = false;
    bool writesFlags = false;
    bool writesMemory = false;
    bool thumb = false;
    bool internalSelfLoop = false;
    bool arm7TimingSafe = false;
    bool differentialVerified = false;
    bool activeReady = false;
    bool usesVramMap = false;
    bool nativeAlu = false;
    bool nativeUsesFlags = false;
    uint8_t nativePrefixLength = 0;
    uint32_t nativeExtraCycles = 0;
    R5900NativeVariant nativePrefix; // one budgeted leaf, every eligible prefix
    R5900NativeVariant nativeTrace;

    uint32_t *hostCode = nullptr;
    uint32_t hostWords = 0;
};

class DynarecR5900
{
    public:
        explicit DynarecR5900(Memory *memory, uint8_t targetCpuId = 0);

        bool init(size_t cacheBytes = 2 * 1024 * 1024);
        void shutdown();
        void reset();

        // Non-VRAM remaps invalidate all blocks; VRAM remaps clear data
        // caches and invalidate only blocks with embedded VRAM dependencies.
        bool synchronizeMemoryMap();

        const R5900CompiledBlock *findBlock(uint32_t pc, bool thumb) const;

        // Infrastructure probe used by CI/runtime diagnostics. It emits and
        // executes a tiny leaf function without touching emulated CPU state.
        bool emitProbe();
        bool runProbe(uint32_t *value = nullptr) const;

        // Decode a small, deterministic ARM data-processing subset, emit
        // equivalent R5900 code and execute it against isolated register state.
        // This is the correctness gate before wiring blocks into the scheduler.
        bool runArmAluSelfTest();
        bool runNativeAluTraceSelfTest();

        // Repeat the same ALU gate using a snapshot of the live ARM9 register
        // bank. The emulated CPU itself is never modified by this test.
        bool runArm9StateSelfTest(const Interpreter &cpu, uint32_t *stateHash = nullptr);

        // Try the exact next live ARM9 opcode without mutating it. Returns 1
        // when validated, 0 when it is outside the current subset, and -1 on a
        // mismatch. Only pipeline[0] is used so register state is exact.
        int runArm9PipelineSelfTest(const Interpreter &cpu,
            uint32_t *guestPc = nullptr, uint32_t *opcode = nullptr);

        // Compile a contiguous real ARM9 ALU block, optionally ending in B,
        // into one R5900 function and compare registers/next PC against a
        // software shadow result. The live emulated CPU remains untouched.
        int runArm9BlockShadowSelfTest(const Interpreter &cpu,
            uint32_t *guestPc = nullptr, uint32_t *instructionCount = nullptr,
            uint32_t *stateHash = nullptr, size_t maxInstructions = 16);

        // ARM7 guarded backend. Every candidate block is shadowed and then
        // differentially checked against the Interpreter before live commit.
        // Supported timing-gated subset includes data-processing, B/BL/BX,
        // direct word/byte/aligned-halfword/literal memory, MUL/MLA and the
        // restricted one/multi-register block-transfer forms.
        int runArm7AluBranchShadowSelfTest(const Interpreter &cpu,
            uint32_t *guestPc = nullptr, uint32_t *instructionCount = nullptr,
            uint32_t *stateHash = nullptr, size_t maxInstructions = 16);
        int runArm7AluBranchDifferentialSelfTest(Interpreter &cpu,
            uint32_t *guestPc = nullptr, uint32_t *instructionCount = nullptr,
            uint32_t *stateHash = nullptr);
        int runArm7ThumbDifferentialSelfTest(Interpreter &cpu,
            uint32_t *guestPc = nullptr, uint32_t *instructionCount = nullptr,
            uint32_t *stateHash = nullptr, size_t maxInstructions = 16);
        int runArm9ThumbDifferentialSelfTest(Interpreter &cpu,
            uint32_t *guestPc = nullptr, uint32_t *instructionCount = nullptr,
            uint32_t *stateHash = nullptr, size_t maxInstructions = 24);
        int runArm7ActiveAluBranchBlock(Interpreter &cpu,
            uint32_t cycleBudget, uint32_t *guestInstructions = nullptr);

        // Differential gate against NooDS' own interpreter. Direct-memory
        // store blocks are transactionally journaled on both paths, compared,
        // and rolled back before the live CPU resumes.
        int runArm9InterpreterDifferentialSelfTest(Interpreter &cpu,
            uint32_t *guestPc = nullptr, uint32_t *instructionCount = nullptr,
            uint32_t *stateHash = nullptr);

        // Execute one already-safe ARM9 block against live state. On a cache
        // miss the candidate is shadow-validated and differentially checked
        // once before it can commit. Store blocks and blocks that do not fit
        // entirely inside cycleBudget fall back to the interpreter.
        int runArm9ActiveBlock(Interpreter &cpu, uint32_t cycleBudget,
            uint32_t *guestInstructions = nullptr);

        // PROFILE/shadow analysis only. Reads opcodes exclusively through the
        // ARM9 direct map and never executes or mutates guest state.
        bool analyzeArmBlock(uint32_t pc, R5900BlockAnalysis *analysis,
            size_t maxInstructions = R5900_ANALYSIS_MAX_INSTRUCTIONS);
        bool isDirectArmHalfwordAccess(uint32_t opcode, uint32_t address) const;
        bool isDirectArmWordAccess(uint32_t opcode, uint32_t address) const;
        void beginFrame();
        void resetProfile() { profile = R5900DynarecProfile(); }
        const R5900DynarecProfile &getProfile() const { return profile; }

        size_t codeCacheUsed() const { return cache.usedBytes(); }
        size_t codeCacheCapacity() const { return cache.capacity(); }
        size_t codeCacheLargestFree() const { return cache.largestFreeBytes(); }
        size_t codeCacheVirginBytes() const { return cache.virginBytes(); }
        uint64_t codeCacheReusedBytesTotal() const { return cache.reusedBytesTotal(); }
        size_t blockCount() const { return blocks.size(); }

    private:
        // Keep the direct live lookup comfortably larger than the hard
        // 2048-block metadata ceiling. This cuts hash collisions that would
        // otherwise fall back to a linear blocks[] scan on hot dispatches.
        static constexpr size_t ACTIVE_CACHE_SLOTS = 4096;
        enum ActiveRejectKind : uint8_t
        {
            ACTIVE_REJECT_NONE = 0,
            ACTIVE_REJECT_VERIFY,
            ACTIVE_REJECT_WRITE,
            ACTIVE_REJECT_STATE
        };

        Memory *memory;
        uint8_t targetCpuId = 0;
        bool nativeTraceEnabled = true;
        R5900CodeCache cache;
        std::vector<R5900CompiledBlock> blocks;

        // Exact open-addressed directory: active dispatch has no vector scan
        // when multiple hot PCs hash to the same slot.
        JitBlockDirectory blockDirectory;
        JitCodePageIndex codePageIndex;
        uint32_t activeRejectedPc[ACTIVE_CACHE_SLOTS] = {};
        uint8_t activeRejectedKind[ACTIVE_CACHE_SLOTS] = {};

        uint32_t usageFrame = 0;
        uint32_t mappedGeneration = 0;
        uint32_t mappedDataGeneration = 0;
        uint32_t *probeCode = nullptr;
        R5900DynarecProfile profile;
        JitCompileThrottle compileThrottle;
        Arm9CallWait::Verified bootWait;
        LiveDecodeCache<Arm9PollLoop::Decoded, 3> pollDecode;
        LiveDecodeCache<CounterLoop::Decoded, 2> counterDecode;
        LiveDecodeCache<Arm7IrqPrefix::Decoded, 4> irqDecode;
        LiveDecodeCache<Arm9FillLoop::Decoded, 3> fillDecode;
        LiveDecodeCache<Arm9CacheLoop::Decoded, 4> cacheWalkDecode;
        bool allowCompileAttempt(uint32_t key, unsigned minRemaining = 1);

        size_t activeLookupSlot(uint32_t key) const
        {
            // key bit 0 distinguishes ARM/Thumb entries. Fold it explicitly
            // because the guest-address hash otherwise starts at >>2.
            return ((key >> 2) ^ (key >> 13) ^ key) &
                (ACTIVE_CACHE_SLOTS - 1);
        }
        void clearActiveLookups();
        void invalidateBlockKey(uint32_t pc, bool thumb);
        void cacheActiveBlock(uint32_t key, uint16_t indexPlusOne);
        void cacheActiveReject(uint32_t pc, ActiveRejectKind kind);
        ActiveRejectKind findActiveReject(uint32_t pc) const;
        R5900CompiledBlock *findMutableBlock(uint32_t pc, bool thumb);
        bool arm7StoreTouchesCode(const R5900CompiledBlock *block,
            uint32_t address, uint8_t size);
        bool blockCodeMatches(const R5900CompiledBlock *candidate) const;
        void rememberCompiledCodePages(const R5900CompiledBlock &block, uint32_t id);
        bool compactRetiredBlocks();
        void removeRetiredBlocks();
        bool prepareCompileSpace();
        bool rebuildLiveCodeArena(std::vector<JitCodeArena::WeightedSpan> *weighted = nullptr);
        bool writeOverlapsCompiledCode(uint32_t address, uint8_t size);
        bool writeRangeOverlapsCode(uint32_t address, uint32_t size, const uint8_t *page);
        void retireWrittenCode(uint32_t address, uint8_t size);
        int runDirectCounterLoop(Interpreter &cpu, uint32_t guestPc, bool thumb,
            uint32_t op0, uint32_t op1, uint32_t budget, uint32_t *guestInstructions);
        int runDirectIrqPrefix(Interpreter &cpu, uint32_t guestPc,
            uint32_t op0, uint32_t op1, uint32_t budget, uint32_t *guestInstructions);
        int runNativeAluVariant(Interpreter &cpu, R5900CompiledBlock *block,
            uint32_t budget, uint32_t *guestInstructions);
        bool emitArmAluBlock(uint32_t opcode, uint32_t **entry, uint8_t *rd);
        bool emitArmAluSequence(const uint32_t *opcodes, size_t count,
            uint32_t guestPc, uint32_t **entry, uint32_t *hostWords);
        bool emitThumbSequence(const uint16_t *opcodes, size_t count,
            uint32_t guestPc, uint32_t **entry, uint32_t *hostWords);
        bool compileThumbBlock(const Interpreter &cpu,
            size_t maxInstructions = 16);
        bool compileArm7ThumbBlock(const Interpreter &cpu,
            size_t maxInstructions = 16);
};

#endif
