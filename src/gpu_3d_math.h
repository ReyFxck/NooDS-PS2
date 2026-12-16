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

// Exact 8-bit perspective quotient for a qualified DS scanline. The
// original numerator fits in uint32_t for positive 16-bit W and spans
// <=256; both denominator and residual step are <= 65535*256.
// Advancing the remainder avoids repeated EE integer division. Very
// short or steep spans can jump several quotients with one division.
class Gpu3DPerspectiveStepper
{
public:
    static bool eligible(uint32_t w1, uint32_t w2, uint32_t span)
    {
        return w1 && w2 && w1 <= 0xFFFFu && w2 <= 0xFFFFu &&
            span && span <= 256u;
    }

    void reset(uint32_t w1, uint32_t w2, uint32_t span, uint32_t offset)
    {
        delta = static_cast<int32_t>(w1) - static_cast<int32_t>(w2);
        denominator = w1 * offset + w2 * (span - offset);
        const uint32_t numerator = (w1 * offset) << 8;
        factor = numerator / denominator;
        residual = numerator - factor * denominator;
        increment = (w1 << 8) - factor * delta;
    }

    uint32_t current() const { return factor; }

    void advance()
    {
        denominator += delta;
        residual += increment;
        if (residual < denominator) return;
        uint32_t count = 1;
        residual -= denominator;
        if (residual >= denominator)
        {
            residual -= denominator;
            count++;
            if (residual >= denominator)
            {
                const uint32_t extra = residual / denominator;
                residual -= extra * denominator;
                count += extra;
            }
        }
        factor += count;
        increment -= count * delta;
    }

private:
    uint32_t denominator = 1, factor = 0, residual = 0, increment = 0;
    int32_t delta = 0;
};

// Use the same directional rounding as interpolateFill, not a signed
// difference (which rounds decreasing coordinates differently).
inline uint32_t gpu3dPerspectiveValue(uint32_t a, uint32_t b, uint32_t factor)
{
    if (a <= b) return a + (((b - a) * factor) >> 8);
    return b + (((a - b) * (0x100u - factor)) >> 8);
}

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
