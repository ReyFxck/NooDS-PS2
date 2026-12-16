/*
    Copyright 2019-2021 Hydr8gon

    This file is part of NooDS.

    NooDS is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    NooDS is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with NooDS. If not, see <https://www.gnu.org/licenses/>.
*/

#include <cstring>
#ifdef NOODS_PROFILE
#include <ctime>
#endif

#include "gpu_3d_renderer.h"
#include "gpu_3d_math.h"
#include "gpu_2d_math.h"
#include "core.h"
#include "settings.h"

namespace
{
inline uint16_t gpu3dLoad16(const uint8_t *data, size_t index)
{
    uint16_t value = 0;
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    std::memcpy(&value, data + index, sizeof(value));
#else
    value = static_cast<uint16_t>(data[index]) |
        (static_cast<uint16_t>(data[index + 1]) << 8);
#endif
    return value;
}
}

Gpu3DRenderer::Gpu3DRenderer(Core *core): core(core)
{
    textureSlots = core->memory.getTex3D();
    paletteSlots = core->memory.getPal3D();

    // Mark the scanlines as ready to start
    // This is mainly in case 3D is requested before the threads have a chance to start
    for (int i = 0; i < 192; i++)
        ready[i].store(3);
}

Gpu3DRenderer::~Gpu3DRenderer()
{
    // Clean up the threads
    for (int i = 0; i < activeThreads; i++)
    {
        if (threads[i]) 
        {
            threads[i]->join();
            delete threads[i];
        }
    }
}

uint32_t Gpu3DRenderer::rgba5ToRgba6(uint32_t color)
{
    // DS 3D expands each non-zero 5-bit component to (value * 2 + 1).
    // Express that directly so the R5900 hot texel path has no per-channel
    // conditional branches.
    uint32_t r = (color >>  0) & 0x1Fu;
    uint32_t g = (color >>  5) & 0x1Fu;
    uint32_t b = (color >> 10) & 0x1Fu;
    uint32_t a = (color >> 15) & 0x1Fu;
    r = (r << 1) + (r != 0);
    g = (g << 1) + (g != 0);
    b = (b << 1) + (b != 0);
    a = (a << 1) + (a != 0);
    return (a << 18) | (b << 12) | (g << 6) | r;
}

uint32_t *Gpu3DRenderer::getLine(int line)
{
    // The single-threaded PS2 renderer is synchronous.
    if (!activeThreads) return &framebuffer[0][256 * line];
    // If a thread is falling behind, see if this thread can help out instead of waiting around
    // Threads go back for the final pass after drawing their next scanline, so check 2 scanlines ahead
    if (ready[line].load() < 3 && line + activeThreads * 2 < 192)
    {
        int next = line + activeThreads * 2;
        switch (ready[next].exchange(1))
        {
            case 0:
                // Draw the scanline if it hasn't been started yet
                drawScanline1(next);
                ready[next].store(2);
                break;

            case 2:
                // If the thread somehow caught up, restore the scanline's state
                if (ready[next].exchange(2) == 3)
                    ready[next].store(3);
                break;

            case 3:
                // If the thread somehow caught up, restore the scanline's state
                ready[next].store(3);
                break;
        }
    }

    // Wait until a scanline is ready, and then return it
    while (ready[line].load() < 3) std::this_thread::yield();
    return &framebuffer[0][256 * line];
}

#ifdef NOODS_PS2_PORTABLE_TEST
void Gpu3DRenderer::setTestLine(int line, const uint32_t *pixels)
{
    std::memcpy(&framebuffer[0][line * 256], pixels, 256 * sizeof(uint32_t));
    ready[line].store(3);
}
#endif

void Gpu3DRenderer::drawScanline(int line)
{
    if (line == 0)
    {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (profileEnabled)
            detailProfile.frames++;
#endif
        // Finish the previous frame before touching polygon bounds or the
        // per-line mask. Threaded drawScanline1() reads both structures, so
        // rebuilding them first would race a worker still completing the old
        // frame.
        for (int i = 0; i < activeThreads; i++)
        {
            if (threads[i])
            {
                threads[i]->join();
                delete threads[i];
                threads[i] = nullptr;
            }
        }

        // Calculate the scanline bounds for each polygon and build a
        // compact active-polygon mask for every visible line. drawScanline1()
        // can then skip all polygons that do not intersect its line instead of
        // repeating polygonCount range checks 192 times per frame.
        memset(polygonLineMask, 0, sizeof(polygonLineMask));
        memset(translucentMask, 0, sizeof(translucentMask));
        memset(polygonFirstWord, 64, sizeof(polygonFirstWord));
        memset(polygonEndWord, 0, sizeof(polygonEndWord));
        const int polygonCount = core->gpu3D.getPolygonCount();
        polygonMaskWords = static_cast<uint8_t>(
            (polygonCount + 31) >> 5);
        _Polygon *polygons = core->gpu3D.getPolygons();
        for (int i = 0; i < polygonCount; i++)
        {
            polygonTop[i] = 192;
            polygonBot[i] =   0;

            _Polygon *polygon = &polygons[i];
            if (polygon->alpha < 0x3F || polygon->textureFmt == 1 ||
                polygon->textureFmt == 6)
                translucentMask[i >> 5] |= 1u << (i & 31);
            for (int j = 0; j < polygon->size; j++)
            {
                Vertex *vertex = &polygon->vertices[j];
                if (vertex->y < polygonTop[i]) polygonTop[i] = vertex->y;
                if (vertex->y > polygonBot[i]) polygonBot[i] = vertex->y;
            }

            int topVertex = 0;
            auto vertexY = [&](int j) {
                if (polygon->crossed && (j == 2 || j == 3)) j ^= 1;
                return polygon->vertices[j].y;
            };
            for (int j = 1; j < polygon->size; ++j)
                if (vertexY(j) < vertexY(topVertex)) topVertex = j;
            polygonStartVertex[i] = static_cast<uint8_t>(topVertex);
            polygonTextureShift[i] = polygon->sizeS > 0
                ? static_cast<uint8_t>(__builtin_ctz(static_cast<unsigned>(polygon->sizeS))) : 0;

            // Allow horizontal line polygons to be drawn
            if (polygonTop[i] == polygonBot[i]) polygonBot[i]++;

            int firstLine = polygonTop[i];
            int lastLine = polygonBot[i];
            if (firstLine < 0) firstLine = 0;
            if (lastLine > 192) lastLine = 192;
            if (firstLine >= lastLine) continue;

            const uint32_t bit = 1u << (i & 31);
            const int word = i >> 5;
            for (int y = firstLine; y < lastLine; y++)
            {
                polygonLineMask[y][word] |= bit;
                polygonFirstWord[y] = std::min<int>(polygonFirstWord[y], word);
                polygonEndWord[y] = word + 1; // polygons visited in increasing order
            }
        }

        // Update the thread count
        activeThreads = Settings::getThreaded3D();
        if (activeThreads > 3) activeThreads = 3;
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (profileEnabled && activeThreads > 0)
            detailProfile.threadedFrames++;
#endif

        // Set up threaded 3D rendering if enabled
        if (activeThreads > 0)
        {
            // Mark the scanlines as not ready
            for (int i = 0; i < 192; i++)
                ready[i].store(0);

            // Create threads to draw the scanlines
            for (int i = 0; i < activeThreads; i++)
                threads[i] = new std::thread(&Gpu3DRenderer::drawThreaded, this, i);
        }
    }

    // Draw one scanline at a time if threading is disabled
    if (activeThreads == 0)
    {
        drawScanline1(line);
        if (line > 0) finishScanline(line - 1);
        if (line == 191) finishScanline(191);
    }
}

void Gpu3DRenderer::drawThreaded(int thread)
{
    // Draw the 3D scanlines in a threaded sequence
    // The amount of scanlines skipped per thread depends on the number of active threads
    // Together, they render the entire 3D image
    int i;
    for (i = thread; i < 192; i += activeThreads)
    {
        switch (ready[i].exchange(1))
        {
            case 0:
                // Draw a scanline if it hasn't been started, save for the final pass
                drawScanline1(i);
                ready[i].store(2);
                break;

            case 2:
                // Restore the scanline's state if it was already drawn
                ready[i].store(2);
                break;
        }

        if (i < activeThreads) continue;
        int prev = i - activeThreads;

        // Wait for this thread's previous scanline and its surrounding scanlines to be drawn
        while ((prev > 0 && ready[prev - 1].load() < 2) || ready[prev].load() < 2 || ready[prev + 1].load() < 2)
            std::this_thread::yield();

        // Finish this thread's previous scanline
        finishScanline(prev);
        ready[prev].store(3);
    }

    int prev = i - activeThreads;

    // Wait for this thread's final scanline and its surrounding scanlines to be drawn
    while (ready[prev - 1].load() < 2 || ready[prev].load() < 2 || (prev < 191 && ready[prev + 1].load() < 2))
        std::this_thread::yield();

    // Finish this thread's final scanline
    finishScanline(prev);
    ready[prev].store(3);
}

void Gpu3DRenderer::drawScanline1(int line)
{
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    bool scanlineTimingSampled = false;
    clock_t scanlineTimingStart = 0;
    if (profileEnabled && activeThreads == 0)
    {
        detailProfile.scanlines++;
        scanlineTimingSampled =
            profileSample64(scanlineTimingState, 0x8C0u);
        if (scanlineTimingSampled)
        {
            detailProfile.scanlineTimingSamples++;
            scanlineTimingStart = clock();
        }
    }
#endif
    // Convert the clear values
    // The attribute buffer contains the polygon IDs (0-5, 6-11), transparency bit (12), fog bit (13), edge bit (14), and edge alpha (15-20)
    uint32_t color = BIT(26) | rgba5ToRgba6(((clearColor & 0x001F0000) >> 1) | (clearColor & 0x00007FFF));
    int32_t depth = (clearDepth == 0x7FFF) ? 0xFFFFFF : (clearDepth << 9);
    uint32_t attrib = ((clearColor & BIT(15)) >> 2) | ((clearColor & 0x3F000000) >> 18) | ((clearColor & 0x3F000000) >> 24) |
        (0x3F << 15) | (((clearColor & 0x001F0000) && ((clearColor & 0x001F0000) >> 16) < 31) << 12);

    // Clear two pixels per native 64-bit store. Buffers are 8-byte aligned
    // and memcpy keeps the operation alias-safe while PS2 GCC lowers the
    // fixed-size copies to wide stores.
    uint32_t *colorLine = &framebuffer[0][line * 256];
    int32_t *depthLine = &depthBuffer[0][line * 256];
    uint32_t *attribLine = &attribBuffer[0][line * 256];
    gpu2dFill32(colorLine, 256, color);
    gpu2dFill32Words(depthLine, 256, static_cast<uint32_t>(depth));
    gpu2dFill32(attribLine, 256, attrib);

    stencilClear[line] = false;

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    clock_t polygonTimingStart = 0;
    if (scanlineTimingSampled)
    {
        polygonTimingStart = clock();
        detailProfile.clearTicks +=
            static_cast<uint64_t>(
                polygonTimingStart - scanlineTimingStart);
    }
#endif

    // Draw only polygons pre-indexed for this scanline. Two tiny bitset
    // passes preserve the original solid-then-translucent ordering without
    // heap allocation or a 4 KiB per-thread temporary index buffer.
    PaletteCache scanlinePalette;
    for (int pass = 0; pass < 2; pass++)
    {
        const bool wantTranslucent = pass != 0;
        int firstWord = polygonFirstWord[line], endWord = polygonEndWord[line];
#ifdef NOODS_PS2_PORTABLE_TEST
        if (referenceRasterizer)
        {
            firstWord = 0;
            endWord = polygonMaskWords;
        }
#endif
        for (int word = firstWord; word < endWord; word++)
        {
            uint32_t bits = polygonLineMask[line][word] &
                (wantTranslucent ? translucentMask[word] : ~translucentMask[word]);
#ifdef NOODS_PS2_PORTABLE_TEST
            if (referenceRasterizer) bits = polygonLineMask[line][word];
#endif
            while (bits)
            {
                const int bit = __builtin_ctz(bits);
                const int i = (word << 5) + bit;
                bits &= bits - 1;

#ifdef NOODS_PS2_PORTABLE_TEST
                if (referenceRasterizer)
                {
                    const _Polygon &p = core->gpu3D.getPolygons()[i];
                    if ((p.alpha < 63 || p.textureFmt == 1 || p.textureFmt == 6)
                        != wantTranslucent) continue;
                }
#endif
                drawPolygon(line, i, scanlinePalette);
            }
        }
    }

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    if (scanlineTimingSampled)
    {
        detailProfile.polygonTicks +=
            static_cast<uint64_t>(clock() - polygonTimingStart);
    }
#endif
}

