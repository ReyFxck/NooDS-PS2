#include <cstdint>
#include <cstdio>

#include "../src/gpu_3d_math.h"

static uint32_t referenceLinear(uint32_t v1, uint32_t v2,
    uint32_t x1, uint32_t x, uint32_t x2)
{
    if (x <= x1) return v1;
    if (x >= x2) return v2;
    if (v1 <= v2)
        return v1 + (v2 - v1) * (x - x1) / (x2 - x1);
    return v2 + (v1 - v2) * (x2 - x) / (x2 - x1);
}

int main()
{
    for (int size=8; size<=1024; size*=2)
    for (int coordinate=-4097; coordinate<=4097; ++coordinate)
    for (unsigned repeat=0; repeat<2; ++repeat)
    for (unsigned flip=0; flip<2; ++flip)
    {
        int expected=coordinate;
        if (repeat)
        {
            if (flip && (expected & size)) expected=-1-expected;
            expected &= size-1;
        }
        else if (expected < 0) expected=0;
        else if (expected >= size) expected=size-1;
        if (gpu3dTextureCoord(coordinate,size,repeat,flip)!=unsigned(expected)) return 1;
    }

    // Renderer domains: interpolated color <= 504, shifted S/T values
    // stay around 17 bits, and Z is 24-bit. For span <= 256 these preserve
    // the original uint32_t multiplication without overflow.
    const uint32_t values[] =
    {
        0, 1, 2, 7, 31, 63, 255, 504, 511, 4095, 65535,
        0x0001FFFEu, 0x00FFFFFFu
    };

    for (uint32_t span = 1; span <= 1024; span++)
    {
        for (uint32_t a : values)
        {
            for (uint32_t b : values)
            {
                const bool exact =
                    Gpu3DLinearStepper::matchesWrappedUint32Formula(
                        a, b, span);
                Gpu3DLinearStepper stepper(a, b, span);
                for (uint32_t x = 0; x <= span; x++)
                {
                    if (exact)
                    {
                        uint32_t expected =
                            referenceLinear(a, b, 0, x, span);
                        if (stepper.current() != expected)
                        {
                            std::fprintf(stderr,
                                "linear step mismatch span=%u a=%u b=%u x=%u got=%u expected=%u\n",
                                span, a, b, x, stepper.current(), expected);
                            return 1;
                        }
                    }
                    if (x != span)
                        stepper.advance();
                }
            }
        }
    }

    // This is the renderer case the <=256-span test missed: 24-bit Z
    // interpolation across a wider clipped polygon wraps the old uint32_t
    // product. The optimized path must detect it and fall back.
    if (Gpu3DLinearStepper::matchesWrappedUint32Formula(
        0, 0x00FFFFFFu, 300))
    {
        std::fputs("overflow guard failed for wide 24-bit Z span\n", stderr);
        return 1;
    }

    Gpu3DLinearStepper wrappedProbe(0, 0x00FFFFFFu, 300);
    wrappedProbe.advanceBy(257);
    if (wrappedProbe.current() ==
        referenceLinear(0, 0x00FFFFFFu, 0, 257, 300))
    {
        std::fputs("overflow regression probe no longer distinguishes paths\n",
            stderr);
        return 1;
    }

    // Compare every quotient in a wide range of positive, 16-bit W
    // values, clipping offsets and equal-but-nonlinear W. Exercise the
    // large quotient jump and both signs of denominator delta.
    uint32_t state = 0x649A53C1u;
    const uint32_t weights[] = {1, 2, 127, 128, 255, 1025, 4096, 32767, 65535};
    auto checkPerspective = [&](uint32_t a, uint32_t b, uint32_t span, uint32_t first)
    {
        Gpu3DPerspectiveStepper step;
        if (!step.eligible(a,b,span)) return false;
        step.reset(a,b,span,first);
        for (uint32_t x = first; x <= span; x++)
        {
            const uint32_t left = a*x, right = b*(span-x);
            const uint32_t exact = (left << 8)/(left+right);
            if (step.current() != exact) return false;
            const uint32_t v1 = 0xFFFFu + 30000, v2 = 0xFFFFu - 30000;
            if (gpu3dPerspectiveValue(v1,v2,exact) != v2 + ((v1-v2)*(256u-exact)>>8))
                return false;
            if (x != span) step.advance();
        }
        return true;
    };
    for (uint32_t a : weights)
    for (uint32_t b : weights)
    for (uint32_t span=1; span<=256; span++)
        if (!checkPerspective(a,b,span,span/3)) return 1;
    for (unsigned i=0;i<20000;i++)
    {
        state = state*1664525u+1013904223u;
        const uint32_t a = (state&65535u)+1u;
        state = state*1664525u+1013904223u;
        const uint32_t b = (state&65535u)+1u;
        const uint32_t span = (state>>24)+1u;
        if (a<=65535u && b<=65535u && !checkPerspective(a,b,span,0)) return 1;
    }
    if (Gpu3DPerspectiveStepper::eligible(0,1,128) ||
        Gpu3DPerspectiveStepper::eligible(0x10000,1,128) ||
        Gpu3DPerspectiveStepper::eligible(1,1,257)) return 1;

    for (uint32_t n = 0; n <= 63 * 63; n++)
        if (gpu3dDivide63(n) != n / 63) return 1;
    for (uint32_t a = 0; a < 64; a++)
    for (uint32_t b = 0; b < 64; b++)
    for (uint32_t x = 0; x < 64; x++)
    {
        const uint32_t c1 = a | ((63 - a) << 6) | (b << 12) | (a << 18);
        const uint32_t c2 = b | (a << 6) | ((63 - b) << 12) | (b << 18);
        uint32_t expected = (a > b ? a : b) << 18;
        for (uint32_t shift = 0; shift < 18; shift += 6)
            expected |= referenceLinear((c1 >> shift) & 63,
                (c2 >> shift) & 63, 0, x, 63) << shift;
        if (gpu3dBlendColor63(c1, c2, x) != expected) return 1;
    }
    // Check direct advancement including decreasing-rounding state.
    for (uint32_t span = 1; span < 257; span++)
    for (uint32_t a : values)
    for (uint32_t b : values)
    {
        Gpu3DLinearStepper jump(a, b, span), step(a, b, span);
        const uint32_t first = span / 3, second = span - first;
        jump.advanceBy(first);
        for (uint32_t j = 0; j < first; j++) step.advance();
        if (jump.current() != step.current()) return 1;
        jump.advanceBy(second);
        for (uint32_t j = 0; j < second; j++) step.advance();
        if (jump.current() != step.current()) return 1;
    }

    std::puts("gpu_3d_math_test: OK");
    return 0;
}
