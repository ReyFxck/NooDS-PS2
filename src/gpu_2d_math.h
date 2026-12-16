#ifndef GPU_2D_MATH_H
#define GPU_2D_MATH_H

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <algorithm>

inline uint8_t gpu2dAlphaTerm(uint8_t channel, uint8_t factor)
{
    if (factor > 16) factor = 16;
    return static_cast<uint8_t>(
        (static_cast<uint32_t>(channel) * factor) >> 4);
}

inline uint8_t gpu2dBrightIncrease(uint8_t channel, uint8_t factor)
{
    if (factor > 16) factor = 16;
    return static_cast<uint8_t>(channel +
        ((static_cast<uint32_t>(63 - channel) * factor) >> 4));
}

inline uint8_t gpu2dBrightDecrease(uint8_t channel, uint8_t factor)
{
    if (factor > 16) factor = 16;
    return static_cast<uint8_t>(channel -
        ((static_cast<uint32_t>(channel) * factor) >> 4));
}

inline uint16_t gpu2dLoad16(const uint8_t *data, size_t index)
{
    uint16_t value = 0;
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    std::memcpy(&value, data + index, sizeof(value));
#else
    value = static_cast<uint16_t>(data[index]) |
        (static_cast<uint16_t>(data[index + 1]) << 8);
#endif
    return value;
}

inline uint32_t gpu2dLoad32(const uint8_t *data, size_t index)
{
    uint32_t value = 0;
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    std::memcpy(&value, data + index, sizeof(value));
#else
    value = static_cast<uint32_t>(data[index]) |
        (static_cast<uint32_t>(data[index + 1]) << 8) |
        (static_cast<uint32_t>(data[index + 2]) << 16) |
        (static_cast<uint32_t>(data[index + 3]) << 24);
#endif
    return value;
}

inline uint64_t gpu2dLoad64(const uint8_t *data, size_t index)
{
    uint64_t value = 0;
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    std::memcpy(&value, data + index, sizeof(value));
#else
    value = static_cast<uint64_t>(gpu2dLoad32(data, index)) |
        (static_cast<uint64_t>(gpu2dLoad32(data, index + 4)) << 32);
#endif
    return value;
}

// Backdrop clear is executed twice per visible scanline. Keep the stores
// strictly typed as uint32_t (no aliasing tricks), but unroll eight pixels per
// iteration to reduce loop/index overhead on the R5900.
#if defined(NOODS_PS2) && defined(__mips__) && !defined(NOODS_PS2_PORTABLE_TEST)
inline void gpu2dNativeFill32(void *data, int count, uint32_t value)
{
    uint8_t *destination = static_cast<uint8_t *>(data);
    const uint8_t *end = destination + count * 4;
    asm volatile(
            "pextlw $8, %2, %2\n\t"
            "pcpyld $8, $8, $8\n\t"
            "1: sq $8, 0(%0)\n\t"
            "sq $8, 16(%0)\n\t"
            "sq $8, 32(%0)\n\t"
            "sq $8, 48(%0)\n\t"
            "addiu %0, %0, 64\n\t"
            "bne %0, %1, 1b\n\t"
            "nop\n\t"
            : "+&r"(destination) : "r"(end), "r"(value)
            : "$8", "memory");
}

inline bool gpu2dNativeFillWorks()
{
    static const bool valid = []() {
        alignas(16) uint32_t probe[16] = {};
        gpu2dNativeFill32(probe, 16, 0x89ABCDEFu);
        for (auto word : probe)
            if (word != 0x89ABCDEFu) return false;
        return true;
    }();
    return valid;
}
#endif

template<typename Word>
inline void gpu2dFill32Words(Word *destination, int count, uint32_t value)
{
    static_assert(sizeof(Word) == 4, "32-bit words required");
    if (count <= 0) return;
#if defined(NOODS_PS2) && defined(__mips__) && !defined(NOODS_PS2_PORTABLE_TEST)
    if (!(count & 15) && !(reinterpret_cast<uintptr_t>(destination) & 15u) &&
        gpu2dNativeFillWorks())
    {
        gpu2dNativeFill32(destination, count, value);
        return;
    }
#endif
    const uint64_t pair = static_cast<uint64_t>(value) |
        (static_cast<uint64_t>(value) << 32);
    for (; count >= 2; count -= 2, destination += 2)
        std::memcpy(destination, &pair, 8);
    if (count) std::memcpy(destination, &value, 4);
}