void Gpu3DRenderer::finishScanline(int line)
{
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    bool finishProfileSampled = false;
    clock_t finishTimingStart = 0;
    if (profileEnabled && activeThreads == 0)
    {
        finishProfileSampled =
            profileSample64(finishSampleState, 0x8A0u);
        if (finishProfileSampled)
        {
            detailProfile.finishSamples++;
            detailProfile.finishTimingSamples++;
            finishTimingStart = clock();
        }
    }
#endif
    const bool hasPolygons = polygonFirstWord[line] < polygonEndWord[line];
#ifdef NOODS_PS2_PORTABLE_TEST
    const bool skipEmptyEffects = !referenceRasterizer && !hasPolygons;
#else
    const bool skipEmptyEffects = !hasPolygons;
#endif
    // A cleared line has no edge bits and its AA coverage is 63.
    // Fog stays live even on a clear line (clear-color fog is legal).
    // Perform edge marking if enabled
    if (!skipEmptyEffects && (disp3DCnt & BIT(5)))
    {
        const uint32_t clearId = (clearColor >> 24) & 0x3F;
        const int32_t clearZ = clearDepth == 0x7FFF ? 0xFFFFFF : clearDepth << 9;
        for (int i = line * 256; i < (line + 1) * 256; i++)
        {
            if (attribBuffer[0][i] & BIT(14)) // Edge bit
            {
                const uint32_t id = attribBuffer[0][i] & 0x3F;
                const int32_t depth = depthBuffer[0][i];
                auto edge = [&](int neighbour, bool inside)
                {
                    return inside
                        ? (id != (attribBuffer[0][neighbour] & 0x3F) &&
                            depth < depthBuffer[0][neighbour])
                        : (id != clearId && depth < clearZ);
                };
                if (edge(i - 1, (i & 255) > 0) ||
                    edge(i + 1, (i & 255) < 255) ||
                    edge(i - 256, line > 0) || edge(i + 256, line < 191))
                {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                    if (finishProfileSampled)
                        detailProfile.edgePixels++;
#endif
                    framebuffer[0][i] = BIT(26) | rgba5ToRgba6((0x1F << 15) | edgeColor[id >> 3]);
                    attribBuffer[0][i] = (attribBuffer[0][i] & ~(0x3F << 15)) | (0x20 << 15);
                }
            }
        }
    }

    // Draw fog if enabled
    if (disp3DCnt & BIT(7))
    {
        uint32_t fog = rgba5ToRgba6(((fogColor & 0x001F0000) >> 1) | (fogColor & 0x00007FFF));
        const unsigned fogA = (fog >> 18) & 63, fogR = fog & 63,
            fogG = (fog >> 6) & 63, fogB = (fog >> 12) & 63;
        const bool fogAlphaOnly = (disp3DCnt & BIT(6)) != 0;
        const int fogLayers = (disp3DCnt & BIT(4)) ? 2 : 1;
        const int fogControl = (disp3DCnt & 0x0F00) >> 8;
        const int fogShift = 10 - fogControl;
        const bool validFogStep = fogShift >= 0;
        const int fogStep = validFogStep ? (1 << fogShift) : 0;

        for (int layer = 0; layer < fogLayers; layer++) // Apply to the back layer as well if anti-aliased
        {
            for (int i = line * 256; i < (line + 1) * 256; i++)
            {
                if (attribBuffer[layer][i] & BIT(13)) // Fog bit
                {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                    if (finishProfileSampled)
                        detailProfile.fogPixels++;
#endif
                    // Determine the fog table index for the current pixel's
                    // depth. fogStep is a power of two, so reproduce signed
                    // division toward zero with shifts instead of R5900 DIV.
                    int32_t offset = ((depthBuffer[layer][i] / 0x200) - fogOffset);
                    int n;
                    if (validFogStep)
                        n = (offset >= 0)
                            ? (offset >> fogShift)
                            : -((-offset) >> fogShift);
                    else
                        n = (offset > 0) ? 31 : 0;

                    // Get the fog density from the table
                    uint8_t density;
                    if (n >= 31) // Maximum
                    {
                        density = fogTable[31];
                    }
                    else if (n < 0 || !validFogStep) // Minimum
                    {
                        density = fogTable[0];
                    }
                    else // Linear interpolation
                    {
                        // n is non-negative here, so the remainder is too.
                        const int m = offset - (n << fogShift);
                        const int numerator =
                            fogTable[n + 1] * m +
                            fogTable[n] * (fogStep - m);
                        density = static_cast<uint8_t>(numerator >> fogShift);
                    }

                    // Blend the fog with the pixel
                    const uint32_t pixel = framebuffer[layer][i];
                    const unsigned inverse = 128 - density;
                    uint8_t a = (fogA * density + ((pixel >> 18) & 0x3F) * inverse) / 128;
                    if (fogAlphaOnly) // Only alpha
                    {
                        framebuffer[layer][i] = (framebuffer[layer][i] & ~(0x3F << 18)) | (a << 18);
                    }
                    else
                    {
                        uint8_t r = (fogR * density + ((pixel >>  0) & 0x3F) * inverse) / 128;
                        uint8_t g = (fogG * density + ((pixel >>  6) & 0x3F) * inverse) / 128;
                        uint8_t b = (fogB * density + ((pixel >> 12) & 0x3F) * inverse) / 128;
                        framebuffer[layer][i] = BIT(26) | (a << 18) | (b << 12) | (g << 6) | r;
                    }
                }
            }
        }
    }

    // Perform anti-aliasing if enabled
    if (!skipEmptyEffects && (disp3DCnt & BIT(4)))
    {
        for (int i = line * 256; i < (line + 1) * 256; i++)
        {
            if (((attribBuffer[0][i] >> 15) & 0x3F) < 0x3F) // Edge not opaque
            {
                // Blend with the lower pixel, or simply set the alpha if the lower pixel has alpha 0
                if ((framebuffer[1][i] >> 18) & 0x3F)
                    framebuffer[0][i] = BIT(26) | interpolateColor(framebuffer[1][i], framebuffer[0][i], 0, ((attribBuffer[0][i] >> 15) & 0x3F), 0x3F);
                else
                    framebuffer[0][i] = (framebuffer[0][i] & ~0xFC0000) | ((attribBuffer[0][i] & 0x1F8000) << 3);
            }
        }
    }

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    if (finishProfileSampled)
        detailProfile.finishTicks +=
            static_cast<uint64_t>(clock() - finishTimingStart);
#endif
}

FORCE_INLINE uint8_t *Gpu3DRenderer::getTexture(uint32_t address)
{
    // Get a pointer to texture data
    if (address >= 0x80000u) return nullptr;
    uint8_t *slot = textureSlots[address >> 17];
    return slot ? &slot[address & 0x1FFFF] : nullptr;
}

FORCE_INLINE uint8_t *Gpu3DRenderer::getPalette(uint32_t address)
{
    // Get a pointer to palette data
    if (address >= 0x18000u) return nullptr;
    uint8_t *slot = paletteSlots[address >> 14];
    return slot ? &slot[address & 0x3FFF] : nullptr;
}

uint32_t Gpu3DRenderer::interpolateLinear(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2)
{
    if (x <= x1) return v1;
    if (x >= x2) return v2;

    // Linearly interpolate a new value between the min and max values
    if (v1 <= v2)
        return v1 + (v2 - v1) * (x - x1) / (x2 - x1);
    else
        return v2 + (v1 - v2) * (x2 - x) / (x2 - x1);
}

uint32_t Gpu3DRenderer::interpolateLinRev(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2)
{
    if (x <= x1) return v1;
    if (x >= x2) return v2;

    // Linearly interpolate a new value between the min and max values (reverse formula)
    if (v1 <= v2)
        return v2 - (v2 - v1) * (x2 - x) / (x2 - x1);
    else
        return v1 - (v1 - v2) * (x - x1) / (x2 - x1);
}

uint32_t Gpu3DRenderer::interpolateFill(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2, uint32_t w1, uint32_t w2)
{
    if (x <= x1) return v1;
    if (x >= x2) return v2;

    // Fall back to linear interpolation if the W values are equal and their lower bits are clear
    if (w1 == w2 && !(w1 & 0x007F))
        return interpolateLinear(v1, v2, x1, x, x2);

    // Calculate the interpolation factor with a precision of 8 bits for polygon fills
    uint32_t factor = ((w1 * (x - x1)) << 8) / (w2 * (x2 - x) + w1 * (x - x1));

    // Interpolate a new value between the min and max values
    if (v1 <= v2)
        return v1 + (((v2 - v1) * factor) >> 8);
    else
        return v2 + (((v1 - v2) * ((1 << 8) - factor)) >> 8);
}

uint32_t Gpu3DRenderer::interpolateEdge(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2, uint32_t w1, uint32_t w2)
{
    if (x <= x1) return v1;
    if (x >= x2) return v2;

    // Fall back to linear interpolation if the W values are equal and their lower bits are clear
    if (w1 == w2 && !(w1 & 0x00FE))
        return interpolateLinear(v1, v2, x1, x, x2);

    // Adjust the W values to be 15-bit so the calculation doesn't overflow
    uint32_t w1a = w1 >> 1;
    if ((w1 & 1) && !(w2 & 1)) w1a++;
    w1 >>= 1;
    w2 >>= 1;

    // Calculate the interpolation factor with a precision of 9 bits for polygon edges
    uint32_t factor = ((w1 * (x - x1)) << 9) / (w2 * (x2 - x) + w1a * (x - x1));

    // Interpolate a new value between the min and max values
    if (v1 <= v2)
        return v1 + (((v2 - v1) * factor) >> 9);
    else
        return v2 + (((v1 - v2) * ((1 << 9) - factor)) >> 9);
}

