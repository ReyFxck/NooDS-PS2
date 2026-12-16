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

#ifndef GPU_2D_H
#define GPU_2D_H

#include "gpu_2d_math.h"

#ifdef NOODS_PS2
#include "gpu_2d_obj_order.h"
#endif
#include <cstdint>
#ifdef NOODS_PROFILE
#include <ctime>
#endif

class Core;

#ifdef NOODS_PROFILE
enum Gpu2DProfilePhase : uint8_t
{
    GPU2D_PROFILE_CLEAR = 0,
    GPU2D_PROFILE_OBJECTS,
    GPU2D_PROFILE_TEXT,
    GPU2D_PROFILE_AFFINE,
    GPU2D_PROFILE_EXTENDED,
    GPU2D_PROFILE_LARGE,
    GPU2D_PROFILE_COMPOSE,
    GPU2D_PROFILE_OUTPUT,
    GPU2D_PROFILE_BRIGHTNESS,
    GPU2D_PROFILE_PHASE_COUNT
};

#if NOODS_PROFILE_LEVEL >= 2
enum Gpu2DExtendedMode : uint8_t
{
    GPU2D_EXTENDED_DIRECT = 0,
    GPU2D_EXTENDED_INDEXED,
    GPU2D_EXTENDED_TILED,
    GPU2D_EXTENDED_MODE_COUNT
};

struct Gpu2DExtendedCounters
{
    uint64_t pixels = 0;
    uint64_t windowCulled = 0;
    uint64_t wrapped = 0;
    uint64_t rejected = 0;
    uint64_t vramReads = 0;
    uint64_t tileCacheHits = 0;
    uint64_t directPageHits = 0;
    uint64_t paletteReads = 0;
    uint64_t transparent = 0;
    uint64_t writes = 0;
};

struct Gpu2DTextDetailCounters
{
    uint64_t calls = 0;
    uint64_t mode4 = 0;
    uint64_t mode8 = 0;
    uint64_t threeD = 0;
    uint64_t windowed = 0;
    uint64_t tiles = 0;
    uint64_t culledTiles = 0;
    uint64_t directLowerTiles = 0;
    uint64_t hFlipTiles = 0;
    uint64_t vFlipTiles = 0;
    uint64_t tilePageHits = 0;
    uint64_t tilePageMaps = 0;
    uint64_t tileFallbackReads = 0;
    uint64_t rowCacheHits = 0;
    uint64_t uniformRows = 0, opaqueRowHits = 0, sparseRowHits = 0;
    uint64_t indexPageHits = 0;
    uint64_t indexPageMaps = 0;
    uint64_t indexFallbackReads = 0;
    uint64_t pixelsVisited = 0;
    uint64_t transparent = 0;
    uint64_t clipped = 0;
    uint64_t paletteReads = 0;
    uint64_t rejected = 0;
    uint64_t writes = 0;
};

struct Gpu2DObjDetailCounters
{
    uint64_t calls = 0;
    uint64_t windowCalls = 0;
    uint64_t spritesScanned = 0;
    uint64_t spritesDisabled = 0;
    uint64_t spritesOutsideY = 0;
    uint64_t spritesVisible = 0;
    uint64_t culledSprites = 0;
    uint64_t affineSprites = 0;
    uint64_t bitmapSprites = 0;
    uint64_t bpp8Sprites = 0;
    uint64_t bpp4Sprites = 0;
    uint64_t pageHits = 0;
    uint64_t pageMaps = 0;
    uint64_t fallbackReads = 0;
    uint64_t texels = 0;
    uint64_t transparent = 0;
    uint64_t clipped = 0;
    uint64_t objectWindowWrites = 0;
    uint64_t pixelWrites = 0;
};

