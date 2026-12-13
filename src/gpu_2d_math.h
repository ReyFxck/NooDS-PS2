#ifndef GPU_2D_MATH_H
#define GPU_2D_MATH_H

#include <cstdint>
#include <cstddef>
#include <cstring>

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
inline void gpu2dFill32(uint32_t *destination, int count, uint32_t value)
{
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

inline uint64_t gpu2dRgb5PairToRgb6(uint64_t colors)
{
    // Same transform for two independent 32-bit lanes. Masks prevent shifts
    // from carrying bits across the lane boundary.
    return (colors & 0xFFFC0000FFFC0000ull) |
        ((colors & 0x0000001F0000001Full) << 1) |
        ((colors & 0x000003E0000003E0ull) << 2) |
        ((colors & 0x00007C0000007C00ull) << 3);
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
inline void gpu2dWriteOpaqueTextTile(uint32_t *out, const uint8_t *palette,
    Packed indices, bool flip)
{
    if (flip)
        gpu2dWriteOpaqueTextTileOrder<Bits, true>(out, palette, indices);
    else
        gpu2dWriteOpaqueTextTileOrder<Bits, false>(out, palette, indices);
}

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