inline void gpu2dFill32(uint32_t *destination, int count, uint32_t value)
{
#if defined(NOODS_PS2) && defined(__mips__) && !defined(NOODS_PS2_PORTABLE_TEST)
    if (count > 0 && !(count & 15) && !(reinterpret_cast<uintptr_t>(destination) & 15u))
    {
        gpu2dFill32Words(destination, count, value);
        return;
    }
#endif
    // EE/R5900 has native 64-bit stores. Production GPU buffers are explicitly
    // 8-byte aligned, so fill two identical 32-bit pixels per store. Keep a
    // 32-bit fallback for arbitrary callers/tests and use memcpy for the wide
    // store to avoid strict-aliasing violations.
    if ((reinterpret_cast<uintptr_t>(destination) & 7u) == 0)
    {
        const uint64_t pair = static_cast<uint64_t>(value) |
            (static_cast<uint64_t>(value) << 32);
        uint8_t *bytes = static_cast<uint8_t *>(
            __builtin_assume_aligned(destination, 8));

        while (count >= 16)
        {
            std::memcpy(bytes +  0, &pair, sizeof(pair));
            std::memcpy(bytes +  8, &pair, sizeof(pair));
            std::memcpy(bytes + 16, &pair, sizeof(pair));
            std::memcpy(bytes + 24, &pair, sizeof(pair));
            std::memcpy(bytes + 32, &pair, sizeof(pair));
            std::memcpy(bytes + 40, &pair, sizeof(pair));
            std::memcpy(bytes + 48, &pair, sizeof(pair));
            std::memcpy(bytes + 56, &pair, sizeof(pair));
            bytes += 64;
            count -= 16;
        }

        while (count >= 2)
        {
            std::memcpy(bytes, &pair, sizeof(pair));
            bytes += 8;
            count -= 2;
        }

        destination = reinterpret_cast<uint32_t *>(bytes);
    }
    else
    {
        while (count >= 8)
        {
            destination[0] = value;
            destination[1] = value;
            destination[2] = value;
            destination[3] = value;
            destination[4] = value;
            destination[5] = value;
            destination[6] = value;
            destination[7] = value;
            destination += 8;
            count -= 8;
        }
    }

    while (count-- > 0)
        *destination++ = value;
}

// PS2SDK memset takes a byte-at-a-time path unless its destination is
// 16-byte aligned. Align the beginning without assuming the allocation or
// engine layout, then let the SDK use its wide stores for the remainder.
inline void gpu2dFillBytes(void *destination, size_t count, uint8_t value)
{
#ifdef NOODS_PS2
    uint8_t *bytes = static_cast<uint8_t *>(destination);
    while (count && (reinterpret_cast<uintptr_t>(bytes) & 15u))
    {
        *bytes++ = value;
        --count;
    }
    if (count)
        std::memset(bytes, value, count);
#else
    std::memset(destination, value, count);
#endif
}

inline uint32_t gpu2dRgb5ToRgb6(uint32_t color)
{
    // Preserve renderer metadata in bits 18..31 while expanding each RGB5
    // channel into the even RGB6 values used by the original 2D engine.
    return (color & 0xFFFC0000u) |
        ((color & 0x001Fu) << 1) |
        ((color & 0x03E0u) << 2) |
        ((color & 0x7C00u) << 3);
}

// When a coefficient is zero, alpha uses only one RGB5 source.
// Blend output intentionally drops all metadata, unlike an ordinary copy.
inline uint32_t gpu2dSingleAlpha5(uint32_t color,const uint8_t *table)
{
    return table[(color&31u)<<1] | (uint32_t(table[(color>>4)&62u])<<6) |
        (uint32_t(table[(color>>9)&62u])<<12);
}

inline uint32_t gpu2dBrightRgb6(uint32_t color,const uint8_t *table)
{
    return table[color&63u] | (uint32_t(table[(color>>6)&63u])<<6) |
        (uint32_t(table[(color>>12)&63u])<<12);
}

// Flat-colored UI tiles and backdrops often repeat for several pixels.
// Keep the last transformed RGB6 value; metadata is excluded exactly as
// in the scalar brightness formula. No persistent palette/state cache.
inline void gpu2dApplyBrightnessLine(uint32_t *pixels,unsigned count,const uint8_t *table)
{
    uint32_t previous=~0u, result=0;
    for(unsigned i=0;i<count;++i)
    {
        const uint32_t key=pixels[i]&0x3FFFFu;
        if (key!=previous)
        {
            previous=key;
            result=gpu2dBrightRgb6(key,table);
        }
        pixels[i]=result;
    }
}

