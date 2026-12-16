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

#include "gpu_2d.h"
#include "gpu_2d_math.h"
#include "gpu_2d_obj_order.h"
#include "core.h"
#include "settings.h"

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
#define GPU2D_DETAIL_INC(ptr, field, amount) \
    do { if (ptr) (ptr)->field += (amount); } while (0)
#else
#define GPU2D_DETAIL_INC(ptr, field, amount) do {} while (0)
#endif

Gpu2D::Gpu2D(Core *core, bool engine): core(core), engine(engine)
{
    if (engine == 0)
    {
        // Set up 2D GPU engine A
        bgVramAddr = 0x6000000;
        objVramAddr = 0x6400000;
        palette = core->memory.getPalette();
        oam = core->memory.getOam();
        extPalettes = core->memory.getEngAExtPal();
    }
    else
    {
        // Set up 2D GPU engine B
        bgVramAddr = 0x6200000;
        objVramAddr = 0x6600000;
        palette = core->memory.getPalette() + 0x400;
        oam = core->memory.getOam() + 0x400;
        extPalettes = core->memory.getEngBExtPal();
    }

    // Zero BLDALPHA is already represented by the zero-initialized alpha
    // tables. Brightness factor zero is identity.
    for (int value = 0; value < 64; value++)
    {
        blendBrightUp[value] = static_cast<uint8_t>(value);
        blendBrightDown[value] = static_cast<uint8_t>(value);
        masterBrightUp[value] = static_cast<uint8_t>(value);
        masterBrightDown[value] = static_cast<uint8_t>(value);
    }

#ifdef NOODS_PS2
    // Initialize Scratchpad RAM working buffers for scanline processing.
    // PS2 Scratchpad at 0x70000000 (16KB). Each engine gets its own region.
    // Engine A: 0x70000000 - 0x70001200 (~4.5KB)
    // Engine B: 0x70001200 - 0x70002400 (~4.5KB)
    // Total: ~9KB < 16KB
    const uintptr_t spBase = 0x70000000 + (engine ? 0x1200 : 0);
    uintptr_t ptr = spBase;

    // Align to 128 bytes for DMA/MMI
    auto align128 = [](uintptr_t p) { return (p + 127) & ~127u; };

    spLayers[0] = reinterpret_cast<uint32_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(uint32_t);
    spLayers[1] = reinterpret_cast<uint32_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(uint32_t);
    spPriorities[0] = reinterpret_cast<int8_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(int8_t);
    spPriorities[1] = reinterpret_cast<int8_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(int8_t);
    spBlendBits[0] = reinterpret_cast<int8_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(int8_t);
    spBlendBits[1] = reinterpret_cast<int8_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(int8_t);
    spWindowMask = reinterpret_cast<uint8_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(uint8_t);
    spScanlineOutput = reinterpret_cast<uint32_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(uint32_t);
    spFastPath16 = reinterpret_cast<uint16_t*>(align128(ptr)); ptr = align128(ptr) + 256 * sizeof(uint16_t);

    spBuffersInitialized = true;
#endif
}

#ifdef NOODS_PROFILE
bool Gpu2D::beginProfilePhase(Gpu2DProfilePhase phase, clock_t &start)
{
    if (!profileEnabled)
        return false;

    runProfile.phaseCount[phase]++;
    bool sampled = profileSample64(runProfile.phaseSampleState[phase],
        phase + (engine ? 0x300u : 0x200u));
    if (sampled)
        start = clock();
    return sampled;
}

void Gpu2D::endProfilePhase(Gpu2DProfilePhase phase, clock_t start, bool sampled)
{
    if (!sampled)
        return;

    runProfile.phaseTicks[phase] += static_cast<uint64_t>(clock() - start);
    runProfile.phaseSamples[phase]++;
}

#if NOODS_PROFILE_LEVEL >= 2
bool Gpu2D::beginExtendedProfile(Gpu2DExtendedMode mode, clock_t &start)
{
    if (!profileEnabled)
        return false;

    runProfile.phaseCount[GPU2D_PROFILE_EXTENDED]++;
    runProfile.extendedModeCount[mode]++;
    bool sampled = profileSample64(runProfile.extendedModeSampleState[mode],
        mode + (engine ? 0x500u : 0x400u));
    if (sampled)
        start = clock();
    return sampled;
}

void Gpu2D::endExtendedProfile(Gpu2DExtendedMode mode, clock_t start,
    clock_t setupEnd, bool sampled, const Gpu2DExtendedCounters &counters)
{
    if (!sampled)
        return;

    clock_t end = clock();
    uint64_t totalTicks = static_cast<uint64_t>(end - start);
    runProfile.phaseTicks[GPU2D_PROFILE_EXTENDED] += totalTicks;
    runProfile.phaseSamples[GPU2D_PROFILE_EXTENDED]++;
    runProfile.extendedModeTicks[mode] += totalTicks;
    runProfile.extendedSetupTicks[mode] +=
        static_cast<uint64_t>(setupEnd - start);
    runProfile.extendedBodyTicks[mode] +=
        static_cast<uint64_t>(end - setupEnd);
    runProfile.extendedModeSamples[mode]++;

    Gpu2DExtendedCounters &total = runProfile.extendedCounters[mode];
    total.pixels += counters.pixels;
    total.windowCulled += counters.windowCulled;
    total.wrapped += counters.wrapped;
    total.rejected += counters.rejected;
    total.vramReads += counters.vramReads;
    total.tileCacheHits += counters.tileCacheHits;
    total.directPageHits += counters.directPageHits;
    total.paletteReads += counters.paletteReads;
    total.transparent += counters.transparent;
    total.writes += counters.writes;
}
#endif
#endif

uint32_t Gpu2D::rgb5ToRgb6(uint32_t color)
{
    return gpu2dRgb5ToRgb6(color);
}

void Gpu2D::drawGbaScanline(int line)
{
    textFrontToBack = false;
    textTopOnly = false;
    textBlendFast = false;
    textCoveredPixels = 0;
    windowMaskReady = false;
    windowAllMask = windowAnyMask = 0x3F;
    const int bgMosaicSize = ((mosaic >> 4) & 0xFu) + 1;
    const int bgMosaicLine =
        (bgMosaicSize > 1) ? (line - (line % bgMosaicSize)) : line;

    // Reload the internal registers at the start of the frame
    if (line == 0)
    {
        internalX[0] = bgX[0];
        internalX[1] = bgX[1];
        internalY[0] = bgY[0];
        internalY[1] = bgY[1];
    }

    // Early-out for full-screen fade (MASTER_BRIGHT or BLDCNT with BLDY==16).
    // GBA uses 15-bit color, so fill values differ from DS 18-bit.
    const uint8_t masterBrightMode = (masterBright >> 14) & 0x3;
    const uint8_t masterBrightFactor = std::min(masterBright & 0x1F, 16);
    const uint8_t blendMode = (bldCnt >> 6) & 0x3;
    const bool bldAllLayers = (bldCnt & 0x3F) == 0x3F;
    const bool blendFullFade = (blendMode == 2 || blendMode == 3) && bldY == 16 && bldAllLayers;

    if ((masterBrightMode == 1 && masterBrightFactor == 16) ||
        (masterBrightMode == 2 && masterBrightFactor == 16) ||
        blendFullFade)
    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_CLEAR);
#endif
        uint16_t fillColor = 0;
        if (masterBrightMode == 1 && masterBrightFactor == 16)
            fillColor = 0x7FFFu; // White in 15-bit
        else if (masterBrightMode == 2 && masterBrightFactor == 16)
            fillColor = 0;       // Black
        else if (blendMode == 2)
            fillColor = 0x7FFFu;
        else
            fillColor = 0;

        gpu2dFill32(&framebuffer[line * 256], 240, fillColor | BIT(15)); // Mark opaque
        return;
    }

    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_CLEAR);
#endif
        // Clear the layers with the backdrop (first palette index).
        // When blending is disabled the lower layer is never populated or
        // consumed, so avoid clearing 240 pixels and metadata unnecessarily.
        uint16_t backdrop = gpu2dLoad16(palette, 0) & ~BIT(15);
        gpu2dFill32(layers[0], 240, backdrop);
        gpu2dFillBytes(priorities[0], 240 * sizeof(uint8_t), 4);
        gpu2dFillBytes(blendBits[0], 240 * sizeof(uint8_t), 5);
        if (bldCnt != 0)
        {
            gpu2dFill32(layers[1], 240, backdrop);
            gpu2dFillBytes(priorities[1], 240 * sizeof(uint8_t), 4);
            gpu2dFillBytes(blendBits[1], 240 * sizeof(uint8_t), 5);
        }
    }

    // Build object-window and normal OBJ ordering in one OAM scan.
    // drawObjects() still renders all window sprites first so later normal
    // sprites observe the complete object-window mask.
    if (dispCnt & BIT(12))
        drawObjects(line, (dispCnt & BIT(15)) != 0);
    if ((dispCnt & 0x0000E000u) && !windowMaskReady)
        buildWindowMask(line);

    // Draw the background layers depending on the BG mode
    switch (dispCnt & 0x7)
    {
        case 0:
            if (dispCnt & BIT(11)) drawText(3, line, bgMosaicLine);
            if (dispCnt & BIT(10)) drawText(2, line, bgMosaicLine);
            if (dispCnt & BIT(9))  drawText(1, line, bgMosaicLine);
            if (dispCnt & BIT(8))  drawText(0, line, bgMosaicLine);
            break;

        case 1:
            if (dispCnt & BIT(10)) drawAffine(2, line);
            if (dispCnt & BIT(9))    drawText(1, line, bgMosaicLine);
            if (dispCnt & BIT(8))    drawText(0, line, bgMosaicLine);
            break;

        case 2:
            if (dispCnt & BIT(11)) drawAffine(3, line);
            if (dispCnt & BIT(10)) drawAffine(2, line);
            break;

        case 3: case 4: case 5:
            if (dispCnt & BIT(10)) drawExtended(2, line);
            break;

        default:
            LOG("Unknown GBA BG mode: %d\n", dispCnt & 0x0007);
            break;
    }

    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_COMPOSE);
#endif
        // Blend the layers to form the final image. With BLDCNT=0
        // every existing branch is a no-op, so avoid walking all 240 pixels.
        if (bldCnt != 0)
        {
            const uint8_t mode = (bldCnt >> 6) & 0x3;
            const uint8_t eva = std::min((bldAlpha >> 0) & 0x1F, 16);
            const uint8_t evb = std::min((bldAlpha >> 8) & 0x1F, 16);
            for (int i = 0; i < 240; i++)
            {

        // Check if blending can/should be performed
        if (layers[0][i] & BIT(25)) // Semi-transparent pixel
        {
            // Force alpha blending if possible, otherwise allow brightness blending or do nothing
            if (bldCnt & BIT(8 + blendBits[1][i])) // Below pixel is blendable
                goto alpha;
            else if (mode < 2 || !(bldCnt & BIT(blendBits[0][i])))
                continue;
        }
        else if (mode == 0 || !(bldCnt & BIT(blendBits[0][i])) || (mode == 1 && !(bldCnt & BIT(8 + blendBits[1][i]))))
        {
            // Do nothing if blending is disabled or not possible
            continue;
        }

        // Skip blending if the pixel is in the bounds of a window that has it disabled
        if ((dispCnt & 0x0000E000u) &&
            !(windowMask[i] & BIT(5)))
            continue;

        // Apply blending, using 15-bit colors in GBA mode
            switch (mode)
            {
            case 1: // Alpha blending
            alpha:
            {
                uint8_t r = std::min<uint32_t>(((layers[0][i] >>  0) & 0x1F) * eva / 16 + ((layers[1][i] >>  0) & 0x1F) * evb / 16, 31);
                uint8_t g = std::min<uint32_t>(((layers[0][i] >>  5) & 0x1F) * eva / 16 + ((layers[1][i] >>  5) & 0x1F) * evb / 16, 31);
                uint8_t b = std::min<uint32_t>(((layers[0][i] >> 10) & 0x1F) * eva / 16 + ((layers[1][i] >> 10) & 0x1F) * evb / 16, 31);
                layers[0][i] = (b << 10) | (g << 5) | r;
                continue;
            }

            case 2: // Brightness increase
            {
                uint8_t r = (layers[0][i] >>  0) & 0x1F; r += (31 - r) * bldY / 16;
                uint8_t g = (layers[0][i] >>  5) & 0x1F; g += (31 - g) * bldY / 16;
                uint8_t b = (layers[0][i] >> 10) & 0x1F; b += (31 - b) * bldY / 16;
                layers[0][i] = (b << 10) | (g << 5) | r;
                continue;
            }

            case 3: // Brightness decrease
            {
                uint8_t r = (layers[0][i] >>  0) & 0x1F; r -= r * bldY / 16;
                uint8_t g = (layers[0][i] >>  5) & 0x1F; g -= g * bldY / 16;
                uint8_t b = (layers[0][i] >> 10) & 0x1F; b -= b * bldY / 16;
                layers[0][i] = (b << 10) | (g << 5) | r;
                continue;
            }
            }
        }
        }

    }

    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_OUTPUT);
#endif
        // Copy the final image to the framebuffer
        memcpy(&framebuffer[line * 256], layers[0], 240 * sizeof(uint32_t));
    }
}

void Gpu2D::drawScanline(int line, bool rawRequired)
{
    textFrontToBack = false;
    textTopOnly = false;
    textBlendFast = false;
    textCoveredPixels = 0;
    windowMaskReady = false;
    windowAllMask = windowAnyMask = 0x3F;
    // Mode 0 in ordered rendering has no consumer of BG priorities
    // after the ordered text pass. OBJ is still rendered first and its
    // priority is retained until a BG replaces it.
    const bool has3D = (dispCnt & (BIT(3) | BIT(8))) == (BIT(3) | BIT(8));
    const bool plainTextMode = (dispCnt & 7) == 0;
    // Normal alpha needs two layers. Brightness/no-effect modes only
    // need the strongest pixel when neither semi-transparent OBJ nor 3D
    // can override the selected blend mode. Missing targets also make
    // normal alpha unobservable. Keep the usual compose path for brightness.
    const unsigned textEffectMode = (bldCnt >> 6) & 3u;
    const bool noSpecialAlpha = !has3D && !(dispCnt & BIT(12));
    const bool topOnlyEffects = noSpecialAlpha &&
        (textEffectMode != 1 || !(bldCnt & 0x3Fu) || !(bldCnt & 0x3F00u));
    textTopOnly = plainTextMode && (bldCnt == 0 || topOnlyEffects);
    textBlendFast = plainTextMode && bldCnt != 0;
#ifdef NOODS_PS2_PORTABLE_TEST
    if (referenceTextRenderer) textTopOnly = textBlendFast = false;
#endif
    // When ordinary text has no OBJ/3D and only the top pixel is
    // observable, neither the lower color nor its priority/ID is read.
    const bool topOnlyNoLower = textTopOnly && textBlendFast && noSpecialAlpha;
    // Reload the internal registers at the start of the frame
    if (line == 0)
    {
        internalX[0] = bgX[0];
        internalX[1] = bgX[1];
        internalY[0] = bgY[0];
        internalY[1] = bgY[1];
    }

    const int bgMosaicSize = ((mosaic >> 4) & 0xFu) + 1;
    const int bgMosaicLine =
        (bgMosaicSize > 1) ? (line - (line % bgMosaicSize)) : line;

    // MASTER_BRIGHT is downstream of display capture. Engine A needs its
    // raw line whenever capture is active or will start on this line.
    // Only the synchronous caller can prove absence of capture. Affine
    // backgrounds still need their internal coordinates advanced.
    const uint8_t masterBrightMode = (masterBright >> 14) & 0x3;
    const uint8_t masterBrightFactor = std::min(masterBright & 0x1F, 16);
    const bool rawObservable = !engine && rawRequired;
    if (!rawObservable && plainTextMode && masterBrightFactor == 16 &&
        (masterBrightMode == 1 || masterBrightMode == 2) &&
        ((dispCnt >> 16) & 3u) != 3)
    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_CLEAR);
#endif
        gpu2dFill32(&framebuffer[line * 256], 256,
            masterBrightMode == 1 ? 0x3FFFFu : 0u);
        return;
    }

    // Without a raw capture consumer, mode 0 replaces the entire line.
    // Text backgrounds have no affine state to advance, so no layer,
    // window or OBJ work can survive this output.
    if (!rawObservable && plainTextMode && ((dispCnt >> 16) & 3u) == 0)
    {
#ifdef NOODS_PS2_PORTABLE_TEST
        if (!referenceTextRenderer)
#endif
        {
#ifdef NOODS_PROFILE
            ProfileScope profile(this, GPU2D_PROFILE_OUTPUT);
#endif
            uint32_t color = 0xFFFFFFFFu;
            if (masterBrightFactor && (masterBrightMode == 1 || masterBrightMode == 2))
            {
                const uint32_t component = masterBrightMode == 1 ? 63u : masterBrightDown[63];
                color = component | (component << 6) | (component << 12);
            }
            gpu2dFill32(&framebuffer[line * 256], 256, color);
            return;
        }
    }

    // With no enabled layers in text mode, the raw line is a uniform
    // backdrop. Engine A must preserve RGB6 before master brightness for
    // capture, including display-off mode. Engine B keeps its RGB5 line.
    const unsigned backdropDisplayMode = (dispCnt >> 16) & 3u;
    if (plainTextMode && (backdropDisplayMode == 1 ||
        (!engine && backdropDisplayMode == 0)) &&
        !(dispCnt & 0x1F00u) && bldCnt == 0)
    {
#ifdef NOODS_PS2_PORTABLE_TEST
        if (!referenceTextRenderer)
#endif
        {
#ifdef NOODS_PROFILE
            ProfileScope profile(this, GPU2D_PROFILE_OUTPUT);
#endif
#if defined(NOODS_PROFILE) && defined(NOODS_PS2)
            if (profileEnabled) runProfile.uniformBackdropLines++;
#endif
            const uint32_t backdrop = gpu2dLoad16(palette, 0) & ~BIT(15);
            const uint32_t rawColor = gpu2dRgb5ToRgb6(backdrop);
            uint32_t color = backdropDisplayMode == 0 ? 0xFFFFFFFFu : rawColor;
            if (masterBrightFactor && (masterBrightMode == 1 || masterBrightMode == 2))
            {
                const uint8_t *table = masterBrightMode == 1 ? masterBrightUp : masterBrightDown;
                color = table[color & 63u] | (table[(color >> 6) & 63u] << 6) |
                    (table[(color >> 12) & 63u] << 12);
            }
            gpu2dFill32(layers[0], 256, engine ? backdrop : rawColor);
            gpu2dFill32(&framebuffer[line * 256], 256, color);
            return;
        }
    }

    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_CLEAR);
