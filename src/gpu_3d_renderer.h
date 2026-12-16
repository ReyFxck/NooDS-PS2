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

#ifndef GPU_3D_RENDERER_H
#define GPU_3D_RENDERER_H

#include <atomic>
#include <cstdint>
#include <thread>

class Core;
struct Vertex;
struct _Polygon;

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
struct Gpu3DDetailProfile
{
    uint64_t frames = 0;
    uint64_t scanlines = 0;
    uint64_t threadedFrames = 0;
    uint64_t polygonCalls = 0;
    uint64_t solidCalls = 0;
    uint64_t translucentCalls = 0;
    uint64_t polygonSamples = 0;
    uint64_t finishSamples = 0;
    uint64_t sampledPixels = 0;
    uint64_t indexedSpanCalls = 0, indexedSpanPixels = 0;
    uint64_t indexedExtendedCalls = 0, indexedExtendedPixels = 0;
    uint64_t indexedPerspectiveCalls = 0, indexedPerspectivePixels = 0;
    uint64_t indexedAaCalls = 0, indexedEqualCalls = 0, indexedBackWrites = 0;
    uint64_t indexedDecalCalls = 0, indexedToonCalls = 0;
    uint64_t indexed2bppCalls = 0, indexed8bppCalls = 0;
    uint64_t indexedCandidates = 0, indexedRejectMapping = 0, indexedRejectPalette = 0;
    uint64_t indexedRejectMode = 0, indexedRejectColor = 0, indexedRejectPerspective = 0;
    uint64_t indexedRejectDepth = 0;
    uint64_t linearPixels = 0;
    uint64_t perspectivePixels = 0;
    uint64_t depthTests = 0;
    uint64_t depthFailBoth = 0;
    uint64_t shadowPixels = 0;
    uint64_t textureSamples = 0;
    uint64_t texelCacheHits = 0, shadeCacheHits = 0;
    uint64_t textureFormat[8] = {};
    uint64_t paletteCacheHits = 0;
    uint64_t alphaRejects = 0;
    uint64_t opaqueWrites = 0;
    uint64_t transparentWrites = 0;
    uint64_t blendOps = 0;
    uint64_t fogPixels = 0;
    uint64_t edgePixels = 0;

    uint64_t scanlineTimingSamples = 0;
    uint64_t clearTicks = 0;
    uint64_t polygonTicks = 0;
    uint64_t finishTicks = 0;
    uint64_t finishTimingSamples = 0;
};
#endif

class Gpu3DRenderer
{
    public:
        Gpu3DRenderer(Core *core);
        ~Gpu3DRenderer();

        void drawScanline(int line);

        uint32_t *getLine(int line);
#ifdef NOODS_PS2_PORTABLE_TEST
        void setReferenceRasterizer(bool enabled) { referenceRasterizer = enabled; }
        void setExtendedIndexedRasterizer(bool enabled) { extendedIndexedRasterizer = enabled; }
        void setTestLine(int line, const uint32_t *pixels);
#endif

#ifdef NOODS_PROFILE
        void setProfileEnabled(bool enabled) { profileEnabled = enabled; }
        void resetProfile()
        {
#if NOODS_PROFILE_LEVEL >= 2
            detailProfile = Gpu3DDetailProfile();
            detailSampleState = 0;
            finishSampleState = 0;
            scanlineTimingState = 0;
#endif
        }
#if NOODS_PROFILE_LEVEL >= 2
        const Gpu3DDetailProfile &getDetailProfile() const
        {
            return detailProfile;
        }
#endif
#endif

        uint16_t readDisp3DCnt() { return disp3DCnt; }

        void writeDisp3DCnt(uint16_t mask, uint16_t value);
        void writeEdgeColor(int index, uint16_t mask, uint16_t value);
        void writeClearColor(uint32_t mask, uint32_t value);
        void writeClearDepth(uint16_t mask, uint16_t value);
        void writeFogColor(uint32_t mask, uint32_t value);
        void writeFogOffset(uint16_t mask, uint16_t value);
        void writeFogTable(int index, uint8_t value);
        void writeToonTable(int index, uint16_t mask, uint16_t value);