// Evaluate rectangular WIN0/WIN1 with no effective object window. Both
// range endpoints are already normalized to [0,256]. WIN0 has priority;
// compute exact visibility counts (including fully overlapping windows)
// so all/any masks remain correct without scanning the 256 pixels.
inline void gpu2dBuildRectWindow(uint8_t *output,int x0,int e0,int x1,int e1,
    uint8_t m0,uint8_t m1,uint8_t outside,uint8_t &all,uint8_t &any)
{
    const int len0=std::max(0,e0-x0), len1=std::max(0,e1-x1);
    const int overlap=std::max(0,std::min(e0,e1)-std::max(x0,x1));
    const int visible1=len1-overlap;
    const int visibleOutside=256-len0-visible1;
    all=0x3F; any=0;
    if(visibleOutside)
    {
        gpu2dFillBytes(output,256,outside);
        all&=outside; any|=outside;
    }
    if(visible1)
    {
        gpu2dFillBytes(output+x1,len1,m1);
        all&=m1; any|=m1;
    }
    if(len0)
    {
        gpu2dFillBytes(output+x0,len0,m0);
        all&=m0; any|=m0;
    }
}

// Only a real selected target can change a pixel. Semi-transparent OBJ
// can force alpha even when the ordinary mode is 0/brighten/darken.
// Callers must exclude 3D, whose alpha rule is separate.
inline bool gpu2dBlendUnobservable(uint16_t control,bool objects,bool effects)
{
    if(!effects) return true;
    const unsigned mode=(control>>6)&3u;
    const bool first=(control&0x3Fu)!=0, second=(control&0x3F00u)!=0;
    return !(objects && second) && !(mode==1 && first && second) && !(mode>=2 && first);
}

// Both source pixels have RGB5 lanes. The 64-entry tables already
// contain independently truncated RGB6 contributions; use even entries
// directly rather than expanding both pixels before compositing.
inline uint32_t gpu2dBlendAlpha5(uint32_t top, uint32_t lower,
    const uint8_t *a, const uint8_t *b)
{
    unsigned r = a[(top & 31u) << 1] + b[(lower & 31u) << 1];
    unsigned g = a[(top >> 4) & 62u] + b[(lower >> 4) & 62u];
    unsigned blue = a[(top >> 9) & 62u] + b[(lower >> 9) & 62u];
    if (r > 63u) r = 63u;
    if (g > 63u) g = 63u;
    if (blue > 63u) blue = 63u;
    return r | (g << 6) | (blue << 12);
}

// Exact per-channel pair table: both contributions are independently
// truncated before addition, matching DS alpha semantics. Only 1 KiB per
// persistent cache, and built lazily for frequently changing color pairs.
struct Gpu2DAlpha5Table
{
    uint8_t values[1024];
    void build(const uint8_t *a,const uint8_t *b)
    {
        for (unsigned x=0;x<32;++x)
        for (unsigned y=0;y<32;++y)
        {
            unsigned sum=a[x*2]+b[y*2];
            values[(x<<5)|y]=sum>63?63:sum;
        }
    }
    inline uint32_t blend(uint32_t top,uint32_t lower) const
    {
        const unsigned r=values[((top&31u)<<5)|(lower&31u)];
        const unsigned g=values[(top&0x3E0u)|((lower>>5)&31u)];
        const unsigned b=values[((top>>5)&0x3E0u)|((lower>>10)&31u)];
        return r|(g<<6)|(b<<12);
    }
};

