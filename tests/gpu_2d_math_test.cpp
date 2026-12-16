#include <cstdint>
#include <initializer_list>
#include <cstdio>

#include "../src/gpu_2d_math.h"

namespace
{
uint32_t randomState = 0x42F00D5Au;

uint32_t nextRandom()
{
    randomState ^= randomState << 13;
    randomState ^= randomState >> 17;
    randomState ^= randomState << 5;
    return randomState;
}

bool testWrapPowerOfTwo()
{
    const int sizes[] = { 128, 256, 512, 1024 };
    for (int size : sizes)
    {
        for (int value = -4097; value <= 4097; value++)
        {
            int expected = value % size;
            if (expected < 0)
                expected += size;
            if (gpu2dWrapPowerOfTwo(value, size) != expected)
                return false;
        }
    }
    return true;
}

bool testBlendMath()
{
    for (uint32_t channel = 0; channel < 64; channel++)
    {
        for (uint32_t rawFactor = 0; rawFactor < 32; rawFactor++)
        {
            uint32_t factor = rawFactor > 16 ? 16 : rawFactor;
            uint32_t expectedAlpha = channel * factor / 16;
            uint32_t expectedUp =
                channel + (63 - channel) * factor / 16;
            uint32_t expectedDown =
                channel - channel * factor / 16;

            if (gpu2dAlphaTerm(static_cast<uint8_t>(channel),
                    static_cast<uint8_t>(rawFactor)) != expectedAlpha ||
                gpu2dBrightIncrease(static_cast<uint8_t>(channel),
                    static_cast<uint8_t>(rawFactor)) != expectedUp ||
                gpu2dBrightDecrease(static_cast<uint8_t>(channel),
                    static_cast<uint8_t>(rawFactor)) != expectedDown)
                return false;
        }
    }
    return true;
}

bool testTransitionHelpers()
{
    for(unsigned trial=0;trial<30000;++trial)
    {
        int a=nextRandom()%257,b=nextRandom()%257,c=nextRandom()%257,d=nextRandom()%257;
        if(a>b) std::swap(a,b);
        if(c>d) std::swap(c,d);
        if(trial%5==0) a=b;
        if(trial%7==0) c=d;
        const uint8_t m0=nextRandom()&63,m1=nextRandom()&63,out=nextRandom()&63;
        uint8_t mask[258],all=0,any=0,expectedAll=63,expectedAny=0;
        std::memset(mask,0xA5,sizeof(mask));
        gpu2dBuildRectWindow(mask+1,a,b,c,d,m0,m1,out,all,any);
        for(int x=0;x<256;++x)
        {
            const uint8_t expected=x>=a&&x<b?m0:x>=c&&x<d?m1:out;
            if(mask[x+1]!=expected) return false;
            expectedAll&=expected; expectedAny|=expected;
        }
        if(mask[0]!=0xA5||mask[257]!=0xA5||all!=expectedAll||any!=expectedAny) return false;
    }
    for(unsigned control=0;control<0x4000;++control)
    for(bool obj:{false,true})
    {
        bool observable=false;
        for(unsigned top=0;top<6;++top)
        for(unsigned lower=0;lower<6;++lower)
        {
            observable|=gpu2dBlendAction(control,top,lower,false)!=0;
            if(obj&&top==4) observable|=gpu2dBlendAction(control,top,lower,true)!=0;
        }
        if(gpu2dBlendUnobservable(control,obj,true)==observable ||
            !gpu2dBlendUnobservable(control,obj,false)) return false;
    }
    for(unsigned factor=0;factor<=16;++factor)
    for(bool brighten:{false,true})
    {
        uint8_t table[64];
        for(unsigned c=0;c<64;++c)
            table[c]=brighten?gpu2dBrightIncrease(c,factor):gpu2dBrightDecrease(c,factor);
        uint32_t colors[258],reference[258];
        for(unsigned i=0;i<258;++i)
        {
            const uint32_t color=i%3?nextRandom():0xABCD55FFu;
            colors[i]=reference[i]=color;
        }
        for(unsigned i=1;i<257;++i)
        {
            const uint32_t color=reference[i]; uint32_t expected=0;
            for(unsigned shift=0;shift<18;shift+=6)
            {
                const unsigned c=(color>>shift)&63u;
                expected|=(brighten?c+(63-c)*factor/16:c-c*factor/16)<<shift;
            }
            reference[i]=expected;
        }
        gpu2dApplyBrightnessLine(colors+1,256,table);
        if(std::memcmp(colors,reference,sizeof(colors))) return false;
        for(unsigned color=0;color<32768;++color)
        {
            const uint32_t raw=color|0xA5008000u;
            if(gpu2dSingleAlpha5(raw,table)!=gpu2dBrightRgb6(gpu2dRgb5ToRgb6(raw),table))
                return false;
        }
    }
    return true;
}

bool testUniformActions()
{
    // All BLDCNT mode0/1 target combinations and every pair of layer IDs.
    // Mixed groups and top OBJ must retain their per-pixel path.
    for (unsigned control = 0; control < 0x4000; ++control)
    {
        if (((control >> 6) & 3) > 1) continue;
        uint8_t actions[128] = {};
        for (unsigned t=0;t<6;++t)
        for (unsigned l=0;l<6;++l)
            actions[(t<<3)|l]=gpu2dBlendAction(control,t,l,false);
        for (unsigned t=0;t<6;++t)
        for (unsigned l=0;l<6;++l)
        {
            int8_t a[6]={-1,int8_t(t),int8_t(t),int8_t(t),int8_t(t),-1};
            int8_t b[6]={-1,int8_t(l),int8_t(l),int8_t(l),int8_t(l),-1};
            const unsigned mode=(control>>6)&3;
            const int expected=t==4?-1:int(mode==1 && (control&(1u<<t)) &&
                (control&(1u<<(8+l))));
            if (gpu2dUniformAlphaAction4(a+1,b+1,actions)!=expected) return false;
            for (unsigned mask=0;mask<16;++mask)
            {
                uint8_t window[6]={0,0,0,0,0,0};
                for (unsigned j=0;j<4;++j)
                    window[j+1]=static_cast<uint8_t>(0x03u|((mask&(1u<<j))?0x20u:0));
                const int expectedWindow=mask==0 ? 0 : mask==15 ? expected : -1;
                if (gpu2dWindowAlphaAction4(a+1,b+1,actions,window+1)!=expectedWindow)
                    return false;
            }
            for (int j=1;j<=4;++j)
            {
                a[j]=(t+1)%6;
                if(gpu2dUniformAlphaAction4(a+1,b+1,actions)!=-1) return false;
                a[j]=t;
                b[j]=(l+1)%6;
                if(gpu2dUniformAlphaAction4(a+1,b+1,actions)!=-1) return false;
                b[j]=l;
            }
        }
    }
    return true;
}

bool testNativeLoads()
{
    uint8_t data[128];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = static_cast<uint8_t>(nextRandom());

    for (size_t offset = 0; offset + 8 <= sizeof(data); offset++)
    {
        uint16_t expected16 = 0;
        uint32_t expected32 = 0;
        uint64_t expected64 = 0;
        for (size_t byte = 0; byte < 2; byte++)
            expected16 |= static_cast<uint16_t>(data[offset + byte]) <<
                (byte * 8);
        for (size_t byte = 0; byte < 4; byte++)
            expected32 |= static_cast<uint32_t>(data[offset + byte]) <<
                (byte * 8);
        for (size_t byte = 0; byte < 8; byte++)
            expected64 |= static_cast<uint64_t>(data[offset + byte]) <<
                (byte * 8);

        if (gpu2dLoad16(data, offset) != expected16 ||
            gpu2dLoad32(data, offset) != expected32 ||
            gpu2dLoad64(data, offset) != expected64)
            return false;
    }
    return true;
}

bool testFill32()
{
    alignas(8) uint32_t storage[264];
    for (int offset = 0; offset < 4; offset++)
    {
        for (int count = 0; count <= 257; count++)
        {
            for (int i = 0; i < 264; i++)
                storage[i] = 0xDEADBEEFu;

            uint32_t value = nextRandom();
            gpu2dFill32(storage + offset, count, value);

            for (int i = 0; i < 264; i++)
            {
                bool inside = i >= offset && i < offset + count;
                uint32_t expected = inside ? value : 0xDEADBEEFu;
                if (storage[i] != expected)
                    return false;
            }
        }
    }
    return true;
}

bool testFillBytes()
{
    alignas(16) uint8_t storage[288];
    for (int offset = 0; offset < 16; offset++)
        for (int count = 0; count <= 257; count++)
        {
            std::memset(storage, 0xA5, sizeof(storage));
            const uint8_t value = static_cast<uint8_t>(nextRandom());
            gpu2dFillBytes(storage + offset, count, value);
            for (int i = 0; i < static_cast<int>(sizeof(storage)); i++)
                if (storage[i] != ((i >= offset && i < offset + count) ? value : 0xA5))
                    return false;
        }
    return true;
}

bool testRgb5ToRgb6()
{
    for (uint32_t color = 0; color < 0x8000u; color++)
    {
        for (uint32_t metadata : { 0u, 1u << 18, 1u << 24, 1u << 25,
                                   1u << 26, 0xFFFC0000u })
        {
            uint32_t source = color | metadata;
            uint32_t r = ((source >> 0) & 0x1Fu) * 2u;
            uint32_t g = ((source >> 5) & 0x1Fu) * 2u;
            uint32_t b = ((source >> 10) & 0x1Fu) * 2u;
            uint32_t expected = (source & 0xFFFC0000u) |
                (b << 12) | (g << 6) | r;
            if (gpu2dRgb5ToRgb6(source) != expected)
                return false;
        }
    }

    for (int i = 0; i < 200000; i++)
    {
        uint32_t lo = nextRandom();
        uint32_t hi = nextRandom();
        uint64_t pair = static_cast<uint64_t>(lo) |
            (static_cast<uint64_t>(hi) << 32);
        uint64_t expected = static_cast<uint64_t>(gpu2dRgb5ToRgb6(lo)) |
            (static_cast<uint64_t>(gpu2dRgb5ToRgb6(hi)) << 32);
        if (gpu2dRgb5PairToRgb6(pair) != expected)
            return false;
    }

    return true;
}

bool testAffineStepper()
{
    // DS affine reference points are signed 28-bit values. That range plus a
    // full scanline of signed 16-bit deltas cannot overflow int32_t.
    for (int test = 0; test < 20000; test++)
    {
        int32_t startX = static_cast<int32_t>(nextRandom() & 0x0FFFFFFFu);
        int32_t startY = static_cast<int32_t>(nextRandom() & 0x0FFFFFFFu);
        if (startX & 0x08000000) startX |= 0xF0000000;
        if (startY & 0x08000000) startY |= 0xF0000000;

        int16_t stepX = static_cast<int16_t>(nextRandom());
        int16_t stepY = static_cast<int16_t>(nextRandom());
        Gpu2DAffineLineStepper stepper(startX, startY, stepX, stepY);

        for (int pixel = 0; pixel < 256; pixel++)
        {
            int referenceX = (startX + stepX * pixel) >> 8;
            int referenceY = (startY + stepY * pixel) >> 8;
            if (stepper.x() != referenceX || stepper.y() != referenceY)
                return false;
            stepper.advance();
        }
    }
    return true;
}

bool testPowerOfTwoWrap()
{
    static const int sizes[] = { 128, 256, 512, 1024 };
    static const int edgeCoordinates[] = {
        INT32_MIN, -1048577, -1025, -1024, -1023, -513, -512, -511,
        -257, -256, -255, -129, -128, -127, -1, 0, 1, 127, 128,
        129, 255, 256, 257, 511, 512, 513, 1023, 1024, 1025,
        1048577, INT32_MAX
    };

    for (unsigned int s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++)
    {
        int size = sizes[s];
        for (unsigned int i = 0;
            i < sizeof(edgeCoordinates) / sizeof(edgeCoordinates[0]); i++)
        {
            int reference = edgeCoordinates[i] % size;
            if (reference < 0) reference += size;
            if (gpu2dWrapPowerOfTwo(edgeCoordinates[i], size) != reference)
                return false;
        }

        for (int i = 0; i < 250000; i++)
        {
            int coordinate = static_cast<int32_t>(nextRandom());
            int reference = coordinate % size;
            if (reference < 0) reference += size;
            if (gpu2dWrapPowerOfTwo(coordinate, size) != reference)
                return false;
        }
    }
    return true;
}

bool testExtendedTiledOffsets()
{
    static const int sizes[] = { 128, 256, 512, 1024 };
    for (unsigned int s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++)
    {
        int size = sizes[s];
        for (int y = 0; y < size; y++)
        {
            for (int x = 0; x < size; x++)
            {
                uint32_t reference = ((y / 8) * (size / 8) + (x / 8)) * 2;
                if (gpu2dExtendedTileOffset(x, y, size) != reference)
                    return false;

                uint16_t tile = static_cast<uint16_t>(nextRandom());
                uint32_t pixelReference = (tile & 0x03FF) * 64;
                pixelReference += ((tile & 0x0800) ? (7 - y % 8) :
                    (y % 8)) * 8;
                pixelReference += (tile & 0x0400) ? (7 - x % 8) :
                    (x % 8);
                if (gpu2dExtendedPixelOffset(tile, x, y) != pixelReference)
                    return false;
            }
        }
    }
    return true;
}

bool testLastAddressCache()
{
    uint16_t memory[64];
    for (uint32_t i = 0; i < 64; i++)
        memory[i] = static_cast<uint16_t>(nextRandom());

    Gpu2DLastAddressCache<uint16_t> cache;
    uint32_t physicalReads = 0;

    // Model a 1:1 affine scanline: eight adjacent pixels share each tile-map
    // entry. The cached stream must be bit-identical and perform one lookup per
    // tile instead of one per pixel.
    for (uint32_t pixel = 0; pixel < 256; pixel++)
    {
        uint32_t address = pixel >> 3;
        uint16_t value;
        if (!cache.lookup(address, value))
        {
            value = memory[address];
            cache.store(address, value);
            physicalReads++;
        }
        if (value != memory[address])
            return false;
    }
    if (physicalReads != 32)
        return false;

    // The valid bit must keep every possible 32-bit address cacheable.
    cache.store(UINT32_MAX, 0xA55Au);
    uint16_t value = 0;
    return cache.lookup(UINT32_MAX, value) && value == 0xA55Au;
}

bool testDirectPageCache()
{
    uint8_t firstPage[0x1000] = {};
    uint8_t secondPage[0x1000] = {};
    Gpu2DDirectPageCache cache;
    uint8_t *page = nullptr;

    if (cache.lookup(0x06001234u, page))
        return false;
    cache.store(0x06001234u, firstPage);
    if (!cache.lookup(0x06001FFFu, page) || page != firstPage)
        return false;
    if (cache.lookup(0x06002000u, page))
        return false;

    // Null mappings represent overlapping/unmapped VRAM and must not replace
    // the last valid direct page or become cache hits themselves.
    cache.store(0x06002000u, nullptr);
    if (cache.lookup(0x06002001u, page))
        return false;
    if (!cache.lookup(0x06001000u, page) || page != firstPage)
        return false;

    cache.store(0x06002000u, secondPage);
    if (!cache.lookup(0x06002ABCu, page) || page != secondPage ||
        cache.lookup(0x06001000u, page))
        return false;

    // A linear 256-pixel stream should consult its page table once.
    Gpu2DDirectPageCache streamCache;
    uint32_t pageLookups = 0;
    for (uint32_t pixel = 0; pixel < 256; pixel++)
    {
        uint32_t address = 0x06003000u + pixel;
        if (!streamCache.lookup(address, page))
        {
            page = firstPage;
            streamCache.store(address, page);
            pageLookups++;
        }
        if (page != firstPage)
            return false;
    }
    return pageLookups == 1;
}

bool testVisibleTextTile()
{
    // Compare actual pixel placement, transparency, and clipping with the
    // original per-pixel bounds check at both edges of every scrolled line.
    for (int bits : { 4, 8 })
        for (int fineX = 0; fineX < 8; fineX++)
            for (int tile = 0; tile < 33; tile++)
                for (int step : { -1, 1 })
                    for (int trial = 0; trial < 20; trial++)
                    {
                        uint8_t reference[256] = {};
                        uint8_t actual[256] = {};
                        uint64_t packed = nextRandom();
                        if (bits == 8)
                            packed |= static_cast<uint64_t>(nextRandom()) << 32;
                        const uint64_t mask = (1u << bits) - 1u;
                        const int firstX = tile * 8 - fineX +
                            (step < 0 ? 7 : 0);

                        uint64_t oldIndices = packed;
                        for (int x = firstX; oldIndices;
                            x += step, oldIndices >>= bits)
                        {
                            uint8_t index = oldIndices & mask;
                            if (x >= 0 && x < 256 && index)
                                reference[x] = index;
                        }

                        int begin, end;
                        gpu2dVisibleTextTile(firstX, step, begin, end);
                        if (begin < end)
                        {
                            uint64_t indices = packed >> (begin * bits);
                            int x = firstX + begin * step;
                            for (int j = begin; j < end && indices;
                                j++, x += step, indices >>= bits)
                            {
                                uint8_t index = indices & mask;
                                if (index)
                                    actual[x] = index;
                            }
                        }

                        if (std::memcmp(reference, actual, sizeof(actual)))
                            return false;
                    }
    return true;
}
}

