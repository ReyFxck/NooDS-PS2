#ifndef GPU_2D_OBJ_ORDER_H
#define GPU_2D_OBJ_ORDER_H

#include "gpu_2d_math.h"
#include <algorithm>

struct Gpu2DObjLineBucket
{
    uint8_t windowCount = 0;
    uint8_t normalCount = 0;
    uint8_t order[128]; // All 128 OAM entries can overlap a scanline.
};

// The DS renders normal sprites in priority/OAM order before any BG.
// A pixel accepted by one sprite cannot be replaced by a later sprite.
// Keep one bit per available pixel, independent of color/palette contents.
class Gpu2DObjCoverage
{
    uint32_t available[8] = {
        ~0u,~0u,~0u,~0u,~0u,~0u,~0u,~0u
    };
public:
    inline bool canClaim(unsigned x) const
    {
        return (available[x >> 5] & (1u << (x & 31u))) != 0;
    }
    inline bool claim(unsigned x)
    {
        const uint32_t bit=1u<<(x&31u);
        uint32_t &word=available[x>>5];
        if (!(word&bit)) return false;
        word&=~bit;
        return true;
    }
    inline bool hasSpace(int left,int right) const
    {
        left=std::max(0,left);
        right=std::min(256,right);
        if (left>=right) return false;
        const unsigned first=unsigned(left)>>5, last=unsigned(right-1)>>5;
        const uint32_t lowMask=~0u<<(left&31);
        const uint32_t highMask=~0u>>(31-((right-1)&31));
        if (first==last) return (available[first]&lowMask&highMask)!=0;
        if (available[first]&lowMask) return true;
        for (unsigned w=first+1;w<last;++w)
            if (available[w]) return true;
        return (available[last]&highMask)!=0;
    }
};

// Only vertical range, shape/size, enable/type, mosaic and priority affect
// ordering. X, tile number, palette, flips and affine matrix coefficients
// are read live by the renderer and do not require rebuilding all 192 lists.
inline bool gpu2dObjOrderChanged(const uint8_t *oldOam, const uint8_t *oam)
{
    for (unsigned i = 0; i < 1024; i += 8)
    {
        if (((gpu2dLoad32(oldOam, i) ^ gpu2dLoad32(oam, i)) & 0xC000DFFFu) ||
            ((oldOam[i + 5] ^ oam[i + 5]) & 0x0Cu))
            return true;
    }
    return false;
}

// DS OBJ traversal: window objects first, then normal objects by priority,
// stable in increasing OAM index within each priority. Classify each sprite
// only once, then distribute its visible range in final rendering order.
inline void gpu2dBuildObjBuckets(Gpu2DObjLineBucket (&buckets)[192],
                                 const uint8_t* oam, bool window, int mosaicSize)
{
    for (auto& bucket : buckets)
        bucket.windowCount = bucket.normalCount = 0;

    static const uint8_t heights[16] = {
        8,16,32,64, 8,8,16,32, 16,32,32,64, 0,0,0,0
    };
    struct Visible { uint8_t index, first, end; };
    Visible ordered[5][128];
    unsigned counts[5] = {};
    for (unsigned i = 0; i < 128; ++i)
    {
        const uint8_t *entry = oam + i * 8;
        const uint16_t attr0 = gpu2dLoad16(entry, 0);
        if ((attr0 & 0x300) == 0x200) continue;
        const bool objectWindow = (attr0 & 0xC00) == 0x800;
        if (objectWindow && !window) continue;
        const unsigned pass = objectWindow ? 0 : 1 + ((entry[5] >> 2) & 3);
        const uint16_t attr1 = gpu2dLoad16(entry, 2);
        int h = heights[((attr0 >> 12) & 12) | (attr1 >> 14)];
        if ((attr0 & 0x300) == 0x300) h *= 2;
        if (!h) continue;
        int y = attr0 & 255;
        if (y >= 192) y -= 256;
        int first = std::max(0, y), end = y + h;
        if (end <= 0) continue;
        if ((attr0 & 0x1000) && mosaicSize > 1)
        {
            first = (first + mosaicSize - 1) / mosaicSize * mosaicSize;
            end = (end + mosaicSize - 1) / mosaicSize * mosaicSize;
        }
        end = std::min(end, 192);
        if (first >= end) continue;
        ordered[pass][counts[pass]++] = {
            static_cast<uint8_t>(i), static_cast<uint8_t>(first),
            static_cast<uint8_t>(end)};
    }
    for (unsigned pass = 0; pass < 5; ++pass)
        for (unsigned i = 0; i < counts[pass]; ++i)
        {
            const auto &obj = ordered[pass][i];
            for (int line = obj.first; line < obj.end; ++line)
            {
                auto &bucket = buckets[line];
                bucket.order[bucket.windowCount + bucket.normalCount] = obj.index;
                if (!pass) ++bucket.windowCount;
                else ++bucket.normalCount;
            }
        }
}

#endif