// Cache pure RGB5 blend results. Reuse across synchronous scanlines only
// with the same coefficient context. The last-pair path avoids hashing the
// same palette-color pair on long runs of identical background pixels.
struct Gpu2DAlpha5Cache
{
    uint32_t keys[32];
    uint32_t values[32];
    uint32_t valid = 0;
    unsigned coefficientKey = ~0u;
    uint32_t lastKey=~0u, lastValue=0;
    uint32_t colorKeyMask=0x3FFFFFFFu;
    uint8_t singleSource=0;
    unsigned misses=0;
    bool tableReady=false, allowTable=true;
    Gpu2DAlpha5Table table;
    void prepare(unsigned key,bool persistent=true)
    {
        if (coefficientKey != key || persistent!=allowTable)
        {
            coefficientKey=key; valid=0; lastKey=~0u;
            // A zero coefficient makes that source color irrelevant.
            // Keep cache keys stable across changes in an invisible layer.
            colorKeyMask = ((key & 0xFFu) ? 0x7FFFu : 0u) |
                ((key & 0xFF00u) ? 0x3FFF8000u : 0u);
            singleSource = (key&0xFFu) ? ((key&0xFF00u)?0:1) :
                ((key&0xFF00u)?2:3);
            misses=0; tableReady=false; allowTable=persistent;
        }
    }
    inline uint32_t blend(uint32_t top, uint32_t lower,
        const uint8_t *a, const uint8_t *b, bool &hit)
    {
        const uint32_t key = ((top & 0x7FFFu) | ((lower & 0x7FFFu) << 15)) & colorKeyMask;
        if (lastKey==key)
        {
            hit=true;
            return lastValue;
        }
        const unsigned slot = (key ^ (key >> 5) ^ (key >> 10) ^
            (key >> 15) ^ (key >> 20) ^ (key >> 25)) & 31u;
        hit = (valid & (1u << slot)) && keys[slot] == key;
        if (!hit)
        {
            keys[slot] = key;
            valid |= 1u << slot;
            if (singleSource)
            {
                if (singleSource==3) values[slot]=0;
                else if (singleSource==1)
                    values[slot]=(coefficientKey&0xFFu)==32?
                        gpu2dRgb5ToRgb6(top)&0x3FFFFu:gpu2dSingleAlpha5(top,a);
                else
                    values[slot]=(coefficientKey&0xFF00u)==0x2000u?
                        gpu2dRgb5ToRgb6(lower)&0x3FFFFu:gpu2dSingleAlpha5(lower,b);
            }
            else
            {
                // Only a real two-source blend needs a pair table.
                if (allowTable && !tableReady && ++misses>=512)
                {
                    table.build(a,b);
                    tableReady=true;
                }
                values[slot] = tableReady ? table.blend(top,lower) :
                    gpu2dBlendAlpha5(top, lower, a, b);
            }
        }
        lastKey=key; lastValue=values[slot];
        return lastValue;
    }
};

inline uint64_t gpu2dRgb5PairToRgb6(uint64_t colors)
{
    // Same transform for two independent 32-bit lanes. Masks prevent shifts
    // from carrying bits across the lane boundary.
    return (colors & 0xFFFC0000FFFC0000ull) |
        ((colors & 0x0000001F0000001Full) << 1) |
        ((colors & 0x000003E0000003E0ull) << 2) |
        ((colors & 0x00007C0000007C00ull) << 3);
}

// Special 3D alpha uses TWO independently truncated terms. Pack R/G
// into 16-bit lanes of a 32-bit value (no EE 64-bit multiply helper);
// each product fits into 12 bits, so no channel can carry into another.
inline uint32_t gpu2dBlend3D(uint32_t top, uint32_t lower, unsigned alpha)
{
    const uint32_t rgTop = (top & 63u) | ((top & 0xFC0u) << 10);
    const uint32_t rgLower = (lower & 63u) | ((lower & 0xFC0u) << 10);
    const unsigned beta = 64 - alpha;
    const uint32_t rg = (((rgTop * alpha) >> 6) & 0x003F003Fu) +
        (((rgLower * beta) >> 6) & 0x003F003Fu);
    const uint32_t blue = ((((top >> 12) & 63u) * alpha) >> 6) +
        ((((lower >> 12) & 63u) * beta) >> 6);
    return (rg & 63u) | ((rg >> 10) & 0xFC0u) | (blue << 12);
}

#if defined(NOODS_PS2) && defined(__mips__) && !defined(NOODS_PS2_PORTABLE_TEST)
inline void gpu2dNativeConvertRgb5Line(const uint32_t *source, uint32_t *out,
    unsigned count)
{
        // R5900 MMI: each word is an independent RGB pixel. Load masks
        // once, convert four pixels in parallel, store a full quadword.
        alignas(16) static const uint32_t masks[16] = {
            0xFFFC0000u,0xFFFC0000u,0xFFFC0000u,0xFFFC0000u,
            31,31,31,31, 0x3E0,0x3E0,0x3E0,0x3E0,
            0x7C00,0x7C00,0x7C00,0x7C00
        };
        const uint32_t *end = source + count;
        asm volatile(
            "lq $8, 0(%3)\n\t"
            "lq $9, 16(%3)\n\t"
            "lq $10, 32(%3)\n\t"
            "lq $11, 48(%3)\n\t"
            "1: lq $12, 0(%0)\n\t"
            "pand $13, $12, $8\n\t"
            "pand $14, $12, $9\n\t"
            "psllw $14, $14, 1\n\t"
            "por $13, $13, $14\n\t"
            "pand $14, $12, $10\n\t"
            "psllw $14, $14, 2\n\t"
            "por $13, $13, $14\n\t"
            "pand $14, $12, $11\n\t"
            "psllw $14, $14, 3\n\t"
            "por $13, $13, $14\n\t"
            "sq $13, 0(%1)\n\t"
            "addiu %0, %0, 16\n\t"
            "addiu %1, %1, 16\n\t"
            "bne %0, %2, 1b\n\t"
            "nop\n\t"
            : "+&r"(source), "+&r"(out) : "r"(end), "r"(masks)
            : "$8", "$9", "$10", "$11", "$12", "$13", "$14", "memory");
}

