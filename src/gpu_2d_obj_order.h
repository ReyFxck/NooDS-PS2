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

// DS OBJ traversal: window objects first, then normal objects by priority,
// stable in increasing OAM index within each priority. Never truncate or
// overwrite lists when window sprites are interleaved with normal sprites.
inline void gpu2dBuildObjBuckets(Gpu2DObjLineBucket (&buckets)[192],
                                 const uint8_t* oam, bool window, int mosaicSize)
{
    for (auto& bucket : buckets)
        bucket.windowCount = bucket.normalCount = 0;

    static const uint8_t heights[16] = {
        8,16,32,64, 8,8,16,32, 16,32,32,64, 0,0,0,0
    };
    // Distribute each matching sprite once, in final rendering order. This
    // avoids a priority sort for each of the 192 scanlines.
    for (int pass = window ? -1 : 0; pass < 4; ++pass)
    {
        for (int i = 0; i < 128; ++i)
        {
            const uint8_t* entry = oam + i * 8;
            const uint16_t attr0 = gpu2dLoad16(entry, 0);
            if ((attr0 & 0x300) == 0x200) continue;
            const bool objectWindow = (attr0 & 0xC00) == 0x800;
            const int priority = (entry[5] >> 2) & 3;
            if (objectWindow ? pass != -1 : pass != priority) continue;
            const uint16_t attr1 = gpu2dLoad16(entry, 2);
            int h = heights[((attr0 >> 12) & 12) | (attr1 >> 14)];
            if ((attr0 & 0x300) == 0x300) h *= 2;
            if (!h) continue;
            int y = attr0 & 255;
            if (y >= 192) y -= 256;
            int first = std::max(0, y), end = y + h;
            if (end <= 0) continue;
            if (attr0 & 0x1000)
            {
                // The actual renderer samples floor(line/mosaicSize)*mosaicSize.
                first = (first + mosaicSize - 1) / mosaicSize * mosaicSize;
                end = (end + mosaicSize - 1) / mosaicSize * mosaicSize;
            }
            end = std::min(end, 192);
            for (int line = first; line < end; ++line)
            {
                auto& bucket = buckets[line];
                bucket.order[bucket.windowCount + bucket.normalCount] = static_cast<uint8_t>(i);
                if (objectWindow) ++bucket.windowCount;
                else ++bucket.normalCount;
            }
        }
    }
}

#endif