uint32_t Gpu3DRenderer::interpolateColor(uint32_t c1, uint32_t c2, uint32_t x1, uint32_t x, uint32_t x2)
{
    // All per-pixel 3D alpha/AA calls use the fixed 0..63 interval.
    if (x1 == 0 && x2 == 63)
        return gpu3dBlendColor63(c1, c2, x);
    // Apply linear interpolation separately on the RGB values
    uint32_t r = interpolateLinear((c1 >>  0) & 0x3F, (c2 >>  0) & 0x3F, x1, x, x2);
    uint32_t g = interpolateLinear((c1 >>  6) & 0x3F, (c2 >>  6) & 0x3F, x1, x, x2);
    uint32_t b = interpolateLinear((c1 >> 12) & 0x3F, (c2 >> 12) & 0x3F, x1, x, x2);
    uint32_t a = (((c1 >> 18) & 0x3F) > ((c2 >> 18) & 0x3F)) ? ((c1 >> 18) & 0x3F) : ((c2 >> 18) & 0x3F);
    return (a << 18) | (b << 12) | (g << 6) | r;
}

FORCE_INLINE uint32_t Gpu3DRenderer::readPaletteColor(_Polygon *polygon,
    uint8_t *basePalette, unsigned index, unsigned colorIndex, unsigned alpha,
    bool maskBit15, bool profileSampled, PaletteCache *cache)
{
    uint32_t color;
    if (cache && cache->lookup(index, color))
    {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (profileSampled) detailProfile.paletteCacheHits++;
#endif
        return color;
    }
    const unsigned offset = colorIndex * 2u;
    const uint8_t *data = ((polygon->paletteAddr & 0x3FFFu) + offset < 0x4000u)
        ? basePalette + offset : getPalette(polygon->paletteAddr + offset);
    if (!data) return 0;
    uint32_t raw = gpu3dLoad16(data, 0);
    if (maskBit15) raw &= 0x7FFFu;
    color = rgba5ToRgba6((alpha << 15) | raw);
    if (cache) cache->store(index, color);
    return color;
}

uint32_t Gpu3DRenderer::readTexture(_Polygon *polygon, int s, int t,
    uint8_t *basePalette, uint8_t sizeShiftS, bool profileSampled, PaletteCache *cache)
{
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    if (profileSampled)
    {
        detailProfile.textureSamples++;
        detailProfile.textureFormat[polygon->textureFmt & 7u]++;
    }
#endif
    const uint32_t us = gpu3dTextureCoord(s, polygon->sizeS, polygon->repeatS, polygon->flipS);
    const uint32_t ut = gpu3dTextureCoord(t, polygon->sizeT, polygon->repeatT, polygon->flipT);

    auto paletteColor = [&](unsigned index, unsigned colorIndex, unsigned alpha, bool maskBit15)
    {
        return readPaletteColor(polygon, basePalette, index, colorIndex, alpha,
            maskBit15, profileSampled, cache);
    };

    // Decode a texel
    switch (polygon->textureFmt)
    {
        case 1: // A3I5 translucent
        {
            // Get the 8-bit palette index
            uint32_t address = polygon->textureAddr + ((ut << sizeShiftS) + us);
            uint8_t *data = getTexture(address);
            if (!data) return 0;
            uint8_t index = *data;

            // Get the palette
            uint8_t *palette = basePalette;
            if (!palette) return 0;

            // Return the palette color
            uint8_t alpha = (index >> 5) * 4 + (index >> 5) / 2;
            return paletteColor(index, index & 0x1F, alpha, true);
        }

        case 2: // 4-color palette
        {
            // Get the 2-bit palette index
            uint32_t address = polygon->textureAddr + (((ut << sizeShiftS) + us) >> 2);
            uint8_t *data = getTexture(address);
            if (!data) return 0;
            uint8_t index = (*data >> ((us & 3u) << 1)) & 0x03;

            // Return a transparent pixel if enabled
            if (polygon->transparent0 && index == 0)
                return 0;

            // Get the palette
            uint8_t *palette = basePalette;
            if (!palette) return 0;

            // Return the palette color
            return paletteColor(index, index, 31, false);
        }

        case 3: // 16-color palette
        {
            // Get the 4-bit palette index
            uint32_t address = polygon->textureAddr + (((ut << sizeShiftS) + us) >> 1);
            uint8_t *data = getTexture(address);
            if (!data) return 0;
            uint8_t index = (*data >> ((us & 1u) << 2)) & 0x0F;

            // Return a transparent pixel if enabled
            if (polygon->transparent0 && index == 0)
                return 0;

            // Get the palette
            uint8_t *palette = basePalette;
            if (!palette) return 0;

            // Return the palette color
            return paletteColor(index, index, 31, false);
        }

        case 4: // 256-color palette
        {
            // Get the 8-bit palette index
            uint32_t address = polygon->textureAddr + ((ut << sizeShiftS) + us);
            uint8_t *data = getTexture(address);
            if (!data) return 0;
            uint8_t index = *data;

            // Return a transparent pixel if enabled
            if (polygon->transparent0 && index == 0)
                return 0;

            // Get the palette
            uint8_t *palette = basePalette;
            if (!palette) return 0;

            // Return the palette color
            return paletteColor(index, index, 31, false);
        }

        case 5: // 4x4 compressed
        {
            // Get the 2-bit palette index
            uint32_t tile = (ut >> 2) * (1u << (sizeShiftS - 2)) + (us >> 2);
            uint32_t address = polygon->textureAddr + (tile * 4 + (ut & 3u));
            uint8_t *data = getTexture(address);
            if (!data) return 0;
            uint8_t index = (*data >> ((us & 3u) << 1)) & 0x03;

            // Get the palette, using the base for the tile stored in slot 1
            address = 0x20000 + ((polygon->textureAddr & 0x1FFFFu) >> 1) + (((polygon->textureAddr >> 17) == 2) ? 0x10000 : 0);
            const uint8_t *info = getTexture(address + tile * 2u);
            if (!info) return 0;
            uint16_t palBase = gpu3dLoad16(info, 0);
            const uint32_t paletteAddress = polygon->paletteAddr + (palBase & 0x3FFFu) * 4u;
            uint8_t *palette = getPalette(paletteAddress);
            if (!palette) return 0;
            auto compressedColor = [&](unsigned i) -> uint32_t {
                const unsigned offset = i * 2u;
                const uint8_t *data = ((paletteAddress & 0x3FFFu) + offset < 0x4000u)
                    ? palette + offset : getPalette(paletteAddress + offset);
                return data ? rgba5ToRgba6((0x1Fu << 15) | gpu3dLoad16(data, 0)) : 0u;
            };

            // Return the palette color or a transparent or interpolated color based on the mode
            switch ((palBase & 0xC000) >> 14) // Interpolation mode
            {
                case 0:
                {
                    if (index == 3) return 0;
                    return compressedColor(index);
                }

                case 1:
                {
                    switch (index)
                    {
                        case 2:
                        {
                            uint32_t c1 = compressedColor(0);
                            uint32_t c2 = compressedColor(1);
                            return interpolateColor(c1, c2, 0, 1, 2);
                        }

                        case 3:
                        {
                            return 0;
                        }

                        default:
                        {
                            return compressedColor(index);
                        }
                    }
                }

                case 2:
                {
                    return compressedColor(index);
                }

                case 3:
                {
                    switch (index)
                    {
                        case 2:
                        {
                            uint32_t c1 = compressedColor(0);
                            uint32_t c2 = compressedColor(1);
                            return interpolateColor(c1, c2, 0, 3, 8);
                        }

                        case 3:
                        {
                            uint32_t c1 = compressedColor(0);
                            uint32_t c2 = compressedColor(1);
                            return interpolateColor(c1, c2, 0, 5, 8);
                        }

                        default:
                        {
                            return compressedColor(index);
                        }
                    }
                }
            }
        }

        case 6: // A5I3 translucent
        {
            // Get the 8-bit palette index
            uint32_t address = polygon->textureAddr + ((ut << sizeShiftS) + us);
            uint8_t *data = getTexture(address);
            if (!data) return 0;
            uint8_t index = *data;

            // Get the palette
            uint8_t *palette = basePalette;
            if (!palette) return 0;

            // Return the palette color
            uint8_t alpha = index >> 3;
            return paletteColor(index, index & 7u, alpha, true);
        }

        default: // Direct color
        {
            // Get the color data
            uint8_t *data = getTexture(polygon->textureAddr + ((ut << sizeShiftS) + us) * 2u);
            if (!data) return 0;

            // Both bytes of an aligned texel belong to the resolved slot.
            uint16_t color = gpu3dLoad16(data, 0);
            uint8_t alpha = (color & BIT(15)) ? 0x1F : 0;
            return rgba5ToRgba6((alpha << 15) | color);
        }
    }
}