inline bool gpu2dNativeConvertWorks()
{
    static const bool valid = []() {
        alignas(16) uint32_t source[8] = {
            0x0000001Fu, 0x000003E0u, 0x00007C00u, 0xFFFFFFFFu,
            0xA5A5B2C3u, 0x02000000u, 0x00008000u, 0
        };
        alignas(16) uint32_t out[8] = {};
        gpu2dNativeConvertRgb5Line(source, out, 8);
        for (int i = 0; i < 8; i++)
            if (out[i] != gpu2dRgb5ToRgb6(source[i])) return false;
        return true;
    }();
    return valid;
}
#endif

inline void gpu2dConvertRgb5Line(const uint32_t *source, uint32_t *out,
    unsigned count)
{
#if defined(NOODS_PS2) && defined(__mips__) && !defined(NOODS_PS2_PORTABLE_TEST)
    if (count && !(count & 3u) &&
        !((reinterpret_cast<uintptr_t>(source) | reinterpret_cast<uintptr_t>(out)) & 15u) &&
        gpu2dNativeConvertWorks())
    {
        gpu2dNativeConvertRgb5Line(source, out, count);
        return;
    }
#endif
    unsigned i = 0;
    for (; i + 1 < count; i += 2)
    {
        uint64_t pair;
        std::memcpy(&pair, source + i, 8);
        pair = gpu2dRgb5PairToRgb6(pair);
        std::memcpy(out + i, &pair, 8);
    }
    if (i < count) out[i] = gpu2dRgb5ToRgb6(source[i]);
}

// Extended tiled backgrounds are always 128, 256, 512, or 1024 pixels wide.
// Unsigned masking is therefore the exact signed modulo used by wraparound,
// including for negative affine coordinates, without a division per axis.
inline int gpu2dWrapPowerOfTwo(int coordinate, int size)
{
    return static_cast<int>(static_cast<uint32_t>(coordinate) &
        static_cast<uint32_t>(size - 1));
}

inline uint32_t gpu2dExtendedTileOffset(int x, int y, int size)
{
    return (((static_cast<uint32_t>(y) >> 3) *
        (static_cast<uint32_t>(size) >> 3)) +
        (static_cast<uint32_t>(x) >> 3)) << 1;
}

inline uint32_t gpu2dExtendedPixelOffset(uint16_t tile, int x, int y)
{
    uint32_t localX = static_cast<uint32_t>(x) & 7u;
    uint32_t localY = static_cast<uint32_t>(y) & 7u;
    if (tile & 0x0400) localX ^= 7u;
    if (tile & 0x0800) localY ^= 7u;
    return (static_cast<uint32_t>(tile & 0x03FF) << 6) |
        (localY << 3) | localX;
}

// Composition action for a pair of 2D surfaces. OBJ semi-transparency
// overrides normal BLDCNT mode/first-target selection if the lower surface
// is a second target. Window effect masking is applied separately.
inline uint8_t gpu2dBlendAction(uint16_t control, unsigned top,
    unsigned lower, bool semi)
{
    const unsigned mode = (control >> 6) & 3;
    const bool first = (control & (1u << top)) != 0;
    const bool second = (control & (1u << (8 + lower))) != 0;
    if (semi)
        return second ? 1 : (mode >= 2 && first ? mode : 0);
    return first && (mode != 1 || second) ? mode : 0;
}

// Four consecutive text pixels with identical layer IDs share a blend
// decision. OBJ is excluded: its per-pixel semi-transparent bit may vary.
// The caller guarantees effects are enabled everywhere and no 3D exists.
inline int gpu2dUniformAlphaAction4(const int8_t *top, const int8_t *lower,
    const uint8_t *actions)
{
    const unsigned t = static_cast<uint8_t>(top[0]);
    const unsigned l = static_cast<uint8_t>(lower[0]);
    if (t >= 6 || t == 4 || l >= 6) return -1;
    const uint32_t tm = gpu2dLoad32(reinterpret_cast<const uint8_t *>(top), 0);
    const uint32_t lm = gpu2dLoad32(reinterpret_cast<const uint8_t *>(lower), 0);
    if (tm != t * 0x01010101u || lm != l * 0x01010101u) return -1;
    return actions[(t << 3) | l];
}