struct Gpu2DComposeDetailCounters
{
    uint64_t calls = 0;
    uint64_t noBlendCalls = 0;
    uint64_t inactiveBlendCalls = 0;
    uint64_t topOnlyBrightLines = 0;
    uint64_t blendedCalls = 0;
    uint64_t windowedCalls = 0;
    uint64_t pixels = 0;
    uint64_t rgbConversions = 0;
    uint64_t threeDPixels = 0;
    uint64_t semiTransparentPixels = 0;
    uint64_t special3DAlpha = 0;
    uint64_t alphaBlend = 0;
    uint64_t alphaPairHits = 0, alpha5Pixels = 0, alpha3dPairHits = 0;
    uint64_t uniformActionGroups = 0, uniformColorGroups = 0;
    uint64_t brightUp = 0;
    uint64_t brightDown = 0;
    uint64_t windowChecks = 0;
    uint64_t windowRejects = 0;
    uint64_t directWrites = 0;
};
#endif

struct Gpu2DRunProfile
{
    uint64_t phaseCount[GPU2D_PROFILE_PHASE_COUNT] = {};
    uint64_t phaseTicks[GPU2D_PROFILE_PHASE_COUNT] = {};
    uint64_t phaseSamples[GPU2D_PROFILE_PHASE_COUNT] = {};
    uint32_t phaseSampleState[GPU2D_PROFILE_PHASE_COUNT] = {};
    uint64_t affineHiddenLines = 0;
    uint64_t rectWindowLines = 0;
#ifdef NOODS_PS2
    uint64_t objOrderHits = 0;
    uint64_t objOrderMisses = 0;
    uint64_t objOrderInvalidations = 0;
    uint64_t objOrderAvoidedRebuilds = 0;
    uint64_t objOrderPatches = 0;
    uint64_t objOrderPatchOperations = 0;
    uint64_t objMaskSkipLines = 0, objWindowCoverageLines = 0;
    uint64_t uniformBackdropLines = 0;
#endif
#if NOODS_PROFILE_LEVEL >= 2
    uint64_t extendedModeCount[GPU2D_EXTENDED_MODE_COUNT] = {};
    uint64_t extendedModeTicks[GPU2D_EXTENDED_MODE_COUNT] = {};
    uint64_t extendedSetupTicks[GPU2D_EXTENDED_MODE_COUNT] = {};
    uint64_t extendedBodyTicks[GPU2D_EXTENDED_MODE_COUNT] = {};
    uint64_t extendedModeSamples[GPU2D_EXTENDED_MODE_COUNT] = {};
    uint32_t extendedModeSampleState[GPU2D_EXTENDED_MODE_COUNT] = {};
    Gpu2DExtendedCounters extendedCounters[GPU2D_EXTENDED_MODE_COUNT] = {};

    uint64_t textDetailSamples = 0;
    uint64_t objDetailSamples = 0;
    uint64_t composeDetailSamples = 0;
    uint32_t textDetailSampleState = 0;
    uint32_t objDetailSampleState = 0;
    uint32_t composeDetailSampleState = 0;
    Gpu2DTextDetailCounters textDetail;
    Gpu2DObjDetailCounters objDetail;
    Gpu2DComposeDetailCounters composeDetail;
#endif
};
#endif

class Gpu2D
{
    public:
        Gpu2D(Core *core, bool engine);

        void drawGbaScanline(int line);
        // rawRequired defaults to true for threaded callers/tests. The synchronous
        // GPU scheduler may explicitly prove that capture cannot read this line.
        void drawScanline(int line, bool rawRequired = true);

        uint32_t *getFramebuffer() { return framebuffer; }
#ifdef NOODS_PS2
        uint16_t *getFramebuffer16() { return framebufferCT16; }
#endif
        uint32_t *getRawLine()     { return layers[0];   }
#ifdef NOODS_PS2_PORTABLE_TEST
        // Compare the optimized renderer with the previous scanline path.
        void setReferenceTextRenderer(bool enabled) { referenceTextRenderer = enabled; }
#endif

#ifdef NOODS_PROFILE
        void setProfileEnabled(bool enabled) { profileEnabled = enabled; }
        void resetProfile() { runProfile = Gpu2DRunProfile(); }
        const Gpu2DRunProfile &getProfile() const { return runProfile; }
#endif