void Gpu3DRenderer::drawPolygon(int line, int polygonIndex, PaletteCache &paletteCache)
{
    _Polygon *polygon = &core->gpu3D.getPolygons()[polygonIndex];
#ifdef NOODS_PS2_PORTABLE_TEST
    const bool fastRasterizer = !referenceRasterizer;
#else
    constexpr bool fastRasterizer = true;
#endif

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    bool profileSampled = false;
    if (profileEnabled && activeThreads == 0)
    {
        detailProfile.polygonCalls++;
        const bool translucent =
            polygon->alpha < 0x3F || polygon->textureFmt == 1 ||
            polygon->textureFmt == 6;
        if (translucent)
            detailProfile.translucentCalls++;
        else
            detailProfile.solidCalls++;

        profileSampled = profileSample64(detailSampleState, 0x830u);
        if (profileSampled)
            detailProfile.polygonSamples++;
    }
#else
    const bool profileSampled = false;
#endif

    const uint8_t textureSizeShiftS = fastRasterizer
        ? polygonTextureShift[polygonIndex] : (polygon->sizeS > 0
            ? static_cast<uint8_t>(__builtin_ctz(static_cast<unsigned>(polygon->sizeS))) : 0);

    // Formats 1/2/3/4/6 use one fixed palette base for the whole polygon.
    // Resolve it once instead of indexing the palette-slot table for every
    // texel. A missing mapping makes the same formats fully transparent, so
    // the polygon can return immediately.
    uint8_t *basePalette = nullptr;
    if (polygon->textureFmt == 1 || polygon->textureFmt == 2 ||
        polygon->textureFmt == 3 || polygon->textureFmt == 4 ||
        polygon->textureFmt == 6)
    {
        basePalette = getPalette(polygon->paletteAddr);
        if (!basePalette)
            return;
    }

    // Get the polygon vertices
    Vertex *vertices[10];
    for (int i = 0; i < polygon->size; i++)
        vertices[i] = &polygon->vertices[i];

    // Unclipped quad strip polygons have their vertices crossed, so uncross them
    if (polygon->crossed)
        SWAP(vertices[2], vertices[3]);

    // Find the starting (top) vertex
    int start = fastRasterizer ? polygonStartVertex[polygonIndex] : 0;
    if (!fastRasterizer)
        for (int i = 0; i < polygon->size; i++)
            if (vertices[start]->y > vertices[i]->y) start = i;

    // Set the starting edges. Avoid variable modulo in this per-polygon,
    // per-scanline walk; polygon size is tiny and explicit wrap is exact.
    int nextVertex = start + 1;
    if (nextVertex >= polygon->size) nextVertex = 0;
    int prevVertex = start - 1;
    if (prevVertex < 0) prevVertex = polygon->size - 1;
    int v[4] = { start, nextVertex, start, prevVertex };

    // Follow the vertices forwards to the first intersecting edge
    while (vertices[v[1]]->y <= line)
    {
        v[0] = v[1];
        v[1]++;
        if (v[1] >= polygon->size) v[1] = 0;
        if (v[0] == start) break; // Full loop, no intersection
    }

    // Follow the vertices backwards to the first intersecting edge
    while (vertices[v[3]]->y <= line)
    {
        v[2] = v[3];
        v[3]--;
        if (v[3] < 0) v[3] = polygon->size - 1;
        if (v[2] == start) break; // Full loop, no intersection
    }

    // Swap the edges depending on polygon orientation
    if (polygon->clockwise)
    {
        SWAP(v[0], v[2]);
        SWAP(v[1], v[3]);
    }

    // Rearrange the vertices so the lower Y values come first
    if (vertices[v[0]]->y > vertices[v[1]]->y) SWAP(v[0], v[1]);
    if (vertices[v[2]]->y > vertices[v[3]]->y) SWAP(v[2], v[3]);

    uint32_t x1, x2, x3, x4;
    uint32_t x1a = 0x3F, x2a = 0x3F, x3a = 0x3F, x4a = 0x3F;

    // Calculate the left edge bounds
    if (vertices[v[0]]->y == vertices[v[1]]->y) // Horizontal
    {
        x1 = vertices[v[0]]->x;
        x2 = vertices[v[1]]->x;

        // Rearrange the vertices so the lower X values come first
        if (vertices[v[0]]->x > vertices[v[1]]->x)
        {
            SWAP(v[0], v[1]);
            SWAP(x1, x2);
        }
    }
    else if (abs(vertices[v[1]]->x - vertices[v[0]]->x) > vertices[v[1]]->y - vertices[v[0]]->y) // X-major
    {
        // Interpolate with an extra bit of precision so the result can be rounded
        x1 = interpolateLinear(vertices[v[0]]->x << 1, vertices[v[1]]->x << 1, vertices[v[0]]->y, line,     vertices[v[1]]->y) + 1;
        x2 = interpolateLinear(vertices[v[0]]->x << 1, vertices[v[1]]->x << 1, vertices[v[0]]->y, line + 1, vertices[v[1]]->y) + 1;

        bool negative = (vertices[v[0]]->x > vertices[v[1]]->x);

        // Rearrange the vertices so the lower X values come first
        if (negative)
        {
            SWAP(v[0], v[1]);
            SWAP(x1, x2);
        }

        // Calculate the edge alpha values if anti-aliasing is enabled
        if (disp3DCnt & BIT(4))
        {
            x1a = interpolateLinear(vertices[v[0]]->y << 6, vertices[v[1]]->y << 6, vertices[v[0]]->x << 1, x1,     vertices[v[1]]->x << 1) & 0x3F;
            x2a = interpolateLinear(vertices[v[0]]->y << 6, vertices[v[1]]->y << 6, vertices[v[0]]->x << 1, x2 - 2, vertices[v[1]]->x << 1) & 0x3F;

            if (negative)
            {
                x1a = 0x3F - x1a;
                x2a = 0x3F - x2a;
            }
        }

        x1 >>= 1;
        x2 >>= 1;
    }
    else // Y-major
    {
        // Interpolate with extra precision for edge alpha calculation
        // Note that negative Y-major edges seem to be interpolated in reverse from positive ones
        if (vertices[v[0]]->x > vertices[v[1]]->x)
            x1 = interpolateLinRev(vertices[v[0]]->x << 6, vertices[v[1]]->x << 6, vertices[v[0]]->y, line, vertices[v[1]]->y) - 1;
        else
            x1 = interpolateLinear(vertices[v[0]]->x << 6, vertices[v[1]]->x << 6, vertices[v[0]]->y, line, vertices[v[1]]->y);

        // Set the edge alpha values if anti-aliasing is enabled
        if (disp3DCnt & BIT(4))
        {
            if (abs(vertices[v[1]]->x - vertices[v[0]]->x) == vertices[v[1]]->y - vertices[v[0]]->y)
                x2a = x1a = 0x20;
            else
                x2a = x1a = 0x3F - (x1 & 0x3F);
        }

        x2 = x1 >>= 6;
    }

    // Calculate the right edge bounds
    if (vertices[v[2]]->y == vertices[v[3]]->y) // Horizontal
    {
        x3 = vertices[v[2]]->x;
        x4 = vertices[v[3]]->x;

        // Rearrange the vertices so the lower X values come first
        if (vertices[v[2]]->x > vertices[v[3]]->x)
        {
            SWAP(v[2], v[3]);
            SWAP(x3, x4);
        }
    }
    else if (vertices[v[2]]->x == vertices[v[3]]->x) // Vertical
    {
        // Unless a line polygon, vertical right edges have their X reduced by 1
        x3 = vertices[v[2]]->x;
        if ((vertices[v[0]]->x != vertices[v[1]]->x || vertices[v[0]]->x != vertices[v[2]]->x) && x3 > 0) x3--;
        x4 = x3;
    }
    else if (abs(vertices[v[3]]->x - vertices[v[2]]->x) > vertices[v[3]]->y - vertices[v[2]]->y) // X-major
    {
        // Interpolate with an extra bit of precision so the result can be rounded
        x3 = interpolateLinear(vertices[v[2]]->x << 1, vertices[v[3]]->x << 1, vertices[v[2]]->y, line,     vertices[v[3]]->y) + 1;
        x4 = interpolateLinear(vertices[v[2]]->x << 1, vertices[v[3]]->x << 1, vertices[v[2]]->y, line + 1, vertices[v[3]]->y) + 1;

        bool negative = (vertices[v[2]]->x > vertices[v[3]]->x);

        // Rearrange the vertices so the lower X values come first
        if (negative)
        {
            SWAP(v[2], v[3]);
            SWAP(x3, x4);
        }

        // Calculate the edge alpha values if anti-aliasing is enabled
        if (disp3DCnt & BIT(4))
        {
            x3a = interpolateLinear(vertices[v[2]]->y << 6, vertices[v[3]]->y << 6, vertices[v[2]]->x << 1, x3,     vertices[v[3]]->x << 1) & 0x3F;
            x4a = interpolateLinear(vertices[v[2]]->y << 6, vertices[v[3]]->y << 6, vertices[v[2]]->x << 1, x4 - 2, vertices[v[3]]->x << 1) & 0x3F;

            if (!negative)
            {
                x3a = 0x3F - x3a;
                x4a = 0x3F - x4a;
            }
        }

        x3 >>= 1;
        x4 >>= 1;
    }
    else // Y-major
    {
        // Interpolate with extra precision for edge alpha calculation
        // Note that negative Y-major edges seem to be interpolated in reverse from positive ones
        if (vertices[v[2]]->x > vertices[v[3]]->x)
            x3 = interpolateLinRev(vertices[v[2]]->x << 6, vertices[v[3]]->x << 6, vertices[v[2]]->y, line, vertices[v[3]]->y) - 1;
        else
            x3 = interpolateLinear(vertices[v[2]]->x << 6, vertices[v[3]]->x << 6, vertices[v[2]]->y, line, vertices[v[3]]->y);

        // Set the edge alpha values if anti-aliasing is enabled
        if (disp3DCnt & BIT(4))
        {
            if (abs(vertices[v[3]]->x - vertices[v[2]]->x) == vertices[v[3]]->y - vertices[v[2]]->y)
                x4a = x3a = 0x20;
            else
                x4a = x3a = x3 & 0x3F;
        }

        x4 = x3 >>= 6;
    }

    // Reduce the bounds so they don't overlap
    if (x2 > x1) x2--;
    if (x4 > x3) x4--;

    // Handle crossed edges; these become "dotted" if their orientation is wrong
    if (x2 > x3) { x2 = x3;                                     }
    if (x1 > x2) { x2 = x1; x1a = 0x3F - x1a; x2a = 0x3F - x2a; }
    if (x2 > x3) { x3 = x2;                                     }
    if (x3 > x4) { x3 = x4; x3a = 0x3F - x3a; x4a = 0x3F - x4a; }

    // Swap the edges so the leftmost one comes first
    if (x1 > x4)
    {
        SWAP(v[0], v[2]);
        SWAP(v[1], v[3]);
        SWAP(x1, x3);
        SWAP(x2, x4);
        SWAP(x1a, x3a);
        SWAP(x2a, x4a);
    }

    uint32_t lx1, lx, lx2;
    uint32_t rx1, rx, rx2;
    bool hideLeft, hideRight;

    // Choose between X and Y coordinates for interpolation on the left (whichever is more precise)
    if (abs(vertices[v[1]]->x - vertices[v[0]]->x) > abs(vertices[v[1]]->y - vertices[v[0]]->y)) // X-major
    {
        lx1 = vertices[v[0]]->x;
        lx = x1;
        lx2 = vertices[v[1]]->x;
        hideLeft = (vertices[v[0]]->y < vertices[v[1]]->y);
    }
    else // Y-major
    {
        lx1 = vertices[v[0]]->y;
        lx = line;
        lx2 = vertices[v[1]]->y;
        hideLeft = false;
    }

    // Choose between X and Y coordinates for interpolation on the right (whichever is more precise)
    if (abs(vertices[v[3]]->x - vertices[v[2]]->x) > abs(vertices[v[3]]->y - vertices[v[2]]->y)) // X-major
    {
        rx1 = vertices[v[2]]->x;
        rx = x4;
        rx2 = vertices[v[3]]->x;
        hideRight = (vertices[v[2]]->y > vertices[v[3]]->y);
    }
    else // Y-major
    {
        rx1 = vertices[v[2]]->y;
        rx = line;
        rx2 = vertices[v[3]]->y;
        hideRight = (vertices[v[2]]->x != vertices[v[3]]->x);
    }

    // Apply W-shift to reduce (or expand) W values to 16 bits
    uint32_t ws[4];
    if (polygon->wShift >= 0)
    {
        for (int i = 0; i < 4; i++)
            ws[i] = vertices[v[i]]->w >> polygon->wShift;
    }
    else
    {
        for (int i = 0; i < 4; i++)
            ws[i] = vertices[v[i]]->w << -polygon->wShift;
    }

    // Calculate the Z values of the polygon edges on the current line
    uint32_t z1 = interpolateLinear(vertices[v[0]]->z, vertices[v[1]]->z, lx1, lx, lx2);
    uint32_t z2 = interpolateLinear(vertices[v[2]]->z, vertices[v[3]]->z, rx1, rx, rx2);

    // All edge attributes use the same perspective factor for a given side
    // of the polygon. Build one exact interpolator per edge so W, RGB and ST
    // share that division instead of recomputing it six times.
    struct EdgeInterpolationState
    {
        uint32_t xStart, xPos, xEnd;
        uint32_t factor;
        bool atStart, atEnd, linear;
    };

    auto makeEdgeInterpolator = [&](uint32_t xStart, uint32_t xPos,
        uint32_t xEnd, uint32_t weight1, uint32_t weight2)
        -> EdgeInterpolationState
    {
        EdgeInterpolationState state = {};
        state.xStart = xStart;
        state.xPos = xPos;
        state.xEnd = xEnd;
        state.atStart = xPos <= xStart;
        state.atEnd = xPos >= xEnd;
        state.linear = (weight1 == weight2 && !(weight1 & 0x00FE));

        if (!state.atStart && !state.atEnd && !state.linear)
        {
            uint32_t weight1a = weight1 >> 1;
            if ((weight1 & 1) && !(weight2 & 1))
                weight1a++;
            uint32_t half1 = weight1 >> 1;
            uint32_t half2 = weight2 >> 1;
            uint32_t left = half1 * (xPos - xStart);
            uint32_t right = half2 * (xEnd - xPos);
            state.factor = (left << 9) /
                (right + weight1a * (xPos - xStart));
        }

        return state;
    };

    const EdgeInterpolationState leftEdge = makeEdgeInterpolator(
        lx1, lx, lx2, ws[0], ws[1]);
    const EdgeInterpolationState rightEdge = makeEdgeInterpolator(
        rx1, rx, rx2, ws[2], ws[3]);

    auto interpolateEdgeValue = [&](const EdgeInterpolationState &edge,
        uint32_t v1, uint32_t v2) -> uint32_t
    {
        if (edge.atStart) return v1;
        if (edge.atEnd) return v2;
        if (edge.linear)
            return interpolateLinear(v1, v2,
                edge.xStart, edge.xPos, edge.xEnd);

        if (v1 <= v2)
            return v1 + (((v2 - v1) * edge.factor) >> 9);
        return v2 + (((v1 - v2) * (0x200u - edge.factor)) >> 9);
    };

    // Calculate the W values of the polygon edges on the current line
    uint32_t w1 = interpolateEdgeValue(leftEdge, ws[0], ws[1]);
    uint32_t w2 = interpolateEdgeValue(rightEdge, ws[2], ws[3]);

    // Interpolate the vertex color of the polygon edges on the current line
    // The color values are expanded to 9 bits during interpolation for extra precision
    uint32_t r1 = interpolateEdgeValue(leftEdge,
        ((vertices[v[0]]->color >> 0) & 0x3F) << 3,
        ((vertices[v[1]]->color >> 0) & 0x3F) << 3);
    uint32_t g1 = interpolateEdgeValue(leftEdge,
        ((vertices[v[0]]->color >> 6) & 0x3F) << 3,
        ((vertices[v[1]]->color >> 6) & 0x3F) << 3);
    uint32_t b1 = interpolateEdgeValue(leftEdge,
        ((vertices[v[0]]->color >> 12) & 0x3F) << 3,
        ((vertices[v[1]]->color >> 12) & 0x3F) << 3);
    uint32_t r2 = interpolateEdgeValue(rightEdge,
        ((vertices[v[2]]->color >> 0) & 0x3F) << 3,
        ((vertices[v[3]]->color >> 0) & 0x3F) << 3);
    uint32_t g2 = interpolateEdgeValue(rightEdge,
        ((vertices[v[2]]->color >> 6) & 0x3F) << 3,
        ((vertices[v[3]]->color >> 6) & 0x3F) << 3);
    uint32_t b2 = interpolateEdgeValue(rightEdge,
        ((vertices[v[2]]->color >> 12) & 0x3F) << 3,
        ((vertices[v[3]]->color >> 12) & 0x3F) << 3);

    // Interpolate the texture coordinates of the polygon edges on the current line
    // Interpolation is unsigned, so temporarily convert the signed values to unsigned
    int32_t s1 = 0, t1 = 0, s2 = 0, t2 = 0;
    if (!fastRasterizer || polygon->textureFmt)
    {
        s1 = static_cast<int32_t>(interpolateEdgeValue(leftEdge,
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[0]]->s) + 0xFFFF),
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[1]]->s) + 0xFFFF))) - 0xFFFF;
        t1 = static_cast<int32_t>(interpolateEdgeValue(leftEdge,
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[0]]->t) + 0xFFFF),
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[1]]->t) + 0xFFFF))) - 0xFFFF;
        s2 = static_cast<int32_t>(interpolateEdgeValue(rightEdge,
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[2]]->s) + 0xFFFF),
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[3]]->s) + 0xFFFF))) - 0xFFFF;
        t2 = static_cast<int32_t>(interpolateEdgeValue(rightEdge,
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[2]]->t) + 0xFFFF),
            static_cast<uint32_t>(static_cast<int32_t>(vertices[v[3]]->t) + 0xFFFF))) - 0xFFFF;
    }

    // Keep track of shadow mask polygons
    if (polygon->mode == 3 && polygon->id == 0) // Shadow mask polygon
    {
        // Clear the stencil buffer at the start of a shadow mask polygon group
        if (!stencilClear[line])
        {
            memset(&stencilBuffer[line * 256], 0, 256 * sizeof(uint8_t));
            stencilClear[line] = true;
        }
    }
    else
    {
        // End a shadow mask polygon group
        stencilClear[line] = false;
    }

    // Increment the right bound not only for drawing, but for interpolation across the scanline as well
    // This seems to give results accurate to hardware
    uint32_t x1e = x1, x4e = ++x4;

    // Set special bounds that hide some edges for opaque pixels with no edge effects
    if (polygon->alpha != 0 && !(disp3DCnt & (BIT(4) | BIT(5))))
    {
        if (hideLeft)  x1e = x2 + 1;
        if (hideRight) x4e = x3;
        if (!(hideLeft && hideRight) && x4e <= x1e)
            x4e = x1e + 1;
    }

    // Because edge traversal doesn't consider equal values to be intersecting, it skips horizontal edges
    // Instead, simply consider the entire span across the top and bottom of a polygon to be an edge
    bool horizontal = (line == polygonTop[polygonIndex] || line == polygonBot[polygonIndex] - 1);

    // interpolateFill() uses the same perspective factor for every
    // attribute at a given X. Compute that expensive division once per pixel
    // and reuse it for W/color/texture coordinates. Preserve the old linear
    // path verbatim because its per-channel integer rounding is observable.
    const bool linearFill = (w1 == w2 && !(w1 & 0x007F));
    const uint32_t fillSpan = x4 - x1;

    // RGB/ST only use linear interpolation for equal W. Avoid constructing
    // five quotient/remainder steppers that perspective polygons never use.
    const uint32_t attributeSpan = linearFill ? fillSpan : 0;
    const uint32_t textureSpan = fastRasterizer &&
        (!polygon->textureFmt || (s1 == s2 && t1 == t2)) ? 0 : attributeSpan;
    Gpu3DLinearStepper linearR(r1, r2, attributeSpan);
    Gpu3DLinearStepper linearG(g1, g2, attributeSpan);
    Gpu3DLinearStepper linearB(b1, b2, attributeSpan);
    Gpu3DLinearStepper linearS(
        static_cast<uint32_t>(s1 + 0xFFFF),
        static_cast<uint32_t>(s2 + 0xFFFF), textureSpan);
    Gpu3DLinearStepper linearT(
        static_cast<uint32_t>(t1 + 0xFFFF),
        static_cast<uint32_t>(t2 + 0xFFFF), textureSpan);
    // Z is screen-linear even when RGB/ST use perspective correction. Keep
    // the wrapped-product fallback: exact incremental arithmetic would change
    // the original result when its uint32_t multiplication overflows.
    const bool linearZExact = !polygon->wBuffer &&
        Gpu3DLinearStepper::matchesWrappedUint32Formula(z1, z2, fillSpan);
    Gpu3DLinearStepper linearZ(z1, z2, linearZExact ? fillSpan : 0);
    uint32_t linearX = x1, colorX = x1, textureX = x1;
    auto advanceColorTo = [&](uint32_t x)
    {
        if (linearFill && x > colorX)
        {
            const uint32_t count = x - colorX;
            linearR.advanceBy(count); linearG.advanceBy(count); linearB.advanceBy(count);
            colorX = x;
        }
    };
    auto advanceTextureTo = [&](uint32_t x)
    {
        if (textureSpan && x > textureX)
        {
            const uint32_t count = x - textureX;
            linearS.advanceBy(count); linearT.advanceBy(count);
            textureX = x;
        }
    };

    // Hidden edges cannot write for non-shadow solid/unblended surfaces.
    // Clip the span before performing depth/texture work; wireframes and
    // potentially translucent textured edges still use their original loop.
    const bool trimHidden = fastRasterizer && polygon->mode != 3 &&
        polygon->alpha != 0 && (!(disp3DCnt & BIT(3)) ||
            (polygon->alpha == 63 && polygon->textureFmt == 0));
    const uint32_t beginX = trimHidden ? std::max(x1, x1e) : x1;
    const uint32_t endX = std::min<uint32_t>(256u,
        trimHidden ? std::min(x4, x4e) : x4);
    const bool flatColor = fastRasterizer && r1 == r2 && g1 == g2 && b1 == b2;
    const uint32_t alphaBits = (polygon->alpha ? polygon->alpha : 63) << 18;
    const uint32_t baseColor = alphaBits | ((b1 >> 3) << 12) | ((g1 >> 3) << 6) | (r1 >> 3);
    // Cache just the preceding texel, scoped to this polygon/scanline.
    // A magnified texture often samples the same coordinate repeatedly.
    // The CPU cannot modify VRAM during a synchronous draw; disable this
    // reuse on the threaded path.
    const bool reuseTexel = fastRasterizer && activeThreads == 0;
    bool texelValid = false;
    int lastS = 0, lastT = 0;
    uint32_t lastTexel = 0;
    if (reuseTexel && basePalette)
        paletteCache.begin(polygon->paletteAddr, polygon->textureFmt);
    // Resolve the VRAM bank once for uncompressed textures that fit
    // entirely inside it. Compressed formats and cross-bank textures
    // retain the original per-access mapping and palette fallback.
    const unsigned textureFormat=polygon->textureFmt;
    const unsigned texels=uint32_t(polygon->sizeS)*polygon->sizeT;
    const unsigned textureBytes=textureFormat==2 ? texels/4u :
        textureFormat==3 ? texels/2u : textureFormat==7 ? texels*2u : texels;
    const bool directColor=textureFormat==7;
    const uint8_t *directTexture = reuseTexel && textureFormat && textureFormat<=7 &&
        textureFormat!=5 && (directColor ? !(polygon->textureAddr&1u) : basePalette!=nullptr) &&
        polygon->sizeS>=8 && polygon->sizeT>=8 &&
        polygon->sizeS<=1024 && polygon->sizeT<=1024 &&
        (1u<<textureSizeShiftS)==polygon->sizeS &&
        !(polygon->sizeT&(polygon->sizeT-1u)) &&
        textureBytes<=0x20000u-(polygon->textureAddr&0x1FFFFu)
        ? getTexture(polygon->textureAddr) : nullptr;
    // Opaque 4bpp modulation with flat lighting and linear ST needs neither
    // the generic shader nor the second AA layer. Keep the exact depth and
    // coordinate steppers; all other polygon types retain the general path.
    if (directTexture && textureFormat == 3 && flatColor && linearFill &&
        polygon->alpha == 63 && polygon->mode == 0 && !(disp3DCnt & BIT(4)) &&
        !polygon->depthTestEqual && (polygon->wBuffer || linearZExact) &&
        (polygon->paletteAddr & 0x3FFFu) <= 0x4000u - 32u)
    {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (profileEnabled) detailProfile.indexedCandidates++;
#endif
        const uint32_t startX = std::max(beginX, x1e);
        const uint32_t stopX = std::min(endX, x4e);
        if (startX >= stopX) return;
        linearS.advanceBy(startX - x1);
        linearT.advanceBy(startX - x1);
        linearZ.advanceBy(startX - x1);
        int32_t wDepth = static_cast<int32_t>(w1);
        if (polygon->wBuffer)
        {
            if (polygon->wShift > 0) wDepth <<= polygon->wShift;
            else if (polygon->wShift < 0) wDepth >>= -polygon->wShift;
        }
        uint32_t shaded[16];
        unsigned valid = 0;
        uint32_t *const colorLine = framebuffer[0] + line * 256;
        int32_t *const depthLine = depthBuffer[0] + line * 256;
        uint32_t *const attribLine = attribBuffer[0] + line * 256;
        const uint32_t attribBase = (63u << 15) | (polygon->fog << 13) | polygon->id;
        const unsigned red = (baseColor & 63u) + 1;
        const unsigned green = ((baseColor >> 6) & 63u) + 1;
        const unsigned blue = ((baseColor >> 12) & 63u) + 1;
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (profileEnabled)
        {
            detailProfile.indexedSpanCalls++;
            detailProfile.indexedSpanPixels += stopX - startX;
        }
#endif
        for (uint32_t x = startX; x < stopX;
            ++x, linearS.advance(), linearT.advance(), linearZ.advance())
        {
            const int32_t depth = polygon->wBuffer ? wDepth :
                static_cast<int32_t>(linearZ.current());
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled)
            {
                detailProfile.sampledPixels++;
                detailProfile.linearPixels++;
                detailProfile.depthTests++;
            }
#endif
            if (depthLine[x] <= depth)
            {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled) detailProfile.depthFailBoth++;
#endif
                continue;
            }
            const int s = static_cast<int>(linearS.current()) - 0xFFFF;
            const int t = static_cast<int>(linearT.current()) - 0xFFFF;
            const unsigned us = gpu3dTextureCoord(s >> 4, polygon->sizeS, polygon->repeatS, polygon->flipS);
            const unsigned ut = gpu3dTextureCoord(t >> 4, polygon->sizeT, polygon->repeatT, polygon->flipT);
            const unsigned offset = (ut << textureSizeShiftS) + us;
            const unsigned index = (directTexture[offset >> 1] >> ((us & 1u) * 4u)) & 15u;
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled)
            {
                detailProfile.textureSamples++;
                detailProfile.textureFormat[3]++;
            }
