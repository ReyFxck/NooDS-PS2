#include "vu1_g3d.h"
#include "vu1_exact.h"
#include <ctime>
#include <dma.h>

#include <cstdio>
#include <cstring>
#include <cmath>

extern "C" {
    extern const unsigned char noods_vu1_code_start[];
    extern const unsigned char noods_vu1_code_end[];
}

namespace VU1G3D
{
    // These are VIF1 registers, not VU1 execution-control registers.
    static volatile uint32_t& vifStat = *reinterpret_cast<volatile uint32_t*>(0x10003C00);
    static volatile uint32_t& vifMark = *reinterpret_cast<volatile uint32_t*>(0x10003C30);
    constexpr uint32_t VIF_BUSY = 0x1F000007; // FIFO count, VPS, VEW
    constexpr uint32_t VIF_ERROR = 0x00003700; // stalled or error

    static bool initialized = false;
    static bool available = false;
    static uint16_t mark = 0;
    // The packet must remain valid even if a DMA timeout disables the backend.
    alignas(64) static uint32_t vifPacket[4];
    constexpr int VIF_TIMEOUT = 100000;
    struct Calibration
    {
        Stats stats = {"not-initialized", 0, 0, 0, 0};
        clock_t vuTicks = 0, eeTicks = 0;
        bool done = false, profitable = false;
    };
    static Calibration matrixCalibration, boxCalibration;
    Stats stats() { return boxCalibration.stats; }
    Stats matrixStats() { return matrixCalibration.stats; }

    // EE <-> VU transfers are aligned quadwords. Do not access the mapped
    // registers/memory with ordinary compiler-generated scalar memcpy.
    static inline void copyQuadword(void* dst, const void* src)
    {
        asm volatile("lq $8, 0(%1)\n\tsq $8, 0(%0)"
                     : : "r"(dst), "r"(src) : "$8", "memory");
    }

    static void copyToVUUnfenced(void* dst, const void* src, unsigned bytes)
    {
        for (unsigned i = 0; i < bytes; i += STRIDE)
            copyQuadword(static_cast<unsigned char*>(dst) + i,
                         static_cast<const unsigned char*>(src) + i);
    }

    static void copyToVU(void* dst, const void* src, unsigned bytes)
    {
        copyToVUUnfenced(dst, src, bytes);
        asm volatile("sync" ::: "memory");
    }

    static void copyFromVU(void* dst, const void* src, unsigned bytes)
    {
        asm volatile("sync" ::: "memory");
        for (unsigned i = 0; i < bytes; i += STRIDE)
            copyQuadword(static_cast<unsigned char*>(dst) + i,
                         static_cast<const unsigned char*>(src) + i);
    }

    static void fail(const char* reason)
    {
        if (available)
            std::printf("[VU1] %s; continuing with exact EE geometry.\n", reason);
        available = false;
        matrixCalibration.stats.status = boxCalibration.stats.status = reason;
    }

    static bool waitIdle(bool checkMark)
    {
        // Bound the wait even when the microcode or hardware misbehaves.
        for (int i = 0; i < VIF_TIMEOUT; ++i)
        {
            const uint32_t status = vifStat;
            if (status & VIF_ERROR) return false;
            if (!(status & VIF_BUSY) && (!checkMark || (vifMark & 0xFFFF) == mark))
                return true;
        }
        return false;
    }

    static bool run(const int32_t* matrix, const int32_t* input,
                    float* output, int count, int ms = -1, int vs = -1)
    {
        if (!available || count < 1 || count > MAX_VERTICES) return false;
        if (dma_channel_wait(DMA_CHANNEL_VIF1, VIF_TIMEOUT) < 0 || !waitIdle(false))
        {
            fail("VIF1 not idle");
            return false;
        }

        alignas(16) float m[16];
        alignas(16) float v[MAX_VERTICES * 4];
        alignas(16) uint32_t n[4] = { static_cast<uint32_t>(count), 0, 0, 0 };
        // No transpose in memory: a DS row is a column of the transposed
        // matrix, so VU computes exactly the intended row-vector operation.
        if (ms < 0)
            for (int i = 0; i < 16; ++i) m[i] = matrix[i] / 4096.0f;
        else
            for (int i = 0; i < 16; ++i) m[i] = static_cast<float>(matrix[i] >> ms);
        if (vs < 0)
            for (int i = 0; i < count * 4; ++i) v[i] = input[i] / 4096.0f;
        else
            for (int i = 0; i < count * 4; ++i) v[i] = static_cast<float>(input[i] >> vs);
        // VIF is idle: all three non-overlapping writes can share one
        // ordering barrier before the packet that starts the microprogram.
        copyToVUUnfenced(reinterpret_cast<void*>(DATA_BASE + MATRIX), m, sizeof(m));
        copyToVUUnfenced(reinterpret_cast<void*>(DATA_BASE + COUNT), n, sizeof(n));
        copyToVUUnfenced(reinterpret_cast<void*>(DATA_BASE + VERTICES_IN), v, count * STRIDE);
        asm volatile("sync" ::: "memory");

        // MSCAL takes an instruction-pair address; FLUSHE can stall the VIF
        // until the microprogram terminates. Submit via normal VIF1 DMA, so
        // pending commands survive this stall (direct FIFO writes do not
        // reliably resume on some PCSX2 versions). MARK confirms consumption
        // of the whole packet; neither DMA completion alone nor VEW alone
        // guarantees that the VU output is ready.
        mark = static_cast<uint16_t>(vifMark + 1);
        vifPacket[0] = 0x14000000; // MSCAL 0
        vifPacket[1] = 0x10000000; // FLUSHE
        vifPacket[2] = 0x07000000u | mark;
        vifPacket[3] = 0;
        if (dma_channel_send_normal(DMA_CHANNEL_VIF1, vifPacket, 1, 0, 0) < 0 ||
            dma_channel_wait(DMA_CHANNEL_VIF1, VIF_TIMEOUT) < 0 ||
            !waitIdle(true))
        {
            fail("VIF1/VU1 DMA execution timeout");
            return false;
        }

        copyFromVU(output, reinterpret_cast<const void*>(DATA_BASE + VERTICES_OUT),
                   count * STRIDE);
        return true;
    }