// In mode 0/1 without 3D, masking all four pixels disables even the
// semi-transparent OBJ override. An enabled group still uses the exact
// existing layer-ID decision; partial masks retain per-pixel processing.
inline int gpu2dWindowAlphaAction4(const int8_t *top, const int8_t *lower,
    const uint8_t *actions, const uint8_t *window)
{
    constexpr uint32_t effectMask = 0x20202020u;
    const uint32_t effects = gpu2dLoad32(window, 0) & effectMask;
    if (!effects) return 0;
    if (effects != effectMask) return -1;
    return gpu2dUniformAlphaAction4(top, lower, actions);
}

// Test for transparent texels without unpacking the entire row.
// The subtraction idiom detects whether ANY byte is zero (not its position).
inline bool gpu2dTextRowOpaque8(uint64_t indices)
{
    return ((indices - 0x0101010101010101ull) & ~indices &
        0x8080808080808080ull) == 0;
}

inline bool gpu2dTextRowOpaque4(uint32_t indices)
{
    return ((indices | (indices >> 1) | (indices >> 2) |
        (indices >> 3)) & 0x11111111u) == 0x11111111u;
}

// Fast whole-tile write when the eight destinations are available and all
// indices are opaque. Palette is read live: VRAM/palette changes between
// scanlines are never hidden behind a decoded-tile cache.
template<unsigned Bits, bool Flip, typename Packed>
inline __attribute__((always_inline)) void gpu2dWriteOpaqueTextTileOrder(
    uint32_t *out, const uint8_t *palette, Packed indices)
{
    constexpr unsigned mask = (1u << Bits) - 1;
#define GPU2D_TEXT_TEXEL(j) \
    out[Flip ? 7 - (j) : (j)] = 0x8000u | \
        gpu2dLoad16(palette, ((indices >> ((j) * Bits)) & mask) * 2)
    GPU2D_TEXT_TEXEL(0); GPU2D_TEXT_TEXEL(1);
    GPU2D_TEXT_TEXEL(2); GPU2D_TEXT_TEXEL(3);
    GPU2D_TEXT_TEXEL(4); GPU2D_TEXT_TEXEL(5);
    GPU2D_TEXT_TEXEL(6); GPU2D_TEXT_TEXEL(7);
#undef GPU2D_TEXT_TEXEL
}

template<unsigned Bits, typename Packed>
inline unsigned gpu2dWriteOpaqueTextTile(uint32_t *out, const uint8_t *palette,
    Packed indices, bool flip)
{
    // A uniform row needs just one palette read and four paired stores.
    if (indices == static_cast<Packed>((indices >> Bits) | (indices << (Bits * 7))))
    {
        gpu2dFill32(out, 8, 0x8000u | gpu2dLoad16(palette, (indices & ((1u << Bits) - 1)) * 2));
        return 1;
    }
    if (flip)
        gpu2dWriteOpaqueTextTileOrder<Bits, true>(out, palette, indices);
    else
        gpu2dWriteOpaqueTextTileOrder<Bits, false>(out, palette, indices);
    return 8;
}

// Visit only nonzero palette indices in packed order. Transparent runs
// can skip several texels at once. For 8bpp use two 32-bit halves rather
// than a 64-bit count-trailing-zeros helper on the R5900.
template<unsigned Bits, typename Packed, typename Visit>
inline __attribute__((always_inline)) unsigned gpu2dVisitTextTexels(
    Packed indices, unsigned begin, unsigned end, Visit visit)
{
    constexpr unsigned mask=(1u<<Bits)-1u;
    if (begin>=end || begin>=8 || !indices) return 0;
    if (end>8) end=8;
    indices >>= begin*Bits;
    unsigned count=0;
    for (unsigned j=begin;j<end && indices;)
    {
        unsigned index=indices&mask;
        if (!index)
        {
            const uint32_t low=static_cast<uint32_t>(indices);
            const unsigned zeros=low ? __builtin_ctz(low) :
                32u+__builtin_ctz(static_cast<uint32_t>(static_cast<uint64_t>(indices)>>32));
            const unsigned skip=zeros/Bits;
            j+=skip;
            if (j>=end) break;
            indices >>= skip*Bits;
            index=indices&mask;
        }
        visit(j,index);
        ++count; ++j; indices >>= Bits;
    }
    return count;
}

// Exclusive end of the nonzero span, used only for sampled diagnostics.
// Matches the previous scalar loop's early termination at a zero suffix.
template<unsigned Bits, typename Packed>
inline unsigned gpu2dTextRowEnd(Packed indices)
{
    const uint32_t high=static_cast<uint32_t>(static_cast<uint64_t>(indices)>>32);
    const uint32_t low=static_cast<uint32_t>(indices);
    const unsigned bits=high?64u-__builtin_clz(high):
        (low?32u-__builtin_clz(low):0u);
    return (bits+Bits-1u)/Bits;
}