#endif
            if (!index && polygon->transparent0)
            {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled) detailProfile.alphaRejects++;
#endif
                continue;
            }
            if (!(valid & (1u << index)))
            {
                const uint32_t texel = rgba5ToRgba6((31u << 15) | gpu3dLoad16(basePalette, index * 2u));
                const unsigned r = (((texel & 63u) + 1) * red - 1) >> 6;
                const unsigned g = ((((texel >> 6) & 63u) + 1) * green - 1) >> 6;
                const unsigned b = ((((texel >> 12) & 63u) + 1) * blue - 1) >> 6;
                shaded[index] = BIT(26) | (63u << 18) | (b << 12) | (g << 6) | r;
                valid |= 1u << index;
            }
            const bool edge = x <= x2 || x >= x3 || horizontal;
            colorLine[x] = shaded[index];
            depthLine[x] = depth;
            attribLine[x] = (attribLine[x] & 0x0FC0) | attribBase | (edge << 14);
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled)
            {
                detailProfile.opaqueWrites++;
                if (edge) detailProfile.edgePixels++;
            }
#endif
        }
        return;
    }
    // Other indexed opaque spans can use a direct palette-index shader
    // cache while preserving the AA and equal-depth rules. Keep the
    // previously qualified no-AA 4bpp loop intact below.
    const bool indexedTexture = textureFormat >= 2 && textureFormat <= 4;
    const unsigned paletteBytes = textureFormat == 2 ? 8 :
        textureFormat == 3 ? 32 : 512;
    const bool indexedPaletteFits =
        (polygon->paletteAddr & 0x3FFFu) <= 0x4000u - paletteBytes;
    const bool perspectiveSafe = linearFill ||
        Gpu3DPerspectiveStepper::eligible(w1, w2, fillSpan);
    const bool indexedEligible = indexedTexture && directTexture &&
        indexedPaletteFits && flatColor && perspectiveSafe && polygon->alpha == 63 &&
        polygon->mode < 3 && (polygon->wBuffer || linearZExact);
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    if (profileEnabled && reuseTexel && indexedTexture)
    {
        // Exclusive first rejection reason, recorded once per polygon span.
        detailProfile.indexedCandidates++;
        if (!directTexture) detailProfile.indexedRejectMapping++;
        else if (!indexedPaletteFits) detailProfile.indexedRejectPalette++;
        else if (polygon->alpha != 63 || polygon->mode >= 3) detailProfile.indexedRejectMode++;
        else if (!flatColor) detailProfile.indexedRejectColor++;
        else if (!perspectiveSafe) detailProfile.indexedRejectPerspective++;
        else if (!polygon->wBuffer && !linearZExact) detailProfile.indexedRejectDepth++;
    }
