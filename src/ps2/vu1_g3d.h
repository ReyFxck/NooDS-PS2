#ifndef VU1_G3D_H
#define VU1_G3D_H

#include <cstdint>

// Diagnostic backend. All offsets here are EE byte offsets; the VU program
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

    // Each input vector is a row of DS fixed-point 20.12 values. The four
    // rows of the DS matrix are the columns of its transposed VU matrix.
    // Compare to the authoritative EE result, never substitute approximate
    // float geometry for fixed-point geometry (including MMIO queries).
    void init();
    void validate(const int32_t* matrix, const int32_t* input,
                  const int32_t* reference, int count);
}

#endif