        uint32_t readDispCnt()      { return dispCnt;      }
        uint16_t readBgCnt(int bg)  { return bgCnt[bg];    }
        uint16_t readWinIn()        { return winIn;        }
        uint16_t readWinOut()       { return winOut;       }
        uint16_t readBldCnt()       { return bldCnt;       }
        uint16_t readBldAlpha()     { return bldAlpha;     }
        uint16_t readMasterBright() { return masterBright; }

        void writeDispCnt(uint32_t mask, uint32_t value);
        void writeBgCnt(int bg, uint16_t mask, uint16_t value);
        void writeBgHOfs(int bg, uint16_t mask, uint16_t value);
        void writeBgVOfs(int bg, uint16_t mask, uint16_t value);
        void writeBgPA(int bg, uint16_t mask, uint16_t value);
        void writeBgPB(int bg, uint16_t mask, uint16_t value);
        void writeBgPC(int bg, uint16_t mask, uint16_t value);
        void writeBgPD(int bg, uint16_t mask, uint16_t value);
        void writeBgX(int bg, uint32_t mask, uint32_t value);
        void writeBgY(int bg, uint32_t mask, uint32_t value);
        void writeWinH(int win, uint16_t mask, uint16_t value);
        void writeWinV(int win, uint16_t mask, uint16_t value);
        void writeWinIn(uint16_t mask, uint16_t value);
        void writeWinOut(uint16_t mask, uint16_t value);
        void writeMosaic(uint16_t mask, uint16_t value);
        void writeBldCnt(uint16_t mask, uint16_t value);
        void writeBldAlpha(uint16_t mask, uint16_t value);
        void writeBldY(uint8_t value);
        void writeMasterBright(uint16_t mask, uint16_t value);

    private:
        Core *core;
        bool engine;

        uint32_t bgVramAddr, objVramAddr;
        uint8_t *palette, *oam;
        uint8_t **extPalettes;

#ifdef NOODS_PS2
        // Per-scanline Y-bucket lists, preserving all 128 OBJ entries.
        Gpu2DObjLineBucket objLineBuckets[192] = {};
        alignas(16) uint8_t objOamSnapshot[1024] = {};
        uint8_t objCacheMosaic = 0;
        bool objCacheWindow = false;
        bool objBucketsValid = false;

        // Scratchpad RAM (0x70000000) working buffers for current scanline.
        // Eliminates D-Cache write misses and preserves 8KB D-Cache for VRAM/palette.
        // Layout (total ~4.5KB < 16KB Scratchpad):
        //   layers[2][256]      : 2 * 256 * 4  = 2048 bytes (18-bit RGB6 + flags)
        //   priorities[2][256]  : 2 * 256 * 1  = 512 bytes
        //   blendBits[2][256]   : 2 * 256 * 1  = 512 bytes
        //   windowMask[256]     : 256 bytes
        //   scanlineOutput[256] : 256 * 4 = 1024 bytes (composed line before framebuffer copy)
        //   fastPath16[256]     : 256 * 2 = 512 bytes (ABGR1555 for MMI compose)
        // Only the pointed-to scratchpad buffers need 128-byte alignment.
        // Aligning pointer members over-aligns Core beyond C++11 new.
        uint32_t *spLayers[2] = {nullptr, nullptr};
        int8_t *spPriorities[2] = {nullptr, nullptr};
        int8_t *spBlendBits[2] = {nullptr, nullptr};
        uint8_t *spWindowMask = nullptr;
        uint32_t *spScanlineOutput = nullptr;
        uint16_t *spFastPath16 = nullptr;
        bool spBuffersInitialized = false;
#endif

        alignas(16) uint32_t framebuffer[256 * 192] = {};
        alignas(16) uint32_t layers[2][256] = {};
#ifdef NOODS_PS2
        // CT16 framebuffer for direct GS upload - eliminates getFrame16 conversion
        alignas(8) uint16_t framebufferCT16[256 * 192] = {};
#endif
        int8_t priorities[2][256] = {};
        alignas(8) int8_t blendBits[2][256] = {};
        uint8_t windowMask[256] = {};
        uint8_t windowAllMask = 0x3F, windowAnyMask = 0x3F;
        bool windowMaskReady = false;
        bool textFrontToBack = false;
        uint16_t textOrderKey = 0xFFFFu;
        uint8_t textOrder[4] = {};
        uint8_t textOrderCount = 0;
        bool textTopOnly = false;
        bool textBlendFast = false;
#ifdef NOODS_PS2_PORTABLE_TEST
        bool referenceTextRenderer = false;
#endif
        bool textFirstBackground = false;
        uint16_t textCoveredPixels = 0;

