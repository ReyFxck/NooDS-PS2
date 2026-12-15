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
    // Build the allowed OBJ bits once from the resolved window. Four
    // byte lanes compress into one nibble using a 32-bit multiply; bits
    // outside WIN's OBJ enable (bit 4) cannot affect the result.
    static inline uint32_t windowNibble(uint32_t masks)
    {
        return ((masks & 0x10101010u) * 0x01020408u) >> 28;
    }
    inline void restrictWindow(const uint8_t *masks)
    {
        for (unsigned w=0;w<8;++w)
        {
            uint32_t allowed=0;
            for (unsigned g=0;g<8;++g)
                allowed |= windowNibble(gpu2dLoad32(masks,w*32+g*4)) << (g*4);
            // This also preserves any pixels already claimed.
            available[w] &= allowed;
        }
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

// Classify only the attributes affecting a sprite's bucket membership.
struct Gpu2DObjPlacement
{
    int pass, first, end;
    bool operator==(const Gpu2DObjPlacement &other) const
    {
        return pass==other.pass && first==other.first && end==other.end;
    }
};

inline Gpu2DObjPlacement gpu2dObjPlacement(const uint8_t *entry, bool window, int mosaicSize)
{
    const Gpu2DObjPlacement none{5,0,0};
    static const uint8_t heights[16] = {
        8,16,32,64, 8,8,16,32, 16,32,32,64, 0,0,0,0
    };
    const uint16_t attr0 = gpu2dLoad16(entry, 0);
    if ((attr0 & 0x300) == 0x200) return none;
    const bool objectWindow = (attr0 & 0xC00) == 0x800;
    if (objectWindow && !window) return none;
    const unsigned pass = objectWindow ? 0 : 1 + ((entry[5] >> 2) & 3);
    const uint16_t attr1 = gpu2dLoad16(entry, 2);
    int h = heights[((attr0 >> 12) & 12) | (attr1 >> 14)];
    if ((attr0 & 0x300) == 0x300) h *= 2;
    if (!h) return none;
    int y = attr0 & 255;
    if (y >= 192) y -= 256;
    int first = std::max(0, y), end = y + h;
    if (end <= 0) return none;
    if ((attr0 & 0x1000) && mosaicSize > 1)
    {
        first = (first + mosaicSize - 1) / mosaicSize * mosaicSize;
        end = (end + mosaicSize - 1) / mosaicSize * mosaicSize;
    }
    end = std::min(end, 192);
    if (first >= end) return none;
    return {int(pass),first,end};
}

// DS OBJ traversal: window objects first, then normal objects by priority,
// stable in increasing OAM index within each priority. Classify each sprite
// only once, then distribute its visible range in final rendering order.
inline void gpu2dBuildObjBuckets(Gpu2DObjLineBucket (&buckets)[192],
                                 const uint8_t* oam, bool window, int mosaicSize)
{
    for (auto& bucket : buckets)
        bucket.windowCount = bucket.normalCount = 0;

    struct Visible { uint8_t index, first, end; };
    Visible ordered[5][128];
    unsigned counts[5] = {};
    for (unsigned i = 0; i < 128; ++i)
    {
        const auto place=gpu2dObjPlacement(oam+i*8,window,mosaicSize);
        if (place.pass==5) continue;
        ordered[place.pass][counts[place.pass]++] = {
            static_cast<uint8_t>(i), static_cast<uint8_t>(place.first), static_cast<uint8_t>(place.end)};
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

// Small OAM edits (cursor, menu sprites) need not rebuild all 192 rows.
// First collect changes and bound the total bucket operations. Remove
// every changed old entry before inserting any new one, so the live OAM
// priority key is valid for all entries that remain in a bucket.
// Returning false requires a full rebuild (also on an invariant failure).
inline bool gpu2dPatchObjBuckets(Gpu2DObjLineBucket (&buckets)[192],
    const uint8_t *oldOam,const uint8_t *oam,bool window,int mosaicSize,
    unsigned &changed,unsigned &operations)
{
    struct Edit { uint8_t index; Gpu2DObjPlacement before,after; };
    Edit edits[4];
    changed=operations=0;
    for(unsigned i=0;i<128;++i)
    {
        const unsigned off=i*8;
        if (!(((gpu2dLoad32(oldOam,off)^gpu2dLoad32(oam,off))&0xC000DFFFu) ||
            ((oldOam[off+5]^oam[off+5])&0x0Cu))) continue;
        const auto before=gpu2dObjPlacement(oldOam+off,window,mosaicSize);
        const auto after=gpu2dObjPlacement(oam+off,window,mosaicSize);
        if (before==after) continue;
        operations+=(before.end-before.first)+(after.end-after.first);
        if (changed==4 || operations>64) return false;
        edits[changed++]={static_cast<uint8_t>(i),before,after};
    }
    for(unsigned k=0;k<changed;++k)
    {
        const auto &edit=edits[k];
        for(int line=edit.before.first;line<edit.before.end;++line)
        {
            auto &b=buckets[line];
            const unsigned count=b.windowCount+b.normalCount;
            const unsigned start=edit.before.pass==0?0:b.windowCount;
            const unsigned end=edit.before.pass==0?b.windowCount:count;
            auto *at=std::find(b.order+start,b.order+end,edit.index);
            if (at==b.order+end) return false;
            std::memmove(at,at+1,b.order+count-at-1);
            if(edit.before.pass==0) --b.windowCount; else --b.normalCount;
        }
    }
    const auto key=[&](unsigned index) {
        const auto *entry=oam+index*8;
        const unsigned pass=((entry[1]&12u)==8u)?0u:1u+((entry[5]>>2)&3u);
        return (pass<<7)|index;
    };
    for(unsigned k=0;k<changed;++k)
    {
        const auto &edit=edits[k];
        const unsigned wanted=(unsigned(edit.after.pass)<<7)|edit.index;
        for(int line=edit.after.first;line<edit.after.end;++line)
        {
            auto &b=buckets[line];
            const unsigned count=b.windowCount+b.normalCount;
            if(count>=128) return false;
            unsigned lo=edit.after.pass==0?0:b.windowCount;
            unsigned hi=edit.after.pass==0?b.windowCount:count;
            while(lo<hi)
            {
                const unsigned mid=(lo+hi)/2;
                if(key(b.order[mid])<wanted) lo=mid+1; else hi=mid;
            }
            std::memmove(b.order+lo+1,b.order+lo,count-lo);
            b.order[lo]=edit.index;
            if(edit.after.pass==0) ++b.windowCount; else ++b.normalCount;
        }
    }
    return true;
}

#endif
