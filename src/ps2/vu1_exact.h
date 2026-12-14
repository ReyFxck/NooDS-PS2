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

    inline uint32_t scaledMagnitude(const int32_t *values, int count, unsigned &commonShift)
    {
        uint32_t bits = 0, maximum = 0;
        for (int i = 0; i < count; ++i)
        {
            const uint32_t raw = static_cast<uint32_t>(values[i]);
            bits |= raw;
            const uint32_t abs = values[i] < 0 ? 0u - raw : raw;
            if (abs > maximum) maximum = abs;
        }
        commonShift = bits ? __builtin_ctz(bits) : 0;
        // Every value, including the one with maximum magnitude, is
        // divisible by this power of two; no rounding changes the bound.
        return maximum >> commonShift;
    }

    inline bool qualify(const int32_t *matrix, const int32_t *input, int count,
                        unsigned &ms, unsigned &vs)
    {
        const uint32_t m = scaledMagnitude(matrix, 16, ms);
        const uint32_t v = scaledMagnitude(input, count * 4, vs);
        return m <= (1u << 22) && v <= (1u << 22) &&
            uint64_t(m) * v <= (1u << 20);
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