        bool bgAbove(int bg, int x, int layer, int8_t priority) const;

        int internalX[2] = {};
        int internalY[2] = {};

        uint32_t dispCnt = 0;
        uint16_t bgCnt[4] = {};
        uint16_t bgHOfs[4] = {};
        uint16_t bgVOfs[4] = {};
        int16_t bgPA[2] = {};
        int16_t bgPB[2] = {};
        int16_t bgPC[2] = {};
        int16_t bgPD[2] = {};
        int32_t bgX[2] = {};
        int32_t bgY[2] = {};
        uint16_t winX1[2] = {};
        uint16_t winX2[2] = {};
        uint16_t winY1[2] = {};
        uint16_t winY2[2] = {};
        uint16_t winIn = 0;
        uint16_t winOut = 0;
        uint16_t mosaic = 0;
        uint16_t bldCnt = 0;
        uint16_t bldAlpha = 0;
        uint8_t bldY = 0;
        uint16_t masterBright = 0;

        // Register-derived color tables. BLDALPHA/BLDY/MASTER_BRIGHT only
        // change on MMIO writes, so avoid recomputing channel multiplies for
        // every composed pixel.
        uint16_t blendActionKey = 0xFFFF;
        uint8_t blendActions[128] = {};
        Gpu2DAlpha5Cache persistentAlphaCache;
        uint8_t alphaMulA[64] = {};
        uint8_t alphaMulB[64] = {};
        uint8_t blendBrightUp[64] = {};
        uint8_t blendBrightDown[64] = {};
        uint8_t masterBrightUp[64] = {};
        uint8_t masterBrightDown[64] = {};

#ifdef NOODS_PROFILE
        bool profileEnabled = false;
        Gpu2DRunProfile runProfile;

        bool beginProfilePhase(Gpu2DProfilePhase phase, clock_t &start);
        void endProfilePhase(Gpu2DProfilePhase phase, clock_t start, bool sampled);
#if NOODS_PROFILE_LEVEL >= 2
        bool beginExtendedProfile(Gpu2DExtendedMode mode, clock_t &start);
        void endExtendedProfile(Gpu2DExtendedMode mode, clock_t start,
            clock_t setupEnd, bool sampled,
            const Gpu2DExtendedCounters &counters);
#endif

        class ProfileScope
        {
            public:
                ProfileScope(Gpu2D *gpu, Gpu2DProfilePhase phase):
                    gpu(gpu), phase(phase), sampled(gpu->beginProfilePhase(phase, start)) {}
                ~ProfileScope() { gpu->endProfilePhase(phase, start, sampled); }

            private:
                Gpu2D *gpu;
                Gpu2DProfilePhase phase;
                clock_t start = 0;
                bool sampled;
        };
#endif

        static uint32_t rgb5ToRgb6(uint32_t color);

        void buildWindowMask(int line);
        void drawBgPixel(int bg, int line, int x, uint32_t pixel);
        void drawBgPixelNoWindow(int bg, int x, uint32_t pixel,
            int8_t priority);
        void drawObjPixel(int line, int x, uint32_t pixel, int8_t priority);
        void drawObjPixelNoWindow(int x, uint32_t pixel,
            int8_t priority);

        template<bool Ordered, bool TopOnly = false, bool FastBlend = false>
        void drawTextOrdered(int bg, int line, int mosaicLine);
        void drawText(int bg, int line, int mosaicLine);
        void drawAffine(int bg, int line);
        void drawExtended(int bg, int line);
        void drawLarge(int bg, int line);
        void drawObjects(int line, bool window);
};

#endif // GPU_2D_H