// Alternating tile/color pairs, collisions, palette selection, flip and
// disabled caching all retain exactly the original rendering.
static bool testScanlineCaches()
{
    Gpu2DTextRowCache<uint32_t> rows;
    uint32_t row=0;
    if (rows.lookup(0x06000000u,row)) return false;
    rows.store(0x06000000u,0x12345678u);
    rows.store(0x06000020u,0x87654321u);
    if (!rows.lookup(0x06000000u,row) || row!=0x12345678u) return false;
    if (!rows.lookup(0x06000020u,row) || row!=0x87654321u) return false;
    alignas(4) uint8_t palette[512], other[512];
    for(unsigned i=0;i<512;i++) { palette[i]=nextRandom(); other[i]=nextRandom(); }
    Gpu2DOpaqueTextCache<4,uint32_t> opaque;
    uint32_t actual[8], expected[8];
    for(unsigned i=0;i<128;i++)
    {
        const uint8_t *pal=i&8 ? other : palette;
        bool flip=(i&4)!=0, enabled=(i&16)==0;
        if (!enabled) palette[2]^=1;
        // A disabled cache models a different scanline/threaded rendering;
        // a new cache begins each synchronous scanline.
        if ((i&15)==0) opaque=Gpu2DOpaqueTextCache<4,uint32_t>();
        const uint32_t indices=0x12345678u;
        gpu2dWriteOpaqueTextTile<4>(expected,pal,indices,flip);
        unsigned reads=opaque.write(actual,pal,indices,flip,enabled);
        if (std::memcmp(actual,expected,sizeof(actual))!=0) return false;
        if (!enabled && reads!=8) return false;
    }
    // Uniform rows cache just one color; bypassing cache must not permit
    // stale palette data if a caller later re-enables the cache.
    Gpu2DOpaqueTextCache<4,uint32_t> uniform;
    if (uniform.write(actual,palette,0x11111111u,false,true)!=1) return false;
    if (uniform.write(actual,palette,0x11111111u,true,true)!=0) return false;
    palette[2]^=0x7F;
    if (uniform.write(actual,palette,0x11111111u,false,false)!=1) return false;
    if (uniform.write(actual,palette,0x11111111u,false,true)!=1) return false;
    gpu2dWriteOpaqueTextTile<4>(expected,palette,0x11111111u,false);
    if (std::memcmp(actual,expected,sizeof(actual))) return false;
    Gpu2DOpaqueTextCache<8,uint64_t> uniform8;
    if (uniform8.write(actual,other,0xABABABABABABABABull,true,true)!=1) return false;
    if (uniform8.write(actual,other,0xABABABABABABABABull,false,true)!=0) return false;
    gpu2dWriteOpaqueTextTile<8>(expected,other,0xABABABABABABABABull,true);
    if (std::memcmp(actual,expected,sizeof(actual))) return false;
    // The expanded row and alpha caches have a 32-bit occupancy mask;
    // exercise all slots and many collisions against cold/live values.
    for(unsigned i=0;i<256;++i)
    {
        uint32_t addr=0x06000000u+i*32u, value=nextRandom();
        rows.store(addr,value);
        if (!rows.lookup(addr,row) || row!=value) return false;
    }
    // Independent direct-map model, including collisions, rewrites and
    // repeated hits in both directions.
    Gpu2DTextRowCache<uint64_t> wideRows;
    uint32_t tags[16] = {};
    uint64_t expectedRows[16] = {};
    bool valid[16] = {};
    for (unsigned i=0;i<10000;++i)
    {
        uint32_t address=0x06000000u+(nextRandom()%128)*32u;
        unsigned slot=wideRows.slot(address);
        if (i&1)
        {
            uint64_t v=uint64_t(nextRandom())|(uint64_t(nextRandom())<<32);
            wideRows.store(address,v);
            tags[slot]=address; expectedRows[slot]=v; valid[slot]=true;
        }
        for (int j=0;j<3;++j)
        {
            uint64_t value=0;
            const bool found=wideRows.lookup(address,value);
            if (found!=(valid[slot]&&tags[slot]==address)) return false;
            if (found&&value!=expectedRows[slot]) return false;
        }
    }
    Gpu2DAlpha5Cache cache;
    uint8_t a[64], b[64];
    for(unsigned i=0;i<64;i++) {a[i]=i*7/16;b[i]=i*11/16;}
    uint32_t pairs[4][2]={{1,2},{2,3},{12,40},{0x7fff,0x7fff}};
    for(unsigned i=0;i<4096;i++)
    {
        if(i%32==0) {pairs[2][0]=nextRandom();pairs[2][1]=nextRandom();}
        const auto &pair=pairs[i%4];
        bool hit=false;
        if(cache.blend(pair[0],pair[1],a,b,hit)!=gpu2dBlendAlpha5(pair[0],pair[1],a,b)) return false;
    }
    // Changing blend factors invalidates previous pairs, even when the
    // source colors and palette memory are identical.
    for (unsigned factor=0;factor<=16;++factor)
    {
        for (unsigned i=0;i<64;++i) {a[i]=i*factor/16;b[i]=i*(16-factor)/16;}
        cache.prepare(a[32] | (unsigned(b[32])<<8));
        bool hit=false;
        if(cache.blend(0x7FFF,0x1234,a,b,hit)!=gpu2dBlendAlpha5(0x7FFF,0x1234,a,b) || hit) return false;
        if(cache.blend(0x7FFF,0x1234,a,b,hit)!=gpu2dBlendAlpha5(0x7FFF,0x1234,a,b) || !hit) return false;
    }
    // During fades, arbitrary changes in the zero-weight source must
    // not evict a stable blend result. Test both sources and both zero.
    for (unsigned mode=0; mode<3; ++mode)
    {
        const unsigned fa=mode==0 ? 16 : 0, fb=mode==1 ? 16 : 0;
        for(unsigned i=0;i<64;++i) { a[i]=i*fa/16; b[i]=i*fb/16; }
        cache.prepare(a[32] | (unsigned(b[32])<<8));
        for(unsigned i=0;i<2048;++i)
        {
            uint32_t top=fa ? 0x4567u : nextRandom();
            uint32_t lower=fb ? 0x6543u : nextRandom();
            bool hit=false;
            if(cache.blend(top,lower,a,b,hit)!=gpu2dBlendAlpha5(top,lower,a,b) || (i && !hit))
                return false;
        }
    }
    return true;
}