#endif
        // Clear the layers with the backdrop (first palette index).
        // BLDCNT=0 makes the lower layer unobservable, matching the top-only
        // pixel path below and halving this fixed scanline clear.
        uint16_t backdrop = gpu2dLoad16(palette, 0) & ~BIT(15);
        gpu2dFill32(layers[0], 256, backdrop);
        if (!textTopOnly || (dispCnt & BIT(12)))
            gpu2dFillBytes(priorities[0], 256 * sizeof(uint8_t), 4);
        gpu2dFillBytes(blendBits[0], 256 * sizeof(uint8_t), 5);
        if (bldCnt != 0 && !topOnlyNoLower)
        {
            gpu2dFill32(layers[1], 256, backdrop);
            gpu2dFillBytes(priorities[1], 256 * sizeof(uint8_t), 4);
            gpu2dFillBytes(blendBits[1], 256 * sizeof(uint8_t), 5);
        }
    }

    // Build object-window and normal OBJ ordering in one OAM scan.
    // drawObjects() still renders all window sprites first so later normal
    // sprites observe the complete object-window mask.
    if (dispCnt & BIT(12))
    {
        bool effectiveObjWindow=(dispCnt & BIT(15))!=0;
        // OBJ-window pixels have no effect when their mask matches outside.
        // Keep the FIFO/unimplemented mode and the reference path intact.
#ifdef NOODS_PS2_PORTABLE_TEST
        if (!referenceTextRenderer)
#endif
        if (((dispCnt>>16)&3u)!=3 && uint8_t(winOut)==uint8_t(winOut>>8))
            effectiveObjWindow=false;
        drawObjects(line,effectiveObjWindow);
    }
    if ((dispCnt & 0x0000E000u) && !windowMaskReady)
        buildWindowMask(line);

    // A window can disable every color effect on this line. No 3D alpha
    // override then survives, even with semi-transparent OBJ enabled.
    // OBJ priorities have already been prepared by the normal clear.
    if (plainTextMode && !has3D && !(windowAnyMask & BIT(5)))
    {
#ifdef NOODS_PS2_PORTABLE_TEST
        if (!referenceTextRenderer)
#endif
            textTopOnly = true;
    }

    // Draw the background layers depending on the BG mode
    switch (dispCnt & 0x7)
    {
        case 0:
        {
            // Mode 0 contains only text backgrounds (including 3D BG0).
            // Visit the strongest layers first so an opaque tile can hide
            // later tile fetch/decode work. Resolve equal priorities by BG ID
            // explicitly instead of relying on the old 3,2,1,0 draw order.
            const uint16_t orderKey = ((dispCnt >> 8) & 15) |
                ((bgCnt[0] & 3) << 4) | ((bgCnt[1] & 3) << 6) |
                ((bgCnt[2] & 3) << 8) | ((bgCnt[3] & 3) << 10);
            if (textOrderKey != orderKey)
            {
                textOrderKey = orderKey;
                textOrderCount = 0;
                for (int bg = 0; bg < 4; bg++)
                {
                    if (!(dispCnt & BIT(8 + bg))) continue;
                    int at = textOrderCount++;
                    while (at && (bgCnt[textOrder[at - 1]] & 3) > (bgCnt[bg] & 3))
                    {
                        textOrder[at] = textOrder[at - 1];
                        at--;
                    }
                    textOrder[at] = bg;
                }
            }
            const int count = textOrderCount;
            // Sorting pays when there are more BGs than observable slots.
            // Keep the original compact path when neither layer can be hidden.
            textFrontToBack = textTopOnly || textBlendFast || count > (bldCnt != 0 ? 2 : 1);
            if (textFrontToBack)
            {
                for (int i = 0; i < count; i++)
                {
                    if (textCoveredPixels == 256)
                    {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                        // A whole skipped BG is still culled work; account
                        // for it using the same sampling policy as drawText.
                        if (profileEnabled)
                            for (int skipped=i; skipped<count; ++skipped)
                                if (profileSample64(runProfile.textDetailSampleState,
                                        0x620u + static_cast<uint32_t>(engine)))
                                {
                                    ++runProfile.textDetailSamples;
                                    ++runProfile.textDetail.calls;
                                    runProfile.textDetail.culledTiles +=
                                        32 + ((bgHOfs[textOrder[skipped]] & 7) != 0);
                                }
#endif
                        break;
                    }
                    textFirstBackground = i == 0;
                    drawText(textOrder[i], line, bgMosaicLine);
                }
            }
            else
            {
                for (int bg = 3; bg >= 0; bg--)
                    if (dispCnt & BIT(8 + bg)) drawText(bg, line, bgMosaicLine);
            }
            break;
        }

        case 1:
            if (dispCnt & BIT(11)) drawAffine(3, line);
            if (dispCnt & BIT(10))   drawText(2, line, bgMosaicLine);
            if (dispCnt & BIT(9))    drawText(1, line, bgMosaicLine);
            if (dispCnt & BIT(8))    drawText(0, line, bgMosaicLine);
            break;

        case 2:
            if (dispCnt & BIT(11)) drawAffine(3, line);
            if (dispCnt & BIT(10)) drawAffine(2, line);
            if (dispCnt & BIT(9))    drawText(1, line, bgMosaicLine);
            if (dispCnt & BIT(8))    drawText(0, line, bgMosaicLine);
            break;

        case 3:
            if (dispCnt & BIT(11)) drawExtended(3, line);
            if (dispCnt & BIT(10))     drawText(2, line, bgMosaicLine);
            if (dispCnt & BIT(9))      drawText(1, line, bgMosaicLine);
            if (dispCnt & BIT(8))      drawText(0, line, bgMosaicLine);
            break;

        case 4:
            if (dispCnt & BIT(11)) drawExtended(3, line);
            if (dispCnt & BIT(10))   drawAffine(2, line);
            if (dispCnt & BIT(9))      drawText(1, line, bgMosaicLine);
            if (dispCnt & BIT(8))      drawText(0, line, bgMosaicLine);
            break;

        case 5:
            if (dispCnt & BIT(11)) drawExtended(3, line);
            if (dispCnt & BIT(10)) drawExtended(2, line);
            if (dispCnt & BIT(9))      drawText(1, line, bgMosaicLine);
            if (dispCnt & BIT(8))      drawText(0, line, bgMosaicLine);
            break;

        case 6:
            if (dispCnt & BIT(10)) drawLarge(2, line);
            break;

        default:
            LOG("Unknown engine %c BG mode: %d\n", ((engine == 0) ? 'A' : 'B'), dispCnt & 0x7);
            break;
    }

    const uint32_t displayMode = (dispCnt >> 16) & 0x3;
    bool directLayerOutput = false;

    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_COMPOSE);
#endif
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        Gpu2DComposeDetailCounters *composeDetail = nullptr;
        if (profileEnabled &&
            profileSample64(runProfile.composeDetailSampleState,
                0x720u + static_cast<uint32_t>(engine)))
        {
            composeDetail = &runProfile.composeDetail;
            runProfile.composeDetailSamples++;
            composeDetail->calls++;
        }
#endif
        // Engine A's composed scanline is also the source for display capture,
        // even when the display is off or shows VRAM. Compose it before master
        // brightness and preserve it in layers[0] for Gpu::scanline256().
        // When no 3D pixels can exist, effects that are masked for the
        // whole scanline or lack their required target are unobservable.
        // Use the packed RGB conversion without traversing the blend tree.
        const bool inactiveBlend = textBlendFast && !has3D &&
            gpu2dBlendUnobservable(bldCnt,(dispCnt&BIT(12))!=0,
                (windowAnyMask&BIT(5))!=0);
        if (bldCnt == 0 || inactiveBlend)
        {
            GPU2D_DETAIL_INC(composeDetail, noBlendCalls, 1);
            GPU2D_DETAIL_INC(composeDetail, inactiveBlendCalls, inactiveBlend);
            if (displayMode == 1 || !engine)
            {
                directLayerOutput = displayMode == 1;
                const uint64_t threeDMask =
                    static_cast<uint64_t>(BIT(26)) |
                    (static_cast<uint64_t>(BIT(26)) << 32);
                uint32_t *output = directLayerOutput
                    ? &framebuffer[line * 256] : layers[0];

                GPU2D_DETAIL_INC(composeDetail, pixels, 256);
                GPU2D_DETAIL_INC(composeDetail, directWrites, 256);
                // All pixels in the specialized text pass are RGB5;
                // no per-pair 3D flag test or fallback can be necessary.
                if (!has3D)
                {
                    GPU2D_DETAIL_INC(composeDetail, rgbConversions, 256);
                    gpu2dConvertRgb5Line(layers[0], output, 256);
                }
                else
                for (int i = 0; i < 256; i += 2)
                {
                    uint64_t pair;
                    std::memcpy(&pair, &layers[0][i], sizeof(pair));

                    if ((pair & threeDMask) == 0)
                    {
                        GPU2D_DETAIL_INC(composeDetail, rgbConversions, 2);
                        pair = gpu2dRgb5PairToRgb6(pair);
                    }
                    else
                    {
                        uint32_t low = static_cast<uint32_t>(pair);
                        uint32_t high = static_cast<uint32_t>(pair >> 32);
                        if (low & BIT(26))
                            GPU2D_DETAIL_INC(composeDetail, threeDPixels, 1);
                        else
                        {
                            GPU2D_DETAIL_INC(composeDetail, rgbConversions, 1);
                            low = gpu2dRgb5ToRgb6(low);
                        }
                        if (high & BIT(26))
                            GPU2D_DETAIL_INC(composeDetail, threeDPixels, 1);
                        else
                        {
                            GPU2D_DETAIL_INC(composeDetail, rgbConversions, 1);
                            high = gpu2dRgb5ToRgb6(high);
                        }
                        pair = static_cast<uint64_t>(low) |
                            (static_cast<uint64_t>(high) << 32);
                    }

                    std::memcpy(&output[i], &pair, sizeof(pair));
                }
            }
        }
        else if (displayMode == 1 || !engine)
        {
            GPU2D_DETAIL_INC(composeDetail, blendedCalls, 1);
            directLayerOutput = displayMode == 1;
            uint32_t *output = directLayerOutput
                ? &framebuffer[line * 256] : layers[0];
            const uint8_t mode = (bldCnt >> 6) & 0x3;
            const bool noWindows = (dispCnt & 0x0000E000u) == 0;
            const bool effectsUnmasked =
                noWindows || (windowAllMask & BIT(5));
            GPU2D_DETAIL_INC(composeDetail, windowedCalls,
                noWindows ? 0 : 1);
            GPU2D_DETAIL_INC(composeDetail, pixels, 256);

            if (topOnlyNoLower)
            {
                // Only brightness can reach here: alpha/no-effect cases
                // were handled above. Never touch uninitialized lower slots.
                const uint8_t *table=mode==2?blendBrightUp:blendBrightDown;
                const uint8_t targets=bldCnt&0x3Fu;
                for (int i=0;i<256;++i)
                {
                    const uint32_t raw=layers[0][i];
                    const bool apply=(targets&BIT(blendBits[0][i])) &&
                        (effectsUnmasked || (windowMask[i]&BIT(5)));
                    if (apply)
                    {
                        output[i]=gpu2dSingleAlpha5(raw,table);
                        GPU2D_DETAIL_INC(composeDetail,brightUp,mode==2);
                        GPU2D_DETAIL_INC(composeDetail,brightDown,mode==3);
                    }
                    else output[i]=gpu2dRgb5ToRgb6(raw);
                    GPU2D_DETAIL_INC(composeDetail,directWrites,1);
                }
                GPU2D_DETAIL_INC(composeDetail,topOnlyBrightLines,1);
            }
            else if (textBlendFast)
            {
                // Resolve BLDCNT's decision tree only when its value changes,
                // rather than performing variable shifts and numerous mode
                // branches on every pixel of a 2D scanline.
                if (blendActionKey != bldCnt)
                {
                    for (unsigned semi = 0; semi < 2; semi++)
                    for (unsigned top = 0; top < 6; top++)
                    for (unsigned lower = 0; lower < 6; lower++)
                        blendActions[(semi << 6) | (top << 3) | lower] =
                            gpu2dBlendAction(bldCnt, top, lower, semi != 0);
                    blendActionKey = bldCnt;
                }
                // Normal 2D alpha uses RGB5 values directly in the term
                // tables; repeated color pairs reuse the last result.
                // Special 3D alpha and brightness remain separate.
                Gpu2DAlpha5Cache localAlphaCache;
                Gpu2DAlpha5Cache &alphaCache = Settings::getThreaded2D() ?
                    localAlphaCache : persistentAlphaCache;
                // The channel-32 terms uniquely identify the clamped
                // coefficients. Palette edits don't change this pure math.
                alphaCache.prepare(alphaMulA[32] | (unsigned(alphaMulB[32])<<8),
                    !Settings::getThreaded2D());
                uint32_t last3D = 0, last3DLower = 0, last3DBlend = 0;
                bool alpha3DPairValid = false;
                auto blend5Cached = [&](uint32_t top, uint32_t lower) -> uint32_t
                {
                    bool hit;
                    GPU2D_DETAIL_INC(composeDetail, alpha5Pixels, 1);
                    const uint32_t color = alphaCache.blend(top, lower, alphaMulA, alphaMulB, hit);
                    GPU2D_DETAIL_INC(composeDetail, alphaPairHits, hit);
                    return color;
                };
                // Modes 0/1 can only select no effect or normal alpha
                // (including the semi-transparent OBJ override). This
                // remains true inside windows; apply the effect-enable bit
                // before blending, without pre-converting RGB5 values or
                // taking the general 3D/brightness decision tree.
                if (!has3D && mode <= 1)
                {
                    for (int base = 0; base < 256; base += 4)
                    {
                        const int action = effectsUnmasked ?
                            gpu2dUniformAlphaAction4(blendBits[0] + base,
                                blendBits[1] + base, blendActions) :
                            gpu2dWindowAlphaAction4(blendBits[0] + base,
                                blendBits[1] + base, blendActions, windowMask + base);
                        if (action == 0)
                        {
                            // No color effect on this four-pixel group.
                            // Preserve metadata with packed RGB conversion.
                            for (int j = base; j < base + 4; j += 2)
                            {
                                uint64_t pair;
                                std::memcpy(&pair, layers[0] + j, sizeof(pair));
                                pair = gpu2dRgb5PairToRgb6(pair);
                                std::memcpy(output + j, &pair, sizeof(pair));
                            }
                            GPU2D_DETAIL_INC(composeDetail, rgbConversions, 4);
                            GPU2D_DETAIL_INC(composeDetail, directWrites, 4);
                            GPU2D_DETAIL_INC(composeDetail, uniformActionGroups, 1);
                            continue;
                        }
                        if (action == 1)
                        {
                            const uint32_t *top = layers[0] + base;
                            const uint32_t *lower = layers[1] + base;
                            const uint32_t a = top[0], b = lower[0];
                            if (a == top[1] && a == top[2] && a == top[3] &&
                                b == lower[1] && b == lower[2] && b == lower[3])
                            {
                                const uint32_t color = blend5Cached(a, b);
                                gpu2dFill32(output + base, 4, color);
                                GPU2D_DETAIL_INC(composeDetail, alpha5Pixels, 3);
                                GPU2D_DETAIL_INC(composeDetail, alphaPairHits, 3);
                                GPU2D_DETAIL_INC(composeDetail, uniformColorGroups, 1);
                            }
                            else
                            {
                                for (int j = 0; j < 4; ++j)
                                    output[base + j] = blend5Cached(top[j], lower[j]);
                            }
                            GPU2D_DETAIL_INC(composeDetail, alphaBlend, 4);
                            GPU2D_DETAIL_INC(composeDetail, directWrites, 4);
                            GPU2D_DETAIL_INC(composeDetail, uniformActionGroups, 1);
                            continue;
                        }
                        // Mixed IDs, semi-transparent OBJ or masked effects:
                        // retain the exact original per-pixel decision.
                        for (int i = base; i < base + 4; ++i)
                        {
                            const uint32_t raw = layers[0][i];
                            const unsigned semi = (raw >> 19) & 64u;
                            GPU2D_DETAIL_INC(composeDetail, semiTransparentPixels, semi != 0);
                            bool alpha = blendActions[semi |
                                (blendBits[0][i] << 3) | blendBits[1][i]] == 1;
                            if (alpha && !effectsUnmasked)
                            {
                                GPU2D_DETAIL_INC(composeDetail, windowChecks, 1);
                                alpha = (windowMask[i] & BIT(5)) != 0;
                                GPU2D_DETAIL_INC(composeDetail, windowRejects, !alpha);
                            }
                            if (alpha)
                            {
                                GPU2D_DETAIL_INC(composeDetail, alphaBlend, 1);
                                output[i] = blend5Cached(raw, layers[1][i]);
                            }
                            else
                            {
                                GPU2D_DETAIL_INC(composeDetail, rgbConversions, 1);
                                output[i] = gpu2dRgb5ToRgb6(raw);
                            }
                            GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                        }
                    }
                }
                else
                for (int i = 0; i < 256; i++)
                {
                    const uint32_t raw = layers[0][i];
                    const bool top3D = has3D && (raw & BIT(26));
                    // Convert RGB5 only on paths that actually consume RGB6.
                    // Most ordinary alpha pixels use the exact cached RGB5
                    // blend below; eagerly converting those pixels is wasted.
                    auto convertTop = [&]() -> uint32_t {
                        if (top3D) return raw;
                        GPU2D_DETAIL_INC(composeDetail, rgbConversions, 1);
                        return gpu2dRgb5ToRgb6(raw);
                    };
                    uint32_t pixel;
                    unsigned action;
                    if (top3D)
                    {
                        GPU2D_DETAIL_INC(composeDetail, threeDPixels, 1);
                        // Only BG0 is 3D, so its lower layer is necessarily
                        // RGB5. Preserve the special alpha-before-window rule.
                        if (bldCnt & BIT(8 + blendBits[1][i]))
                        {
                            GPU2D_DETAIL_INC(composeDetail, special3DAlpha, 1);
                            const uint32_t lower = layers[1][i] & 0x7FFFu;
                            if (alpha3DPairValid && raw == last3D && lower == last3DLower)
                            {
                                GPU2D_DETAIL_INC(composeDetail, alpha3dPairHits, 1);
                            }
                            else
                            {
                                const unsigned a = ((raw >> 18) & 63) + 1;
                                last3DBlend = gpu2dBlend3D(raw, gpu2dRgb5ToRgb6(lower), a);
                                last3D = raw; last3DLower = lower; alpha3DPairValid = true;
                            }
                            output[i] = last3DBlend;
                            GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                            continue;
                        }
                        action = mode >= 2 && (bldCnt & BIT(blendBits[0][i])) ? mode : 0;
                    }
                    else
                    {
                        const unsigned semi = (raw >> 19) & 64u;
                        GPU2D_DETAIL_INC(composeDetail, semiTransparentPixels, semi != 0);
                        action = blendActions[semi |
                            (blendBits[0][i] << 3) | blendBits[1][i]];
                    }
                    if (action != 0)
                    {
                        if (!effectsUnmasked)
                        {
                            GPU2D_DETAIL_INC(composeDetail, windowChecks, 1);
                            if (!(windowMask[i] & BIT(5)))
                            {
                                GPU2D_DETAIL_INC(composeDetail, windowRejects, 1);
                                GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                                output[i] = convertTop();
                                continue;
                            }
                        }
                        if (action == 1)
                        {
                            GPU2D_DETAIL_INC(composeDetail, alphaBlend, 1);
                            const uint32_t lower = layers[1][i];
                            // Even on a 3D-enabled screen the two selected
                            // layers can both be 2D. Keep window/action rules
                            // unchanged, but reuse the exact RGB5 pair path.
                            if (!has3D || !((raw | lower) & BIT(26)))
                            {
                                output[i] = blend5Cached(raw, lower);
                                GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                                continue;
                            }
                            pixel = convertTop();
                            const uint32_t blend = (has3D && (lower & BIT(26)))
                                ? lower : gpu2dRgb5ToRgb6(lower);
                            const uint32_t r = std::min<uint32_t>(
                                alphaMulA[pixel & 63] + alphaMulB[blend & 63], 63);
                            const uint32_t g = std::min<uint32_t>(
                                alphaMulA[(pixel >> 6) & 63] +
                                alphaMulB[(blend >> 6) & 63], 63);
                            const uint32_t b = std::min<uint32_t>(
                                alphaMulA[(pixel >> 12) & 63] +
                                alphaMulB[(blend >> 12) & 63], 63);
                            pixel = (b << 12) | (g << 6) | r;
                        }
                        else
                        {
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
                            if (action == 2) GPU2D_DETAIL_INC(composeDetail, brightUp, 1);
                            else GPU2D_DETAIL_INC(composeDetail, brightDown, 1);
#endif
                            const uint8_t *table = action == 2 ? blendBrightUp : blendBrightDown;
                            pixel = convertTop();
                            pixel = (table[(pixel >> 12) & 63] << 12) |
                                (table[(pixel >> 6) & 63] << 6) | table[pixel & 63];
                        }
                    }
                    else pixel = convertTop();
                    GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                    output[i] = pixel;
                }
            }
            else
            for (int i = 0; i < 256; i++)
            {
                uint32_t pixel = layers[0][i];
                bool forceAlpha = false;

                // Check if blending can/should be performed
                if (pixel & BIT(26)) // 3D pixel
                {
                    GPU2D_DETAIL_INC(composeDetail, threeDPixels, 1);
                    if (bldCnt & BIT(8 + blendBits[1][i]))
                    {
                        GPU2D_DETAIL_INC(composeDetail, special3DAlpha, 1);
                        // 3D alpha blending overrides the normal rules and,
                        // matching the original path, occurs before window
                        // effect masking.
                        uint32_t blend = rgb5ToRgb6(layers[1][i]);
                        uint8_t alphaA = ((pixel >> 18) & 0x3F) + 1;
                        uint8_t alphaB = 64 - alphaA;
                        uint8_t r = std::min<uint32_t>(
                            ((pixel >> 0) & 0x3F) * alphaA / 64 +
                            ((blend >> 0) & 0x3F) * alphaB / 64, 63);
                        uint8_t g = std::min<uint32_t>(
                            ((pixel >> 6) & 0x3F) * alphaA / 64 +
                            ((blend >> 6) & 0x3F) * alphaB / 64, 63);
                        uint8_t b = std::min<uint32_t>(
                            ((pixel >> 12) & 0x3F) * alphaA / 64 +
                            ((blend >> 12) & 0x3F) * alphaB / 64, 63);
                        output[i] = (b << 12) | (g << 6) | r;
                        GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                        continue;
                    }
                    if (mode < 2 || !(bldCnt & BIT(blendBits[0][i])))
                    {
                        output[i] = pixel;
                        continue;
                    }
                }
                else
                {
                    // Convert the pixel to 18-bit since it isn't a 3D pixel.
                    GPU2D_DETAIL_INC(composeDetail, rgbConversions, 1);
                    pixel = rgb5ToRgb6(pixel);

                    if (pixel & BIT(25)) // Semi-transparent object pixel
                    {
                        GPU2D_DETAIL_INC(composeDetail,
                            semiTransparentPixels, 1);
                        if (bldCnt & BIT(8 + blendBits[1][i]))
                            forceAlpha = true;
                        else if (mode < 2 ||
                            !(bldCnt & BIT(blendBits[0][i])))
                        {
                            output[i] = pixel;
                            continue;
                        }
                    }
                    else if (mode == 0 ||
                        !(bldCnt & BIT(blendBits[0][i])) ||
                        (mode == 1 &&
                            !(bldCnt & BIT(8 + blendBits[1][i]))))
                    {
                        output[i] = pixel;
                        continue;
                    }
                }

                // Skip blending if a window disables color effects. Avoid the
                // entire decision tree on the common no-window path.
                if (!effectsUnmasked)
                {
                    GPU2D_DETAIL_INC(composeDetail, windowChecks, 1);
                    if (!(windowMask[i] & BIT(5)))
                    {
                        GPU2D_DETAIL_INC(composeDetail, windowRejects, 1);
                        GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                        output[i] = pixel;
                        continue;
                    }
                }

                // Apply blending, using 18-bit colors in DS mode.
                if (forceAlpha || mode == 1)
                {
                    GPU2D_DETAIL_INC(composeDetail, alphaBlend, 1);
                    uint32_t blend = (layers[1][i] & BIT(26))
                        ? layers[1][i] : rgb5ToRgb6(layers[1][i]);
                    uint8_t r = std::min<uint32_t>(
                        alphaMulA[(pixel >> 0) & 0x3F] +
                        alphaMulB[(blend >> 0) & 0x3F], 63);
                    uint8_t g = std::min<uint32_t>(
                        alphaMulA[(pixel >> 6) & 0x3F] +
                        alphaMulB[(blend >> 6) & 0x3F], 63);
                    uint8_t b = std::min<uint32_t>(
                        alphaMulA[(pixel >> 12) & 0x3F] +
                        alphaMulB[(blend >> 12) & 0x3F], 63);
                    pixel = (b << 12) | (g << 6) | r;
                }
                else if (mode == 2)
                {
                    GPU2D_DETAIL_INC(composeDetail, brightUp, 1);
                    uint8_t r =
                        blendBrightUp[(pixel >> 0) & 0x3F];
                    uint8_t g =
                        blendBrightUp[(pixel >> 6) & 0x3F];
                    uint8_t b =
                        blendBrightUp[(pixel >> 12) & 0x3F];
                    pixel = (b << 12) | (g << 6) | r;
                }
                else if (mode == 3)
                {
                    GPU2D_DETAIL_INC(composeDetail, brightDown, 1);
                    uint8_t r =
                        blendBrightDown[(pixel >> 0) & 0x3F];
                    uint8_t g =
                        blendBrightDown[(pixel >> 6) & 0x3F];
                    uint8_t b =
                        blendBrightDown[(pixel >> 12) & 0x3F];
                    pixel = (b << 12) | (g << 6) | r;
                }

                GPU2D_DETAIL_INC(composeDetail, directWrites, 1);
                output[i] = pixel;
            }
        }

        if (!engine && directLayerOutput)
            std::memcpy(layers[0], &framebuffer[line * 256],
                256 * sizeof(uint32_t));
    }

    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_OUTPUT);
