#ifndef VU1_G3D_H
#define VU1_G3D_H

#include <cstdint>

// Guarded geometry backend. All offsets here are EE byte offsets; the VU program
// addresses the same data in 16-byte quadwords.
namespace VU1G3D
{
    constexpr uint32_t DATA_BASE = 0x1100C000;
    constexpr uint32_t MICRO_BASE = 0x11008000;
    constexpr uint32_t DATA_SIZE = 0x4000;
    constexpr uint32_t MATRIX = 0x0000;
    constexpr uint32_t COUNT = 0x0040;
    constexpr uint32_t VERTICES_IN = 0x0100;
    constexpr uint32_t VERTICES_OUT = 0x1000;
    constexpr int MAX_VERTICES = 192;
    constexpr uint32_t STRIDE = 16;
    static_assert(MATRIX + 64 <= COUNT, "matrix/count overlap");
    static_assert(COUNT + STRIDE <= VERTICES_IN, "count/input overlap");
    static_assert(VERTICES_IN + MAX_VERTICES * STRIDE <= VERTICES_OUT,
                  "input/output overlap");
    static_assert(VERTICES_OUT + MAX_VERTICES * STRIDE <= DATA_SIZE,
                  "output exceeds VU1 data memory");

    void init();
    // Returns exact geometry only; false means the caller must use EE.
    bool tryTransform(const int32_t* matrix, const int32_t* input,
                      int32_t* output, int count);
    struct Stats
    {
        const char *status;
        uint32_t qualified, rejected, accelerated, checked;
    };
    Stats stats();
    Stats matrixStats();
}

#endif
