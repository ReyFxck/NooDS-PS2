#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <queue>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#define private public
#include "../src/gpu_3d.h"
#include "../src/gpu_3d_renderer.h"
#undef private
#include "../src/core.h"
#include "../src/settings.h"

static uint32_t rnd()
{
    static uint32_t state = 0xC92AB341u;
    state ^= state << 13; state ^= state >> 17; state ^= state << 5;
    return state;
}
static std::string fixture(int size)
{
    char path[] = "/tmp/noods-raster-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && ftruncate(fd, size) == 0 && close(fd) == 0);
    return path;
}

int main(int argc, char **argv)
{
    const bool benchmark = argc == 2 && std::strcmp(argv[1], "--benchmark") == 0;
    if (argc > 1 && !benchmark) return 2;
    const std::string b9 = fixture(0x1000), b7 = fixture(0x4000), fw = fixture(0x40000);
    Settings::setBios9Path(b9); Settings::setBios7Path(b7); Settings::setFirmwarePath(fw);
    Settings::setThreaded2D(0); Settings::setThreaded3D(0);
    std::unique_ptr<Core> core(new Core());
    unlink(b9.c_str()); unlink(b7.c_str()); unlink(fw.c_str());
    core->memory.write<uint8_t>(0, 0x4000240, 0x83); // texture slot 0
    core->memory.write<uint8_t>(0, 0x4000241, 0x8B); // texture slot 1
    core->memory.write<uint8_t>(0, 0x4000244, 0x83); // palette slot 0
    assert(core->memory.getTex3D()[0] && core->memory.getTex3D()[1]);
    assert(core->memory.getPal3D()[0]);
    for (int i = 0; i < 0x20000; i++)
    {
        core->memory.getTex3D()[0][i] = rnd();
        // Valid compressed palette offsets, all four interpolation modes.
        core->memory.getTex3D()[1][i] = (i & 1) ? (rnd() & 0xC0) : (rnd() & 0x1F);
    }
    for (int i = 0; i < 0x4000; i++) core->memory.getPal3D()[0][i] = rnd();

    constexpr int count = 48, pixels = 256 * 192;
    Vertex vertices[count][4] = {};
    core->gpu3D.polygonCountOut = count;
    auto &r = core->gpu3DRenderer;
    // Exercise slot boundaries independently of raster geometry.
    {
        _Polygon p = {};
        p.sizeS = p.sizeT = 8;
        p.textureFmt = 7;
        p.textureAddr = 0x1FFF8;
        auto *next = core->memory.getTex3D()[1];
        const uint8_t save0=next[0],save1=next[1];
        next[0]=0x1F; next[1]=0x80;
        assert(r.readTexture(&p,4,0,nullptr,3)==r.rgba5ToRgba6(0xF801Fu));
        next[0]=save0; next[1]=save1;
        p.textureAddr=0x80000;
        assert(r.readTexture(&p,0,0,nullptr,3)==0);
        p.textureFmt=5; p.textureAddr=0;
        auto **tex=core->memory.getTex3D();
        tex[1]=nullptr;
        assert(r.readTexture(&p,0,0,nullptr,3)==0);
        tex[1]=next;
        // Palette index crossing a bank must resolve the new slot.
        auto *pal = core->memory.getPal3D();
        auto *old = pal[1]; std::vector<uint8_t> extra(0x4000);
        pal[1]=extra.data(); extra[0]=0x1F;
        p.textureFmt=4; p.textureAddr=0; p.paletteAddr=0x3FFE;
        auto *tex0=core->memory.getTex3D()[0];
        const uint8_t prev=tex0[0]; tex0[0]=1;
        Gpu3DRenderer::PaletteCache cache;
        const uint32_t expected=r.rgba5ToRgba6(0xF801Fu);
        assert(r.readTexture(&p,0,0,pal[0]+0x3FFE,3,false,&cache)==expected);
        assert(r.readTexture(&p,0,0,pal[0]+0x3FFE,3,false,&cache)==expected);
        p.paletteAddr=0x17FFE;
        assert(r.readTexture(&p,0,0,extra.data()+0x3FFE,3)==0);
        tex0[0]=prev; pal[1]=old;
    }
    std::vector<uint32_t> color(2 * pixels), attrib(2 * pixels);
    std::vector<int32_t> depth(2 * pixels);
    std::vector<uint8_t> stencil(pixels);
    unsigned varied = 0;
    uint64_t extendedCalls = 0, sampledBackWrites = 0, perspectiveCalls = 0;
    double benchBeforeMs = 0.0, benchAfterMs = 0.0;
    unsigned benchPairs = 0;
    for (unsigned scene = 0; scene < 109; scene++)
    {
        const bool indexed = scene >= 25;
        const bool extended = scene >= 37;
        const bool perspective = scene >= 73;
        const unsigned variant = extended ? (scene - 37) % 36 : 0;
        const bool aa = extended ? (variant / 9) & 1 : (!indexed && (scene & 2));
        core->gpu3D.polygonCountOut = scene == 24 ? 0 : count;
        for (int j = 0; j < count; j++)
        {
            auto &p = core->gpu3D.getPolygons()[j];
            p = _Polygon();
            p.size = j % 3 == 0 ? 3 : 4;
            p.vertices = vertices[j];
            p.clockwise = true;
            p.id = j % 63 + 1;
            p.alpha = j % 11 == 0 ? 0 : (j % 3 == 0 ? 24 : 63);
            p.mode = (j + scene) % 4;
            if (p.mode == 3 && j % 2 == 0) p.id = 0;
            p.textureFmt = (j + scene) % 8;
            p.sizeS = p.sizeT = 8;
            p.textureAddr = (j * 128) & 0xFFFF;
            p.paletteAddr = 0;
            p.repeatS = (j & 1); p.repeatT = (j & 2);
            p.flipS = (j & 4); p.flipT = (j & 8);
            p.transparent0 = (j & 1);
            p.transNewDepth = (j & 2); p.fog = (j & 4);
            p.depthTestEqual = j % 5 == 0;
            p.wBuffer = scene % 6 == 0;
            p.wShift = 0;
            if (indexed)
            {
                p.mode = 0; p.alpha = 63; p.textureFmt = 3;
                p.depthTestEqual = j % 13 == 0;
                p.wBuffer = (scene & 1) != 0;
                p.wShift = p.wBuffer ? int(scene % 3) - 1 : 0;
                if (j % 17 == 0) p.paletteAddr = 0x3FF0; // cross-bank fallback
                if (extended)
                {
                    p.mode = variant % 3;
                    p.textureFmt = 2 + (variant / 3) % 3;
                    // Mix strict surfaces with equal-depth overlaps, in both
                    // W/Z precision. Cross-bank palettes still fall back.
                    p.depthTestEqual = variant >= 18 && j % 4 != 0;
                    if (j % 17 == 0) p.paletteAddr = 0x3FFE;
                    if (j % 19 == 0) p.textureAddr = 0x1FFF8;
                }
            }
            const int left = rnd() % 190, top = rnd() % 130;
            const int right = std::min(255, left + 16 + int(rnd() % 100));
            const int bottom = std::min(191, top + 12 + int(rnd() % 80));
            const int xs[] = {left, right, right - int(rnd() % 10), left + int(rnd() % 10)};
            const int ys[] = {top, top + int(rnd() % 5), bottom, bottom - int(rnd() % 5)};
            const uint32_t flat = (j % 5 == 1) ? 0x3FFFFu : rnd() & 0x3FFFF;
            for (int k = 0; k < p.size; k++)
            {
                Vertex &v = vertices[j][k];
                v.x = xs[k]; v.y = ys[k];
                v.z = extended && variant >= 18 ? 0x100000 + (j % 4) * 0x80 :
                    0x100000 + j * 0x2000 + int(rnd() & 0x1FFF);
                v.w = perspective ? (j % 7 == 0 ? 1025 : 512 + int(rnd() % 4096)) :
                    ((!indexed && (scene & 1)) ? 1024 + (rnd() & 127) : 1024);
                v.color = indexed || (j & 1) ? flat : rnd() & 0x3FFFF;
                v.s = (j % 5 == 1) ? 32 : int(rnd() % 256) - 64;
                v.t = (j % 5 == 1) ? 32 : int(rnd() % 256) - 64;
            }
        }
        r.writeClearColor(~0u, 0x001F001Fu | (scene & 1 ? 0x8000u : 0));
        r.writeClearDepth(0xFFFF, 0x7FFF);
        r.writeDisp3DCnt(0xFFFF, ((scene & 1) ? 8 : 0) |
            (aa ? 16 : 0) | ((scene & 4) ? 32 : 0) |
            ((scene & 8) ? 128 : 0) | ((scene & 16) ? 2 : 0));
        for (int i = 0; i < 32; i++)
        {
            r.writeToonTable(i, 0xFFFF, rnd() & 0x7FFF);
            r.writeFogTable(i, uint8_t(i * 4));
        }
        auto render = [&](bool reference)
        {
            // The AA back buffer is not fully overwritten every frame;
            // start both renderers from precisely the same state.
            std::memset(r.framebuffer, 0, sizeof(r.framebuffer));
            std::memset(r.depthBuffer, 0, sizeof(r.depthBuffer));
            std::memset(r.attribBuffer, 0, sizeof(r.attribBuffer));
            std::memset(r.stencilBuffer, 0, sizeof(r.stencilBuffer));
            r.setReferenceRasterizer(reference);
            for (int line = 0; line < 192; line++) r.drawScanline(line);
        };
        render(true);
        std::memcpy(color.data(), r.framebuffer, sizeof(r.framebuffer));
        std::memcpy(depth.data(), r.depthBuffer, sizeof(r.depthBuffer));
        std::memcpy(attrib.data(), r.attribBuffer, sizeof(r.attribBuffer));
        std::memcpy(stencil.data(), r.stencilBuffer, sizeof(r.stencilBuffer));
#if NOODS_PROFILE_LEVEL >= 2
        r.setProfileEnabled(true);
        r.resetProfile();
#endif
        render(false);
#if NOODS_PROFILE_LEVEL >= 2
        if (indexed) assert(r.getDetailProfile().indexedSpanCalls > 0);
        if (extended)
        {
            const auto &p = r.getDetailProfile();
            extendedCalls += p.indexedExtendedCalls;
            sampledBackWrites += p.indexedBackWrites;
            perspectiveCalls += p.indexedPerspectiveCalls;
            if (perspective) assert(p.indexedPerspectiveCalls > 0);
            const bool previousOnly = variant == 3 && !perspective; // modulation / 4bpp / no AA / strict
            if (!previousOnly) assert(p.indexedExtendedCalls > 0);
            if (aa) assert(p.indexedAaCalls > 0);
            if (variant >= 18) assert(p.indexedEqualCalls > 0);
            if (variant % 3 == 1) assert(p.indexedDecalCalls > 0);
            if (variant % 3 == 2) assert(p.indexedToonCalls > 0);
            if ((variant / 3) % 3 == 0) assert(p.indexed2bppCalls > 0);
            if ((variant / 3) % 3 == 2) assert(p.indexed8bppCalls > 0);
            assert(p.indexedRejectPalette > 0 && p.indexedRejectMapping > 0);
        }
#endif
        // Check the complete AA backing layer and stencil as well as the
        // displayed image in every scene.
        if (std::memcmp(color.data() + pixels, r.framebuffer[1], sizeof(r.framebuffer[1])) ||
            std::memcmp(depth.data() + pixels, r.depthBuffer[1], sizeof(r.depthBuffer[1])) ||
            std::memcmp(attrib.data() + pixels, r.attribBuffer[1], sizeof(r.attribBuffer[1])) ||
            std::memcmp(stencil.data(), r.stencilBuffer, sizeof(r.stencilBuffer)))
        {
            std::fprintf(stderr, "scene=%u: AA backing layer or stencil mismatch\n", scene);
            return 1;
        }
        for (int i = 0; i < pixels; i++)
        {
            if (r.framebuffer[0][i] != color[i] ||
                r.depthBuffer[0][i] != depth[i] || r.attribBuffer[0][i] != attrib[i])
            {
                std::fprintf(stderr, "scene=%u pixel=%d color=%08x/%08x depth=%08x/%08x attrib=%08x/%08x\n",
                    scene, i, r.framebuffer[0][i], color[i],
                    r.depthBuffer[0][i], depth[i], r.attribBuffer[0][i], attrib[i]);
                return 1;
            }
            if (color[i] != color[0]) varied++;
        }
        if (benchmark && extended)
        {
#ifdef NOODS_PROFILE
            r.setProfileEnabled(false);
#endif
            // Paired timings keep the identical scene, current 4bpp fast
            // path and all other optimizations. Only the new extension is
            // disabled for the baseline. Alternate order to reduce bias.
            for (unsigned pair = 0; pair < 5; pair++)
            {
                for (unsigned side = 0; side < 2; side++)
                {
                    const bool enabled = ((side + pair + scene) & 1) != 0;
                    r.setExtendedIndexedRasterizer(enabled);
                    const auto start = std::chrono::steady_clock::now();
                    render(false);
                    const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - start).count();
                    (enabled ? benchAfterMs : benchBeforeMs) += ms;
                    // Both paths must still match the exact oracle.
                    if (std::memcmp(color.data(), r.framebuffer, sizeof(r.framebuffer)) ||
                        std::memcmp(depth.data(), r.depthBuffer, sizeof(r.depthBuffer)) ||
                        std::memcmp(attrib.data(), r.attribBuffer, sizeof(r.attribBuffer)) ||
                        std::memcmp(stencil.data(), r.stencilBuffer, sizeof(r.stencilBuffer)))
                    {
                        std::fprintf(stderr, "benchmark scene=%u extension=%d mismatch\n", scene, enabled);
                        return 1;
                    }
                }
                benchPairs++;
            }
            r.setExtendedIndexedRasterizer(true);
        }
    }
    assert(varied > 100000);
#if NOODS_PROFILE_LEVEL >= 2
    assert(extendedCalls > 0);
    assert(sampledBackWrites > 0);
    assert(perspectiveCalls > 0);
    std::printf("perspective: %llu specialized spans\n", static_cast<unsigned long long>(perspectiveCalls));
    std::printf("indexed extension: %llu spans, %llu sampled AA back writes\n",
        static_cast<unsigned long long>(extendedCalls),
        static_cast<unsigned long long>(sampledBackWrites));
#endif
    if (benchmark)
        std::printf("host-only paired benchmark: %u pairs, baseline %.3f ms, extension %.3f ms\n",
            benchPairs, benchBeforeMs, benchAfterMs);
    std::printf("gpu_3d_render_test: OK (109 full frames, %u varied pixels)\n", varied);
}