// Whole visible tile with all destination slots free. Index zero must
// preserve both existing color and layer ID. No priority/window branches
// are needed once the caller has established those invariants.
template<unsigned Bits, typename Packed>
inline unsigned gpu2dWriteSparseTextTile(uint32_t *out, int8_t *ids,
    const uint8_t *palette, Packed indices, bool flip, unsigned bg)
{
    return gpu2dVisitTextTexels<Bits>(indices,0,8,[&](unsigned j,unsigned index) {
        const unsigned x=flip?7-j:j;
        out[x]=0x8000u|gpu2dLoad16(palette,index*2u);
        ids[x]=bg;
    });
}

// Decoded sparse rows may repeat across tile-map entries. Cache the
// actual nontransparent destinations, not the already composited layers.
// No reads from the palette on a hit; uncovered pixels remain untouched.
template<unsigned Bits, typename Packed>
struct Gpu2DSparseTextCache
{
    struct Entry
    {
        const uint8_t *palette = nullptr;
        Packed indices = 0;
        uint32_t colors[8];
        unsigned mask = 0, count = 0;
        bool flip = false;
    };
    Entry entries[4];
    unsigned write(uint32_t *out, int8_t *ids, const uint8_t *palette,
        Packed indices, bool flip, unsigned bg, bool enabled, bool &hit)
    {
        hit = false;
        if (!enabled) return gpu2dWriteSparseTextTile<Bits>(out,ids,palette,indices,flip,bg);
        const uint64_t key=static_cast<uint64_t>(indices);
        const unsigned slot=(key ^ (key>>13) ^ (key>>32) ^
            (reinterpret_cast<uintptr_t>(palette)>>5) ^ unsigned(flip))&3u;
        Entry &e=entries[slot];
        hit=e.palette==palette && e.indices==indices && e.flip==flip;
        if (hit)
        {
            unsigned mask=e.mask;
            while (mask)
            {
                const unsigned x=__builtin_ctz(mask);
                mask&=mask-1;
                out[x]=e.colors[x]; ids[x]=bg;
            }
            return e.count;
        }
        e.palette=palette; e.indices=indices; e.flip=flip;
        e.mask=e.count=0;
        e.count=gpu2dVisitTextTexels<Bits>(indices,0,8,[&](unsigned j,unsigned index) {
            const unsigned x=flip?7-j:j;
            const uint32_t color=0x8000u|gpu2dLoad16(palette,index*2u);
            e.colors[x]=out[x]=color;
            ids[x]=bg;
            e.mask|=1u<<x;
        });
        return e.count;
    }
};

// Small per-BG, per-scanline caches. Callers disable reuse if the GPU is
// threaded: neither VRAM nor the palette may be assumed immutable then.
template<class Packed>
struct Gpu2DTextRowCache
{
    uint32_t keys[16];
    Packed rows[16];
    unsigned valid = 0;
    uint32_t lastAddress = 0;
    Packed lastRow = 0;
    static unsigned slot(uint32_t address)
    {
        return ((address >> 5) ^ (address >> 6) ^ (address >> 9)) & 15u;
    }
    bool lookup(uint32_t address, Packed &row)
    {
        // Repeated map entries often reference the very same tile row.
        // Only the most recent successful lookup/store can use this path.
        if (valid && lastAddress == address) { row = lastRow; return true; }
        unsigned i = slot(address);
        if (!(valid & (1u << i)) || keys[i] != address) return false;
        lastAddress = address;
        lastRow = row = rows[i];
        return true;
    }
    void store(uint32_t address, Packed row)
    {
        unsigned i = slot(address);
        keys[i] = address; rows[i] = row; valid |= 1u << i;
        lastAddress = address; lastRow = row;
    }
};

// Cache the most recently copied opaque row and three other indexed
// rows. Alternating text tiles need not re-expand their palette on every
// map entry. Only the synchronous, per-scanline caller enables reuse.
template<unsigned Bits, class Packed>
struct Gpu2DOpaqueTextCache
{
    struct Entry
    {
        const uint8_t *palette = nullptr;
        Packed indices = 0;
        bool flip = false, uniform = false;
        uint32_t colors[8];
    };
    Entry entries[4];
    unsigned valid=0, last=0;