#endif
    if (indexedEligible
#ifdef NOODS_PS2_PORTABLE_TEST
        && extendedIndexedRasterizer
#endif
    )
    {
        // Select interpolation at span granularity. Force inlining of the
        // two constant call sites so the EE compiler can remove the unused
        // stepper, conditional depth/coordinate calculation and profile branch
        // from each pixel loop, without duplicating the shared shader source.
        const auto drawIndexed = [&](bool linear) __attribute__((always_inline))
        {
            const uint32_t startX = std::max(beginX, x1e);
            const uint32_t stopX = std::min(endX, x4e);
            if (startX >= stopX) return;
            Gpu3DPerspectiveStepper perspective;
            if (!linear)
                perspective.reset(w1, w2, fillSpan, startX - x1);
            else
            {
                linearS.advanceBy(startX - x1);
                linearT.advanceBy(startX - x1);
            }
            const uint32_t biasedS1 = static_cast<uint32_t>(s1 + 0xFFFF);
            const uint32_t biasedS2 = static_cast<uint32_t>(s2 + 0xFFFF);
            const uint32_t biasedT1 = static_cast<uint32_t>(t1 + 0xFFFF);
            const uint32_t biasedT2 = static_cast<uint32_t>(t2 + 0xFFFF);
            linearZ.advanceBy(startX - x1);
            int32_t wDepth = static_cast<int32_t>(w1);
            if (polygon->wBuffer && linear)
            {
                if (polygon->wShift > 0) wDepth <<= polygon->wShift;
                else if (polygon->wShift < 0) wDepth >>= -polygon->wShift;
            }
            const bool aa = disp3DCnt & BIT(4);
            const bool equalDepth = polygon->depthTestEqual;
            const uint32_t margin = polygon->wBuffer ? 0xFFu : 0x200u;
            const uint32_t attribBase = (polygon->fog << 13) | polygon->id;
            const bool decal = polygon->mode == 1;
            const bool toon = polygon->mode == 2;
            const bool highlight = toon && (disp3DCnt & BIT(1));
            const uint32_t toonColor = toon ? rgba5ToRgba6(toonTable[(baseColor & 63u) / 2]) : 0;
            const uint32_t lighting = toon && !highlight ? toonColor : baseColor;
            const unsigned red = (lighting & 63u) + 1;
            const unsigned green = ((lighting >> 6) & 63u) + 1;
            const unsigned blue = ((lighting >> 12) & 63u) + 1;
            // 2/4bpp never collide; 8bpp uses sixteen direct-mapped slots.
            // Cache validity includes the full index, not merely its low nibble.
            uint32_t shaded[16];
            uint8_t tags[16];
            unsigned valid = 0;
            const int lineBase = line * 256;
            auto passes = [&](int32_t old, int32_t depth)
            {
                // Match the unsigned depth margin arithmetic of the general path.
                return equalDepth ? (old >= depth - margin && old <= depth + margin) : old > depth;
            };
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileEnabled)
            {
                detailProfile.indexedSpanCalls++;
                detailProfile.indexedSpanPixels += stopX - startX;
                detailProfile.indexedExtendedCalls++;
                detailProfile.indexedExtendedPixels += stopX - startX;
                if (!linear)
                {
                    detailProfile.indexedPerspectiveCalls++;
                    detailProfile.indexedPerspectivePixels += stopX - startX;
                }
                if (aa) detailProfile.indexedAaCalls++;
                if (equalDepth) detailProfile.indexedEqualCalls++;
                if (decal) detailProfile.indexedDecalCalls++;
                if (toon) detailProfile.indexedToonCalls++;
                if (textureFormat == 2) detailProfile.indexed2bppCalls++;
                if (textureFormat == 4) detailProfile.indexed8bppCalls++;
            }
#endif
            auto advance = [&]()
            {
                if (linear) { linearS.advance(); linearT.advance(); }
                else perspective.advance();
                linearZ.advance();
            };
            for (uint32_t x = startX; x < stopX; ++x, advance())
            {
                const int i = lineBase + x;
                int32_t depth = polygon->wBuffer ? wDepth :
                    static_cast<int32_t>(linearZ.current());
                const uint32_t factor = perspective.current();
                if (polygon->wBuffer && !linear)
                {
                    depth = static_cast<int32_t>(gpu3dPerspectiveValue(w1, w2, factor));
                    if (polygon->wShift > 0) depth <<= polygon->wShift;
                    else if (polygon->wShift < 0) depth >>= -polygon->wShift;
                }
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled)
                {
                    detailProfile.sampledPixels++;
                    if (linear) detailProfile.linearPixels++;
                    else detailProfile.perspectivePixels++;
                    detailProfile.depthTests++;
                }
#endif
                unsigned layer = 0;
                if (!passes(depthBuffer[0][i], depth))
                {
                    if (!aa || !(attribBuffer[0][i] & BIT(14)) || !passes(depthBuffer[1][i], depth))
                    {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                        if (profileSampled) detailProfile.depthFailBoth++;
#endif
                        continue;
                    }
                    layer = 1;
                }
                const int s = static_cast<int>(linear ? linearS.current() :
                    gpu3dPerspectiveValue(biasedS1, biasedS2, factor)) - 0xFFFF;
                const int t = static_cast<int>(linear ? linearT.current() :
                    gpu3dPerspectiveValue(biasedT1, biasedT2, factor)) - 0xFFFF;
                const unsigned us = gpu3dTextureCoord(s >> 4, polygon->sizeS, polygon->repeatS, polygon->flipS);
                const unsigned ut = gpu3dTextureCoord(t >> 4, polygon->sizeT, polygon->repeatT, polygon->flipT);
                const unsigned offset = (ut << textureSizeShiftS) + us;
                const unsigned index = textureFormat == 4 ? directTexture[offset] :
                    textureFormat == 3 ? (directTexture[offset >> 1] >> ((us & 1u) * 4u)) & 15u :
                    (directTexture[offset >> 2] >> ((us & 3u) * 2u)) & 3u;
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled)
                {
                    detailProfile.textureSamples++;
                    detailProfile.textureFormat[textureFormat]++;
                }