    static bool matches(const float* result, const int32_t* expected, int count)
    {
        for (int i = 0; i < count * 4; ++i)
        {
            // The DS arithmetic shifts fixed-point products down (floor,
            // including negatives). Avoid undefined float->int conversion.
            const double scaled = std::floor(static_cast<double>(result[i]) * 4096.0);
            if (!(scaled >= -2147483648.0 && scaled < 2147483648.0) ||
                static_cast<int32_t>(scaled) != expected[i])
                return false;
        }
        return true;
    }

    void init()
    {
        if (initialized) return;
        initialized = true;
        // Do not reset VIF1 or touch VU0: both can be in use by the SDK.
        available = true;
        if (dma_channel_wait(DMA_CHANNEL_VIF1, VIF_TIMEOUT) < 0 || !waitIdle(false))
        {
            fail("VIF1 unavailable at init");
            return;
        }
        const unsigned size = reinterpret_cast<uintptr_t>(noods_vu1_code_end) -
                              reinterpret_cast<uintptr_t>(noods_vu1_code_start);
        if (!size || size > DATA_SIZE || size % STRIDE)
        {
            fail("invalid microprogram size");
            return;
        }
        copyToVU(reinterpret_cast<void*>(MICRO_BASE), noods_vu1_code_start, size);

        // Non-symmetric matrix with negative values and translations, testing
        // both a single vertex and a multi-vertex batch.
        const int32_t m[16] = {
            8192, 4096, 0, 0, 0, -4096, 0, 0,
            0, 0, 8192, 0, 12288, -8192, 4096, 4096
        };
        const int32_t input[8] = {4096, 8192, -4096, 4096, -4096, 0, 8192, 4096};
        const int32_t expected[8] = {20480, -12288, -4096, 4096, 4096, -12288, 20480, 4096};
        alignas(16) float output[8] = {};
        if (!run(m, input, output, 1) || !matches(output, expected, 1) ||
            !run(m, input, output, 2) || !matches(output, expected, 2))
        {
            fail("microprogram self-test failed");
            return;
        }
        matrixCalibration.stats.status = boxCalibration.stats.status = "self-test-passed; measuring";
        std::printf("[VU1] Self-test passed; measuring exact batches.\n");
    }

    bool tryTransform(const int32_t* matrix, const int32_t* input,
                      int32_t* output, int count)
    {
        if (!available || (count != 4 && count < 8) || count > MAX_VERTICES)
            return false;
        Calibration &cal = count == 4 ? matrixCalibration : boxCalibration;
        if (cal.done && !cal.profitable) return false;
        Stats &counters = cal.stats;
        auto &benchmarkDone = cal.done;
        auto &profitable = cal.profitable;
        auto &vuTicks = cal.vuTicks;
        auto &eeTicks = cal.eeTicks;

        clock_t begin = benchmarkDone ? 0 : clock();
        unsigned ms, vs;
        if (!VU1Exact::qualify(matrix, input, count, ms, vs))
        {
            ++counters.rejected;
            if (!benchmarkDone && counters.rejected >= 256)
            {
                benchmarkDone = true;
                counters.status = "too few exact batches; VU idle";
            }
            return false;
        }
        ++counters.qualified;
        alignas(16) float result[MAX_VERTICES * 4];
        if (!run(matrix, input, result, count, ms, vs)) return false;
        for (int i = 0; i < count * 4; ++i)
            if (!VU1Exact::recover(result[i], ms, vs, output[i]))
            {
                fail("exact batch recovery failed");
                return false;
            }

        if (!benchmarkDone || (counters.qualified & 255u) == 0)
        {
            clock_t end = clock();
            if (!benchmarkDone) vuTicks += end - begin;
            // Measure the EE reference separately, and always check before
            // accepting output from a calibration or periodic check batch.
            for (int i = 0; i < count; ++i)
                for (int j = 0; j < 4; ++j)
                {
                    int64_t sum = 0;
                    for (int k = 0; k < 4; ++k)
                        sum += static_cast<int64_t>(input[4*i+k]) * matrix[4*k+j];
                    if (output[4*i+j] != (sum >> 12))
                    {
                        fail("exact batch mismatch");
                        return false;
                    }
                }
            if (!benchmarkDone) eeTicks += clock() - end;
            ++counters.checked;
            if (!benchmarkDone && counters.checked >= 16)
            {
                benchmarkDone = true;
                // A synchronous VU round-trip may be slower than the EE.
                // Require a measurable gain; otherwise stop probing.
                profitable = eeTicks > 0 && vuTicks < eeTicks / 2;
                counters.status = profitable ? "accelerated" : "EE faster; VU idle";
            }
            return true; // the result was independently checked
        }
        ++counters.accelerated;
        return true;
    }
}