    static unsigned slotFor(const uint8_t *palette, Packed indices, bool flip)
    {
        const uint64_t key=static_cast<uint64_t>(indices);
        return (key ^ (key>>13) ^ (key>>32) ^
            (reinterpret_cast<uintptr_t>(palette)>>5) ^ unsigned(flip))&3u;
    }
    bool matches(unsigned slot, const uint8_t *palette, Packed indices, bool flip) const
    {
        const Entry &e=entries[slot];
        return (valid&(1u<<slot)) && e.palette==palette &&
            e.indices==indices && (e.uniform || e.flip==flip);
    }
    unsigned write(uint32_t *out, const uint8_t *palette, Packed indices,
        bool flip, bool enabled)
    {
        if (!enabled)
        {
            valid=0;
            return gpu2dWriteOpaqueTextTile<Bits>(out,palette,indices,flip);
        }
        unsigned slot=last;
        if (!matches(slot,palette,indices,flip))
        {
            slot=slotFor(palette,indices,flip);
            if (!matches(slot,palette,indices,flip))
            {
                Entry &e=entries[slot];
                const unsigned reads=gpu2dWriteOpaqueTextTile<Bits>(out,palette,indices,flip);
                e.palette=palette; e.indices=indices; e.flip=flip;
                e.uniform=reads==1;
                if (e.uniform) e.colors[0]=out[0];
                else std::memcpy(e.colors,out,sizeof(e.colors));
                valid|=1u<<slot; last=slot;
                return reads;
            }
        }
        last=slot;
        const Entry &e=entries[slot];
        if (e.uniform) gpu2dFill32(out,8,e.colors[0]);
        else std::memcpy(out,e.colors,sizeof(e.colors));
        return 0;
    }
};

// Resolve clipping once per eight-pixel text tile. The tile still runs in
// packed index order, which may go right-to-left when the h-flip bit is set.
inline void gpu2dVisibleTextTile(int firstX, int step,
    int &begin, int &end)
{
    if (step > 0)
    {
        begin = firstX < 0 ? -firstX : 0;
        end = firstX + 8 > 256 ? 256 - firstX : 8;
    }
    else
    {
        begin = firstX > 255 ? firstX - 255 : 0;
        end = firstX < 7 ? firstX + 1 : 8;
    }
}

// Affine BG coordinates advance linearly across a scanline. Keeping the
// fixed-point accumulators here avoids two multiplications for every pixel
// while preserving the original 24.8 fixed-point result exactly.
class Gpu2DAffineLineStepper
{
    public:
        Gpu2DAffineLineStepper(int32_t x, int32_t y, int16_t dx, int16_t dy):
            xAccumulator(x), yAccumulator(y), xStep(dx), yStep(dy) {}

        int x() const { return xAccumulator >> 8; }
        int y() const { return yAccumulator >> 8; }

        void advance()
        {
            xAccumulator += xStep;
            yAccumulator += yStep;
        }

    private:
        int32_t xAccumulator;
        int32_t yAccumulator;
        int16_t xStep;
        int16_t yStep;
};

// GPU scanline rendering is atomic with respect to CPU execution, so repeated
// reads from the same VRAM address within one draw call observe the same value.
// Extended affine backgrounds commonly sample one tile-map entry for several
// adjacent pixels; retaining the last entry avoids repeating the full memory
// map lookup without changing VRAM overlap semantics on cache misses.
template <typename T> class Gpu2DLastAddressCache
{
    public:
        bool lookup(uint32_t address, T &value) const
        {
            if (!valid || address != cachedAddress)
                return false;
            value = cachedValue;
            return true;
        }

        void store(uint32_t address, T value)
        {
            cachedAddress = address;
            cachedValue = value;
            valid = true;
        }

    private:
        uint32_t cachedAddress = 0;
        T cachedValue = T();
        bool valid = false;
};

// Direct VRAM mappings are stable for the duration of a GPU scanline task.
// Affine backgrounds frequently read hundreds of bytes from the same 4 KiB
// page, so retaining that page avoids repeating the sparse-table lookup for
// every pixel. Null/overlapped mappings are never cached and keep using the
// normal Memory fallback path.
class Gpu2DDirectPageCache
{
    public:
        bool lookup(uint32_t address, uint8_t *&page) const
        {
            if (!valid || (address & ~0xFFFu) != cachedAddress)
                return false;
            page = cachedPage;
            return true;
        }

        void store(uint32_t address, uint8_t *page)
        {
            if (!page)
                return;
            cachedAddress = address & ~0xFFFu;
            cachedPage = page;
            valid = true;
        }

    private:
        uint32_t cachedAddress = 0;
        uint8_t *cachedPage = nullptr;
        bool valid = false;
};

#endif