#endif
                const bool transparent = !index && polygon->transparent0;
                // A decal uses the polygon color even for transparent texels.
                if (transparent && !decal)
                {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                    if (profileSampled) detailProfile.alphaRejects++;
#endif
                    continue;
                }
                const unsigned slot = index & 15u;
                if (!(valid & (1u << slot)) || tags[slot] != index)
                {
                    const uint32_t texel = transparent ? 0 :
                        rgba5ToRgba6((31u << 15) | gpu3dLoad16(basePalette, index * 2u));
                    unsigned r, g, b;
                    if (decal)
                    {
                        // The general decal formula uses /64, including at alpha 0/63.
                        const uint32_t source = transparent ? baseColor : texel;
                        r = ((source & 63u) * 63u) >> 6;
                        g = (((source >> 6) & 63u) * 63u) >> 6;
                        b = (((source >> 12) & 63u) * 63u) >> 6;
                    }
                    else
                    {
                        r = (((texel & 63u) + 1) * red - 1) >> 6;
                        g = ((((texel >> 6) & 63u) + 1) * green - 1) >> 6;
                        b = ((((texel >> 12) & 63u) + 1) * blue - 1) >> 6;
                        if (highlight)
                        {
                            r = std::min<uint32_t>(63u, r + (toonColor & 63u));
                            g = std::min<uint32_t>(63u, g + ((toonColor >> 6) & 63u));
                            b = std::min<uint32_t>(63u, b + ((toonColor >> 12) & 63u));
                        }
                    }
                    shaded[slot] = BIT(26) | (63u << 18) | (b << 12) | (g << 6) | r;
                    tags[slot] = index;
                    valid |= 1u << slot;
                }
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                else if (profileSampled) detailProfile.shadeCacheHits++;
#endif
                const bool edge = x <= x2 || x >= x3 || horizontal;
                uint8_t edgeAlpha = 63;
                if (aa && layer == 0 && edge)
                {
                    framebuffer[1][i] = framebuffer[0][i];
                    depthBuffer[1][i] = depthBuffer[0][i];
                    attribBuffer[1][i] = attribBuffer[0][i];
                    if (x <= x2) edgeAlpha = interpolateLinear(x1a, x2a, x1, x, x2);
                    else if (x >= x3) edgeAlpha = interpolateLinear(x3a, x4a, x3, x, x4);
                }
                framebuffer[layer][i] = shaded[slot];
                depthBuffer[layer][i] = depth;
                attribBuffer[layer][i] = (attribBuffer[layer][i] & 0x0FC0) |
                    (edgeAlpha << 15) | (edge << 14) | attribBase;
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled)
                {
                    detailProfile.opaqueWrites++;
                    if (edge) detailProfile.edgePixels++;
                    if (layer) detailProfile.indexedBackWrites++;
                }
#endif
            }
        };
        if (linearFill) drawIndexed(true);
        else drawIndexed(false);
        return;
    }
    auto sampleTexture = [&](int s, int t)
    {
        if (reuseTexel && texelValid && s == lastS && t == lastT)
        {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled) detailProfile.texelCacheHits++;
#endif
            return lastTexel;
        }
        uint32_t value;
        if (directTexture)
        {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled)
            {
                detailProfile.textureSamples++;
                detailProfile.textureFormat[textureFormat]++;
            }
#endif
            const unsigned us=gpu3dTextureCoord(s,polygon->sizeS,polygon->repeatS,polygon->flipS);
            const unsigned ut=gpu3dTextureCoord(t,polygon->sizeT,polygon->repeatT,polygon->flipT);
            const unsigned offset=(ut<<textureSizeShiftS)+us;
            if (textureFormat==4)
            {
                // Keep the hottest 8bpp path free of unpacking work.
                const unsigned index=directTexture[offset];
                value=!index && polygon->transparent0 ? 0 :
                    readPaletteColor(polygon,basePalette,index,index,31,false,profileSampled,&paletteCache);
            }
            else if (textureFormat==7)
            {
                const uint16_t raw=gpu3dLoad16(directTexture,offset*2u);
                value=rgba5ToRgba6(((raw&BIT(15)?31u:0u)<<15)|raw);
            }
            else if (textureFormat==1 || textureFormat==6)
            {
                const unsigned index=directTexture[offset];
                const unsigned alpha=textureFormat==1 ? ((index>>5)*4u+(index>>5)/2u) : index>>3;
                const unsigned colorIndex=index&(textureFormat==1?31u:7u);
                value=readPaletteColor(polygon,basePalette,index,colorIndex,alpha,true,profileSampled,&paletteCache);
            }
            else
            {
                const unsigned index=textureFormat==2 ?
                    (directTexture[offset>>2]>>((us&3u)*2u))&3u :
                    (directTexture[offset>>1]>>((us&1u)*4u))&15u;
                value=!index && polygon->transparent0 ? 0 :
                    readPaletteColor(polygon,basePalette,index,index,31,false,profileSampled,&paletteCache);
            }
        }
        else
            value = readTexture(polygon, s, t, basePalette,
                textureSizeShiftS, profileSampled, reuseTexel ? &paletteCache : nullptr);
        if (reuseTexel)
        {
            texelValid = true; lastS = s; lastT = t; lastTexel = value;
        }
        return value;
    };

    // With constant vertex color, texture mode and toon state fixed for
    // this polygon scanline, identical texels produce identical shaded
    // colors. This deliberately does not cache depth, alpha tests or writes.
    const bool reuseShade = flatColor && reuseTexel;
    bool shadeValid = false;
    uint32_t lastShadeTexel = 0, lastShade = 0;
    uint32_t shadeKeys[16], shadeValues[16];
    unsigned shadeMask = 0;

    // Draw a line segment
    for (uint32_t x = beginX; x < endX; x++)
    {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (profileSampled)
        {
            detailProfile.sampledPixels++;
            if (linearFill)
                detailProfile.linearPixels++;
            else
                detailProfile.perspectivePixels++;
        }
#endif
        uint32_t fillFactor = 0;
        bool fillFactorReady = false;

        auto fillValue = [&](uint32_t v1, uint32_t v2) -> uint32_t
        {
            if (x <= x1) return v1;
            if (x >= x4) return v2;
            if (v1 == v2) return v1;

            if (linearFill)
                return interpolateLinear(v1, v2, x1, x, x4);

            if (!fillFactorReady)
            {
                const uint32_t left = w1 * (x - x1);
                const uint32_t right = w2 * (x4 - x);
                fillFactor = (left << 8) / (right + left);
                fillFactorReady = true;
            }

            if (v1 <= v2)
                return v1 + (((v2 - v1) * fillFactor) >> 8);
            return v2 + (((v1 - v2) * (0x100u - fillFactor)) >> 8);
        };
        // Skip the polygon interior for wireframe polygons
        if (!horizontal && polygon->alpha == 0 && x == x2 + 1 && x3 > x2)
            x = x3;

        // Invalid viewports can cause out-of-bounds vertices, so only draw within bounds
        if (x >= 256) break;

        if (x > linearX)
        {
            const uint32_t advance = x - linearX;
            if (!fastRasterizer)
            {
                advanceColorTo(x);
                advanceTextureTo(x);
            }
            if (linearZExact) linearZ.advanceBy(advance);
            linearX = x;
        }

        bool layer = 0;
        int i = line * 256 + x;

        // Calculate the depth value of the current pixel
        int32_t depth;
        if (polygon->wBuffer)
        {
            depth = linearFill ? static_cast<int32_t>(w1) :
                static_cast<int32_t>(fillValue(w1, w2));
            if (polygon->wShift > 0)
                depth <<= polygon->wShift;
            else if (polygon->wShift < 0)
                depth >>= -polygon->wShift;
        }
        else
        {
            depth = linearZExact ?
                static_cast<int32_t>(linearZ.current()) :
                static_cast<int32_t>(
                    interpolateLinear(z1, z2, x1, x, x4));
        }

        // Depth test the pixel on the front layer, and on the back layer if under an anti-aliased edge
        bool depthPass[2];
        if (polygon->depthTestEqual)
        {
            uint32_t margin = (polygon->wBuffer ? 0xFF : 0x200);
            depthPass[0] = (depthBuffer[0][i] >= depth - margin && depthBuffer[0][i] <= depth + margin);
            depthPass[1] = (disp3DCnt & BIT(4)) && (attribBuffer[0][i] & BIT(14)) &&
                (depthBuffer[1][i] >= depth - margin && depthBuffer[1][i] <= depth + margin);
        }
        else
        {
            depthPass[0] = (depthBuffer[0][i] > depth);
            depthPass[1] = (disp3DCnt & BIT(4)) && (attribBuffer[0][i] & BIT(14)) && (depthBuffer[1][i] > depth);
        }
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (profileSampled)
        {
            detailProfile.depthTests++;
            if (!depthPass[0] && !depthPass[1])
                detailProfile.depthFailBoth++;
            if (polygon->mode == 3)
                detailProfile.shadowPixels++;
        }
#endif

        // Check if the pixel should be drawn
        if (polygon->mode == 3) // Shadow
        {
            if (polygon->id == 0) // Mask
            {
                // Don't render shadow mask pixels, but set a stencil buffer bit for ones that fail the depth test
                if (!depthPass[0]) stencilBuffer[i] |= BIT(0);
                if (!depthPass[1]) stencilBuffer[i] |= BIT(1);
                continue;
            }
            else if (!depthPass[0] || !(stencilBuffer[i] & BIT(0)) || (attribBuffer[0][i] & 0x3F) == polygon->id)
            {
                // Only render non-mask shadow pixels if the stencil bit is set and the old pixel's polygon ID differs
                if (!depthPass[1] || !(stencilBuffer[i] & BIT(1)) || (attribBuffer[1][i] & 0x3F) == polygon->id)
                    continue;

                // Draw the pixel on the back layer
                layer = 1;
            }
        }
        else if (!depthPass[0])
        {
            // Only render normal pixels if the depth test passes
            if (!depthPass[1])
                continue;

            // Draw the pixel on the back layer
            layer = 1;
        }

        uint32_t texel = 0;
#ifdef NOODS_PS2
        if (polygon->textureFmt != 0)
        {
            if (fastRasterizer) advanceTextureTo(x);
            // Sample first: modulation and toon multiply texture alpha by
            // polygon alpha. A zero result can never write color or depth.
            // Decal/shadow retain polygon alpha and must not take this path.
            int s = static_cast<int>(linearFill ?
                linearS.current() :
                fillValue(static_cast<uint32_t>(s1 + 0xFFFF),
                    static_cast<uint32_t>(s2 + 0xFFFF))) - 0xFFFF;
            int t = static_cast<int>(linearFill ?
                linearT.current() :
                fillValue(static_cast<uint32_t>(t1 + 0xFFFF),
                    static_cast<uint32_t>(t2 + 0xFFFF))) - 0xFFFF;
            texel = sampleTexture(s >> 4, t >> 4);

            if (!(texel & 0xFC0000u) &&
                (polygon->mode == 0 || polygon->mode == 2))
            {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled)
                    detailProfile.alphaRejects++;
#endif
                continue;
            }
        }