#endif
        // Copy the final image to the framebuffer
        switch (displayMode) // Display mode
        {
            case 0: // Display off
            {
                // Fill the display with white
                // Use the aligned wide-store path already used by backdrop
                // clears. Keep all bits set, including renderer metadata.
                gpu2dFill32(&framebuffer[line * 256], 256, 0xFFFFFFFFu);
                break;
            }

            case 1: // Layers
            {
                if (!directLayerOutput)
                    memcpy(&framebuffer[line * 256], layers[0],
                        256 * sizeof(uint32_t));
                break;
            }

            case 2: // VRAM display
            {
                // Draw raw bitmap data from a VRAM block
                uint32_t address = 0x6800000 + ((dispCnt & 0x000C0000) >> 18) * 0x20000 + line * 256 * 2;
                // A raw display line is at most 512 bytes, aligned within
                // the 4 KiB page. Only use mapped VRAM; bank overlaps or
                // unmapped LCDC still use the ordinary memory semantics.
                const auto *page = core->memory.getDirectReadPage(0, address);
                if (page && (address & 4095u) <= 4096u - 512u)
                {
                    const auto *pixels = page + (address & 4095u);
                    for (int i = 0; i < 256; i++)
                        framebuffer[line * 256 + i] = rgb5ToRgb6(gpu2dLoad16(pixels, i * 2));
                }
                else
                    for (int i = 0; i < 256; i++)
                        framebuffer[line * 256 + i] = rgb5ToRgb6(core->memory.read<uint16_t>(0, address + i * 2));
                break;
            }

            case 3: // Main memory display
            {
                LOG("Unimplemented engine %c display mode: display FIFO\n", ((engine == 0) ? 'A' : 'B'));
                break;
            }
        }
    }

    {
#ifdef NOODS_PROFILE
        ProfileScope profile(this, GPU2D_PROFILE_BRIGHTNESS);
#endif
        // Apply master brightness (DS-only, 18-bit)
        switch ((masterBright >> 14) & 0x3) // Mode
        {
            case 1: // Increase
            {
                uint8_t factor = std::min(masterBright & 0x1F, 16);
                if (!factor)
                    break;
                if (factor == 16)
                {
                    gpu2dFill32(&framebuffer[line * 256], 256, 0x3FFFFu);
                    break;
                }
#ifdef NOODS_PS2_PORTABLE_TEST
                if (!referenceTextRenderer)
#endif
                {
                    gpu2dApplyBrightnessLine(&framebuffer[line*256],256,masterBrightUp);
                    break;
                }
                for (int i = 0; i < 256; i++)
                {
                    uint32_t *pixel =
                        &framebuffer[line * 256 + i];
                    uint8_t r =
                        masterBrightUp[(*pixel >> 0) & 0x3F];
                    uint8_t g =
                        masterBrightUp[(*pixel >> 6) & 0x3F];
                    uint8_t b =
                        masterBrightUp[(*pixel >> 12) & 0x3F];
                    *pixel = (b << 12) | (g << 6) | r;
                }
                break;
            }

            case 2: // Decrease
            {
                uint8_t factor = std::min(masterBright & 0x1F, 16);
                if (!factor)
                    break;
                if (factor == 16)
                {
                    gpu2dFill32(&framebuffer[line * 256], 256, 0);
                    break;
                }
#ifdef NOODS_PS2_PORTABLE_TEST
                if (!referenceTextRenderer)
#endif
                {
                    gpu2dApplyBrightnessLine(&framebuffer[line*256],256,masterBrightDown);
                    break;
                }
                for (int i = 0; i < 256; i++)
                {
                    uint32_t *pixel =
                        &framebuffer[line * 256 + i];
                    uint8_t r =
                        masterBrightDown[(*pixel >> 0) & 0x3F];
                    uint8_t g =
                        masterBrightDown[(*pixel >> 6) & 0x3F];
                    uint8_t b =
                        masterBrightDown[(*pixel >> 12) & 0x3F];
                    *pixel = (b << 12) | (g << 6) | r;
                }
                break;
            }
        }
    }
}

FORCE_INLINE void Gpu2D::buildWindowMask(int line)
{
    if (!(dispCnt & 0x0000E000u))
    {
        windowAllMask = windowAnyMask = 0x3F;
        windowMaskReady = true;
        return;
    }

    const bool win0Y = (dispCnt & BIT(13)) &&
        line >= winY1[0] && line < winY2[0];
    const bool win1Y = (dispCnt & BIT(14)) &&
        line >= winY1[1] && line < winY2[1];
    bool objWindow = (dispCnt & BIT(15)) != 0;
    const uint8_t win0Mask = static_cast<uint8_t>(winIn);
    const uint8_t win1Mask = static_cast<uint8_t>(winIn >> 8);
    const uint8_t objMask = static_cast<uint8_t>(winOut >> 8);
    const uint8_t outsideMask = static_cast<uint8_t>(winOut);
#ifdef NOODS_PS2_PORTABLE_TEST
    const bool optimizedWindow=!referenceTextRenderer;
#else
    constexpr bool optimizedWindow=true;
#endif
    if (optimizedWindow && !core->isGbaMode() && ((dispCnt>>16)&3u)!=3 &&
        objMask==outsideMask) objWindow=false;
    const uint32_t *frameLine = &framebuffer[line * 256];

    // A uniform effective window does not need to inspect OBJ pixels
    // or horizontal boundaries (common during fades and menu transitions).
    const bool uniformWindow =
#ifdef NOODS_PS2_PORTABLE_TEST
        !referenceTextRenderer &&
#endif
        (!win0Y || win0Mask == outsideMask) &&
        (!win1Y || win1Mask == outsideMask) &&
        (!objWindow || objMask == outsideMask);
    if ((!win0Y && !win1Y && !objWindow) || uniformWindow)
    {
        std::memset(windowMask, outsideMask, sizeof(windowMask));
        windowAllMask = windowAnyMask = outsideMask & 0x3F;
        windowMaskReady = true;
        return;
    }
    if (optimizedWindow && !objWindow)
    {
        gpu2dBuildRectWindow(windowMask,win0Y?winX1[0]:0,win0Y?winX2[0]:0,
            win1Y?winX1[1]:0,win1Y?winX2[1]:0,win0Mask,win1Mask,outsideMask,
            windowAllMask,windowAnyMask);
        windowMaskReady=true;
#ifdef NOODS_PROFILE
        if (profileEnabled) runProfile.rectWindowLines++;
#endif
        return;
    }
    uint8_t allMask = 0x3F, anyMask = 0;
    for (int x = 0; x < 256; x++)
    {
        uint8_t mask;
        if (win0Y && x >= winX1[0] && x < winX2[0])
            mask = win0Mask;
        else if (win1Y && x >= winX1[1] && x < winX2[1])
            mask = win1Mask;
        else if (objWindow && (frameLine[x] & BIT(24)))
            mask = objMask;
        else
            mask = outsideMask;

        windowMask[x] = mask;
        allMask &= mask;
        anyMask |= mask;
    }
    windowAllMask = allMask;
    windowAnyMask = anyMask;
    windowMaskReady = true;
}

// These helpers run for every opaque BG texel. At -O2 the R5900 compiler
// otherwise emits calls from the inner loops, repeatedly computing the layer
// addresses and spilling caller registers. Keep the priority/window/blend
// decisions in the caller so its loop can reuse those addresses and values.
FORCE_INLINE bool Gpu2D::bgAbove(int bg, int x, int layer,
    int8_t priority) const
{
    // Preserve the original priority contract: lower priority wins; equal
    // priority BGs use the lower BG ID, and BGs replace an equal-priority OBJ.
    // Other modes and GBA retain their existing back-to-front insertion order.
    return textFrontToBack
        ? (priority < priorities[layer][x] ||
            (priority == priorities[layer][x] && bg <= blendBits[layer][x]))
        : priority <= priorities[layer][x];
}

FORCE_INLINE void Gpu2D::drawBgPixelNoWindow(int bg, int x,
    uint32_t pixel, int8_t priority)
{
    if (bgAbove(bg, x, 0, priority))
    {
        if (textFrontToBack &&
            (bldCnt != 0 ? (blendBits[1][x] >= 4 && blendBits[0][x] < 4)
                         : blendBits[0][x] >= 4))
            textCoveredPixels++;
        // With blending disabled only the top visible layer can affect the
        // final framebuffer. Avoid maintaining the second layer for every BG
        // pixel; it is cleared again before any later scanline can use it.
        if (bldCnt != 0)
        {
            layers[1][x] = layers[0][x];
            priorities[1][x] = priorities[0][x];
            blendBits[1][x] = blendBits[0][x];
        }

        layers[0][x] = pixel;
        priorities[0][x] = priority;
        blendBits[0][x] = bg;
    }
    else if (bldCnt != 0 && bgAbove(bg, x, 1, priority))
    {
        if (textFrontToBack && blendBits[1][x] >= 4) textCoveredPixels++;
        layers[1][x] = pixel;
        priorities[1][x] = priority;
        blendBits[1][x] = bg;
    }
}

FORCE_INLINE void Gpu2D::drawBgPixel(int bg, int line, int x, uint32_t pixel)
{
    (void)line;
    // Skip the pixel if it's in the bounds of a window that has its layer disabled
    if ((dispCnt & 0x0000E000u) &&
        !(windowAllMask & BIT(bg)) &&
        !(windowMask[x] & BIT(bg)))
        return;

    drawBgPixelNoWindow(bg, x, pixel, bgCnt[bg] & 3);
}

FORCE_INLINE void Gpu2D::drawObjPixelNoWindow(int x,
    uint32_t pixel, int8_t priority)
{
    if (!(layers[0][x] & BIT(15)) || priority < priorities[0][x])
    {
        layers[0][x] = pixel;
        priorities[0][x] = priority;
        blendBits[0][x] = 4;
    }
}

void Gpu2D::drawObjPixel(int line, int x, uint32_t pixel, int8_t priority)
{
    // Skip the pixel if it's in the bounds of a window that has objects disabled
    if (dispCnt & 0x0000E000) // Windows enabled
    {
        uint8_t enabled;
        if ((dispCnt & BIT(13)) && x >= winX1[0] && x < winX2[0] && line >= winY1[0] && line < winY2[0])
            enabled = winIn >> 0; // Window 0
        else if ((dispCnt & BIT(14)) && x >= winX1[1] && x < winX2[1] && line >= winY1[1] && line < winY2[1])
            enabled = winIn >> 8; // Window 1
        else if ((dispCnt & BIT(15)) && (framebuffer[line * 256 + x] & BIT(24)))
            enabled = winOut >> 8; // Object window
        else
            enabled = winOut >> 0; // Outside of windows
        if (!(enabled & BIT(4))) return;
    }

    // Draw a pixel to the top layer if the old one is transparent or lower priority
    // Objects are drawn first, and are treated as one layer, so they don't push pixels down
    if (!(layers[0][x] & BIT(15)) || priority < priorities[0][x])
    {
        layers[0][x] = pixel;
        priorities[0][x] = priority;
        blendBits[0][x] = 4;
    }
}

