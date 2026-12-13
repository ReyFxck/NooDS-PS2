#ifndef NOODS_PS2_VU1_EXACT_H
#define NOODS_PS2_VU1_EXACT_H
#include <cstdint>

namespace VU1Exact
{
    // Factor common powers of two out of each operand. Restrict the sum of
    // absolute products to 22 bits, leaving headroom in the VU mantissa.
    // Every individual product and partial sum is then an exact integer.
    inline unsigned shift(const int32_t *values, int count)
    {
        uint32_t bits = 0;
        for (int i = 0; i < count; ++i) bits |= static_cast<uint32_t>(values[i]);
        return bits ? __builtin_ctz(bits) : 0;
    }

    inline uint64_t magnitude(int32_t value)
    {
        return value < 0 ? static_cast<uint64_t>(-static_cast<int64_t>(value)) : value;
    }

    inline bool qualify(const int32_t *matrix, const int32_t *input, int count,
                        unsigned &ms, unsigned &vs)
    {
        ms = shift(matrix, 16);
        vs = shift(input, count * 4);
        uint64_t m = 0, v = 0;
        for (int i = 0; i < 16; ++i)
        {
            uint64_t a = magnitude(matrix[i] >> ms);
            if (a > m) m = a;
        }
        for (int i = 0; i < count * 4; ++i)
        {
            uint64_t a = magnitude(input[i] >> vs);
            if (a > v) v = a;
        }
        // Avoid overflow in the bound calculation. Also restrict conversion
        // of zero-product operands to exactly representable integers.
        return m <= (1u << 22) && v <= (1u << 22) && m * v <= (1u << 20);
    }

    inline bool recover(float value, unsigned ms, unsigned vs, int32_t &out)
    {
        if (!(value >= -4194304.0f && value <= 4194304.0f)) return false;
        int64_t n = static_cast<int32_t>(value);
        if (static_cast<float>(n) != value) return false;
        int scale = static_cast<int>(ms + vs) - 12;
        if (scale >= 0)
        {
            if (!n) { out = 0; return true; }
            if (scale > 31) return false;
            n *= int64_t(1) << scale;
        }
        else
            n >>= -scale; // arithmetic floor, as in DS fixed-point geometry
        if (n < INT32_MIN || n > INT32_MAX) return false;
        out = static_cast<int32_t>(n);
        return true;
    }
}
#endif
