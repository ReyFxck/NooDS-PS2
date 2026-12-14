#ifndef GPU_3D_MATH_H
#define GPU_3D_MATH_H

// DS texture dimensions are powers of two. Preserve negative coordinates
// and mirrored repeat exactly, including the negative repeat periods.
inline unsigned gpu3dTextureCoord(int coordinate, unsigned size, bool repeat, bool flip)
{
    if (repeat)
    {
        unsigned value = static_cast<unsigned>(coordinate);
        if (flip && (value & size)) value = ~value;
        return value & (size - 1u);
    }
    return coordinate < 0 ? 0u : (static_cast<unsigned>(coordinate) >= size
        ? size - 1u : static_cast<unsigned>(coordinate));
}

#include <cstdint>

class Gpu3DLinearStepper
{
public:
    Gpu3DLinearStepper(uint32_t start, uint32_t end, uint32_t span):
        value(start), span(span), increasing(start <= end)
    {
        if (!span || start == end)
        {
            this->span = 0;
            return;
        }

        const uint32_t delta =
            increasing ? (end - start) : (start - end);
        whole = delta / span;
        remainder = delta % span;
        error = increasing ? 0 : (span - 1);
    }

    uint32_t current() const { return value; }

    static bool matchesWrappedUint32Formula(uint32_t start,
        uint32_t end, uint32_t span)
    {
        if (span <= 1)
            return true;
        const uint32_t delta =
            (start <= end) ? (end - start) : (start - end);
        return static_cast<uint64_t>(delta) *
            static_cast<uint64_t>(span - 1) <= 0xFFFFFFFFull;
    }

    void advance()
    {
        if (!span)
            return;

        if (increasing)
            value += whole;
        else
            value -= whole;

        error += remainder;
        if (error >= span)
        {
            error -= span;
            if (increasing)
                value++;
            else
                value--;
        }
    }

    void advanceBy(uint32_t count)
    {
        if (!span || !count) return;
        if (count <= 4)
        {
            while (count--) advance();
            return;
        }
        // Wireframe/hidden-edge jumps can cross many pixels. Advance the
        // quotient/remainder state directly, preserving the same rounding.
        const uint64_t total = static_cast<uint64_t>(error) +
            static_cast<uint64_t>(remainder) * count;
        uint32_t quotient;
        if (total <= 0xFFFFFFFFull)
        {
            const uint32_t small = static_cast<uint32_t>(total);
            quotient = small / span;
            error = small % span;
        }
        else
        {
            quotient = static_cast<uint32_t>(total / span);
            error = static_cast<uint32_t>(total % span);
        }
        const uint32_t increment = whole * count + quotient;
        if (increasing) value += increment;
        else value -= increment;
    }

private:
    uint32_t value = 0;
    uint32_t span = 0;
    uint32_t whole = 0;
    uint32_t remainder = 0;
    uint32_t error = 0;
    bool increasing = true;
};

// For 6-bit channels, n <= 63*63. This identity is exact for every
// possible weighted sum; no hardware division is needed.
inline uint32_t gpu3dDivide63(uint32_t n)
{
    return (n + 1 + (n >> 6)) >> 6;
}

inline uint32_t gpu3dBlendColor63(uint32_t c1, uint32_t c2, unsigned x)
{
    if (x == 0) return (c1 & 0x3FFFFu) |
        (((c1 & 0xFC0000u) > (c2 & 0xFC0000u)) ?
            (c1 & 0xFC0000u) : (c2 & 0xFC0000u));
    if (x > 63) x = 63;
    const unsigned y = 63 - x;
    const uint32_t r = gpu3dDivide63((c1 & 63) * y + (c2 & 63) * x);
    const uint32_t g = gpu3dDivide63(((c1 >> 6) & 63) * y + ((c2 >> 6) & 63) * x);
    const uint32_t b = gpu3dDivide63(((c1 >> 12) & 63) * y + ((c2 >> 12) & 63) * x);
    const uint32_t a1 = c1 & 0xFC0000u, a2 = c2 & 0xFC0000u;
    return (a1 > a2 ? a1 : a2) | (b << 12) | (g << 6) | r;
}

#endif