    private:
        Core *core;
        // Stable addresses of Memory's texture/palette slot arrays. VRAM
        // remaps update their entries in place, so the renderer can avoid
        // rediscovering the arrays on every texel lookup.
        uint8_t **textureSlots = nullptr;
        uint8_t **paletteSlots = nullptr;

#ifdef NOODS_PROFILE
        bool profileEnabled = false;
#if NOODS_PROFILE_LEVEL >= 2
        Gpu3DDetailProfile detailProfile;
        uint32_t detailSampleState = 0;
        uint32_t finishSampleState = 0;
        uint32_t scanlineTimingState = 0;
#endif
#endif

        alignas(16) uint32_t framebuffer[2][256 * 192] = {};
        alignas(16) int32_t depthBuffer[2][256 * 192] = {};
        alignas(16) uint32_t attribBuffer[2][256 * 192] = {};
        uint8_t stencilBuffer[256 * 192] = {};
        bool stencilClear[256] = {};

        int polygonTop[2048] = {};
        int polygonBot[2048] = {};
        uint8_t polygonStartVertex[2048] = {};
        uint8_t polygonTextureShift[2048] = {};
        // 2048 polygon bits per scanline. Built once at line 0 so the
        // renderer doesn't rescan every polygon for all 192 scanlines.
        uint32_t polygonLineMask[192][64] = {};
        uint8_t polygonMaskWords = 0;
        uint8_t polygonFirstWord[192] = {};
        uint8_t polygonEndWord[192] = {};
        uint32_t translucentMask[64] = {};
#ifdef NOODS_PS2_PORTABLE_TEST
        bool referenceRasterizer = false;
        bool extendedIndexedRasterizer = true;
#endif

        int activeThreads = 0;
        std::thread *threads[3] = {};
        std::atomic<int> ready[192];

        uint16_t disp3DCnt = 0;
        uint16_t edgeColor[8] = {};
        uint32_t clearColor = 0;
        uint16_t clearDepth = 0;
        uint32_t fogColor = 0;
        uint16_t fogOffset = 0;
        uint8_t fogTable[32] = {};
        uint16_t toonTable[32] = {};

        static uint32_t rgba5ToRgba6(uint32_t color);

        void drawThreaded(int thread);
        void drawScanline1(int line);
        void finishScanline(int line);

        uint8_t *getTexture(uint32_t address);
        uint8_t *getPalette(uint32_t address);

        static uint32_t interpolateLinear(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2);
        static uint32_t interpolateLinRev(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2);
        static uint32_t interpolateFill(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2, uint32_t w1, uint32_t w2);
        static uint32_t interpolateEdge(uint32_t v1, uint32_t v2, uint32_t x1, uint32_t x, uint32_t x2, uint32_t w1, uint32_t w2);
        static uint32_t interpolateColor(uint32_t c1, uint32_t c2, uint32_t x1, uint32_t x, uint32_t x2);

        struct PaletteCache {
            // Direct index, scoped to synchronous drawing of a scanline.
            // Alpha-indexed formats have distinct decoded values.
            uint32_t entries[256];
            uint32_t valid[8] = {};
            uint32_t address = 0xFFFFFFFFu;
            unsigned format = 0;
            void begin(uint32_t addr, unsigned fmt)
            {
                if (address == addr && format == fmt) return;
                address = addr; format = fmt;
                for (auto &word : valid) word = 0;
            }
            bool lookup(unsigned index, uint32_t &color) const
            {
                if (!(valid[index >> 5] & (1u << (index & 31)))) return false;
                color = entries[index];
                return true;
            }
            void store(unsigned index, uint32_t color)
            {
                entries[index] = color;
                valid[index >> 5] |= 1u << (index & 31);
            }
        };
        uint32_t readPaletteColor(_Polygon *polygon, uint8_t *basePalette,
            unsigned index, unsigned colorIndex, unsigned alpha, bool maskBit15,
            bool profileSampled, PaletteCache *cache);
        uint32_t readTexture(_Polygon *polygon, int s, int t,
            uint8_t *basePalette, uint8_t sizeShiftS,
            bool profileSampled = false, PaletteCache *cache = nullptr);
        void drawPolygon(int line, int polygonIndex, PaletteCache &paletteCache);
};

#endif // GPU_3D_RENDERER_H
