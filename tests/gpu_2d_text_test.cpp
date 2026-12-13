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

        for (unsigned n = 0; n < 4096; n++)
        {
            int line = n % 192;
            unsigned bgMask = n & 15;
            bool objects = n & 16;
            unsigned window = (n >> 5) & 3;
            unsigned blend = n % 3 == 0 ? (randomWord() & 0x3FFFu) : 0;
            // Periodically exercise alternate display modes and master brightness.
            unsigned display = n % 13 == 0 ? 0 : (n % 17 == 0 ? 2 : 1);
            gpu.writeDispCnt(~0u, (display << 16) | (bgMask << 8) |
                (objects ? 0x1010u : 0) | (window << 13) |
                ((objects && n % 7 == 0) ? 0x8000u : 0));
            gpu.writeWinH(0, 0xFFFF, 0x10A8);
            gpu.writeWinH(1, 0xFFFF, 0x80F0);
            gpu.writeWinV(0, 0xFFFF, 0x00C0);
            gpu.writeWinV(1, 0xFFFF, 0x00C0);
            gpu.writeWinIn(0xFFFF, randomWord() & 0x3F3F);
            gpu.writeWinOut(0xFFFF, randomWord() & 0x3F3F);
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