template<unsigned Bits, typename Packed>
bool testSparseTiles()
{
    uint8_t palette[512];
    for (auto &byte : palette) byte=nextRandom();
    Gpu2DSparseTextCache<Bits,Packed> cache;
    for (unsigned trial=0;trial<10000;++trial)
    for (bool flip : {false,true})
    {
        Packed indices=Packed(nextRandom());
        if (Bits==8) indices=Packed((uint64_t(indices)<<32u)|nextRandom());
        // Intentionally exercise zero and sparse indices as well as dense rows.
        if (trial%3==0) indices &= Packed(0x00FF00FF00FF00FFull);
        if (trial%7==0) indices=0;
        uint32_t output[8], expected[8];
        int8_t ids[8], expectedIds[8];
        unsigned count=0;
        for (unsigned i=0;i<8;++i)
        {
            output[i]=expected[i]=nextRandom();
            ids[i]=expectedIds[i]=5;
        }
        for (unsigned i=0;i<8;++i)
        {
            unsigned idx=(indices>>(i*Bits))&((1u<<Bits)-1);
            if (!idx) continue;
            unsigned x=flip?7-i:i;
            expected[x]=0x8000u|gpu2dLoad16(palette,idx*2u);
            expectedIds[x]=2;
            ++count;
        }
        for (unsigned repeat=0;repeat<3;++repeat)
        {
            bool hit=false;
            if (cache.write(output,ids,palette,indices,flip,2,repeat!=2,hit)!=count ||
                (repeat==1 && !hit) || (repeat==2 && hit) ||
                std::memcmp(output,expected,sizeof(output)) || std::memcmp(ids,expectedIds,sizeof(ids)))
                return false;
            // Refill the visible destinations to prove a hit actually writes.
            for (unsigned x=0;x<8;++x)
                if (expectedIds[x]==2) { output[x]=0; ids[x]=5; }
        }
    }
    return true;
}