void Gpu2D::drawText(int bg, int line, int mosaicLine)
{
    if (windowMaskReady && !(windowAnyMask & BIT(bg)))
    {
#ifdef NOODS_PS2_PORTABLE_TEST
        if (!referenceTextRenderer)
#endif
            return;
    }
    if (textTopOnly)
        drawTextOrdered<true, true>(bg, line, mosaicLine);
    else if (textBlendFast)
        drawTextOrdered<true, false, true>(bg, line, mosaicLine);
    else if (textFrontToBack)
        drawTextOrdered<true>(bg, line, mosaicLine);
    else
        drawTextOrdered<false>(bg, line, mosaicLine);
}

template<bool Ordered, bool TopOnly, bool FastBlend>
void Gpu2D::drawTextOrdered(int bg, int line, int mosaicLine)
{
#ifdef NOODS_PROFILE
    ProfileScope profile(this, GPU2D_PROFILE_TEXT);
#endif
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    Gpu2DTextDetailCounters *textDetail = nullptr;
    if (profileEnabled && profileSample64(runProfile.textDetailSampleState,
        0x620u + static_cast<uint32_t>(engine)))
    {
        textDetail = &runProfile.textDetail;
        runProfile.textDetailSamples++;
        textDetail->calls++;
    }
#endif

    // Every previously drawn BG precedes this one in the stable priority
    // order. Once the last observable layer is covered by BG pixels across
    // the full line, later BGs cannot contribute, including at equal priority.
    // OBJ/backdrop pixels do not count: a later BG may still outrank them.
    if (Ordered && textCoveredPixels == 256)
    {
        GPU2D_DETAIL_INC(textDetail, culledTiles, 32 + ((bgHOfs[bg] & 7) != 0));
        return;
    }

    // If 3D is enabled, override BG0 in text mode. The normal text path
    // already bypasses per-pixel window checks when no windows are active;
    // do the same here because 3D BG0 can cover all 256 pixels of every line.
    if (!core->isGbaMode() && bg == 0 && (dispCnt & BIT(3)))
    {
        uint32_t *data = core->gpu3DRenderer.getLine(line);
        const bool noWindows = (dispCnt & 0x0000E000u) == 0;
        const bool layerUnmasked =
            noWindows || (windowAllMask & BIT(0));
        GPU2D_DETAIL_INC(textDetail, threeD, 1);
        GPU2D_DETAIL_INC(textDetail, windowed, noWindows ? 0 : 1);
        const int8_t bgPriority = bgCnt[0] & 0x3;
        if (TopOnly || FastBlend)
        {
            const bool objects = (dispCnt & BIT(12)) != 0;
            if (!objects && layerUnmasked && textFirstBackground)
            {
                for (int i = 0; i < 256; ++i)
                {
                    GPU2D_DETAIL_INC(textDetail, pixelsVisited, 1);
                    const uint32_t pixel = data[i];
                    if (!(pixel & 0xFC0000u))
                    {
                        GPU2D_DETAIL_INC(textDetail, transparent, 1);
                        continue;
                    }
                    layers[0][i] = pixel;
                    blendBits[0][i] = 0;
                    if (TopOnly) textCoveredPixels++;
                    GPU2D_DETAIL_INC(textDetail, writes, 1);
                }
                return;
            }
            for (int i = 0; i < 256; i++)
            {
                GPU2D_DETAIL_INC(textDetail, pixelsVisited, 1);
                const uint32_t pixel = data[i];
                if (!(pixel & 0xFC0000u))
                {
                    GPU2D_DETAIL_INC(textDetail, transparent, 1);
                    continue;
                }
                if (!layerUnmasked && !(windowMask[i] & BIT(0)))
                    continue;
                GPU2D_DETAIL_INC(textDetail, writes, 1);
                if (blendBits[0][i] >= 4 &&
                    (!objects || bgPriority <= priorities[0][i]))
                {
                    if (FastBlend && blendBits[0][i] == 4)
                    {
                        layers[1][i] = layers[0][i];
                        priorities[1][i] = priorities[0][i];
                        blendBits[1][i] = 4;
                    }
                    layers[0][i] = pixel;
                    blendBits[0][i] = 0;
                    if (TopOnly) textCoveredPixels++;
                }
                else if (FastBlend && blendBits[1][i] >= 4 &&
                    bgPriority <= priorities[1][i])
                {
                    layers[1][i] = pixel;
                    blendBits[1][i] = 0;
                    textCoveredPixels++;
                }
            }
        }
        else
        if (layerUnmasked)
        {
            for (int i = 0; i < 256; i++)
            {
                GPU2D_DETAIL_INC(textDetail, pixelsVisited, 1);
                if (data[i] & 0xFC0000)
                {
                    GPU2D_DETAIL_INC(textDetail, writes, 1);
                    drawBgPixelNoWindow(0, i, data[i], bgPriority);
                }
                else
                {
                    GPU2D_DETAIL_INC(textDetail, transparent, 1);
                }
            }
        }
        else
        {
            for (int i = 0; i < 256; i++)
            {
                GPU2D_DETAIL_INC(textDetail, pixelsVisited, 1);
                if (data[i] & 0xFC0000)
                {
                    GPU2D_DETAIL_INC(textDetail, writes, 1);
                    drawBgPixel(0, line, i, data[i]);
                }
                else
                {
                    GPU2D_DETAIL_INC(textDetail, transparent, 1);
                }
            }
        }
        return;
    }

    // Get the base data addresses
    uint32_t tileBase  = bgVramAddr + ((dispCnt >> 11) & 0x70000) + ((bgCnt[bg] <<  3) & 0x0F800);
    uint32_t indexBase = bgVramAddr + ((dispCnt >>  8) & 0x70000) + ((bgCnt[bg] << 12) & 0x3C000);

    // Move the tile address to the current line
    int yOffset =
        (((bgCnt[bg] & BIT(6)) ? mosaicLine : line) + bgVOfs[bg]) &
        0x1FF;
    tileBase += (yOffset & 0xF8) << 3;
    const unsigned row = yOffset & 7u;
    const unsigned row4 = row * 4u, row4Flipped = (7u - row) * 4u;
    const unsigned row8 = row * 8u, row8Flipped = (7u - row) * 8u;

    // If the Y-offset exceeds 256 and the background is 512 pixels tall, move to the next 256x256 section
    // If the background is 512 pixels wide, move 2 sections to skip the second X section
    if (yOffset >= 256 && (bgCnt[bg] & BIT(15)))
        tileBase += (bgCnt[bg] & BIT(14)) ? 0x1000 : 0x800;

    const bool gba = core->isGbaMode();
    const bool noWindows = (dispCnt & 0x0000E000u) == 0;
    const bool layerUnmasked =
        noWindows || (windowAllMask & BIT(bg));
    GPU2D_DETAIL_INC(textDetail, windowed, noWindows ? 0 : 1);
    const int8_t bgPriority = bgCnt[bg] & 0x3;
    const int fineX = bgHOfs[bg] & 7;
    const int tileCount = 32 + (fineX != 0);
    int8_t destination[256];
    bool visibleTiles[33] = {};
    const bool simpleTop = Ordered && textFirstBackground &&
        !(dispCnt & BIT(12)) && layerUnmasked;
    if (TopOnly || FastBlend)
    {
        // No per-scanline destination prepass: coverage is checked by tile.
    }
    else if (simpleTop)
        memset(visibleTiles, 1, sizeof(visibleTiles));
    else if (Ordered)
    {
        // A BG visits each destination pixel at most once, so determine its
        // insertion layer once, before touching the tile map or VRAM. Index 0
        // remains transparent and leaves that destination available to later
        // BGs. The lower layer is still required for every nonzero BLDCNT,
        // including semi-transparent OBJ and special 3D alpha composition.
        for (int x = 0; x < 256; x++)
        {
            int target = -1;
            if (layerUnmasked || (windowMask[x] & BIT(bg)))
            {
                if (bgAbove(bg, x, 0, bgPriority)) target = 0;
                else if (bldCnt != 0 && bgAbove(bg, x, 1, bgPriority)) target = 1;
            }
            destination[x] = target;
            if (target >= 0) visibleTiles[(x + fineX) >> 3] = true;
        }
    }

    const bool hasObjects = (dispCnt & BIT(12)) != 0;
    bool freeTile = false, freeLowerTile = false;
    // Bits 2 of the layer IDs distinguish OBJ/backdrop (4/5) from
    // an already painted BG (0..3). Test eight destinations at a time.
    auto tileAvailable = [&](int tileIndex)
    {
        freeTile = simpleTop;
        freeLowerTile = false;
        if (simpleTop) return true;
        const int left = tileIndex * 8 - fineX;
        if (left >= 0 && left <= 248)
        {
            constexpr uint64_t mask = 0x0404040404040404ull;
            const uint64_t ids = gpu2dLoad64(
                reinterpret_cast<const uint8_t *>(blendBits[0]), left);
            const uint64_t lowerIds = FastBlend
                ? gpu2dLoad64(reinterpret_cast<const uint8_t *>(blendBits[1]), left) : 0;
            uint64_t available = FastBlend ? lowerIds & mask : ids & mask;
            if (!available) return false;
            bool tileUnmasked = layerUnmasked;
            if (!layerUnmasked)
            {
                // The per-pixel window mask is already resolved. Align its
                // BG-enable bit to bit 2 of each layer-ID byte and reject
                // a tile before reading its map/indices if no visible pixel
                // can contribute. No byte may carry into an adjacent lane.
                const uint64_t bgMask = 0x0101010101010101ull << bg;
                const uint64_t allowed = gpu2dLoad64(windowMask, left) & bgMask;
                tileUnmasked = allowed == bgMask;
                available &= bg < 2 ? allowed << (2 - bg) : allowed >> (bg - 2);
                if (!available) return false;
            }
            // All backdrop in the top slot implies the lower slot is
            // backdrop too. In that case the first opaque BG doesn't need
            // to copy anything into the lower layer.
            freeTile = tileUnmasked && (hasObjects || FastBlend
                ? ids == 0x0505050505050505ull : available == mask);
            // An already drawn BG outranks every remaining BG. If all
            // eight lower slots are still backdrop, this tile can write
            // directly to the second layer without testing each priority.
            freeLowerTile = FastBlend && tileUnmasked && !(ids & mask) &&
                lowerIds == 0x0505050505050505ull;
            GPU2D_DETAIL_INC(textDetail, directLowerTiles, freeLowerTile);
            return available != 0;
        }
        // At the clipped edges only access in-range pixels.
        for (int x = std::max(0, left); x < std::min(256, left + 8); x++)
            if (blendBits[FastBlend ? 1 : 0][x] >= 4 &&
                (layerUnmasked || (windowMask[x] & BIT(bg)))) return true;
        return false;
    };

    auto putTextPixel = [&](int x, const uint8_t *pal, uint8_t index)
    {
        GPU2D_DETAIL_INC(textDetail, writes, 1);
        if (TopOnly)
        {
            // Once a BG is drawn, no later BG can outrank it (the caller
            // sorted by priority and BG ID). Only existing OBJ may compete.
            if (!freeTile &&
                (blendBits[0][x] < 4 ||
                 (hasObjects && bgPriority > priorities[0][x]) ||
                 (!layerUnmasked && !(windowMask[x] & BIT(bg)))))
            {
                GPU2D_DETAIL_INC(textDetail, rejected, 1);
                return;
            }
            GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
            layers[0][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
            blendBits[0][x] = bg;
            textCoveredPixels++;
            return;
        }
        if (FastBlend)
        {
            // A later (weaker) BG cannot replace a previously painted BG.
            // Retain both layer IDs and the OBJ priority for special alpha
            // and window effects, without precomputing 256 destinations.
            if (freeLowerTile)
            {
                GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
                layers[1][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
                blendBits[1][x] = bg;
                textCoveredPixels++;
                return;
            }
            if (!layerUnmasked && !(windowMask[x] & BIT(bg)))
            {
                GPU2D_DETAIL_INC(textDetail, rejected, 1);
                return;
            }
            if (freeTile || (blendBits[0][x] >= 4 &&
                (!hasObjects || bgPriority <= priorities[0][x])))
            {
                // A backdrop in slot zero implies slot one is already
                // backdrop. Only an actual OBJ must move to the lower slot.
                if (!freeTile && blendBits[0][x] == 4)
                {
                    layers[1][x] = layers[0][x];
                    priorities[1][x] = priorities[0][x];
                    blendBits[1][x] = blendBits[0][x];
                }
                GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
                layers[0][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
                blendBits[0][x] = bg;
            }
            else if (blendBits[1][x] >= 4 &&
                (!hasObjects || bgPriority <= priorities[1][x]))
            {
                GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
                layers[1][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
                blendBits[1][x] = bg;
                textCoveredPixels++;
            }
            else
                GPU2D_DETAIL_INC(textDetail, rejected, 1);
            return;
        }
        if (!Ordered)
        {
            // Keep the original insertion path for single-BG, GBA and mixed
            // modes. Specialization removes all coverage/destination logic.
            if (!layerUnmasked && !(windowMask[x] & BIT(bg)))
            {
                GPU2D_DETAIL_INC(textDetail, rejected, 1);
                return;
            }
            if (bgPriority <= priorities[0][x])
            {
                if (bldCnt != 0)
                {
                    layers[1][x] = layers[0][x];
                    priorities[1][x] = priorities[0][x];
                    blendBits[1][x] = blendBits[0][x];
                }
                GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
                layers[0][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
                priorities[0][x] = bgPriority;
                blendBits[0][x] = bg;
            }
            else if (bldCnt != 0 && bgPriority <= priorities[1][x])
            {
                GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
                layers[1][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
                priorities[1][x] = bgPriority;
                blendBits[1][x] = bg;
            }
            else
                GPU2D_DETAIL_INC(textDetail, rejected, 1);
            return;
        }
        const int target = simpleTop ? 0 : destination[x];
        if (target < 0)
        {
            GPU2D_DETAIL_INC(textDetail, rejected, 1);
            return;
        }
        if (target == 0)
        {
            if (Ordered &&
                (bldCnt != 0 ? (blendBits[1][x] >= 4 && blendBits[0][x] < 4)
                             : blendBits[0][x] >= 4))
                textCoveredPixels++;
            if (bldCnt != 0)
            {
                layers[1][x] = layers[0][x];
                priorities[1][x] = priorities[0][x];
                blendBits[1][x] = blendBits[0][x];
            }
            GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
            layers[0][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
            priorities[0][x] = bgPriority;
            blendBits[0][x] = bg;
        }
        else
        {
            if (Ordered && blendBits[1][x] >= 4) textCoveredPixels++;
            GPU2D_DETAIL_INC(textDetail, paletteReads, 1);
            layers[1][x] = gpu2dLoad16(pal, index * 2) | BIT(15);
            priorities[1][x] = bgPriority;
            blendBits[1][x] = bg;
        }
    };
    Gpu2DDirectPageCache indexPageCache;
    // Only reuse row contents during synchronous rendering. Threaded mode
    // retains live memory reads, and no cache persists across scanlines.
    const bool cacheRows = !Settings::getThreaded2D();

    // H-offset fine scroll is constant across the whole scanline. Iterate 32
    // tiles when aligned and fetch the 33rd only when a partial tile is
    // actually visible. Advance tile-map X directly instead of rebuilding the
    // wrapped pixel coordinate for every tile.
    const int firstTileX = (bgHOfs[bg] >> 3) & 0x3F;
    const bool wide = (bgCnt[bg] & BIT(14)) != 0;

    // One 32-tile map row is 64-byte aligned, so all entries fit in
    // a single direct page. Wide backgrounds have at most two such
    // rows. Resolve a row lazily after tile culling; no hash/tag lookup
    // is necessary for subsequent entries in the same half.
    const uint8_t *mapRows[2] = {};
    bool resolvedRows[2] = {};
    auto readTile = [&](unsigned tileX) -> uint16_t {
        const unsigned half = wide ? (tileX >> 5) : 0;
        const unsigned column = (tileX & 31u) * 2u;
        const uint32_t address = tileBase + half * 0x800u;
#ifdef NOODS_PS2_PORTABLE_TEST
        if (referenceTextRenderer)
            return core->memory.read<uint16_t>(gba, address + column);
#endif
        if (!resolvedRows[half])
        {
            const uint8_t *page = core->memory.getDirectReadPage(gba, address);
            if (page)
                mapRows[half] = page + (address & 0xFFFu);
            // Threaded rendering retains the previous retry policy for
            // unavailable mappings; synchronous maps cannot change here.
            resolvedRows[half] = page || cacheRows;
            if (page) GPU2D_DETAIL_INC(textDetail, tilePageMaps, 1);
        }
        else if (mapRows[half])
            GPU2D_DETAIL_INC(textDetail, tilePageHits, 1);
        if (mapRows[half]) return gpu2dLoad16(mapRows[half], column);
        GPU2D_DETAIL_INC(textDetail, tileFallbackReads, 1);
        return core->memory.read<uint16_t>(gba, address + column);
    };

    uint8_t *extendedPalette = nullptr;
    if ((bgCnt[bg] & BIT(7)) && (dispCnt & BIT(30)))
    {
        // Extended-palette slot selection depends only on the BG, not on the
        // individual tile, so resolve it once per scanline.
        int slot = (bg < 2 && (bgCnt[bg] & BIT(13))) ? (bg + 2) : bg;
        if (!extPalettes[slot])
            return;
        extendedPalette = extPalettes[slot];
    }

    // Draw a line
    if (bgCnt[bg] & BIT(7)) // 8-bit
    {
        GPU2D_DETAIL_INC(textDetail, mode8, 1);
        Gpu2DTextRowCache<uint64_t> rowCache;
        Gpu2DOpaqueTextCache<8, uint64_t> opaqueCache;
        Gpu2DSparseTextCache<8, uint64_t> sparseCache;
        for (int tileIndex = 0; tileIndex < tileCount; tileIndex++)
        {
            GPU2D_DETAIL_INC(textDetail, tiles, 1);
            if ((TopOnly || FastBlend) ? !tileAvailable(tileIndex) : (Ordered && !visibleTiles[tileIndex]))
            {
                GPU2D_DETAIL_INC(textDetail, culledTiles, 1);
                continue;
            }
            const int i = tileIndex << 3;
            const int tileX = (firstTileX + tileIndex) & 0x3F;
            const uint16_t tile = readTile(tileX);
            uint8_t *page = nullptr;

            GPU2D_DETAIL_INC(textDetail, hFlipTiles, (tile & BIT(10)) ? 1 : 0);
            GPU2D_DETAIL_INC(textDetail, vFlipTiles, (tile & BIT(11)) ? 1 : 0);

            // Get the tile's palette. Extended slot selection was already
            // resolved once for this scanline above.
            uint8_t *pal = extendedPalette
                ? &extendedPalette[(tile & 0xF000) >> 3]
                : palette;

            // Get the palette indices for the current line of the tile, flipped vertically if enabled
            uint32_t indexAddr = indexBase + (tile & 0x3FF) * 64 + ((tile & BIT(11)) ? row8Flipped : row8);
            uint64_t indices;
            page = nullptr;
            const bool rowHit = cacheRows && rowCache.lookup(indexAddr, indices);
            if (rowHit)
            {
                GPU2D_DETAIL_INC(textDetail, rowCacheHits, 1);
            }
            else if (indexPageCache.lookup(indexAddr, page))
            {
                GPU2D_DETAIL_INC(textDetail, indexPageHits, 1);
                indices = gpu2dLoad64(page, indexAddr & 0xFFFu);
            }
            else if ((page = core->memory.getDirectReadPage(gba, indexAddr)))
            {
                GPU2D_DETAIL_INC(textDetail, indexPageMaps, 1);
                indexPageCache.store(indexAddr, page);
                indices = gpu2dLoad64(page, indexAddr & 0xFFFu);
            }
            else
            {
                GPU2D_DETAIL_INC(textDetail, indexFallbackReads, 2);
                indices = core->memory.read<uint32_t>(gba, indexAddr) |
                    (static_cast<uint64_t>(core->memory.read<uint32_t>(gba, indexAddr + 4)) << 32);
            }

            if (cacheRows && !rowHit) rowCache.store(indexAddr, indices);
            // A zero row is entirely transparent regardless of flip/scroll.
            if (!indices)
            {
                GPU2D_DETAIL_INC(textDetail, transparent, 8);
                continue;
            }

            // Draw the current line of the tile, flipped horizontally if enabled
            const int xStep = (tile & BIT(10)) ? -1 : 1;
            const int firstX = i - fineX + ((tile & BIT(10)) ? 7 : 0);
            int begin, end;
            gpu2dVisibleTextTile(firstX, xStep, begin, end);
            if (begin >= end)
                continue;
            if ((TopOnly || FastBlend) && (freeTile || freeLowerTile) &&
                begin == 0 && end == 8 && gpu2dTextRowOpaque8(indices))
            {
                const int left = i - fineX;
                const unsigned slot = freeLowerTile ? 1 : 0;
                const unsigned paletteReads = opaqueCache.write(
                    layers[slot] + left, pal, indices, xStep < 0, cacheRows);
                const uint64_t ids = 0x0101010101010101ull * bg;
                std::memcpy(blendBits[slot] + left, &ids, sizeof(ids));
                if (TopOnly || freeLowerTile)
                    textCoveredPixels += 8;
                GPU2D_DETAIL_INC(textDetail, pixelsVisited, 8);
                GPU2D_DETAIL_INC(textDetail, writes, 8);
                GPU2D_DETAIL_INC(textDetail, paletteReads, paletteReads);
                GPU2D_DETAIL_INC(textDetail, uniformRows, paletteReads == 1);
                GPU2D_DETAIL_INC(textDetail, opaqueRowHits, paletteReads == 0);
                (void)paletteReads;
                continue;
            }
            if ((TopOnly || FastBlend) && (freeTile || freeLowerTile) &&
                begin == 0 && end == 8)
            {
                const int left = i - fineX;
                const unsigned slot = freeLowerTile ? 1 : 0;
                bool hit;
                const unsigned writes = sparseCache.write(
                    layers[slot] + left, blendBits[slot] + left,
                    pal, indices, xStep < 0, bg, cacheRows, hit);
                if (TopOnly || freeLowerTile) textCoveredPixels += writes;
                GPU2D_DETAIL_INC(textDetail, pixelsVisited, 8);
                GPU2D_DETAIL_INC(textDetail, writes, writes);
                GPU2D_DETAIL_INC(textDetail, transparent, 8 - writes);
                GPU2D_DETAIL_INC(textDetail, paletteReads, hit ? 0 : writes);
                GPU2D_DETAIL_INC(textDetail, sparseRowHits, hit);
                (void)writes;
                continue;
            }
            const unsigned flipMask=xStep<0?7u:0u;
            const int left=i-fineX;
            const unsigned visited=gpu2dVisitTextTexels<8>(indices,begin,end,
                [&](unsigned j,unsigned index) {
                    putTextPixel(left+static_cast<int>(j^flipMask),pal,
                        static_cast<uint8_t>(index));
                });
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (textDetail)
            {
                const int rowEnd=gpu2dTextRowEnd<8>(indices);
                const unsigned visible=std::max(0,std::min(end,rowEnd)-begin);
                textDetail->pixelsVisited+=rowEnd;
                textDetail->clipped+=rowEnd-visible;
                textDetail->transparent+=visible-visited;
            }
#endif
            (void)visited;
        }
    }
    else // 4-bit
    {
        GPU2D_DETAIL_INC(textDetail, mode4, 1);
        Gpu2DTextRowCache<uint32_t> rowCache;
        Gpu2DOpaqueTextCache<4, uint32_t> opaqueCache;
        Gpu2DSparseTextCache<4, uint32_t> sparseCache;
        for (int tileIndex = 0; tileIndex < tileCount; tileIndex++)
        {
            GPU2D_DETAIL_INC(textDetail, tiles, 1);
            if ((TopOnly || FastBlend) ? !tileAvailable(tileIndex) : (Ordered && !visibleTiles[tileIndex]))
            {
                GPU2D_DETAIL_INC(textDetail, culledTiles, 1);
                continue;
            }
            const int i = tileIndex << 3;
            const int tileX = (firstTileX + tileIndex) & 0x3F;
            const uint16_t tile = readTile(tileX);
            uint8_t *page = nullptr;

            GPU2D_DETAIL_INC(textDetail, hFlipTiles, (tile & BIT(10)) ? 1 : 0);
            GPU2D_DETAIL_INC(textDetail, vFlipTiles, (tile & BIT(11)) ? 1 : 0);

            // Get the tile's palette
            // In 4-bit mode, the tile can select from multiple 16-color palettes
            uint8_t *pal = &palette[(tile & 0xF000) >> 7];

            // Get the palette indices for the current line of the tile, flipped vertically if enabled
            uint32_t indexAddr = indexBase + (tile & 0x3FF) * 32 + ((tile & BIT(11)) ? row4Flipped : row4);
            uint32_t indices;
            page = nullptr;
            const bool rowHit = cacheRows && rowCache.lookup(indexAddr, indices);
            if (rowHit)
            {
                GPU2D_DETAIL_INC(textDetail, rowCacheHits, 1);
            }
            else if (indexPageCache.lookup(indexAddr, page))
            {
                GPU2D_DETAIL_INC(textDetail, indexPageHits, 1);
                indices = gpu2dLoad32(page, indexAddr & 0xFFFu);
            }
            else if ((page = core->memory.getDirectReadPage(gba, indexAddr)))
            {
                GPU2D_DETAIL_INC(textDetail, indexPageMaps, 1);
                indexPageCache.store(indexAddr, page);
                indices = gpu2dLoad32(page, indexAddr & 0xFFFu);
            }
            else
            {
                GPU2D_DETAIL_INC(textDetail, indexFallbackReads, 1);
                indices = core->memory.read<uint32_t>(gba, indexAddr);
            }

            if (cacheRows && !rowHit) rowCache.store(indexAddr, indices);
            // Fast path: a zero row is entirely transparent (8 pixels).
            // Each 4bpp tile row = 8 pixels = 32 bits. Check once and skip.
            if (!indices)
            {
                GPU2D_DETAIL_INC(textDetail, transparent, 8);
                continue;
            }

            // Draw the current line of the tile, flipped horizontally if enabled
            const int xStep = (tile & BIT(10)) ? -1 : 1;
            const int firstX = i - fineX + ((tile & BIT(10)) ? 7 : 0);
            int begin, end;
            gpu2dVisibleTextTile(firstX, xStep, begin, end);
            if (begin >= end)
                continue;
            if ((TopOnly || FastBlend) && (freeTile || freeLowerTile) &&
                begin == 0 && end == 8 && gpu2dTextRowOpaque4(indices))
            {
                const int left = i - fineX;
                const unsigned slot = freeLowerTile ? 1 : 0;
                const unsigned paletteReads = opaqueCache.write(
                    layers[slot] + left, pal, indices, xStep < 0, cacheRows);
                const uint64_t ids = 0x0101010101010101ull * bg;
                std::memcpy(blendBits[slot] + left, &ids, sizeof(ids));
                if (TopOnly || freeLowerTile)
                    textCoveredPixels += 8;
                GPU2D_DETAIL_INC(textDetail, pixelsVisited, 8);
                GPU2D_DETAIL_INC(textDetail, writes, 8);
                GPU2D_DETAIL_INC(textDetail, paletteReads, paletteReads);
                GPU2D_DETAIL_INC(textDetail, uniformRows, paletteReads == 1);
                GPU2D_DETAIL_INC(textDetail, opaqueRowHits, paletteReads == 0);
                (void)paletteReads;
                continue;
            }
            if ((TopOnly || FastBlend) && (freeTile || freeLowerTile) &&
                begin == 0 && end == 8)
            {
                const int left = i - fineX;
                const unsigned slot = freeLowerTile ? 1 : 0;
                bool hit;
                const unsigned writes = sparseCache.write(
                    layers[slot] + left, blendBits[slot] + left,
                    pal, indices, xStep < 0, bg, cacheRows, hit);
                if (TopOnly || freeLowerTile) textCoveredPixels += writes;
                GPU2D_DETAIL_INC(textDetail, pixelsVisited, 8);
                GPU2D_DETAIL_INC(textDetail, writes, writes);
                GPU2D_DETAIL_INC(textDetail, transparent, 8 - writes);
                GPU2D_DETAIL_INC(textDetail, paletteReads, hit ? 0 : writes);
                GPU2D_DETAIL_INC(textDetail, sparseRowHits, hit);
                (void)writes;
                continue;
            }
            const unsigned flipMask=xStep<0?7u:0u;
            const int left=i-fineX;
            const unsigned visited=gpu2dVisitTextTexels<4>(indices,begin,end,
                [&](unsigned j,unsigned index) {
                    putTextPixel(left+static_cast<int>(j^flipMask),pal,
                        static_cast<uint8_t>(index));
                });
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
            if (textDetail)
            {
                const int rowEnd=gpu2dTextRowEnd<4>(indices);
                const unsigned visible=std::max(0,std::min(end,rowEnd)-begin);
                textDetail->pixelsVisited+=rowEnd;
                textDetail->clipped+=rowEnd-visible;
                textDetail->transparent+=visible-visited;
            }
#endif
            (void)visited;
        }
    }
}

void Gpu2D::drawAffine(int bg, int line)
{
    bool cullWindow = (dispCnt & 0x0000E000u) && windowMaskReady &&
        !(windowAllMask & BIT(bg));
#ifdef NOODS_PS2_PORTABLE_TEST
    if (referenceTextRenderer) cullWindow = false;
#endif

#ifdef NOODS_PROFILE
    ProfileScope profile(this, GPU2D_PROFILE_AFFINE);
#endif

    if (cullWindow && !(windowAnyMask & BIT(bg)))
    {
#ifdef NOODS_PROFILE
        if (profileEnabled) runProfile.affineHiddenLines++;
#endif
        internalX[bg - 2] += bgPB[bg - 2];
        internalY[bg - 2] += bgPD[bg - 2];
        return;
    }

    // Get the base data addresses
    uint32_t tileBase  = bgVramAddr + ((bgCnt[bg] & 0x1F00) >> 8) * 0x0800 + ((dispCnt & 0x38000000) >> 27) * 0x10000;
    uint32_t indexBase = bgVramAddr + ((bgCnt[bg] & 0x003C) >> 2) * 0x4000 + ((dispCnt & 0x07000000) >> 24) * 0x10000;

    // Get the background's size. Classic affine sizes are always powers of two.
    const int size = 128 << ((bgCnt[bg] & 0xC000) >> 14);
    const int tilesPerRow = size >> 3;
    const bool wrap = bg < 2 || (bgCnt[bg] & BIT(13));

    // Increment the fixed-point affine coordinates instead of multiplying by
    // the pixel index on every iteration. This is the same stepper already
    // validated by the extended-background renderer.
    Gpu2DAffineLineStepper coordinates(internalX[bg - 2], internalY[bg - 2],
        bgPA[bg - 2], bgPC[bg - 2]);
    const bool gba = core->isGbaMode();
    const bool noWindows = (dispCnt & 0x0000E000u) == 0;
    const bool layerUnmasked =
        noWindows || (windowAllMask & BIT(bg));
    const int8_t bgPriority = bgCnt[bg] & 0x3;
    auto putBgPixel = [&](int x, uint32_t pixel)
    {
        if (layerUnmasked || cullWindow)
            drawBgPixelNoWindow(bg, x, pixel, bgPriority);
        else
            drawBgPixel(bg, line, x, pixel);
    };
    Gpu2DLastAddressCache<uint8_t> tileCache;
    Gpu2DDirectPageCache tilePageCache;
    Gpu2DDirectPageCache indexPageCache;

    // Draw a line
    for (int i = 0; i < 256; i++)
    {
        int rotscaleX = coordinates.x();
        int rotscaleY = coordinates.y();
        coordinates.advance();
        if (cullWindow && !(windowMask[i] & BIT(bg))) continue;

        // Handle display area overflow. Since size is a power of two, a mask
        // is exactly equivalent to positive modulo and avoids two divisions.
        if (wrap)
        {
            rotscaleX = gpu2dWrapPowerOfTwo(rotscaleX, size);
            rotscaleY = gpu2dWrapPowerOfTwo(rotscaleY, size);
        }
        else if (rotscaleX < 0 || rotscaleX >= size ||
            rotscaleY < 0 || rotscaleY >= size) // Transparent
        {
            continue;
        }

        // Get the current tile. Adjacent affine pixels often remain in the
        // same tile, and their tile/index bytes usually remain in one VRAM page.
        uint32_t tileAddr = tileBase +
            (rotscaleY >> 3) * tilesPerRow + (rotscaleX >> 3);
        uint8_t tile;
        if (!tileCache.lookup(tileAddr, tile))
        {
            uint8_t *page = nullptr;
            if (tilePageCache.lookup(tileAddr, page))
                tile = page[tileAddr & 0xFFFu];
            else if ((page = core->memory.getDirectReadPage(gba, tileAddr)))
            {
                tilePageCache.store(tileAddr, page);
                tile = page[tileAddr & 0xFFFu];
            }
            else
                tile = core->memory.read<uint8_t>(gba, tileAddr);
            tileCache.store(tileAddr, tile);
        }

        // Get the palette index for the current pixel of the tile.
        uint32_t indexAddr = indexBase + tile * 64 +
            (rotscaleY & 7) * 8 + (rotscaleX & 7);
        uint8_t *page = nullptr;
        uint8_t index;
        if (indexPageCache.lookup(indexAddr, page))
            index = page[indexAddr & 0xFFFu];
        else if ((page = core->memory.getDirectReadPage(gba, indexAddr)))
        {
            indexPageCache.store(indexAddr, page);
            index = page[indexAddr & 0xFFFu];
        }
        else
            index = core->memory.read<uint8_t>(gba, indexAddr);

        // Draw a pixel
        if (index)
            putBgPixel(i, gpu2dLoad16(palette, index * 2) | BIT(15));
    }

    // Increment the internal registers at the end of the scanline
    internalX[bg - 2] += bgPB[bg - 2];
    internalY[bg - 2] += bgPD[bg - 2];
}

void Gpu2D::drawExtended(int bg, int line)
{
    bool cullWindow = (dispCnt & 0x0000E000u) && windowMaskReady &&
        !(windowAllMask & BIT(bg));
#ifdef NOODS_PS2_PORTABLE_TEST
    if (referenceTextRenderer) cullWindow = false;
#endif

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL < 2
    ProfileScope profile(this, GPU2D_PROFILE_EXTENDED);
#endif

    const bool gba = core->isGbaMode();
    const uint16_t control = bgCnt[bg];
    const bool bitmap = gba || (control & BIT(7));
    const bool directColor = bitmap &&
        ((gba && (dispCnt & 0x0007) != 4) || (!gba && (control & BIT(2))));
    const int affine = bg - 2;

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    Gpu2DExtendedMode extendedMode = bitmap
        ? (directColor ? GPU2D_EXTENDED_DIRECT : GPU2D_EXTENDED_INDEXED)
        : GPU2D_EXTENDED_TILED;
    clock_t extendedStart = 0;
    clock_t extendedSetupEnd = 0;
    Gpu2DExtendedCounters extendedCounters;
    bool extendedSampled = beginExtendedProfile(extendedMode, extendedStart);
#define GPU2D_EXT_COUNT(field, amount) \
    do { if (extendedSampled) extendedCounters.field += (amount); } while (0)
#else
#define GPU2D_EXT_COUNT(field, amount) do {} while (0)
#endif

    if (cullWindow && !(windowAnyMask & BIT(bg)))
    {
#ifdef NOODS_PROFILE
        if (profileEnabled) runProfile.affineHiddenLines++;
#if NOODS_PROFILE_LEVEL >= 2
        GPU2D_EXT_COUNT(pixels, 256);
        GPU2D_EXT_COUNT(windowCulled, 256);
        if (extendedSampled) extendedSetupEnd = clock();
        endExtendedProfile(extendedMode, extendedStart, extendedSetupEnd,
            extendedSampled, extendedCounters);
#endif
#endif
        internalX[affine] += bgPB[affine];
        internalY[affine] += bgPD[affine];
        return;
    }
    const bool precheckedWindow = cullWindow ||
        !(dispCnt & 0x0000E000u) || (windowAllMask & BIT(bg));
    const int8_t priority = control & 3;
    auto putPixel = [&](int x, uint32_t color)
    {
        if (precheckedWindow) drawBgPixelNoWindow(bg, x, color, priority);
        else drawBgPixel(bg, line, x, color);
    };

    if (bitmap)
    {
        uint32_t dataBase = bgVramAddr;
        int sizeX, sizeY;

        // Get information about the bitmap data
        if (gba)
        {
            // Get the base data address
            dataBase += ((control & 0x1F00) >> 8) * 0x0800;

            // Modes 4 and 5 have two bitmaps; one can be drawn while the other is displayed
            // Draw the second bitmap if enabled
            if ((dispCnt & BIT(4)) && (dispCnt & 0x0007) > 3)
                dataBase += 0xA000;

            // Get the bitmap size
            switch (dispCnt & 0x0007)
            {
                case 5:  sizeX = 160; sizeY = 128; break;
                default: sizeX = 240; sizeY = 160; break;
            }
        }
        else
        {
            // Get the base data address
            dataBase += ((control & 0x1F00) >> 8) * 0x4000;

            // Get the bitmap size
            switch ((control & 0xC000) >> 14)
            {
                case 0: sizeX = 128; sizeY = 128; break;
                case 1: sizeX = 256; sizeY = 256; break;
                case 2: sizeX = 512; sizeY = 256; break;
                case 3: sizeX = 512; sizeY = 512; break;
            }
        }

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (extendedSampled)
            extendedSetupEnd = clock();
#endif

        const bool wrap = (control & BIT(13)) != 0;
        Gpu2DAffineLineStepper coordinates(internalX[affine], internalY[affine],
            bgPA[affine], bgPC[affine]);

        if (directColor)
        {
            // Draw a line
            for (int i = 0; i < 256; i++)
            {
                // Calculate the rotscaled coordinates relative to the background
                int rotscaleX = coordinates.x();
                int rotscaleY = coordinates.y();
                coordinates.advance();
                GPU2D_EXT_COUNT(pixels, 1);
                if (cullWindow && !(windowMask[i] & BIT(bg)))
                {
                    GPU2D_EXT_COUNT(windowCulled, 1);
                    continue;
                }

                // Handle display area overflow
                if (wrap)
                {
                    if (!gba)
                    {
                        // DS extended bitmap dimensions are powers of two.
                        rotscaleX &= sizeX - 1;
                        rotscaleY &= sizeY - 1;
                    }
                    else
                    {
                        rotscaleX %= sizeX;
                        if (rotscaleX < 0) rotscaleX += sizeX;
                        rotscaleY %= sizeY;
                        if (rotscaleY < 0) rotscaleY += sizeY;
                    }
                    GPU2D_EXT_COUNT(wrapped, 1);
                }
                else if (rotscaleX < 0 || rotscaleX >= sizeX || rotscaleY < 0 || rotscaleY >= sizeY) // Transparent
                {
                    GPU2D_EXT_COUNT(rejected, 1);
                    continue;
                }

                // Draw a pixel, ignoring transparency in GBA mode
                GPU2D_EXT_COUNT(vramReads, 1);
                uint16_t pixel = (static_cast<uint16_t>(gba) << 15) |
                    core->memory.read<uint16_t>(gba,
                        dataBase + (rotscaleY * sizeX + rotscaleX) * 2);
                if (pixel & BIT(15))
                {
                    GPU2D_EXT_COUNT(writes, 1);
                    putPixel(i, pixel);
                }
                else
                {
                    GPU2D_EXT_COUNT(transparent, 1);
                }
            }
        }
        else // 256 color bitmap
        {
            // Draw a line
            for (int i = 0; i < 256; i++)
            {
                // Calculate the rotscaled coordinates relative to the background
                int rotscaleX = coordinates.x();
                int rotscaleY = coordinates.y();
                coordinates.advance();
                GPU2D_EXT_COUNT(pixels, 1);
                if (cullWindow && !(windowMask[i] & BIT(bg)))
                {
                    GPU2D_EXT_COUNT(windowCulled, 1);
                    continue;
                }

                // Handle display area overflow
                if (wrap)
                {
                    if (!gba)
                    {
                        // DS extended bitmap dimensions are powers of two.
                        rotscaleX &= sizeX - 1;
                        rotscaleY &= sizeY - 1;
                    }
                    else
                    {
                        rotscaleX %= sizeX;
                        if (rotscaleX < 0) rotscaleX += sizeX;
                        rotscaleY %= sizeY;
                        if (rotscaleY < 0) rotscaleY += sizeY;
                    }
                    GPU2D_EXT_COUNT(wrapped, 1);
                }
                else if (rotscaleX < 0 || rotscaleX >= sizeX || rotscaleY < 0 || rotscaleY >= sizeY) // Transparent
                {
                    GPU2D_EXT_COUNT(rejected, 1);
                    continue;
                }

                // Get the palette index for the current pixel
                GPU2D_EXT_COUNT(vramReads, 1);
                uint8_t index = core->memory.read<uint8_t>(gba,
                    dataBase + rotscaleY * sizeX + rotscaleX);

                // Draw a pixel
                if (index)
                {
                    GPU2D_EXT_COUNT(paletteReads, 1);
                    GPU2D_EXT_COUNT(writes, 1);
                    putPixel(i, gpu2dLoad16(palette, index * 2) | BIT(15));
                }
                else
                {
                    GPU2D_EXT_COUNT(transparent, 1);
                }
            }
        }
    }
    else // Extended affine
    {
        // Get the base data addresses
        uint32_t tileBase  = bgVramAddr + ((control & 0x1F00) >> 8) * 0x0800 + ((dispCnt & 0x38000000) >> 27) * 0x10000;
        uint32_t indexBase = bgVramAddr + ((control & 0x003C) >> 2) * 0x4000 + ((dispCnt & 0x07000000) >> 24) * 0x10000;

        // Get the background's size
        int size = 128 << ((control & 0xC000) >> 14);
        const bool wrap = bg < 2 || (control & BIT(13));
        const bool extendedPalette = (dispCnt & BIT(30)) != 0;

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
        if (extendedSampled)
            extendedSetupEnd = clock();
#endif

        Gpu2DAffineLineStepper coordinates(internalX[affine], internalY[affine],
            bgPA[affine], bgPC[affine]);
        Gpu2DLastAddressCache<uint16_t> tileCache;
        Gpu2DDirectPageCache tilePageCache;
        Gpu2DDirectPageCache indexPageCache;

        // Draw a line
        for (int i = 0; i < 256; i++)
        {
            // Calculate the rotscaled coordinates relative to the background
            int rotscaleX = coordinates.x();
            int rotscaleY = coordinates.y();
            coordinates.advance();
            GPU2D_EXT_COUNT(pixels, 1);
            if (cullWindow && !(windowMask[i] & BIT(bg)))
            {
                GPU2D_EXT_COUNT(windowCulled, 1);
                continue;
            }

            // Handle display area overflow
            if (wrap)
            {
                rotscaleX = gpu2dWrapPowerOfTwo(rotscaleX, size);
                rotscaleY = gpu2dWrapPowerOfTwo(rotscaleY, size);
                GPU2D_EXT_COUNT(wrapped, 1);
            }
            else if (rotscaleX < 0 || rotscaleX >= size || rotscaleY < 0 || rotscaleY >= size) // Transparent
            {
                GPU2D_EXT_COUNT(rejected, 1);
                continue;
            }

            // Get the current tile
            uint32_t tileAddr = tileBase +
                gpu2dExtendedTileOffset(rotscaleX, rotscaleY, size);
            uint16_t tile;
            if (!tileCache.lookup(tileAddr, tile))
            {
                GPU2D_EXT_COUNT(vramReads, 1);
                uint8_t *page = nullptr;
                if (tilePageCache.lookup(tileAddr, page))
                {
                    GPU2D_EXT_COUNT(directPageHits, 1);
                    tile = gpu2dLoad16(page, tileAddr & 0xFFFu);
                }
                else if ((page = core->memory.getDirectReadPage(gba, tileAddr)))
                {
                    tilePageCache.store(tileAddr, page);
                    tile = gpu2dLoad16(page, tileAddr & 0xFFFu);
                }
                else
                {
                    tile = core->memory.read<uint16_t>(gba, tileAddr);
                }
                tileCache.store(tileAddr, tile);
            }
            else
            {
                GPU2D_EXT_COUNT(tileCacheHits, 1);
            }

            // Get the tile's palette
            uint8_t *pal;
            if (extendedPalette)
            {
                // In extended palette mode, the tile can select from multiple 256-color palettes
                if (!extPalettes[bg])
                {
                    GPU2D_EXT_COUNT(transparent, 1);
                    continue;
                }
                pal = &extPalettes[bg][(tile & 0xF000) >> 3];
            }
            else // Standard palette
            {
                pal = palette;
            }

            // Get the palette index for the current pixel of the tile, flipped vertically or horizontally if enabled
            uint32_t indexAddr = indexBase +
                gpu2dExtendedPixelOffset(tile, rotscaleX, rotscaleY);
            GPU2D_EXT_COUNT(vramReads, 1);
            uint8_t *page = nullptr;
            uint8_t index;
            if (indexPageCache.lookup(indexAddr, page))
            {
                GPU2D_EXT_COUNT(directPageHits, 1);
                index = page[indexAddr & 0xFFFu];
            }
            else if ((page = core->memory.getDirectReadPage(gba, indexAddr)))
            {
                indexPageCache.store(indexAddr, page);
                index = page[indexAddr & 0xFFFu];
            }
            else
            {
                index = core->memory.read<uint8_t>(gba, indexAddr);
            }

            // Draw a pixel
            if (index)
            {
                GPU2D_EXT_COUNT(paletteReads, 1);
                GPU2D_EXT_COUNT(writes, 1);
                putPixel(i, gpu2dLoad16(pal, index * 2) | BIT(15));
            }
            else
            {
                GPU2D_EXT_COUNT(transparent, 1);
            }
        }
    }

#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    endExtendedProfile(extendedMode, extendedStart, extendedSetupEnd,
        extendedSampled, extendedCounters);
#endif
#undef GPU2D_EXT_COUNT

    // Increment the internal registers at the end of the scanline
    internalX[affine] += bgPB[affine];
    internalY[affine] += bgPD[affine];
}

void Gpu2D::drawLarge(int bg, int line)
{
    bool cullWindow = (dispCnt & 0x0000E000u) && windowMaskReady &&
        !(windowAllMask & BIT(bg));
#ifdef NOODS_PS2_PORTABLE_TEST
    if (referenceTextRenderer) cullWindow = false;
#endif

#ifdef NOODS_PROFILE
    ProfileScope profile(this, GPU2D_PROFILE_LARGE);
#endif

    if (cullWindow && !(windowAnyMask & BIT(bg)))
    {
#ifdef NOODS_PROFILE
        if (profileEnabled) runProfile.affineHiddenLines++;
#endif
        internalX[bg - 2] += bgPB[bg - 2];
        internalY[bg - 2] += bgPD[bg - 2];
        return;
    }

    // Get the bitmap size
    int sizeX, sizeY;
    if (((bgCnt[bg] & 0xC000) >> 14) == 0)
    {
        sizeX =  512;
        sizeY = 1024;
    }
    else
    {
        sizeX = 1024;
        sizeY =  512;
    }

    Gpu2DAffineLineStepper coordinates(internalX[bg - 2], internalY[bg - 2],
        bgPA[bg - 2], bgPC[bg - 2]);
    Gpu2DDirectPageCache pageCache;
    const bool wrap = bgCnt[bg] & BIT(13);
    const bool precheckedWindow = cullWindow ||
        !(dispCnt & 0x0000E000u) || (windowAllMask & BIT(bg));
    const int8_t priority = bgCnt[bg] & 3;
    // Draw a line
    for (int i = 0; i < 256; i++)
    {
        int rotscaleX = coordinates.x();
        int rotscaleY = coordinates.y();
#ifdef NOODS_PS2_PORTABLE_TEST
        if (referenceTextRenderer)
        {
            // Independent original multiply-and-read path for the oracle.
            rotscaleX = (internalX[bg - 2] + bgPA[bg - 2] * i) >> 8;
            rotscaleY = (internalY[bg - 2] + bgPC[bg - 2] * i) >> 8;
        }
#endif
        coordinates.advance();
        if (cullWindow && !(windowMask[i] & BIT(bg))) continue;

        // Handle display area overflow
        if (wrap) // Wraparound
        {
            // Large bitmap dimensions are always powers of two.
            rotscaleX &= sizeX - 1;
            rotscaleY &= sizeY - 1;
        }
        else if (rotscaleX < 0 || rotscaleX >= sizeX || rotscaleY < 0 || rotscaleY >= sizeY) // Transparent
        {
            continue;
        }

        // A full large bitmap requires 512KB of VRAM, but engine B can only use 128KB
        // For engine B, wrap the 128KB bitmap 4 times to cover the full area
        if (engine == 1)
            rotscaleY &= (sizeY / 4) - 1;

        // Get the palette index for the current pixel
        const uint32_t addr = bgVramAddr + rotscaleY * sizeX + rotscaleX;
        uint8_t *page = nullptr;
        uint8_t index;
#ifdef NOODS_PS2_PORTABLE_TEST
        if (referenceTextRenderer)
            index = core->memory.read<uint8_t>(0, addr);
        else
#endif
        if (pageCache.lookup(addr, page))
            index = page[addr & 0xFFFu];
        else if ((page = core->memory.getDirectReadPage(0, addr)))
        {
            pageCache.store(addr, page);
            index = page[addr & 0xFFFu];
        }
        else
            index = core->memory.read<uint8_t>(0, addr);

        // Draw a pixel
        if (index)
        {
            const uint32_t color = gpu2dLoad16(palette, index * 2) | BIT(15);
            if (precheckedWindow) drawBgPixelNoWindow(bg, i, color, priority);
            else drawBgPixel(bg, line, i, color);
        }
    }

    // Increment the internal registers at the end of the scanline
    internalX[bg - 2] += bgPB[bg - 2];
    internalY[bg - 2] += bgPD[bg - 2];
}

void Gpu2D::drawObjects(int line, bool window)
{
#ifdef NOODS_PROFILE
    ProfileScope profile(this, GPU2D_PROFILE_OBJECTS);
#endif
#if defined(NOODS_PROFILE) && NOODS_PROFILE_LEVEL >= 2
    Gpu2DObjDetailCounters *objDetail = nullptr;
    if (profileEnabled && profileSample64(runProfile.objDetailSampleState,
        0x6A0u + static_cast<uint32_t>(engine)))
    {
        objDetail = &runProfile.objDetail;
        runProfile.objDetailSamples++;
        objDetail->calls++;
        objDetail->windowCalls += window ? 1u : 0u;
    }
#endif

    const bool gba = core->isGbaMode();
    const bool noWindows = (dispCnt & 0x0000E000u) == 0;
    const int objMosaicSize = ((mosaic >> 12) & 0xFu) + 1;
    const int objMosaicLine =
        (objMosaicSize > 1) ? (line - (line % objMosaicSize)) : line;
    uint32_t *frameLine = &framebuffer[line * 256];

    // Win0/Win1 can be resolved before OBJ drawing when object-window is not
    // active. With object-window enabled, render its sprites first and build
    // the complete mask exactly at the boundary before normal OBJ pixels.
    if (!noWindows && !window && !windowMaskReady)
        buildWindowMask(line);

    // The DS ordering means accepted pixels are final in the OBJ pass.
    // GBA retains its original transparent-pixel priority behavior.
#ifdef NOODS_PS2
    const bool orderedCoverage = !gba
#ifdef NOODS_PS2_PORTABLE_TEST
        && !referenceTextRenderer
#endif
        ;
#else
    const bool orderedCoverage = false;
#endif
    // The rectangular/effectively uniform window already excludes every
    // normal OBJ. Avoid even looking at the OAM snapshot/buckets, while
    // leaving true OBJ-window sprites to the normal pass.
    if (orderedCoverage && !window && windowMaskReady && !(windowAnyMask & BIT(4)))
    {
#if defined(NOODS_PROFILE) && defined(NOODS_PS2)
        if (profileEnabled) runProfile.objMaskSkipLines++;
#endif
        return;
    }
    Gpu2DObjCoverage coverage;
    bool coverageWindowReady = false;
    auto putObjPixel = [&](int x, uint32_t pixel, int8_t priority)
    {
        GPU2D_DETAIL_INC(objDetail, pixelWrites, 1);
        if (orderedCoverage && (noWindows || windowMaskReady))
        {
            if (!coverageWindowReady && !noWindows && !(windowAllMask & BIT(4)) &&
                !(windowMask[x] & BIT(4))) return;
            if (!coverage.claim(x)) return;
            layers[0][x]=pixel;
            priorities[0][x]=priority;
            blendBits[0][x]=4;
            return;
        }
        if (noWindows || (windowMaskReady && (windowAllMask & BIT(4))))
        {
            drawObjPixelNoWindow(x, pixel, priority);
        }
        else if (windowMaskReady)
        {
            if (windowMask[x] & BIT(4))
                drawObjPixelNoWindow(x, pixel, priority);
        }
        else
        {
            // Only reachable while object-window sprites are still being
            // generated; retain the original exact decision tree as fallback.
            drawObjPixel(line, x, pixel, priority);
        }
    };
    auto canReadObjPixel = [&](int px, int type)
    {
        // A normal DS OBJ which has already lost the ordered competition
        // cannot affect blending. Never apply this to GBA or OBJ-window.
        return !orderedCoverage || type == 2 ||
            (!noWindows && !windowMaskReady) ||
            (coverage.canClaim(px) &&
                (coverageWindowReady || noWindows || (windowAllMask & BIT(4)) ||
                    (windowMask[px] & BIT(4))));
    };
    Gpu2DDirectPageCache objectPageCache;

    auto readObject8 = [&](uint32_t address) -> uint8_t
    {
        GPU2D_DETAIL_INC(objDetail, texels, 1);
        uint8_t *page = nullptr;
        if (objectPageCache.lookup(address, page))
        {
            GPU2D_DETAIL_INC(objDetail, pageHits, 1);
            return page[address & 0xFFFu];
        }
        if ((page = core->memory.getDirectReadPage(gba, address)))
        {
            GPU2D_DETAIL_INC(objDetail, pageMaps, 1);
            objectPageCache.store(address, page);
            return page[address & 0xFFFu];
        }
        GPU2D_DETAIL_INC(objDetail, fallbackReads, 1);
        return core->memory.read<uint8_t>(gba, address);
    };

    auto readObject16 = [&](uint32_t address) -> uint16_t
    {
        GPU2D_DETAIL_INC(objDetail, texels, 1);
        uint8_t *page = nullptr;
        if (objectPageCache.lookup(address, page))
        {
            GPU2D_DETAIL_INC(objDetail, pageHits, 1);
            return gpu2dLoad16(page, address & 0xFFFu);
        }
        if ((page = core->memory.getDirectReadPage(gba, address)))
        {
            GPU2D_DETAIL_INC(objDetail, pageMaps, 1);
            objectPageCache.store(address, page);
            return gpu2dLoad16(page, address & 0xFFFu);
        }
        GPU2D_DETAIL_INC(objDetail, fallbackReads, 1);
        return core->memory.read<uint16_t>(gba, address);
    };

    auto readObject32 = [&](uint32_t address) -> uint32_t
    {
        uint8_t *page = nullptr;
        const uint32_t offset = address & 0xFFFu;
        if (offset <= 0xFFCu && objectPageCache.lookup(address, page))
        {
            GPU2D_DETAIL_INC(objDetail, pageHits, 1);
            return gpu2dLoad32(page, offset);
        }
        if (offset <= 0xFFCu &&
            (page = core->memory.getDirectReadPage(gba, address)))
        {
            GPU2D_DETAIL_INC(objDetail, pageMaps, 1);
            objectPageCache.store(address, page);
            return gpu2dLoad32(page, offset);
        }
        GPU2D_DETAIL_INC(objDetail, fallbackReads, 1);
        return core->memory.read<uint32_t>(gba, address);
    };

    auto readObject64 = [&](uint32_t address) -> uint64_t
    {
        uint8_t *page = nullptr;
        const uint32_t offset = address & 0xFFFu;
        if (offset <= 0xFF8u && objectPageCache.lookup(address, page))
        {
            GPU2D_DETAIL_INC(objDetail, pageHits, 1);
            return gpu2dLoad64(page, offset);
        }
        if (offset <= 0xFF8u &&
            (page = core->memory.getDirectReadPage(gba, address)))
        {
            GPU2D_DETAIL_INC(objDetail, pageMaps, 1);
            objectPageCache.store(address, page);
            return gpu2dLoad64(page, offset);
        }
        GPU2D_DETAIL_INC(objDetail, fallbackReads, 2);
        return static_cast<uint64_t>(
            core->memory.read<uint32_t>(gba, address)) |
            (static_cast<uint64_t>(
                core->memory.read<uint32_t>(gba, address + 4)) << 32);
    };

    // Classify OAM once per frame using Y-bucket tables.
    // Built at line 0 (after VBlank OAM copy) or when OAM is dirty.
    // Keep fallback buffers alive until the rendering loop below finishes.
    uint8_t localWindowOrder[128];
    uint8_t localNormalOrder[128];
    const uint8_t *windowOrder = localWindowOrder;
    const uint8_t *normalOrder = localNormalOrder;
    uint8_t windowCount = 0;
    uint8_t normalCount = 0;
    uint8_t priorityOrder[4][128];
    uint8_t priorityCount[4] = {};

#ifdef NOODS_PS2
    const bool cacheable = !gba && !Settings::getThreaded2D() && line >= 0 && line < 192
#ifdef NOODS_PS2_PORTABLE_TEST
        && !referenceTextRenderer
#endif
        ;
    if (cacheable)
    {
        bool rebuild = !objBucketsValid || objCacheWindow != window ||
            objCacheMosaic != objMosaicSize;
        if (!rebuild && !gpu2dOamEqual(objOamSnapshot, oam))
        {
            unsigned changed=0, operations=0;
            rebuild = !gpu2dPatchObjBuckets(objLineBuckets,objOamSnapshot,oam,
                window,objMosaicSize,changed,operations);
            // Keep the snapshot current even when only X, palette, tile
            // or affine coefficients changed.
            if (!rebuild)
            {
                std::memcpy(objOamSnapshot, oam, 1024);
#ifdef NOODS_PROFILE
                if (profileEnabled)
                {
                    if (changed)
                    {
                        runProfile.objOrderPatches++;
                        runProfile.objOrderPatchOperations+=operations;
                    }
                    else runProfile.objOrderAvoidedRebuilds++;
                }
#endif
            }
        }
        if (rebuild)
        {
            std::memcpy(objOamSnapshot, oam, 1024);
#ifdef NOODS_PROFILE
            if (profileEnabled) runProfile.objOrderInvalidations++;
#endif
            objCacheWindow = window;
            objCacheMosaic = objMosaicSize;
            gpu2dBuildObjBuckets(objLineBuckets, oam, window, objMosaicSize);
            objBucketsValid = true;
        }
    }

    // Use pre-built bucket for this scanline
    if (cacheable)
    {
        const Gpu2DObjLineBucket &bucket = objLineBuckets[line];
        windowCount = bucket.windowCount;
        normalCount = bucket.normalCount;
        windowOrder = bucket.order;
        normalOrder = bucket.order + windowCount;

#ifdef NOODS_PROFILE
        if (profileEnabled) runProfile.objOrderHits++;
#endif

        // Early-out: no sprites on this line
        if (windowCount == 0 && normalCount == 0)
        {
            GPU2D_DETAIL_INC(objDetail, culledSprites, 1);
            return;
        }
    }
    else
#endif
    {
        // Non-cacheable path (GBA, threaded, or out of bounds) - original logic
        windowCount = 0;
        normalCount = 0;

        for (int i = 0; i < 128; i++)
        {
            GPU2D_DETAIL_INC(objDetail, spritesScanned, 1);
            const uint8_t byte = oam[i * 8 + 1];
            const uint8_t type = (byte >> 2) & 0x3;
            if ((byte & 0x3) == 2)
            {
                GPU2D_DETAIL_INC(objDetail, spritesDisabled, 1);
                continue;
            }

            if (type == 2)
            {
                if (window)
                    localWindowOrder[windowCount++] = static_cast<uint8_t>(i);
                else
                    GPU2D_DETAIL_INC(objDetail, spritesDisabled, 1);
            }
            else
            {
                if (gba)
                    localNormalOrder[normalCount++] = static_cast<uint8_t>(i);
                else
                {
                    const unsigned priority = (oam[i * 8 + 5] >> 2) & 3;
                    priorityOrder[priority][priorityCount[priority]++] = i;
                }
            }
        }

        if (!gba)
            for (int priority = 0; priority < 4; priority++)
                for (int i = 0; i < priorityCount[priority]; i++)
                    localNormalOrder[normalCount++] = priorityOrder[priority][i];
    }
    const int orderedCount =
        static_cast<int>(windowCount) + static_cast<int>(normalCount);
    for (int order = 0; order < orderedCount; order++)
    {
        if (!noWindows && window && !windowMaskReady &&
            order == static_cast<int>(windowCount))
        {
            buildWindowMask(line);
        }

        // Window sprites have already populated the mask. If normal
        // DS OBJ pixels are disabled for the full line, none of the
        // remaining sprites can change either layer or the window.
        if (orderedCoverage && windowMaskReady && !(windowAnyMask & BIT(4)) &&
            order >= static_cast<int>(windowCount))
        {
            GPU2D_DETAIL_INC(objDetail, culledSprites, orderedCount - order);
            break;
        }

        // When many normal sprites compete on a partially masked line,
        // make window visibility part of their shared coverage bitmap.
        // This rejects fully masked spans before VRAM/affine work and
        // eliminates per-texel window checks. Wait until OBJ-window has
        // finished, because it may change the mask.
        if (orderedCoverage && order == static_cast<int>(windowCount) &&
            normalCount >= 16 && windowMaskReady &&
            (windowAnyMask & BIT(4)) && !(windowAllMask & BIT(4)))
        {
            coverage.restrictWindow(windowMask);
            coverageWindowReady = true;
#if defined(NOODS_PROFILE) && defined(NOODS_PS2)
            if (profileEnabled) runProfile.objWindowCoverageLines++;
#endif
        }

        const int i = (order < windowCount)
            ? windowOrder[order]
            : normalOrder[order - windowCount];
        const uint8_t byte = oam[i * 8 + 1];
        const uint8_t type = (byte >> 2) & 0x3;

        // Get the current object
        // Each object takes up 8 bytes in memory, but the last 2 bytes are reserved for rotscale
        uint16_t object[3] =
        {
            (uint16_t)gpu2dLoad16(oam, i * 8 + 0),
            (uint16_t)gpu2dLoad16(oam, i * 8 + 2),
            (uint16_t)gpu2dLoad16(oam, i * 8 + 4)
        };

        // Determine the dimensions of the object. This runs for every
        // active sprite on every scanline, so use the OAM shape/size code as a
        // direct lookup instead of a 12-way branch.
        static const uint8_t objectWidth[16] =
        {
             8, 16, 32, 64,
            16, 32, 32, 64,
             8,  8, 16, 32,
             0,  0,  0,  0
        };
        static const uint8_t objectHeight[16] =
        {
             8, 16, 32, 64,
             8,  8, 16, 32,
            16, 32, 32, 64,
             0,  0,  0,  0
        };
        const uint8_t dimensionCode =
            static_cast<uint8_t>(((object[0] >> 12) & 0xC) |
                ((object[1] >> 14) & 0x3));
        const int width = objectWidth[dimensionCode];
        const int height = objectHeight[dimensionCode];
        if (!width)
        {
            LOG("Unknown object dimensions: shape=%d, size=%d\n",
                (object[0] >> 14) & 0x3, (object[1] >> 14) & 0x3);
            continue;
        }

        // Double the object bounds for rotscale objects with the double size bit set
        int width2 = width, height2 = height;
        if ((object[0] & 0x0300) == 0x0300)
        {
            width2  *= 2;
            height2 *= 2;
        }

        // Get the Y coordinate and wrap it around if it exceeds the screen bounds
        int y = object[0] & 0xFF;
        if (y >= 192) y -= 256;

        // Don't draw anything if the current scanline lies outside of the object's bounds
        int spriteY =
            ((object[0] & BIT(12)) ? objMosaicLine : line) - y;
        if (spriteY < 0 || spriteY >= height2)
        {
            GPU2D_DETAIL_INC(objDetail, spritesOutsideY, 1);
            continue;
        }
        GPU2D_DETAIL_INC(objDetail, spritesVisible, 1);

        // Get the X coordinate and wrap it around if it exceeds the screen bounds
        int x = object[1] & 0x1FF;
        if (x >= 256) x -= 512;

        // Objects are higher priority than background layers, so the priority is given a little boost
        int8_t priority = ((object[2] >> 10) & 0x3) - 1;

        if (!gba && type != 2)
        {
            // A covered sprite cannot contribute to any later BG/blend
            // operation: the OBJ pass retains only the winning OBJ. Reject
            // before affine setup, texture fetches or palette reads. Bounds
            // include affine double-size; transparent holes in earlier
            // sprites stay uncovered and keep this fallback live.
            const int left = std::max(0, x);
            const int right = std::min(256, x + width2);
            bool visible = false;
            if (orderedCoverage && (noWindows || windowMaskReady))
                visible = (noWindows || (windowAnyMask & BIT(4))) &&
                    coverage.hasSpace(left,right);
            else
                for (int px = left; px < right; px++)
                {
                    if (!noWindows && windowMaskReady && !(windowMask[px] & BIT(4)))
                        continue;
                    if (!(layers[0][px] & BIT(15)) || priority < priorities[0][px])
                    {
                        visible = true;
                        break;
                    }
                }
            if (!visible)
            {
                GPU2D_DETAIL_INC(objDetail, culledSprites, 1);
                continue;
            }
        }

        // Draw bitmap objects
        if (!gba && type == 3)
        {
            GPU2D_DETAIL_INC(objDetail, bitmapSprites, 1);
            uint32_t dataBase;
            int bitmapWidth;

            // Determine the address and width of the bitmap
            if (dispCnt & BIT(6)) // 1D mapping
            {
                dataBase = objVramAddr + (object[2] & 0x3FF) * ((dispCnt & BIT(22)) ? 256 : 128);
                bitmapWidth = width;
            }
            else // 2D mapping
            {
                uint8_t xMask = (dispCnt & BIT(5)) ? 0x1F : 0x0F;
                dataBase = objVramAddr + (object[2] & xMask) * 0x10 + (object[2] & 0x3FF & ~xMask) * 0x80;
                bitmapWidth = (dispCnt & BIT(5)) ? 256 : 128;
            }

            if (object[0] & BIT(8)) // Rotscale
            {
                // Get the rotscale parameters
                int16_t params[4] =
                {
                    (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x06),
                    (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x0E),
                    (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x16),
                    (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x1E)
                };

                // Preclip to the visible screen and seed the exact affine
                // coordinates at the first visible pixel.
                int jStart = std::max(0, -x);
                int jEnd = std::min(width2, 256 - x);
                GPU2D_DETAIL_INC(objDetail, clipped,
                    width2 - std::max(0, jEnd - jStart));
#ifdef NOODS_PS2_PORTABLE_TEST
                if (referenceTextRenderer) { jStart = 0; jEnd = width2; }
#endif
                const int centeredY = spriteY - height2 / 2;
                const int centeredX = jStart - width2 / 2;
                Gpu2DAffineLineStepper objectCoordinates(
                    params[0] * centeredX + params[1] * centeredY,
                    params[2] * centeredX + params[3] * centeredY,
                    params[0], params[2]);

                // Draw the visible portion of the object.
                for (int j = jStart; j < jEnd; j++)
                {
                    int rotscaleX = objectCoordinates.x() + width / 2;
                    int rotscaleY = objectCoordinates.y() + height / 2;
                    objectCoordinates.advance();

                    int offset = x + j;
#ifdef NOODS_PS2_PORTABLE_TEST
                    if (offset < 0 || offset >= 256) continue;
#endif
                    if (rotscaleX < 0 || rotscaleX >= width) continue;
                    if (rotscaleY < 0 || rotscaleY >= height) continue;
                    if (!canReadObjPixel(offset, type)) continue;

                    // Draw a pixel
                    uint16_t pixel = readObject16(
                        dataBase + (rotscaleY * bitmapWidth + rotscaleX) * 2);
                    if (pixel & BIT(15))
                        putObjPixel(offset, pixel, priority);
                }
            }
            else
            {
                // Clip once and walk the bitmap row sequentially. A normal
                // OBJ line is at most 128 bytes, so it almost always stays on
                // one direct VRAM page and avoids a cache lookup per pixel.
                int jStart = (x < 0) ? -x : 0;
                int jEnd = width;
                if (x + jEnd > 256)
                    jEnd = 256 - x;
                if (jStart < 0) jStart = 0;
                if (jEnd > width) jEnd = width;
                GPU2D_DETAIL_INC(objDetail, clipped,
                    static_cast<uint64_t>(
                        width - (jEnd > jStart ? jEnd - jStart : 0)));

                if (jStart < jEnd)
                {
                    uint32_t address = dataBase +
                        (spriteY * bitmapWidth + jStart) * 2;
                    uint32_t directTag = 0xFFFFFFFFu;
                    uint8_t *directPage = nullptr;

                    for (int j = jStart; j < jEnd; j++, address += 2)
                    {
                        if (!canReadObjPixel(x + j, type)) continue;
                        GPU2D_DETAIL_INC(objDetail, texels, 1);
                        const uint32_t tag = address >> 12;
                        if (tag != directTag)
                        {
                            directTag = tag;
                            if (objectPageCache.lookup(address, directPage))
                            {
                                GPU2D_DETAIL_INC(objDetail, pageHits, 1);
                            }
                            else
                            {
                                directPage =
                                    core->memory.getDirectReadPage(gba, address);
                                if (directPage)
                                {
                                    GPU2D_DETAIL_INC(objDetail, pageMaps, 1);
                                    objectPageCache.store(address, directPage);
                                }
                            }
                        }

                        uint16_t pixel;
                        if (directPage &&
                            (address & 0xFFFu) <= 0xFFEu)
                        {
                            pixel = gpu2dLoad16(directPage, address & 0xFFFu);
                        }
                        else
                        {
                            GPU2D_DETAIL_INC(objDetail, fallbackReads, 1);
                            pixel =
                                core->memory.read<uint16_t>(gba, address);
                        }

                        if (pixel & BIT(15))
                            putObjPixel(x + j, pixel, priority);
                        else
                            GPU2D_DETAIL_INC(objDetail, transparent, 1);
                    }
                }
            }

            continue;
        }

        // Get the base tile address
        uint32_t tileBase;
        if (gba)
        {
            tileBase = 0x6010000 + (object[2] & 0x3FF) * 32;
        }
        else
        {
            // On the DS, the boundary between tiles can be 32, 64, 128, or 256 bytes for 1D tile mapping
            uint16_t bound = (dispCnt & BIT(4)) ? (32 << ((dispCnt >> 20) & 0x3)) : 32;
            tileBase = objVramAddr + (object[2] & 0x3FF) * bound;
        }

        if (object[0] & BIT(8)) // Rotscale
        {
            GPU2D_DETAIL_INC(objDetail, affineSprites, 1);
            // Get the rotscale parameters
            int16_t params[4] =
            {
                (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x06),
                (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x0E),
                (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x16),
                (int16_t)gpu2dLoad16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x1E)
            };

            if (object[0] & BIT(13)) // 8-bit
            {
                GPU2D_DETAIL_INC(objDetail, bpp8Sprites, 1);
                int mapWidth = (dispCnt & BIT(gba ? 6 : 4)) ? width : 128;

                // Get the object's palette
                uint8_t *pal;
                if (dispCnt & BIT(31)) // Extended palette
                {
                    // In extended palette mode, the object can select from multiple 256-color palettes
                    if (!extPalettes[4]) continue;
                    pal = &extPalettes[4][(object[2] & 0xF000) >> 3];
                }
                else // Standard palette
                {
                    pal = &palette[0x200];
                }

                // Preclip to the visible screen and seed the exact affine
                // coordinates at the first visible pixel.
                int jStart = std::max(0, -x);
                int jEnd = std::min(width2, 256 - x);
                GPU2D_DETAIL_INC(objDetail, clipped,
                    width2 - std::max(0, jEnd - jStart));
#ifdef NOODS_PS2_PORTABLE_TEST
                if (referenceTextRenderer) { jStart = 0; jEnd = width2; }
#endif
                const int centeredY = spriteY - height2 / 2;
                const int centeredX = jStart - width2 / 2;
                Gpu2DAffineLineStepper objectCoordinates(
                    params[0] * centeredX + params[1] * centeredY,
                    params[2] * centeredX + params[3] * centeredY,
                    params[0], params[2]);

                // Draw the visible portion of the object.
                for (int j = jStart; j < jEnd; j++)
                {
                    int rotscaleX = objectCoordinates.x() + width / 2;
                    int rotscaleY = objectCoordinates.y() + height / 2;
                    objectCoordinates.advance();

                    int offset = x + j;
#ifdef NOODS_PS2_PORTABLE_TEST
                    if (offset < 0 || offset >= 256) continue;
#endif
                    if (rotscaleX < 0 || rotscaleX >= width) continue;
                    if (rotscaleY < 0 || rotscaleY >= height) continue;
                    if (!canReadObjPixel(offset, type)) continue;

                    // Get the palette index for the current pixel
                    uint8_t index = readObject8(tileBase +
                        ((rotscaleY >> 3) * mapWidth + (rotscaleY & 7)) * 8 +
                        (rotscaleX >> 3) * 64 + (rotscaleX & 7));

                    if (index && type == 2) // Object window
                    {
                        // Mark object window pixels with an extra bit, and don't draw anything
                        GPU2D_DETAIL_INC(objDetail, objectWindowWrites, 1);
                        frameLine[offset] |= BIT(24);
                    }
                    else
                    {
                        // Draw a pixel, marking semi-transparent pixels with an extra bit
                        if (index)
                            putObjPixel(offset, ((type == 1) << 25) | BIT(15) | gpu2dLoad16(pal, index * 2), priority);

                        // Update the priority even if the pixel is transparent
                        // This is a quirky behavior of the GBA, but it seems to have been fixed on the DS
                        if (gba && priority < priorities[0][offset] && blendBits[0][offset] == 4)
                            priorities[0][offset] = priority;
                    }
                }
            }
            else // 4-bit
            {
                GPU2D_DETAIL_INC(objDetail, bpp4Sprites, 1);
                int mapWidth = (dispCnt & BIT(gba ? 6 : 4)) ? width : 256;

                // Get the object's palette
                // In 4-bit mode, the object can select from multiple 16-color palettes
                uint8_t *pal = &palette[0x200 + ((object[2] & 0xF000) >> 12) * 32];

                // Preclip to the visible screen and seed the exact affine
                // coordinates at the first visible pixel.
                int jStart = std::max(0, -x);
                int jEnd = std::min(width2, 256 - x);
                GPU2D_DETAIL_INC(objDetail, clipped,
                    width2 - std::max(0, jEnd - jStart));
#ifdef NOODS_PS2_PORTABLE_TEST
                if (referenceTextRenderer) { jStart = 0; jEnd = width2; }
#endif
                const int centeredY = spriteY - height2 / 2;
                const int centeredX = jStart - width2 / 2;
                Gpu2DAffineLineStepper objectCoordinates(
                    params[0] * centeredX + params[1] * centeredY,
                    params[2] * centeredX + params[3] * centeredY,
                    params[0], params[2]);

                // Draw the visible portion of the object.
                for (int j = jStart; j < jEnd; j++)
                {
                    int rotscaleX = objectCoordinates.x() + width / 2;
                    int rotscaleY = objectCoordinates.y() + height / 2;
                    objectCoordinates.advance();

                    int offset = x + j;
#ifdef NOODS_PS2_PORTABLE_TEST
                    if (offset < 0 || offset >= 256) continue;
#endif
                    if (rotscaleX < 0 || rotscaleX >= width) continue;
                    if (rotscaleY < 0 || rotscaleY >= height) continue;
                    if (!canReadObjPixel(offset, type)) continue;

                    // Get the palette index for the current pixel
                    uint8_t index = readObject8(tileBase +
                        ((rotscaleY >> 3) * mapWidth + (rotscaleY & 7)) * 4 +
                        (rotscaleX >> 3) * 32 + ((rotscaleX & 7) >> 1));
                    index = (rotscaleX & 1) ? ((index & 0xF0) >> 4) : (index & 0x0F);

                    if (index && type == 2) // Object window
                    {
                        // Mark object window pixels with an extra bit, and don't draw anything
                        GPU2D_DETAIL_INC(objDetail, objectWindowWrites, 1);
                        frameLine[offset] |= BIT(24);
                    }
                    else
                    {
                        // Draw a pixel, marking semi-transparent pixels with an extra bit
                        if (index)
                            putObjPixel(offset, ((type == 1) << 25) | BIT(15) | gpu2dLoad16(pal, index * 2), priority);

                        // Update the priority even if the pixel is transparent
                        // This is a quirky behavior of the GBA, but it seems to have been fixed on the DS
                        if (gba && priority < priorities[0][offset] && blendBits[0][offset] == 4)
                            priorities[0][offset] = priority;
                    }
                }
            }
        }
        else if (object[0] & BIT(13)) // 8-bit
        {
            GPU2D_DETAIL_INC(objDetail, bpp8Sprites, 1);
            // Adjust the current tile to align with the current Y coordinate relative to the object
            int mapWidth = (dispCnt & BIT(gba ? 6 : 4)) ? width : 128;
            if (object[1] & BIT(13)) // Vertical flip
                tileBase += (7 - (spriteY & 7) + ((height - 1 - spriteY) >> 3) * mapWidth) * 8;
            else
                tileBase += ((spriteY & 7) + (spriteY >> 3) * mapWidth) * 8;

            // Get the object's palette
            uint8_t *pal;
            if (dispCnt & BIT(31)) // Extended palette
            {
                // In extended palette mode, the object can select from multiple 256-color palettes
                if (!extPalettes[4]) continue;
                pal = &extPalettes[4][(object[2] & 0xF000) >> 3];
            }
            else // Standard palette
            {
                pal = &palette[0x200];
            }

            // Clip once per sprite instead of checking screen bounds for
            // every texel. Texture j remains in the original logical order,
            // including horizontal flip.
            const bool hFlip = (object[1] & BIT(12)) != 0;
            int jStart = 0;
            int jEnd = width;
            if (!hFlip)
            {
                if (x < 0) jStart = -x;
                if (x + jEnd > 256) jEnd = 256 - x;
            }
            else
            {
                if (x + width > 256) jStart = x + width - 256;
                if (x < 0) jEnd = x + width;
            }
            if (jStart < 0) jStart = 0;
            if (jEnd > width) jEnd = width;
            GPU2D_DETAIL_INC(objDetail, clipped,
                static_cast<uint64_t>(width - (jEnd > jStart ? (jEnd - jStart) : 0)));
            if (jStart >= jEnd) continue;

            // Draw one 8-pixel tile row at a time. Normal OBJ rows are
            // contiguous in VRAM, so one 64-bit fetch replaces eight page-cache
            // lookups/byte reads while preserving logical texel order for flip.
            for (int tileJ = jStart & ~7; tileJ < jEnd; tileJ += 8)
            {
                const int localStart =
                    (jStart > tileJ) ? (jStart - tileJ) : 0;
                const int localEnd =
                    (jEnd < tileJ + 8) ? (jEnd - tileJ) : 8;
                const int firstX=hFlip ? x+width-tileJ-localEnd : x+tileJ+localStart;
                if (orderedCoverage && type!=2 &&
                    !coverage.hasSpace(firstX,firstX+localEnd-localStart))
                    continue;
                const uint64_t packed = readObject64(
                    tileBase + (tileJ >> 3) * 64);
                GPU2D_DETAIL_INC(objDetail, texels,
                    static_cast<uint64_t>(localEnd - localStart));
                if (orderedCoverage)
                {
                    const unsigned count=gpu2dVisitTextTexels<8>(packed,localStart,localEnd,
                        [&](unsigned local,unsigned index) {
                            const int j=tileJ+static_cast<int>(local);
                            const int offset=hFlip ? x+width-j-1 : x+j;
                            if (type==2)
                            {
                                GPU2D_DETAIL_INC(objDetail, objectWindowWrites, 1);
                                frameLine[offset]|=BIT(24);
                            }
                            else
                                putObjPixel(offset,((type==1)<<25)|BIT(15)|
                                    gpu2dLoad16(pal,index*2),priority);
                        });
                    GPU2D_DETAIL_INC(objDetail, transparent, localEnd-localStart-count);
                    (void)count;
                    continue;
                }

                for (int local = localStart; local < localEnd; local++)
                {
                    const int j = tileJ + local;
                    const int offset =
                        hFlip ? (x + width - j - 1) : (x + j);
                    const uint8_t index =
                        static_cast<uint8_t>(packed >> (local * 8));

                    if (!index)
                    {
                        GPU2D_DETAIL_INC(objDetail, transparent, 1);
                    }
                    else if (type == 2) // Object window
                    {
                        GPU2D_DETAIL_INC(objDetail, objectWindowWrites, 1);
                        frameLine[offset] |= BIT(24);
                    }
                    else
                    {
                        putObjPixel(offset,
                            ((type == 1) << 25) | BIT(15) |
                            gpu2dLoad16(pal, index * 2), priority);
                    }

                    // Preserve the GBA transparent-OBJ priority quirk.
                    if (gba && priority < priorities[0][offset] &&
                        blendBits[0][offset] == 4)
                        priorities[0][offset] = priority;
                }
            }
        }
        else // 4-bit
        {
            GPU2D_DETAIL_INC(objDetail, bpp4Sprites, 1);
            // Adjust the current tile to align with the current Y coordinate relative to the object
            int mapWidth = (dispCnt & BIT(gba ? 6 : 4)) ? width : 256;
            if (object[1] & BIT(13)) // Vertical flip
                tileBase += (7 - (spriteY & 7) + ((height - 1 - spriteY) >> 3) * mapWidth) * 4;
            else
                tileBase += ((spriteY & 7) + (spriteY >> 3) * mapWidth) * 4;

            // Get the palette of the object
            // In 4-bit mode, the object can select from multiple 16-color palettes
            uint8_t *pal = &palette[0x200 + ((object[2] & 0xF000) >> 12) * 32];

            // Clip once per sprite instead of checking screen bounds for
            // every 4-bit texel.
            const bool hFlip = (object[1] & BIT(12)) != 0;
            int jStart = 0;
            int jEnd = width;
            if (!hFlip)
            {
                if (x < 0) jStart = -x;
                if (x + jEnd > 256) jEnd = 256 - x;
            }
            else
            {
                if (x + width > 256) jStart = x + width - 256;
                if (x < 0) jEnd = x + width;
            }
            if (jStart < 0) jStart = 0;
            if (jEnd > width) jEnd = width;
            GPU2D_DETAIL_INC(objDetail, clipped,
                static_cast<uint64_t>(width - (jEnd > jStart ? (jEnd - jStart) : 0)));
            if (jStart >= jEnd) continue;

            // Four bytes encode one 8-pixel 4bpp tile row. Fetch them
            // together instead of repeating the same byte/page lookup twice.
            for (int tileJ = jStart & ~7; tileJ < jEnd; tileJ += 8)
            {
                const int localStart =
                    (jStart > tileJ) ? (jStart - tileJ) : 0;
                const int localEnd =
                    (jEnd < tileJ + 8) ? (jEnd - tileJ) : 8;
                const int firstX=hFlip ? x+width-tileJ-localEnd : x+tileJ+localStart;
                if (orderedCoverage && type!=2 &&
                    !coverage.hasSpace(firstX,firstX+localEnd-localStart))
                    continue;
                const uint32_t packed = readObject32(
                    tileBase + (tileJ >> 3) * 32);
                GPU2D_DETAIL_INC(objDetail, texels,
                    static_cast<uint64_t>(localEnd - localStart));
                if (orderedCoverage)
                {
                    const unsigned count=gpu2dVisitTextTexels<4>(packed,localStart,localEnd,
                        [&](unsigned local,unsigned index) {
                            const int j=tileJ+static_cast<int>(local);
                            const int offset=hFlip ? x+width-j-1 : x+j;
                            if (type==2)
                            {
                                GPU2D_DETAIL_INC(objDetail, objectWindowWrites, 1);
                                frameLine[offset]|=BIT(24);
                            }
                            else
                                putObjPixel(offset,((type==1)<<25)|BIT(15)|
                                    gpu2dLoad16(pal,index*2),priority);
                        });
                    GPU2D_DETAIL_INC(objDetail, transparent, localEnd-localStart-count);
                    (void)count;
                    continue;
                }

                for (int local = localStart; local < localEnd; local++)
                {
                    const int j = tileJ + local;
                    const int offset =
                        hFlip ? (x + width - j - 1) : (x + j);
                    const uint8_t index =
                        static_cast<uint8_t>((packed >> (local * 4)) & 0xFu);

                    if (!index)
                    {
                        GPU2D_DETAIL_INC(objDetail, transparent, 1);
                    }
                    else if (type == 2) // Object window
                    {
                        GPU2D_DETAIL_INC(objDetail, objectWindowWrites, 1);
                        frameLine[offset] |= BIT(24);
                    }
                    else
                    {
                        putObjPixel(offset,
                            ((type == 1) << 25) | BIT(15) |
                            gpu2dLoad16(pal, index * 2), priority);
                    }

                    if (gba && priority < priorities[0][offset] &&
                        blendBits[0][offset] == 4)
                        priorities[0][offset] = priority;
                }
            }
        }
    }

    if (!noWindows && !windowMaskReady)
        buildWindowMask(line);
}

void Gpu2D::writeDispCnt(uint32_t mask, uint32_t value)
{
    // Write to the DISPCNT register
    mask &= ((engine == 0) ? 0xFFFFFFFF : 0xC0B1FFF7);
    dispCnt = (dispCnt & ~mask) | (value & mask);
    if (core->isGbaMode()) dispCnt &= 0xFFFF;
}

void Gpu2D::writeBgCnt(int bg, uint16_t mask, uint16_t value)
{
    // Write to one of the BGCNT registers
    if (core->isGbaMode() && bg < 2) mask &= 0xDFFF;
    bgCnt[bg] = (bgCnt[bg] & ~mask) | (value & mask);
}

void Gpu2D::writeBgHOfs(int bg, uint16_t mask, uint16_t value)
{
    // Write to one of the BGHOFS registers
    mask &= 0x01FF;
    bgHOfs[bg] = (bgHOfs[bg] & ~mask) | (value & mask);
}

void Gpu2D::writeBgVOfs(int bg, uint16_t mask, uint16_t value)
{
    // Write to one of the BGVOFS registers
    mask &= 0x01FF;
    bgVOfs[bg] = (bgVOfs[bg] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPA(int bg, uint16_t mask, uint16_t value)
{
    // Write to one of the BGPA registers
    bgPA[bg - 2] = (bgPA[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPB(int bg, uint16_t mask, uint16_t value)
{
    // Write to one of the BGPB registers
    bgPB[bg - 2] = (bgPB[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPC(int bg, uint16_t mask, uint16_t value)
{
    // Write to one of the BGPC registers
    bgPC[bg - 2] = (bgPC[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPD(int bg, uint16_t mask, uint16_t value)
{
    // Write to one of the BGPD registers
    bgPD[bg - 2] = (bgPD[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgX(int bg, uint32_t mask, uint32_t value)
{
    // Write to one of the BGX registers
    mask &= 0x0FFFFFFF;
    bgX[bg - 2] = (bgX[bg - 2] & ~mask) | (value & mask);

    // Extend the sign to 32 bits
    if (bgX[bg - 2] & BIT(27)) bgX[bg - 2] |= 0xF0000000; else bgX[bg - 2] &= ~0xF0000000;

    // Reload the internal register
    internalX[bg - 2] = bgX[bg - 2];
}

void Gpu2D::writeBgY(int bg, uint32_t mask, uint32_t value)
{
    // Write to one of the BGY registers
    mask &= 0x0FFFFFFF;
    bgY[bg - 2] = (bgY[bg - 2] & ~mask) | (value & mask);

    // Extend the sign to 32 bits
    if (bgY[bg - 2] & BIT(27)) bgY[bg - 2] |= 0xF0000000; else bgY[bg - 2] &= ~0xF0000000;

    // Reload the internal register
    internalY[bg - 2] = bgY[bg - 2];
}


void Gpu2D::writeWinH(int win, uint16_t mask, uint16_t value)
{
    // Write to one of the WINH registers
    if (mask & 0x00FF) winX2[win] = (value & 0x00FF) >> 0;
    if (mask & 0xFF00) winX1[win] = (value & 0xFF00) >> 8;

    // Handle invalid values
    if (winX1[win] > winX2[win])
        winX2[win] = 256;
}

void Gpu2D::writeWinV(int win, uint16_t mask, uint16_t value)
{
    // Write to one of the WINV registers
    if (mask & 0x00FF) winY2[win] = (value & 0x00FF) >> 0;
    if (mask & 0xFF00) winY1[win] = (value & 0xFF00) >> 8;

    // Handle invalid values
    if (winY1[win] > winY2[win])
        winY2[win] = 192;
}

void Gpu2D::writeWinIn(uint16_t mask, uint16_t value)
{
    // Write to the WININ register
    mask &= 0x3F3F;
    winIn = (winIn & ~mask) | (value & mask);
}

void Gpu2D::writeWinOut(uint16_t mask, uint16_t value)
{
    // Write to the WINOUT register
    mask &= 0x3F3F;
    winOut = (winOut & ~mask) | (value & mask);
}

void Gpu2D::writeMosaic(uint16_t mask, uint16_t value)
{
    mosaic = (mosaic & ~mask) | (value & mask);
}

void Gpu2D::writeBldCnt(uint16_t mask, uint16_t value)
{
    // Write to the BLDCNT register
    mask &= 0x3FFF;
    bldCnt = (bldCnt & ~mask) | (value & mask);
}

void Gpu2D::writeBldAlpha(uint16_t mask, uint16_t value)
{
    // Write to the BLDALPHA register
    mask &= 0x1F1F;
    const uint16_t next = (bldAlpha & ~mask) | (value & mask);
    if (next == bldAlpha) return;
    bldAlpha = next;

    const uint8_t eva = std::min<uint16_t>(bldAlpha & 0x1F, 16);
    const uint8_t evb = std::min<uint16_t>((bldAlpha >> 8) & 0x1F, 16);
    for (int channel = 0; channel < 64; channel++)
    {
        // Preserve the renderer's original per-term truncation.
        alphaMulA[channel] =
            gpu2dAlphaTerm(static_cast<uint8_t>(channel), eva);
        alphaMulB[channel] =
            gpu2dAlphaTerm(static_cast<uint8_t>(channel), evb);
    }
}

void Gpu2D::writeBldY(uint8_t value)
{
    // Write to the BLDY register
    bldY = value & 0x1F;
    if (bldY > 16) bldY = 16;

    for (int channel = 0; channel < 64; channel++)
    {
        blendBrightUp[channel] = gpu2dBrightIncrease(
            static_cast<uint8_t>(channel), bldY);
        blendBrightDown[channel] = gpu2dBrightDecrease(
            static_cast<uint8_t>(channel), bldY);
    }
}

void Gpu2D::writeMasterBright(uint16_t mask, uint16_t value)
{
    // Write to the MASTER_BRIGHT register
    mask &= 0xC01F;
    masterBright = (masterBright & ~mask) | (value & mask);

    const uint8_t factor =
        std::min<uint16_t>(masterBright & 0x1F, 16);
    for (int channel = 0; channel < 64; channel++)
    {
        masterBrightUp[channel] = gpu2dBrightIncrease(
            static_cast<uint8_t>(channel), factor);
        masterBrightDown[channel] = gpu2dBrightDecrease(
            static_cast<uint8_t>(channel), factor);
    }
}
