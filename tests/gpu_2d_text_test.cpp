#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>

#include "../src/core.h"
#include "../src/settings.h"
#include "../src/gpu_2d_math.h"

static uint32_t randomWord()
{
    static uint32_t state = 0xABC37E19u;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static std::string fixture(int size)
{
    char path[] = "/tmp/noods-text-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && ftruncate(fd, size) == 0 && close(fd) == 0);
    return path;
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = value;
    p[1] = value >> 8;
}

template<unsigned Bits,class Packed>
static void checkTransparentVisits(Packed indices)
{
    constexpr unsigned mask=(1u<<Bits)-1;
    unsigned expectedEnd=0;
    for (unsigned i=0;i<8;++i)
        if ((indices>>(i*Bits))&mask) expectedEnd=i+1;
    assert(gpu2dTextRowEnd<Bits>(indices)==expectedEnd);
    for (unsigned begin=0;begin<=8;++begin)
    for (unsigned end=begin;end<=8;++end)
    {
        unsigned count=0, last=0;
        uint32_t visited[8]={};
        const unsigned actual=gpu2dVisitTextTexels<Bits>(indices,begin,end,
            [&](unsigned j,unsigned index) {
                assert(j>=begin && j<end && index!=0);
                assert(!count || last<j);
                last=j; visited[j]=index; ++count;
            });
        unsigned expected=0;
        for (unsigned j=0;j<8;++j)
        {
            const unsigned index=j>=begin && j<end ?
                (indices>>(j*Bits))&mask : 0u;
            assert(visited[j]==index);
            expected+=index!=0;
        }
        assert(actual==count && count==expected);
    }
}

int main()
{
    // Exhaust all single-byte/nibble values at all eight positions, plus
    // random rows: zero detection must never treat a transparent texel as
    // opaque. Validate the unrolled palette writer in both directions.
    uint8_t colors[512];
    for (auto &v : colors) v = randomWord();
    for (int pos = 0; pos < 8; pos++)
    for (unsigned value = 0; value < 256; value++)
    {
        const uint64_t p8 = (0x8181818181818181ull & ~(0xFFull << (pos * 8))) |
            (static_cast<uint64_t>(value) << (pos * 8));
        const uint32_t p4 = (0x55555555u & ~(0xFu << (pos * 4))) |
            ((value & 15) << (pos * 4));
        assert(gpu2dTextRowOpaque8(p8) == (value != 0));
        assert(gpu2dTextRowOpaque4(p4) == ((value & 15) != 0));
        for (bool flip : {false, true})
        {
            uint32_t out[8];
            gpu2dWriteOpaqueTextTile<8>(out, colors, p8, flip);
            for (int j = 0; j < 8; j++)
                assert(out[flip ? 7 - j : j] ==
                    (0x8000u | gpu2dLoad16(colors, ((p8 >> (j * 8)) & 255) * 2)));
            gpu2dWriteOpaqueTextTile<4>(out, colors, p4, flip);
            for (int j = 0; j < 8; j++)
                assert(out[flip ? 7 - j : j] ==
                    (0x8000u | gpu2dLoad16(colors, ((p4 >> (j * 4)) & 15) * 2)));
        }
    }

    // All single-nonzero positions and clipping combinations, including
    // zero low halves for 8bpp and long leading/trailing transparent runs.
    checkTransparentVisits<4>(uint32_t(0));
    checkTransparentVisits<8>(uint64_t(0));
    for (unsigned pos=0;pos<8;++pos)
    for (unsigned value=1;value<256;++value)
    {
        checkTransparentVisits<4>(uint32_t(value&15)<<(pos*4));
        checkTransparentVisits<8>(uint64_t(value)<<(pos*8));
    }
    for (unsigned trial=0;trial<10000;++trial)
    {
        uint32_t row4=randomWord();
        uint64_t row8=uint64_t(randomWord())|(uint64_t(randomWord())<<32);
        if (trial&1) { row4 &= randomWord(); row8 &= uint64_t(randomWord())<<32; }
        checkTransparentVisits<4>(row4);
        checkTransparentVisits<8>(row8);
    }

    // Repeated, alternating opaque rows are retained even when the last
    // row is different. Compare against live palette expansion, including
    // collision/replacement, palette selection, h-flip and cache disable.
    {
        Gpu2DOpaqueTextCache<4,uint32_t> cache;
        uint32_t out[8], ref[8];
        const uint32_t first=0x12345678u;
        uint32_t second=0;
        for(unsigned i=1;i<16;++i)
        {
            const uint32_t row=0x12345670u|i;
            if(cache.slotFor(colors,row,false)!=cache.slotFor(colors,first,false))
            { second=row; break; }
        }
        assert(second);
        assert(cache.write(out,colors,first,false,true)==8);
        assert(cache.write(out,colors,second,false,true)==8);
        for(unsigned i=0;i<1000;++i)
        {
            const uint32_t v=(i&1)?second:first;
            assert(cache.write(out,colors,v,false,true)==0);
            gpu2dWriteOpaqueTextTile<4>(ref,colors,v,false);
            assert(!std::memcmp(out,ref,sizeof(out)));
        }
        for(unsigned i=0;i<10000;++i)
        {
            const uint32_t v=(randomWord()&0xEEEEEEEEu)|0x11111111u;
            const bool flip=i&1;
            const uint8_t *pal=colors+((i&2)?32:0);
            cache.write(out,pal,v,flip,true);
            gpu2dWriteOpaqueTextTile<4>(ref,pal,v,flip);
            assert(!std::memcmp(out,ref,sizeof(out)));
        }
        cache.write(out,colors,first,false,true);
        colors[2]^=0xFF;
        cache.write(out,colors,second,false,false);
        cache.write(out,colors,first,false,true);
        gpu2dWriteOpaqueTextTile<4>(ref,colors,first,false);
        assert(!std::memcmp(out,ref,sizeof(out)));
    }

    // Every uniform row, including flipped and intentionally 4-byte-aligned writes.
    for (unsigned value = 0; value < 256; ++value)
    for (bool flip : {false, true})
    {
        alignas(8) uint32_t output[10] = {};
        assert(gpu2dWriteOpaqueTextTile<8>(output + 1, colors, 0x0101010101010101ull * value, flip) == 1);
        for (int i=1;i<=8;i++) assert(output[i] == (0x8000u | gpu2dLoad16(colors,value*2)));
        assert(gpu2dWriteOpaqueTextTile<4>(output + 1, colors, 0x11111111u * (value & 15), flip) == 1);
        for (int i=1;i<=8;i++) assert(output[i] == (0x8000u | gpu2dLoad16(colors,(value&15)*2)));
        assert(output[0] == 0 && output[9] == 0);
    }

    for (unsigned a = 0; a <= 16; ++a)
    for (unsigned b = 0; b <= 16; ++b)
    {
        uint8_t ta[64], tb[64];
        for (unsigned c=0;c<64;c++) { ta[c]=gpu2dAlphaTerm(c,a); tb[c]=gpu2dAlphaTerm(c,b); }
        Gpu2DAlpha5Table table;
        table.build(ta,tb);
        Gpu2DAlpha5Cache cache;
        cache.prepare(ta[32] | (unsigned(tb[32])<<8));
        for (unsigned x=0;x<32;x++)
        for (unsigned y=0;y<32;y++)
        {
            const uint32_t top=x | ((31-x)<<5) | (y<<10);
            const uint32_t lower=y | (x<<5) | ((31-y)<<10);
            uint32_t expected=0;
            for (unsigned channel=0;channel<3;channel++)
            {
                unsigned aa=((top>>(channel*5))&31u)*2u;
                unsigned bb=((lower>>(channel*5))&31u)*2u;
                expected |= std::min(63u,(aa*a)/16u+(bb*b)/16u)<<(channel*6);
            }
            assert(gpu2dBlendAlpha5(top,lower,ta,tb)==expected);
            assert(table.blend(top,lower)==expected);
            bool hit=false;
            assert(cache.blend(top,lower,ta,tb,hit)==expected);
            assert(cache.blend(top,lower,ta,tb,hit)==expected && hit);
        }
        // A zero coefficient needs only one source (or black), so the
        // adaptive pair table must never be built for that workload.
        assert(cache.tableReady == (a != 0 && b != 0));
        cache.prepare(ta[32] | (unsigned(tb[32])<<8),false);
        for (unsigned i=0;i<100;++i)
        {
            const uint32_t top=randomWord(),lower=randomWord();
            bool hit=false;
            assert(cache.blend(top,lower,ta,tb,hit)==gpu2dBlendAlpha5(top,lower,ta,tb));
        }
        assert(!cache.tableReady);
    }

    for (unsigned a = 1; a <= 64; a++)
    for (unsigned x = 0; x < 64; x++)
    for (unsigned y = 0; y < 64; y++)
    {
        const uint32_t top = x | ((63 - x) << 6) | (y << 12);
        const uint32_t lower = y | (x << 6) | ((63 - y) << 12);
        uint32_t expected = 0;
        for (unsigned shift = 0; shift < 18; shift += 6)
            expected |= ((((top >> shift) & 63) * a / 64) +
                (((lower >> shift) & 63) * (64 - a) / 64)) << shift;
        assert(gpu2dBlend3D(top, lower, a) == expected);
    }
    alignas(16) uint32_t source[260], out[260];
    for (auto &value : source) value = randomWord();
    for (unsigned offset = 0; offset < 4; offset++)
    {
        gpu2dConvertRgb5Line(source + offset, out + offset, 255);
        for (unsigned i = offset; i < offset + 255; i++)
            assert(out[i] == gpu2dRgb5ToRgb6(source[i]));
    }
    gpu2dConvertRgb5Line(source, out, 256);
    for (unsigned i = 0; i < 256; i++)
        assert(out[i] == gpu2dRgb5ToRgb6(source[i]));

    const std::string bios9 = fixture(0x1000);
    const std::string bios7 = fixture(0x4000);
    const std::string firmware = fixture(0x40000);
    Settings::setBios9Path(bios9);
    Settings::setBios7Path(bios7);
    Settings::setFirmwarePath(firmware);
    Settings::setThreaded2D(0);
    Settings::setThreaded3D(0);
    std::unique_ptr<Core> core(new Core());
    unlink(bios9.c_str()); unlink(bios7.c_str()); unlink(firmware.c_str());

    core->memory.write<uint8_t>(0, 0x4000240u, 0x81); // A BG
    core->memory.write<uint8_t>(0, 0x4000241u, 0x82); // A OBJ
    core->memory.write<uint8_t>(0, 0x4000242u, 0x84); // B BG
    core->memory.write<uint8_t>(0, 0x4000243u, 0x84); // B OBJ

    unsigned cases = 0, nonBackdrop = 0;
    for (int engine = 0; engine < 2; engine++)
    {
        Gpu2D &gpu = core->gpu2D[engine];
        const uint32_t bgBase = 0x6000000u + engine * 0x200000u;
        const uint32_t objBase = 0x6400000u + engine * 0x200000u;
        uint8_t *palette = core->memory.getPalette() + engine * 0x400;
        uint8_t *oam = core->memory.getOam() + engine * 0x400;
        for (int j = 0; j < 1024; j++) palette[j] = randomWord();
        for (unsigned j = 0; j < 0x20000u; j += 4)
        {
            // Include all-transparent, fully opaque and mixed tile rows.
            const uint32_t word = randomWord();
            core->memory.write<uint32_t>(0, bgBase + j,
                j % 20 == 0 ? 0u : (j % 12 == 0 ? 0x11111111u : word));
            core->memory.write<uint32_t>(0, objBase + j, randomWord());
        }
        assert(core->memory.read<uint32_t>(0, bgBase + 12) == 0x11111111u);
        for (int j = 0; j < 128; j++)
            put16(oam + j * 8, 0x0200); // disabled

        // Two opaque backgrounds with alpha blending exercise the
        // direct lower-slot write, including transparent and flipped rows.
        for (unsigned depth : {4u, 8u})
        for (unsigned fine : {0u, 3u})
        for (unsigned flip : {0u, 0x400u})
        for (bool mixed : {false, true})
        {
            gpu.writeDispCnt(~0u, 0x10300u);
            gpu.writeBldCnt(0xFFFF, 0x0241u); // BG0 over BG1, alpha
            gpu.writeBldAlpha(0xFFFF, 0x0808u);
            gpu.writeMasterBright(0xFFFF, 0);
            gpu.writeBgCnt(0, 0xFFFF, (24u << 8) | (depth == 8 ? 0x80u : 0u));
            gpu.writeBgCnt(1, 0xFFFF, (25u << 8) | 4u | 1u | (depth == 8 ? 0x80u : 0u));
            for (unsigned bg = 0; bg < 2; ++bg)
            {
                gpu.writeBgHOfs(bg, 0xFFFF, fine);
                gpu.writeBgVOfs(bg, 0xFFFF, 0);
                for (unsigned x = 0; x < 32; ++x)
                    core->memory.write<uint16_t>(0, bgBase + (24u + bg) * 0x800u + x * 2, flip);
                uint32_t row = depth == 8
                    ? (bg == 0 ? 0x01010101u : (mixed ? 0x00020002u : 0x02020202u))
                    : (bg == 0 ? 0x11111111u : (mixed ? 0x02020202u : 0x22222222u));
                core->memory.write<uint32_t>(0, bgBase + bg * 0x4000u, row);
                core->memory.write<uint32_t>(0, bgBase + bg * 0x4000u + 4u, row);
            }
            put16(palette + 2, 0x001Fu);
            put16(palette + 4, 0x7C00u);
            uint32_t ref[256], raw[256];
            gpu.setReferenceTextRenderer(true);
            gpu.drawScanline(0);
            std::copy(gpu.getFramebuffer(), gpu.getFramebuffer()+256, ref);
            std::copy(gpu.getRawLine(), gpu.getRawLine()+256, raw);
            gpu.setReferenceTextRenderer(false);
            gpu.drawScanline(0);
            assert(!std::memcmp(ref, gpu.getFramebuffer(), sizeof(ref)));
            assert(!std::memcmp(raw, gpu.getRawLine(), sizeof(raw)));
            if (!mixed)
                for (auto pixel : ref) assert((pixel & 0x3FFFFu) == (31u | (31u << 12)));
        }

        // Dense normal OBJ, a fully hidden line, partial rectangular
        // windows and an actual OBJ-window completed before coverage
        // preparation. Also edit OAM while the early mask skip is active.
        for (unsigned j=0;j<32;j+=4)
            core->memory.write<uint32_t>(0,objBase+j,0x11111111u);
        put16(palette,0);
        put16(palette+0x202,0x03E0u);
        for (unsigned i=0;i<20;++i)
        {
            put16(oam+i*8,0);
            put16(oam+i*8+2,i*8);
            put16(oam+i*8+4,0);
        }
        put16(oam+20*8,0x0800u); // true OBJ-window
        put16(oam+20*8+2,32);
        put16(oam+20*8+4,0);
        gpu.writeBldCnt(0xFFFF,0);
        gpu.writeMasterBright(0xFFFF,0);
        gpu.writeMosaic(0xFFFF,0);
        gpu.writeWinH(0,0xFFFF,0x2040);
        gpu.writeWinV(0,0xFFFF,0x00C0);
        for (unsigned mode=0;mode<4;++mode)
        {
            gpu.writeDispCnt(~0u,0x11010u|(mode==2?0x8000u:(mode<2?0x2000u:0u)));
            gpu.writeWinIn(0xFFFF,mode==1?0x10u:0u);
            gpu.writeWinOut(0xFFFF,mode==2?0x1000u:0u);
            if(mode==1) put16(oam+19*8+2,40); // edits after skipped line
            uint32_t expected[256],raw[256];
            std::fill(gpu.getFramebuffer(),gpu.getFramebuffer()+256,0);
            gpu.setReferenceTextRenderer(true);
            gpu.drawScanline(0);
            std::copy(gpu.getFramebuffer(),gpu.getFramebuffer()+256,expected);
            std::copy(gpu.getRawLine(),gpu.getRawLine()+256,raw);
            std::fill(gpu.getFramebuffer(),gpu.getFramebuffer()+256,0);
            gpu.setReferenceTextRenderer(false);
            gpu.resetProfile();
            gpu.setProfileEnabled(true);
            gpu.drawScanline(0);
            assert(!std::memcmp(expected,gpu.getFramebuffer(),sizeof(expected)));
            assert(!std::memcmp(raw,gpu.getRawLine(),sizeof(raw)));
            const auto &p=gpu.getProfile();
            assert(p.objMaskSkipLines==unsigned(mode==0));
            assert(p.objWindowCoverageLines==unsigned(mode==1||mode==2));
            if(mode==0) assert(p.objOrderHits==0);
            gpu.setProfileEnabled(false);
            ++cases;
        }
        for(unsigned i=0;i<128;++i) put16(oam+i*8,0x0200u);

        // Blank displays still read the live palette backdrop and apply
        // brightness. For engine A, verify the pre-brightness capture line
        // even when the LCD is disabled.
        for (unsigned display = engine ? 1u : 0u; display <= 1; ++display)
        {
            for (unsigned n = 0; n < 128; ++n)
            {
                const int line = n % 192;
                put16(palette, randomWord());
                gpu.writeDispCnt(~0u, (display << 16) | ((n & 7u) << 13));
                gpu.writeWinIn(0xFFFF, randomWord() & 0x3F3F);
                gpu.writeWinOut(0xFFFF, randomWord() & 0x3F3F);
                gpu.writeBldCnt(0xFFFF, 0);
                gpu.writeMasterBright(0xFFFF, ((n / 32u) << 14) | (n & 31u));
                auto *frame = gpu.getFramebuffer() + line * 256;
                uint32_t ref[256], raw[256];
                gpu.setReferenceTextRenderer(true);
                gpu.drawScanline(line);
                std::copy(frame, frame + 256, ref);
                std::copy(gpu.getRawLine(), gpu.getRawLine() + 256, raw);
                gpu.setReferenceTextRenderer(false);
                gpu.drawScanline(line);
                assert(!std::memcmp(ref, frame, sizeof(ref)));
                assert(!std::memcmp(raw, gpu.getRawLine(), sizeof(raw)));
            }
        }

        // Top-layer-only brightness and window-masked effects must not
        // change the composed raw line, including competing text priorities.
        for (unsigned n=0;n<256;++n)
        {
            const int line=n%192;
            const unsigned mode=n&3u;
            const bool objects=(n&16u)!=0;
            const bool maskEffects=(n&32u)!=0;
            gpu.writeDispCnt(~0u,0x10F00u | (objects?0x1000u:0u) |
                (maskEffects?0x2000u:0u));
            gpu.writeBldCnt(0xFFFF,(mode<<6)|((n&8u)?0x3Fu:0u)|
                ((n&4u)?0x3F00u:0u));
            gpu.writeBldAlpha(0xFFFF,0x0808u);
            gpu.writeBldY(n%17u);
            gpu.writeMasterBright(0xFFFF,0);
            gpu.writeWinH(0,0xFFFF,(n&64u)?0x13A7u:0x10A8u);
            gpu.writeWinV(0,0xFFFF,0x00C0);
            gpu.writeWinIn(0xFFFF,(n&64u)?0x1515u:0x1F1Fu);
            gpu.writeWinOut(0xFFFF,(n&64u)?0x1A1Au:0x1F1Fu);
            for (unsigned bg=0;bg<4;++bg)
            {
                gpu.writeBgCnt(bg,0xFFFF,((24u+bg)<<8)|((bg&3u)<<2)|((n+bg)&3u));
                gpu.writeBgHOfs(bg,0xFFFF,n&7u);
                gpu.writeBgVOfs(bg,0xFFFF,(n>>3)&7u);
            }
            auto *frame=gpu.getFramebuffer()+line*256;
            uint32_t ref[256],raw[256];
            gpu.setReferenceTextRenderer(true);
            gpu.drawScanline(line);
            std::copy(frame,frame+256,ref);
            std::copy(gpu.getRawLine(),gpu.getRawLine()+256,raw);
            gpu.setReferenceTextRenderer(false);
            gpu.drawScanline(line);
            assert(!std::memcmp(ref,frame,sizeof(ref)));
            assert(!std::memcmp(raw,gpu.getRawLine(),sizeof(raw)));
        }

        // Dense, overlapping DS sprites with transparent holes, mixed
        // 4/8bpp, bitmap, affine double-size and object-window priorities.
        // The scalar reference bypasses coverage bits and sparse traversal.
        for (unsigned n=0;n<192;++n)
        {
            const int line=n%64;
            gpu.writeDispCnt(~0u,0x11010u | ((n&1)?0x8000u:0u) |
                ((n&2)?0x2000u:0u) | ((n&4)?0x40u:0u));
            gpu.writeBldCnt(0xFFFF,0x2050u);
            gpu.writeBldAlpha(0xFFFF,0x0808u);
            gpu.writeMasterBright(0xFFFF,0);
            gpu.writeWinH(0,0xFFFF,0x0860);
            gpu.writeWinV(0,0xFFFF,0x00C0);
            gpu.writeWinIn(0xFFFF,(n&8)?0x2030u:0x3F3Fu);
            gpu.writeWinOut(0xFFFF,(n&16)?0x3F20u:0x303Fu);
            gpu.writeMosaic(0xFFFF,(n&3u)<<12);
            for (unsigned j=0;j<128;++j)
            {
                if (j>=32) { put16(oam+j*8,0x0200u); continue; }
                const unsigned mode=(j+n)%4;
                const unsigned affine=j%7==0 ? (j%2?0x300u:0x100u) : 0u;
                const int x=(n&32u) ? 240+(j%8)*9-14+int(n%9) :
                    (j%8)*9-14+int(n%9);
                put16(oam+j*8,((line-4)&255u)|(mode<<10)|affine|
                    ((j&1u)?0x2000u:0u)|((j&2u)?0x1000u:0u));
                put16(oam+j*8+2,(x&511)|0x8000u|
                    (affine ? 0u : ((j&3u)<<12)));
                put16(oam+j*8+4,((j*8)&1023u)|(((j+n)&3u)<<10)|((j&3u)<<12));
            }
            // Matrix zero maps identically; bitmap and tile rows mutate live.
            put16(oam+6,(n&64u)?0xFF20u:0x0100u);
            put16(oam+14,(n&64u)?0x0060u:0u);
            put16(oam+22,(n&64u)?0xFFC0u:0u);
            put16(oam+30,(n&64u)?0x0180u:0x0100u);
            core->memory.write<uint32_t>(0,objBase+((n*4u)&0x1FFFCu),
                (n&1u)?0u:0x02010003u);
            auto *frame=gpu.getFramebuffer()+line*256;
            uint32_t ref[256],raw[256];
            std::fill(frame,frame+256,0);
            gpu.setReferenceTextRenderer(true);
            gpu.drawScanline(line);
            std::copy(frame,frame+256,ref);
            std::copy(gpu.getRawLine(),gpu.getRawLine()+256,raw);
            std::fill(frame,frame+256,0);
            gpu.setReferenceTextRenderer(false);
            gpu.drawScanline(line);
            assert(!std::memcmp(ref,frame,sizeof(ref)));
            assert(!std::memcmp(raw,gpu.getRawLine(),sizeof(raw)));
        }

        // Affine and bitmap BGs: compare windows (including fully masked
        // lines), signed increments, wrapping, and the next scanline's
        // internal affine state. Reference renders each pixel before masking.
        for (unsigned mode = 1; mode <= 6; ++mode)
        for (unsigned kind = 0; kind < 3; ++kind)
        for (unsigned window = 0; window < 4; ++window)
        for (bool wrap : {false, true})
        {
            const int bg = mode == 2 || mode >= 5 ? 2 : 3;
            const uint16_t ctrl = ((mode >= 3 && mode <= 5 && kind) ? 0u : (24u << 8)) | (wrap ? 0x2000u : 0u) |
                ((mode >= 3 && mode <= 5 && kind) ? 0x80u : 0u) |
                (kind == 2 ? 4u : 0u);
            gpu.writeDispCnt(~0u, 0x10000u | (1u << (bg+8)) |
                (window ? 0x2000u : 0u) | mode);
            gpu.writeBgCnt(bg, 0xFFFF, ctrl);
            gpu.writeWinH(0, 0xFFFF, 0x20C0);
            gpu.writeWinV(0, 0xFFFF, 0x00C0);
            gpu.writeWinIn(0xFFFF, window == 1 ? 0x3Fu : 0);
            gpu.writeWinOut(0xFFFF, window == 2 ? 0x3Fu : 0);
            gpu.writeBldCnt(0xFFFF, 0);
            gpu.writeMasterBright(0xFFFF, 0);
            gpu.writeBgPA(bg, 0xFFFF, kind & 1 ? 0xFF80 : 0x0180);
            gpu.writeBgPC(bg, 0xFFFF, kind & 1 ? 0x0200 : 0xFF80);
            gpu.writeBgPB(bg, 0xFFFF, 0x0080);
            gpu.writeBgPD(bg, 0xFFFF, 0x0100);
            std::array<std::array<uint32_t,256>,3> ref, raw;
            for (bool reference : {true,false})
            {
                gpu.setReferenceTextRenderer(reference);
                gpu.writeWinIn(0xFFFF, window == 1 ? 0x3Fu : 0);
                gpu.writeWinOut(0xFFFF, window == 2 ? 0x3Fu : 0);
                gpu.writeBgX(bg, ~0u, kind & 1 ? 0x8000u : 0x0FFFF800u);
                gpu.writeBgY(bg, ~0u, 0x0400u);
                for (unsigned line = 24; line < 27; ++line)
                {
                    // Unmask the third line without resetting BGX or BGY.
                    // Hidden scanlines must still advance the coordinates.
                    if (line == 26)
                    {
                        gpu.writeWinIn(0xFFFF, 0x3Fu);
                        gpu.writeWinOut(0xFFFF, 0x3Fu);
                    }
                    gpu.drawScanline(line);
                    const auto *frame = gpu.getFramebuffer() + line * 256;
                    if (reference)
                    {
                        std::copy(frame, frame+256, ref[line-24].begin());
                        std::copy(gpu.getRawLine(), gpu.getRawLine()+256, raw[line-24].begin());
                    }
                    else
                    {
                        assert(!std::memcmp(frame,ref[line-24].data(),256*sizeof(uint32_t)));
                        assert(!std::memcmp(gpu.getRawLine(),raw[line-24].data(),256*sizeof(uint32_t)));
                        ++cases;
                    }
                }
            }
        }

        // The map-row shortcut must wrap both halves correctly, and must
        // never treat overlapping VRAM banks as a direct pointer. Re-map
        // between scenes and compare with independent bus reads.
        {
            const uint32_t extraBank = engine ? 0x04000248u : 0x04000244u;
            for (bool overlap : {false,true,false})
            {
                core->memory.write<uint8_t>(0,extraBank,overlap?0x81u:0u);
                assert((core->memory.getDirectReadPage(0,bgBase)==nullptr)==overlap);
                for (unsigned depth : {4u,8u})
                for (bool wide : {false,true})
                for (unsigned scroll : {0u,1u,247u,248u,255u,256u,511u})
                {
                    gpu.writeDispCnt(~0u,0x10100u);
                    gpu.writeBldCnt(0xFFFF,0);
                    gpu.writeMasterBright(0xFFFF,0);
                    gpu.writeBgCnt(0,0xFFFF,0x10u|(wide?0x4000u:0u)|(depth==8?0x80u:0u));
                    gpu.writeBgHOfs(0,0xFFFF,scroll);
                    gpu.writeBgVOfs(0,0xFFFF,0);
                    for(unsigned half=0;half<2;++half)
                        for(unsigned tile=0;tile<32;++tile)
                            core->memory.write<uint16_t>(0,bgBase+half*0x800u+tile*2,
                                static_cast<uint16_t>((tile+half*32u)|((tile&1u)?0x400u:0u)));
                    uint32_t expected[256], raw[256];
                    gpu.setReferenceTextRenderer(true);
                    gpu.drawScanline(0);
                    std::copy(gpu.getFramebuffer(),gpu.getFramebuffer()+256,expected);
                    std::copy(gpu.getRawLine(),gpu.getRawLine()+256,raw);
                    gpu.setReferenceTextRenderer(false);
                    gpu.drawScanline(0);
                    assert(!std::memcmp(expected,gpu.getFramebuffer(),sizeof(expected)));
                    assert(!std::memcmp(raw,gpu.getRawLine(),sizeof(raw)));
                    ++cases;
                }
            }
        }

        for (unsigned n = 0; n < 4096; n++)
        {
            int line = n % 192;
            unsigned bgMask = n & 15;
            bool objects = n & 16;
            unsigned window = (n >> 5) & 3;
            unsigned blend = n % 3 == 0 ? (randomWord() & 0x3FFFu) : 0;
            // Periodically exercise alternate display modes and master brightness.
            unsigned display = n % 13 == 0 ? 0 : (n % 17 == 0 ? 2 : 1);
            const bool threeD = engine == 0 && (n & 128);
            if (threeD)
            {
                uint32_t pixels[256];
                for (int x = 0; x < 256; x++)
                {
                    const unsigned a = x % 7 == 0 ? 0 : (x % 5 == 0 ? 63 : (randomWord() & 63));
                    pixels[x] = 0x04000000u | (a << 18) | (randomWord() & 0x3FFFFu);
                }
                core->gpu3DRenderer.setTestLine(line, pixels);
            }
            gpu.writeDispCnt(~0u, (display << 16) | (bgMask << 8) |
                (threeD ? 8u : 0u) |
                (objects ? 0x1010u : 0) | (window << 13) |
                ((objects && n % 7 == 0) ? 0x8000u : 0));
            gpu.writeWinH(0, 0xFFFF, n%3==0?randomWord():0x10A8);
            gpu.writeWinH(1, 0xFFFF, n%3==0?randomWord():0x80F0);
            gpu.writeWinV(0, 0xFFFF, 0x00C0);
            gpu.writeWinV(1, 0xFFFF, 0x00C0);
            if (n % 11 == 0)
            {
                const unsigned uniform = (randomWord() & 63u) * 0x101u;
                gpu.writeWinIn(0xFFFF, uniform);
                gpu.writeWinOut(0xFFFF, uniform);
            }
            else
            {
                gpu.writeWinIn(0xFFFF, randomWord() & 0x3F3F);
                const unsigned out=randomWord()&0x3F3F;
                gpu.writeWinOut(0xFFFF,n%13==0?(out&63u)*0x101u:out);
            }
            gpu.writeMosaic(0xFFFF, randomWord() & 0xFFFF);
            gpu.writeBldCnt(0xFFFF, blend);
            gpu.writeBldAlpha(0xFFFF, randomWord() & 0x1F1F);
            gpu.writeBldY(n % 16);
            gpu.writeMasterBright(0xFFFF, n % 5 == 0 ? 0x4000u | (n % 16) : 0);

            for (int bg = 0; bg < 4; bg++)
            {
                gpu.writeBgCnt(bg, 0xFFFF, ((24 + bg * 2) << 8) |
                    (bg << 2) | (randomWord() & 0xC0C3u));
                gpu.writeBgHOfs(bg, 0xFFFF, randomWord() & 511);
                gpu.writeBgVOfs(bg, 0xFFFF, randomWord() & 511);
            }
            // Mutate live OAM, palette and arbitrary VRAM words every line.
            for (int j = 0; j < 12; j++)
            {
                put16(oam + j * 8, (line & 255) | ((j % 3) << 10) |
                    ((j & 1) ? 0x2000 : 0));
                put16(oam + j * 8 + 2, (j * 23 + (n & 7)) | ((j & 3) << 12));
                put16(oam + j * 8 + 4, j * 8 | ((j & 3) << 10));
            }
            put16(palette + ((n & 511) * 2), randomWord());
            core->memory.write<uint32_t>(0, bgBase + (randomWord() & 0x1FFFC), randomWord());

            std::array<uint32_t, 256> reference, raw;
            uint32_t *frame = gpu.getFramebuffer() + line * 256;
            // OBJ-window rendering uses the frame as scratch; begin both
            // passes with identical contents.
            std::fill(frame, frame + 256, 0);
            gpu.setReferenceTextRenderer(true);
            gpu.drawScanline(line);
            std::copy(frame, frame + 256, reference.begin());
            std::copy(gpu.getRawLine(), gpu.getRawLine() + 256, raw.begin());

            std::fill(frame, frame + 256, 0);
            gpu.setReferenceTextRenderer(false);
            gpu.drawScanline(line);
            for (int x = 0; x < 256; x++)
            {
                if (frame[x] != reference[x] || gpu.getRawLine()[x] != raw[x])
                {
                    std::fprintf(stderr, "engine=%d case=%u line=%d x=%d frame=%08x/%08x raw=%08x/%08x\n",
                        engine, n, line, x, frame[x], reference[x],
                        gpu.getRawLine()[x], raw[x]);
                    return 1;
                }
                if (display == 1 && bgMask && raw[x] != raw[0]) nonBackdrop++;
            }
            cases++;
        }
    }
    assert(nonBackdrop > 100000);
    std::printf("gpu_2d_text_test: OK (%u scanlines, %u varied pixels)\n", cases, nonBackdrop);
}