int main()
{
    if (!testUniformActions()) { std::fprintf(stderr,"uniform blend decision mismatch\n"); return 1; }
    if (!testTransitionHelpers()) { std::fprintf(stderr,"transition math mismatch\n"); return 1; }
    if (!testSparseTiles<4,uint32_t>() || !testSparseTiles<8,uint64_t>()) return 1;
    if (!testScanlineCaches()) { std::fprintf(stderr, "scanline cache mismatch\n"); return 1; }
    if (!testWrapPowerOfTwo())
    {
        std::fprintf(stderr, "power-of-two wrap mismatch\n");
        return 1;
    }
    if (!testBlendMath())
    {
        std::fprintf(stderr, "GPU2D blend math mismatch\n");
        return 1;
    }
    if (!testNativeLoads())
    {
        std::fprintf(stderr, "native little-endian load mismatch\n");
        return 1;
    }
    if (!testFillBytes())
    {
        std::fprintf(stderr, "testFillBytes failed\n");
        return 1;
    }
    if (!testFill32())
    {
        std::fprintf(stderr, "fill32 mismatch\n");
        return 1;
    }
    if (!testRgb5ToRgb6())
    {
        std::fprintf(stderr, "rgb5ToRgb6 mismatch\n");
        return 1;
    }
    if (!testAffineStepper())
    {
        std::fprintf(stderr, "affine line stepper mismatch\n");
        return 1;
    }
    if (!testPowerOfTwoWrap())
    {
        std::fprintf(stderr, "power-of-two affine wrap mismatch\n");
        return 1;
    }
    if (!testExtendedTiledOffsets())
    {
        std::fprintf(stderr, "extended tiled address mismatch\n");
        return 1;
    }
    if (!testLastAddressCache())
    {
        std::fprintf(stderr, "last-address tile cache mismatch\n");
        return 1;
    }
    if (!testDirectPageCache())
    {
        std::fprintf(stderr, "direct-page cache mismatch\n");
        return 1;
    }
    if (!testVisibleTextTile())
    {
        std::fprintf(stderr, "text tile clipping mismatch\n");
        return 1;
    }
    return 0;
}
