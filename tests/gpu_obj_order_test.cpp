#include <cassert>
#include <cstdio>
#include <random>
#include <vector>
#include "../src/gpu_2d_obj_order.h"

int main()
{
    // Snapshot equality covers all bytes, including live affine values
    // and attributes that do not affect the Y-bucket ordering.
    alignas(16) uint8_t lhs[1040]={},rhs[1040]={};
    for(unsigned shift=0;shift<16;++shift)
    {
        assert(gpu2dOamEqual(lhs+shift,rhs+shift));
        for(unsigned i=0;i<1024;++i)
        {
            rhs[shift+i]^=uint8_t(1u<<(i&7));
            assert(!gpu2dOamEqual(lhs+shift,rhs+shift));
            rhs[shift+i]=lhs[shift+i];
        }
        if(shift) {
            rhs[shift-1]^=1;
            assert(gpu2dOamEqual(lhs+shift,rhs+shift));
            rhs[shift-1]^=1;
        }
        rhs[shift+1024]^=1;
        assert(gpu2dOamEqual(lhs+shift,rhs+shift));
        rhs[shift+1024]^=1;
    }
    Gpu2DObjLineBucket buckets[192] = {};
    uint8_t oam[1024] = {};
    // Every OBJ overlaps the same scanline, with interleaved object windows
    // and normal objects of mixed priorities (old code corrupted the list).
    for (int i = 0; i < 128; ++i)
    {
        oam[i * 8 + 1] = (i % 3 == 0) ? 8 : 0;
        oam[i * 8 + 5] = (i % 4) << 2;
    }
    gpu2dBuildObjBuckets(buckets, oam, true, 1);
    assert(buckets[0].windowCount == 43 && buckets[0].normalCount == 85);
    assert(buckets[0].order[0] == 0 && buckets[0].order[42] == 126);
    // Flip every attribute bit individually; only order-relevant bits
    // should invalidate the cached lists. Compare every retained list.
    uint8_t changed[1024];
    std::memcpy(changed, oam, sizeof(changed));
    const uint64_t mask = 0x00000C00C000DFFFull;
    for (unsigned bit = 0; bit < 64; ++bit)
    {
        changed[bit / 8] ^= 1u << (bit % 8);
        assert(gpu2dObjOrderChanged(oam, changed) == ((mask >> bit) & 1u));
        if (!gpu2dObjOrderChanged(oam, changed))
        {
            Gpu2DObjLineBucket updated[192] = {};
            gpu2dBuildObjBuckets(updated, changed, true, 1);
            for (int line = 0; line < 192; ++line)
            {
                const unsigned count = buckets[line].windowCount + buckets[line].normalCount;
                assert(updated[line].windowCount == buckets[line].windowCount);
                assert(updated[line].normalCount == buckets[line].normalCount);
                assert(!std::memcmp(updated[line].order, buckets[line].order, count));
            }
        }
        changed[bit / 8] ^= 1u << (bit % 8);
    }
    std::mt19937 rng(42);
    // Exhaustive clipped ranges on a partially covered 256-pixel line.
    // Compare each word-boundary decision with an independent bool array.
    for (unsigned trial=0;trial<32;++trial)
    {
        Gpu2DObjCoverage coverage;
        bool free[256];
        std::fill(free,free+256,true);
        for (unsigned i=0;i<512;++i)
        {
            unsigned x=rng()&255u;
            assert(coverage.claim(x)==free[x]);
            free[x]=false;
        }
        for (int l=-4;l<=260;++l)
        for (int r=l;r<=260;++r)
        {
            bool any=false;
            for (int x=std::max(0,l);x<std::min(256,r);++x)
                any|=free[x];
            assert(coverage.hasSpace(l,r)==any);
        }
        for (unsigned x=0;x<256;++x)
            assert(coverage.claim(x)==free[x]);
        assert(!coverage.hasSpace(-100,400));
    }
    // Check all 16 enable-bit patterns with unpredictable adjacent flags;
    // compare packed coverage, claims and clipped spans to scalar state.
    for (unsigned pattern=0;pattern<16;++pattern)
    for (unsigned trial=0;trial<256;++trial)
    {
        uint32_t raw=rng()&~0x10101010u;
        for (unsigned j=0;j<4;++j)
            if (pattern&(1u<<j)) raw|=0x10u<<(8*j);
        assert(Gpu2DObjCoverage::windowNibble(raw)==pattern);
    }
    for(unsigned trial=0;trial<64;++trial)
    {
        uint8_t mask[258]; // intentionally unaligned input
        Gpu2DObjCoverage coverage;
        bool free[256];
        for(unsigned x=0;x<256;++x)
        {
            mask[x+1]=rng();
            free[x]=bool(mask[x+1]&16u);
            if((rng()&7u)==0) {coverage.claim(x);free[x]=false;}
        }
        coverage.restrictWindow(mask+1);
        for(int l=-3;l<=257;++l)
        for(int r=l;r<=257;r+=3)
        {
            bool any=false;
            for(int x=std::max(0,l);x<std::min(256,r);++x) any|=free[x];
            assert(coverage.hasSpace(l,r)==any);
        }
        for(unsigned x=0;x<256;++x) assert(coverage.claim(x)==free[x]);
    }
    const int heights[4][4] = {{8,16,32,64},{8,8,16,32},{16,32,32,64},{0,0,0,0}};
    // Compare every cached list against a direct per-scanline scan, including
    // OAM y wrapping, affine double size, mosaic, and disabled/win sprites.
    for (int trial = 0; trial < 75; ++trial)
    {
        if (trial)
            for (auto& byte : oam) byte = static_cast<uint8_t>(rng());
        const int mosaic = 1 + trial % 16;
        const bool window = (trial % 3) != 1;
        gpu2dBuildObjBuckets(buckets, oam, window, mosaic);
        for (int line = 0; line < 192; ++line)
        {
            std::vector<int> expected;
            unsigned windows = 0;
            for (int pass = -1; pass < 4; ++pass)
            for (int i = 0; i < 128; ++i)
            {
                const uint8_t* obj = oam + i * 8;
                const int affine = obj[1] & 3, type = (obj[1] >> 2) & 3;
                if (affine == 2 || (type == 2 && !window)) continue;
                if (pass != (type == 2 ? -1 : ((obj[5] >> 2) & 3))) continue;
                const int h = heights[obj[1] >> 6][obj[3] >> 6] * (affine == 3 ? 2 : 1);
                const int y = obj[0] >= 192 ? int(obj[0]) - 256 : obj[0];
                const int sample = (obj[1] & 16) ? line - line % mosaic : line;
                if (sample < y || sample >= y + h) continue;
                expected.push_back(i);
                if (type == 2) ++windows;
            }
            const auto& b = buckets[line];
            assert(b.windowCount == windows);
            assert(b.normalCount + b.windowCount == expected.size());
            for (unsigned k = 0; k < expected.size(); ++k)
                assert(b.order[k] == expected[k]);
        }
    }
    // Compare incremental changes against full reconstruction for small
    // cursor-like movements, disabled sprites, repriority and type changes.
    // Dense/large edits must gracefully request the full rebuild.
    unsigned patches=0, fallbacks=0, semanticNoops=0;
    for(unsigned trial=0;trial<2400;++trial)
    {
        const bool window=trial%2;
        const int mosaic=1+trial%16;
        for(unsigned i=0;i<128;++i)
        {
            auto *entry=oam+i*8;
            entry[0]=rng()%192;
            entry[1]=(rng()%4==0?8:0)|(rng()%7==0?16:0);
            entry[3]=0; // Small 8x8 sprites.
            entry[5]=rng()&12;
        }
        gpu2dBuildObjBuckets(buckets,oam,window,mosaic);
        std::memcpy(changed,oam,sizeof(oam));
        const unsigned edits=trial%17==0?16:1+trial%4;
        for(unsigned n=0;n<edits;++n)
        {
            const unsigned i=rng()%128, off=i*8;
            switch((trial+n)%7)
            {
                case 0: changed[off]++; break;
                case 1: changed[off+5]^=4; break;
                case 2: changed[off+1]^=8; break;
                case 3: changed[off+1]^=2; break;
                case 4: changed[off+2]^=63; break;
                case 5: changed[off+3]^=0xC0; break;
                case 6: changed[off+1]^=0x10; break;
            }
        }
        unsigned count=0,operations=0;
        if(gpu2dPatchObjBuckets(buckets,oam,changed,window,mosaic,count,operations))
        {
            if(count) { ++patches; assert(operations<=64&&count<=4); }
            else ++semanticNoops;
        }
        else
        {
            ++fallbacks;
            gpu2dBuildObjBuckets(buckets,changed,window,mosaic);
        }
        Gpu2DObjLineBucket expected[192]={};
        gpu2dBuildObjBuckets(expected,changed,window,mosaic);
        for(unsigned y=0;y<192;++y)
        {
            const auto &a=buckets[y],&b=expected[y];
            assert(a.windowCount==b.windowCount&&a.normalCount==b.normalCount);
            assert(!std::memcmp(a.order,b.order,a.windowCount+a.normalCount));
        }
    }
    assert(patches>500&&fallbacks>50&&semanticNoops>100);
    std::printf("OAM patch: %u incremental, %u full rebuilds, %u semantic no-ops\n",
        patches,fallbacks,semanticNoops);
    std::puts("gpu_obj_order_test: OK");
}