#endif
        // Interpolate the vertex color at the current pixel.
        uint32_t color = baseColor;
        if (!flatColor)
        {
            if (fastRasterizer) advanceColorTo(x);
            uint32_t r = (linearFill ? linearR.current() :
                fillValue(r1, r2)) >> 3;
            uint32_t g = (linearFill ? linearG.current() :
                fillValue(g1, g2)) >> 3;
            uint32_t b = (linearFill ? linearB.current() :
                fillValue(b1, b2)) >> 3;
            color = alphaBits | (b << 12) | (g << 6) | r;
        }

        // Blend the texture with the vertex color.
        if (polygon->textureFmt != 0)
        {
#ifndef NOODS_PS2
            if (fastRasterizer) advanceTextureTo(x);
            int s = static_cast<int>(linearFill ?
                linearS.current() :
                fillValue(static_cast<uint32_t>(s1 + 0xFFFF),
                    static_cast<uint32_t>(s2 + 0xFFFF))) - 0xFFFF;
            int t = static_cast<int>(linearFill ?
                linearT.current() :
                fillValue(static_cast<uint32_t>(t1 + 0xFFFF),
                    static_cast<uint32_t>(t2 + 0xFFFF))) - 0xFFFF;
            texel = sampleTexture(s >> 4, t >> 4);
#endif
            const bool lastShadeHit=reuseShade && shadeValid && lastShadeTexel==texel;
            const unsigned shadeSlot= reuseShade && !lastShadeHit ?
                (texel ^ (texel >> 6) ^ (texel >> 12) ^ (texel >> 18)) & 15u : 0;
            if (lastShadeHit)
            {
                color = lastShade;
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled) detailProfile.shadeCacheHits++;
#endif
            }
            else if (reuseShade && (shadeMask & (1u << shadeSlot)) &&
                shadeKeys[shadeSlot] == texel)
            {
                color = shadeValues[shadeSlot];
                shadeValid = true; lastShadeTexel = texel; lastShade = color;
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                if (profileSampled) detailProfile.shadeCacheHits++;
#endif
            }
            else
            {
            // Apply texture blending
            // These formulas are a translation of the pseudocode from GBATEK to C++
            switch (polygon->mode)
            {
                case 0: // Modulation
                {
                    // Multiplication by (63+1) is exactly the identity.
                    if (fastRasterizer && color == 0xFFFFFFu)
                    {
                        color = texel;
                        break;
                    }
                    uint8_t r = ((((texel >>  0) & 0x3F) + 1) * (((color >>  0) & 0x3F) + 1) - 1) / 64;
                    uint8_t g = ((((texel >>  6) & 0x3F) + 1) * (((color >>  6) & 0x3F) + 1) - 1) / 64;
                    uint8_t b = ((((texel >> 12) & 0x3F) + 1) * (((color >> 12) & 0x3F) + 1) - 1) / 64;
                    uint8_t a = ((((texel >> 18) & 0x3F) + 1) * (((color >> 18) & 0x3F) + 1) - 1) / 64;
                    color = (a << 18) | (b << 12) | (g << 6) | r;
                    break;
                }

                case 1: // Decal
                case 3: // Shadow
                {
                    uint8_t at = ((texel >> 18) & 0x3F);
                    uint8_t r = (((texel >>  0) & 0x3F) * at + ((color >>  0) & 0x3F) * (63 - at)) / 64;
                    uint8_t g = (((texel >>  6) & 0x3F) * at + ((color >>  6) & 0x3F) * (63 - at)) / 64;
                    uint8_t b = (((texel >> 12) & 0x3F) * at + ((color >> 12) & 0x3F) * (63 - at)) / 64;
                    uint8_t a =  ((color >> 18) & 0x3F);
                    color = (a << 18) | (b << 12) | (g << 6) | r;
                    break;
                }

                case 2: // Toon/Highlight
                {
                    uint32_t toon = rgba5ToRgba6(toonTable[(color & 0x3F) / 2]);
                    uint8_t r, g, b;

                    if (disp3DCnt & BIT(1)) // Highlight
                    {
                        r = ((((texel >>  0) & 0x3F) + 1) * (((color >>  0) & 0x3F) + 1) - 1) / 64;
                        g = ((((texel >>  6) & 0x3F) + 1) * (((color >>  6) & 0x3F) + 1) - 1) / 64;
                        b = ((((texel >> 12) & 0x3F) + 1) * (((color >> 12) & 0x3F) + 1) - 1) / 64;
                        r += ((toon >>  0) & 0x3F); if (r > 63) r = 63;
                        g += ((toon >>  6) & 0x3F); if (g > 63) g = 63;
                        b += ((toon >> 12) & 0x3F); if (b > 63) b = 63;
                    }
                    else // Toon
                    {
                        r = ((((texel >>  0) & 0x3F) + 1) * (((toon >>  0) & 0x3F) + 1) - 1) / 64;
                        g = ((((texel >>  6) & 0x3F) + 1) * (((toon >>  6) & 0x3F) + 1) - 1) / 64;
                        b = ((((texel >> 12) & 0x3F) + 1) * (((toon >> 12) & 0x3F) + 1) - 1) / 64;
                    }

                    uint8_t a = ((((texel >> 18) & 0x3F) + 1) * (((color >> 18) & 0x3F) + 1) - 1) / 64;
                    color = (a << 18) | (b << 12) | (g << 6) | r;
                    break;
                }
            }
            if (reuseShade)
            {
                shadeValid = true;
                lastShadeTexel = texel;
                lastShade = color;
                shadeKeys[shadeSlot] = texel;
                shadeValues[shadeSlot] = color;
                shadeMask |= 1u << shadeSlot;
            }
            }
        }
        else if (polygon->mode == 2) // Toon/Highlight (no texture)
        {
            uint32_t toon = rgba5ToRgba6(toonTable[(color & 0x3F) / 2]);
            uint8_t r, g, b;

            if (disp3DCnt & BIT(1)) // Highlight
            {
                r = ((color >>  0) & 0x3F) + ((toon >>  0) & 0x3F); if (r > 63) r = 63;
                g = ((color >>  6) & 0x3F) + ((toon >>  6) & 0x3F); if (g > 63) g = 63;
                b = ((color >> 12) & 0x3F) + ((toon >> 12) & 0x3F); if (b > 63) b = 63;
            }
            else // Toon
            {
                r = ((toon >>  0) & 0x3F);
                g = ((toon >>  6) & 0x3F);
                b = ((toon >> 12) & 0x3F);
            }

            color = (color & 0xFC0000) | (b << 12) | (g << 6) | r;
        }

        // Skip fully transparent pixels, and hidden edge pixels if the pixel is opaque or blending is disabled
        if (!(color & 0xFC0000) ||
            ((x < x1e || x >= x4e) &&
                ((color >> 18) == 0x3F || !(disp3DCnt & BIT(3)))))
        {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled)
                detailProfile.alphaRejects++;
#endif
            continue;
        }

        // Draw a pixel, marked with an extra bit as an indicator for 2D blending
        if ((color >> 18) == 0x3F) // Opaque
        {
            uint8_t edgeAlpha = 0x3F;
            bool edge = (x <= x2 || x >= x3 || horizontal);
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled)
            {
                detailProfile.opaqueWrites++;
                if (edge)
                    detailProfile.edgePixels++;
            }
#endif

            // Push the previous pixel to the back layer if drawing a front anti-aliased edge pixel
            if ((disp3DCnt & BIT(4)) && layer == 0 && edge)
            {
                framebuffer[1][i]  = framebuffer[0][i];
                depthBuffer[1][i]  = depthBuffer[0][i];
                attribBuffer[1][i] = attribBuffer[0][i];

                // Set the pixel transparency for anti-aliasing
                if (x <= x2)
                    edgeAlpha = interpolateLinear(x1a, x2a, x1, x, x2);
                else if (x >= x3)
                    edgeAlpha = interpolateLinear(x3a, x4a, x3, x, x4);
            }

            framebuffer[layer][i] = BIT(26) | color;
            depthBuffer[layer][i] = depth;
            attribBuffer[layer][i] = (attribBuffer[layer][i] & 0x0FC0) | (edgeAlpha << 15) |
                (edge << 14) | (polygon->fog << 13) | polygon->id;
        }
        else if (!(attribBuffer[layer][i] & BIT(12)) || ((attribBuffer[layer][i] >> 6) & 0x3F) != polygon->id) // Transparent
        {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (profileSampled)
            {
                detailProfile.transparentWrites++;
                if ((disp3DCnt & BIT(3)) &&
                    (framebuffer[layer][i] & 0xFC0000))
                    detailProfile.blendOps++;
            }
#endif
            // Transparent pixels are only drawn if the old pixel isn't transparent or the polygon ID differs
            framebuffer[layer][i] = BIT(26) | (((disp3DCnt & BIT(3)) && (framebuffer[layer][i] & 0xFC0000)) ?
                interpolateColor(framebuffer[layer][i], color, 0, color >> 18, 63) : color);
            if (polygon->transNewDepth) depthBuffer[layer][i] = depth;
            attribBuffer[layer][i] = (attribBuffer[layer][i] & 0x1FE03F) | BIT(12) | (polygon->id << 6);

            // Blend with the back layer as well if drawing over a front anti-aliased edge pixel
            if ((disp3DCnt & BIT(4)) && layer == 0 && (attribBuffer[0][i] & BIT(14)))
            {
                framebuffer[1][i] = BIT(26) | (((disp3DCnt & BIT(3)) && (framebuffer[1][i] & 0xFC0000)) ?
                    interpolateColor(framebuffer[1][i], color, 0, color >> 18, 63) : color);
                if (polygon->transNewDepth) depthBuffer[1][i] = depth;
                attribBuffer[1][i] = (attribBuffer[1][i] & 0x1FE03F) | BIT(12) | (polygon->id << 6);
            }
        }
    }
}

void Gpu3DRenderer::writeDisp3DCnt(uint16_t mask, uint16_t value)
{
    // If any of the error bits are set, acknowledge the errors by clearing them
    if (value & BIT(12)) disp3DCnt &= ~BIT(12);
    if (value & BIT(13)) disp3DCnt &= ~BIT(13);

    // Write to the DISP3DCNT register and invalidate the 3D if a parameter changed
    mask &= 0x4FFF;
    if ((value & mask) == (disp3DCnt & mask)) return;
    disp3DCnt = (disp3DCnt & ~mask) | (value & mask);
    core->gpu.invalidate3D();
}

void Gpu3DRenderer::writeEdgeColor(int index, uint16_t mask, uint16_t value)
{
    // Write to one of the EDGE_COLOR registers and invalidate the 3D if a parameter changed
    mask &= 0x7FFF;
    if ((value & mask) == (edgeColor[index] & mask)) return;
    edgeColor[index] = (edgeColor[index] & ~mask) | (value & mask);
    core->gpu.invalidate3D();
}

void Gpu3DRenderer::writeClearColor(uint32_t mask, uint32_t value)
{
    // Write to the CLEAR_COLOR register and invalidate the 3D if a parameter changed
    mask &= 0x3F1FFFFF;
    if ((value & mask) == (clearColor & mask)) return;
    clearColor = (clearColor & ~mask) | (value & mask);
    core->gpu.invalidate3D();
}

void Gpu3DRenderer::writeClearDepth(uint16_t mask, uint16_t value)
{
    // Write to the CLEAR_DEPTH register and invalidate the 3D if a parameter changed
    mask &= 0x7FFF;
    if ((value & mask) == (clearDepth & mask)) return;
    clearDepth = (clearDepth & ~mask) | (value & mask);
    core->gpu.invalidate3D();
}

void Gpu3DRenderer::writeToonTable(int index, uint16_t mask, uint16_t value)
{
    // Write to one of the TOON_TABLE registers and invalidate the 3D if a parameter changed
    mask &= 0x7FFF;
    if ((value & mask) == (toonTable[index] & mask)) return;
    toonTable[index] = (toonTable[index] & ~mask) | (value & mask);
    core->gpu.invalidate3D();
}

void Gpu3DRenderer::writeFogColor(uint32_t mask, uint32_t value)
{
    // Write to the FOG_COLOR register and invalidate the 3D if a parameter changed
    mask &= 0x001F7FFF;
    if ((value & mask) == (fogColor & mask)) return;
    fogColor = (fogColor & ~mask) | (value & mask);
    core->gpu.invalidate3D();
}

void Gpu3DRenderer::writeFogOffset(uint16_t mask, uint16_t value)
{
    // Write to the FOG_OFFSET register and invalidate the 3D if a parameter changed
    mask &= 0x7FFF;
    if ((value & mask) == (fogOffset & mask)) return;
    fogOffset = (fogOffset & ~mask) | (value & mask);
    core->gpu.invalidate3D();
}

void Gpu3DRenderer::writeFogTable(int index, uint8_t value)
{
    // Write to one of the FOG_TABLE registers and invalidate the 3D if a parameter changed
    if ((value & 0x7F) == (fogTable[index] & 0x7F)) return;
    fogTable[index] = value & 0x7F;
    core->gpu.invalidate3D();
}
