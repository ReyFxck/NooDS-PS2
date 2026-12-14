#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <queue>
#include <vector>
#include <string>
#include <unistd.h>
#define private public
#include "../src/gpu_3d.h"
#include "../src/gpu.h"
#undef private
#include "../src/core.h"
#include "../src/settings.h"
#include "../src/gpu_2d_math.h"
#include "../src/gpu_color.h"
#include "../src/ps2/vu1_exact.h"

static std::string fixture(int size)
{
    char path[] = "/tmp/noods-geometry-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && ftruncate(fd, size) == 0 && close(fd) == 0);
    return path;
}

int main()
{
    auto b9 = fixture(0x1000), b7 = fixture(0x4000), fw = fixture(0x40000);
    Settings::setBios9Path(b9); Settings::setBios7Path(b7); Settings::setFirmwarePath(fw);
    Settings::setThreaded2D(0); Settings::setThreaded3D(0);
    Core* core = new Core();
    unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());
    // Non-commutative matrices and in-place vertex assignment. Preserve
    // texture coordinates and color as required by the geometry pipeline.
    Matrix a, b;
    a.data[12] = 2048; a.data[13] = -1024;
    b.data[0] = 8192; b.data[5] = 4096; b.data[1] = 2048;
    Matrix c = a * b;
    assert(c.data[12] == 4096 && c.data[13] == 0);
    Vertex v;
    v.x = -1025; v.y = 2049; v.z = 100; v.w = 4096;
    v.s = 12; v.t = -14; v.color = 0x3FFFF;
    const Vertex original = v;
    v = v * c;
    assert(v.x == 2046 && v.y == 1536 && v.z == 100 && v.w == 4096);
    assert(v.s == original.s && v.t == original.t && v.color == original.color);

    // Exercise actual geometry commands -> clipping -> viewport -> renderer.
    auto& gpu = core->gpu3D;
    gpu.viewportCmd(0xBFFF0000);
    gpu.coordinate.data[12] = 512; // shift right by 1/8 clip units
    gpu.coordinate.data[13] = 256;
    gpu.clipDirty = true;
    gpu.polygonAttrCmd((31u << 16) | (3u << 6) | (1u << 24));
    gpu.beginVtxsCmd(1);
    gpu.colorCmd(0x001F);
    const int16_t x[] = {-2048, 2048, 2048, -2048};
    const int16_t y[] = {-2048, -2048, 2048, 2048};
    for (int i = 0; i < 4; ++i)
    {
        std::vector<uint32_t> params = {
            uint32_t(uint16_t(x[i])) | (uint32_t(uint16_t(y[i])) << 16), 0
        };
        gpu.vtx16Cmd(params);
    }
    assert(gpu.polygonCountIn == 1 && gpu.vertexCountIn == 4);
    assert(gpu.verticesIn[0].x == -1536 && gpu.verticesIn[0].y == -1792);
    gpu.swapBuffers();
    assert(gpu.getPolygons()[0].vertices[0].x == 80);
    auto& renderer = core->gpu3DRenderer;
    renderer.writeClearColor(~0u, 0);
    renderer.writeClearDepth(0xFFFFu, 0x7FFFu);
    for (int line = 0; line <= 96; ++line) renderer.drawScanline(line);
    assert((renderer.getLine(95)[128] & 0x3FFFFu) == 63u);

    // Real 4bpp OBJ with transparent index zero, overlapping backdrop.
    auto& gpu2 = core->gpu2D[0];
    auto* oam = core->memory.getOam();
    auto* palette = core->memory.getPalette();
    for (int i = 0; i < 128; ++i) oam[i * 8 + 1] = 2;
    oam[0] = 0; oam[1] = 0; oam[2] = 8; oam[3] = 0; oam[4] = 0; oam[5] = 0;
    palette[0] = 0; palette[1] = 0;
    palette[0x202] = 0xE0; palette[0x203] = 0x03;
    core->memory.write<uint8_t>(0, 0x4000241, 0x82); // VRAM B -> engine A OBJ
    core->memory.write<uint32_t>(0, 0x6400000, 0x11110111);
    gpu2.writeDispCnt(0xFFFFFFFFu, (1u << 16) | (1u << 12) | (1u << 4));
    gpu2.drawScanline(0);
    assert((gpu2.getFramebuffer()[8] & 0x3FFFFu) == (62u << 6));
    assert((gpu2.getFramebuffer()[11] & 0x3FFFFu) == 0);
    gpu2.writeMasterBright(0xFFFFu, 0x4008u);
    gpu2.drawScanline(0);
    assert((gpu2.getFramebuffer()[8] & 0x3FFFFu) ==
        (uint32_t(gpu2dBrightIncrease(0, 8)) |
         (uint32_t(gpu2dBrightIncrease(62, 8)) << 6) |
         (uint32_t(gpu2dBrightIncrease(0, 8)) << 12)));
    // Exact VU qualification handles negative fractional fixed-point terms
    // and rejects overflowing or imprecise products.
    int32_t matrix[16] = {4096, 0, 0, 0, 0, 4096, 0, 0,
                          0, 0, 4096, 0, 0, 0, 0, 4096};
    int32_t input[4] = {-2049, 123, 512, 4096};
    unsigned ms, vs;
    assert(VU1Exact::qualify(matrix, input, 1, ms, vs));
    int32_t recovered;
    assert(VU1Exact::recover(-2049.0f, ms, vs, recovered) && recovered == -2049);
    assert(VU1Exact::recover(-3.0f, 10, 0, recovered) && recovered == -1);
    assert(!VU1Exact::recover(1.5f, 0, 0, recovered));
    assert(!VU1Exact::recover(4194304.0f, 30, 30, recovered));
    Matrix left, right;
    for (int i=0;i<16;i++)
    {
        left.data[i]=(i%5-2)*1024;
        right.data[i]=(i%7-3)*2048;
    }
    const Matrix referenceProduct = left * right;
    assert(VU1Exact::qualify(right.data,left.data,4,ms,vs));
    for (int i=0;i<4;i++)
    for (int j=0;j<4;j++)
    {
        float sum=0;
        for (int k=0;k<4;k++)
            sum += static_cast<float>(left.data[i*4+k] >> vs) *
                   static_cast<float>(right.data[k*4+j] >> ms);
        assert(VU1Exact::recover(sum,ms,vs,recovered));
        assert(recovered==referenceProduct.data[i*4+j]);
    }
    // INT32_MIN cannot be negated in signed 32-bit arithmetic.
    int32_t extremes[4]={INT32_MIN, 0, 0, 0};
    assert(VU1Exact::scaledMagnitude(extremes,4,ms)==1 && ms==31);
    extremes[1]=1;
    assert(VU1Exact::scaledMagnitude(extremes,4,ms)==0x80000000u && ms==0);
    matrix[0] = INT32_MAX;
    assert(!VU1Exact::qualify(matrix, input, 1, ms, vs));
#ifdef NOODS_PS2
    // Exercise the actual native queue, screen ordering, LCD off, reuse,
    // and ensure the legacy RGB6 queue remains empty.
    auto &present = core->gpu;
    present.enableFrameOutput16();
    present.powCnt1 = 0x8001;
    present.vCount = 191;
    present.scanline355();
    assert(present.framebuffers.empty());
    assert(present.framebuffersCT16.size() == 1);
    std::vector<uint16_t> screen(256 * 192 * 2);
    assert(present.getFrame16(screen.data()));
    assert(screen[8] == gpuRgb6ToGsCt16(gpu2.getFramebuffer()[8]));
    assert(!present.getFrame16(screen.data()));
    present.powCnt1 = 0;
    present.vCount = 191;
    present.scanline355();
    assert(present.getFrame16(screen.data()));
    assert(screen[8] == 0 && screen[256*192+8] == 0);
    assert(present.recycledFramebuffersCT16.size() == 1);
#endif
    delete core;
    std::puts("gpu_geometry_test: OK");
}
