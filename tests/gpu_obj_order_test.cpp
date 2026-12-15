#include <cassert>
#include <cstdio>
#include <random>
#include <vector>
#include "../src/gpu_2d_obj_order.h"

int main()
{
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
    std::puts("gpu_obj_order_test: OK");
}
