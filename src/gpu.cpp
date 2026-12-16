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

#include <algorithm>
#include <cstring>

#include "gpu.h"
#include "gpu_color.h"
#include "core.h"
#include "settings.h"

Gpu::Gpu(Core *core): core(core)
{
    // Mark the thread as not drawing to start
    ready.store(false);
    drawing.store(0);

    // Prepare tasks to be used with the scheduler
    gbaScanline240Task = std::bind(&Gpu::gbaScanline240, this);
    gbaScanline308Task = std::bind(&Gpu::gbaScanline308, this);
    scanline256Task = std::bind(&Gpu::scanline256, this);
    scanline355Task = std::bind(&Gpu::scanline355, this);
}

Gpu::~Gpu()
{
    // Clean up the thread
    if (thread)
    {
        running = false;
        thread->join();
        delete thread;
    }

    // Clean up queued and recycled framebuffers.
    while (!framebuffers.empty())
    {
        delete[] framebuffers.front();
        framebuffers.pop();
    }
    while (!recycledFramebuffers.empty())
    {
        delete[] recycledFramebuffers.front();
        recycledFramebuffers.pop();
    }
#ifdef NOODS_PS2
    while (!framebuffersCT16.empty())
    {
        delete[] framebuffersCT16.front();
        framebuffersCT16.pop();
    }
    while (!recycledFramebuffersCT16.empty())
    {
        delete[] recycledFramebuffersCT16.front();
        recycledFramebuffersCT16.pop();
    }
#endif

}

void Gpu::scheduleInit()
{
    // Schedule initial NDS GPU tasks (these will reschedule themselves indefinitely)
    core->schedule(Task(&scanline256Task, 256 * 6, TASK_PROFILE_GPU_DRAW));
    core->schedule(Task(&scanline355Task, 355 * 6, TASK_PROFILE_GPU_TIMING));
}

void Gpu::gbaScheduleInit()
{
    // Schedule initial GBA GPU tasks (these will reschedule themselves indefinitely)
    core->schedule(Task(&gbaScanline240Task, 240 * 4, TASK_PROFILE_GPU_DRAW));
    core->schedule(Task(&gbaScanline308Task, 308 * 4, TASK_PROFILE_GPU_TIMING));
}

#ifdef NOODS_PROFILE
bool Gpu::beginProfilePhase(GpuProfilePhase phase, clock_t &start)
{
    if (!profileEnabled)
        return false;

    runProfile.phaseCount[phase]++;

    // V-blank runs only once per frame, so measuring every call is cheap and
    // gives useful data in a 60-frame window. Scanline phases remain sampled.
    bool sampled = (phase == GPU_PROFILE_VBLANK) ||
        profileSample64(runProfile.phaseSampleState[phase], phase + 0x100u);
    if (sampled)
        start = clock();
    return sampled;
}

void Gpu::endProfilePhase(GpuProfilePhase phase, clock_t start, bool sampled)
{
    if (!sampled)
        return;

    runProfile.phaseTicks[phase] += static_cast<uint64_t>(clock() - start);
    runProfile.phaseSamples[phase]++;
}
#endif

uint32_t Gpu::rgb5ToRgb8(uint32_t color)
{
    return gpuRgb5ToRgb8(color);
}

uint32_t Gpu::rgb6ToRgb8(uint32_t color)
{
    return gpuRgb6ToRgb8(color);
}

uint16_t Gpu::rgb6ToRgb5(uint32_t color)
{
    // Division by two is an exact shift for the unsigned 6-bit components.
    uint8_t r = ((color >>  0) & 0x3F) >> 1;
    uint8_t g = ((color >>  6) & 0x3F) >> 1;
    uint8_t b = ((color >> 12) & 0x3F) >> 1;
    return BIT(15) | (b << 10) | (g << 5) | r;
}

bool Gpu::getFrame(uint32_t *out, bool gbaCrop)
{
#ifdef NOODS_PS2
    if (output16) return false;
#endif
    // Check if a new frame is ready
    if (!ready.load())
        return false;

    // Keep the queue lookup out of the pixel loops. The producer only appends,
    // so the front pointer remains valid until we recycle it below.
    uint32_t *source = framebuffers.front();

    if (gbaCrop)
    {
        // Output the frame in RGB8 format, cropped for GBA
        for (int y = 0; y < 160; y++)
            for (int x = 0; x < 240; x++)
                out[y * 240 + x] = rgb5ToRgb8(source[y * 256 + x]);
    }
    else if (core->isGbaMode())
    {
        int offset = (powCnt1 & BIT(15)) ? 0 : (256 * 192); // Display swap
        uint32_t base = 0x6800000 + gbaBlock * 0x20000;
        gbaBlock = !gbaBlock;

        // The DS draws the GBA screen by capturing it to alternating VRAM blocks and then displaying that
        // While not used officially, it's possible to copy images into VRAM before entering GBA mode to use as a border
        // Output the GBA frame, centered, with the current VRAM border around it
        for (int y = 0; y < 192; y++)
        {
            for (int x = 0; x < 256; x++)
            {
                if (x >= 8 && x < 256 - 8 && y >= 16 && y < 192 - 16)
                    out[offset + y * 256 + x] = rgb5ToRgb8(source[(y - 16) * 256 + (x - 8)]);
                else
                    out[offset + y * 256 + x] = rgb5ToRgb8(core->memory.read<uint16_t>(0, base + (y * 256 + x) * 2));
            }
        }

        // Clear the secondary display
        memset(&out[256 * 192 - offset], 0, 256 * 192 * sizeof(uint32_t));
    }
    else
    {
        // Output the full frame in RGB8 format. Manual four-pixel unrolling
        // trims loop/index overhead on the EE without changing conversion.
        for (int i = 0; i < 256 * 192 * 2; i += 4)
        {
            out[i + 0] = rgb6ToRgb8(source[i + 0]);
            out[i + 1] = rgb6ToRgb8(source[i + 1]);
            out[i + 2] = rgb6ToRgb8(source[i + 2]);
            out[i + 3] = rgb6ToRgb8(source[i + 3]);
        }
    }

    recycleFrame();
    return true;
}

#ifdef NOODS_PS2
uint16_t *Gpu::allocateFrame16()
{
    std::lock_guard<std::mutex> lock(mutex);
    if (framebuffersCT16.size() >= 2) return nullptr;
    if (recycledFramebuffersCT16.empty())
        return new uint16_t[256 * 192 * 2];
    uint16_t *buffer = recycledFramebuffersCT16.front();
    recycledFramebuffersCT16.pop();
    return buffer;
}

void Gpu::queueFrame16(uint16_t *buffer)
{
    std::lock_guard<std::mutex> lock(mutex);
    framebuffersCT16.push(buffer);
    ready.store(true);
}

bool Gpu::getFrame16(uint16_t *out)
{
    if (!output16 || !ready.load()) return false;

    uint16_t *source;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (framebuffersCT16.empty()) return false;
        source = framebuffersCT16.front();
        framebuffersCT16.pop();
        ready.store(!framebuffersCT16.empty());
    }
    memcpy(out, source, 256 * 192 * 2 * sizeof(uint16_t));
    {
        std::lock_guard<std::mutex> lock(mutex);
        recycledFramebuffersCT16.push(source);
    }
    return true;
}
#endif

void Gpu::recycleFrame()
{
    // The producer reuses this buffer on the next V-blank.
    mutex.lock();
    uint32_t *usedFramebuffer = framebuffers.front();
    framebuffers.pop();
    recycledFramebuffers.push(usedFramebuffer);
    ready.store(!framebuffers.empty());
    mutex.unlock();
}

void Gpu::gbaScanline240()
{
    if (vCount < 160)
    {
        if (thread)
        {
            // Wait for the thread to finish the scanline
            while (drawing.load() != 0)
                std::this_thread::yield();
        }
        else
        {
            // Draw the current scanline
            core->gpu2D[0].drawGbaScanline(vCount);
        }

        // Trigger H-blank DMA transfers for visible scanlines
        core->dma[1].trigger(2);
    }

    // Set the H-blank flag
    dispStat[1] |= BIT(1);

    // Trigger an H-blank IRQ if enabled
    if (dispStat[1] & BIT(4))
        core->interpreter[1].sendInterrupt(1);

    // Reschedule the task for the next scanline
    core->schedule(Task(&gbaScanline240Task, 308 * 4, TASK_PROFILE_GPU_DRAW));
}

void Gpu::gbaScanline308()
{
    // Clear the H-blank flag
    dispStat[1] &= ~BIT(1);

    // Move to the next scanline
    switch (++vCount)
    {
        case 160: // End of visible scanlines
        {
            // Stop the thread now that the frame has been drawn
            if (thread)
            {
                running = false;
                thread->join();
                delete thread;
                thread = nullptr;
            }

            // Set the V-blank flag
            dispStat[1] |= BIT(0);

            // Trigger a V-blank IRQ if enabled
            if (dispStat[1] & BIT(3))
                core->interpreter[1].sendInterrupt(0);

            // Trigger V-blank DMA transfers
            core->dma[1].trigger(1);

#ifdef NOODS_PS2
            if (output16)
            {
                if (uint16_t *buffer = allocateFrame16())
                {
                    int offset = (powCnt1 & BIT(15)) ? 0 : 256 * 192;
                    uint32_t base = 0x6800000 + gbaBlock * 0x20000;
                    gbaBlock = !gbaBlock;
                    const uint32_t *source = core->gpu2D[0].getFramebuffer();
                    for (int y = 0; y < 192; ++y)
                        for (int x = 0; x < 256; ++x)
                        {
                            uint32_t color = (x >= 8 && x < 248 && y >= 16 && y < 176)
                                ? source[(y - 16) * 256 + x - 8]
                                : core->memory.read<uint16_t>(0, base + (y * 256 + x) * 2);
                            buffer[offset + y * 256 + x] = gpuRgb5ToGsCt16(color);
                        }
                    memset(buffer + 256 * 192 - offset, 0, 256 * 192 * sizeof(uint16_t));
                    queueFrame16(buffer);
                }
            }
            else
#endif
            // Allow up to 2 framebuffers to be queued, to preserve frame pacing if emulation runs ahead
            if (framebuffers.size() < 2)
            {
                // Reuse full-sized buffers across DS/GBA mode transitions.
                uint32_t *framebuffer = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!recycledFramebuffers.empty())
                    {
                        framebuffer = recycledFramebuffers.front();
                        recycledFramebuffers.pop();
                    }
                }
                if (!framebuffer)
                    framebuffer = new uint32_t[256 * 192 * 2];
                memcpy(&framebuffer[0], core->gpu2D[0].getFramebuffer(), 256 * 160 * sizeof(uint32_t));

                // Add the frame to the queue
                mutex.lock();
                framebuffers.push(framebuffer);
                ready.store(true);
                mutex.unlock();
            }

            break;
        }

        case 227: // Last scanline
        {
            // Clear the V-blank flag
            dispStat[1] &= ~BIT(0);
            break;
        }

        case 228: // End of frame
        {
            // Start the next frame
            vCount = 0;

            // Start the 2D thread if enabled
            if (Settings::getThreaded2D() && !thread)
            {
                running = true;
                thread = new std::thread(&Gpu::drawGbaThreaded, this);
            }

            break;
        }
    }

    // Signal that the next scanline should start drawing
    if (vCount < 160 && thread)
        drawing.store(1);

    // Check if the current scanline matches the V-counter
    if (vCount == (dispStat[1] >> 8))
    {
        // Set the V-counter flag
        dispStat[1] |= BIT(2);

        // Trigger a V-counter IRQ if enabled
        if (dispStat[1] & BIT(5))
            core->interpreter[1].sendInterrupt(2);
    }
    else if (dispStat[1] & BIT(2))
    {
        // Clear the V-counter flag on the next line
        dispStat[1] &= ~BIT(2);
    }

    // Reschedule the task for the next scanline
    core->schedule(Task(&gbaScanline308Task, 308 * 4, TASK_PROFILE_GPU_TIMING));
}

void Gpu::scanline256()
{
    if (vCount < 192)
    {
        if (thread)
        {
            // Make sure the thread has started before changing the state
            while (drawing.load() == 1)
                std::this_thread::yield();

            switch (drawing.exchange(3))
            {
                case 2:
                    // Draw engine B's scanline if it hasn't started yet (and purposely fall through)
                    core->gpu2D[1].drawScanline(vCount);

                case 3:
                    // Wait for the thread to finish the scanlines
                    while (drawing.load() != 0)
                        std::this_thread::yield();
                    break;
            }
        }
        else
        {
            // Draw the current scanlines
#ifdef NOODS_PROFILE
            clock_t phaseStart = 0;
            bool phaseSampled = beginProfilePhase(GPU_PROFILE_2D_A, phaseStart);
#endif
            // Capture starts after the scanlines on line 0. HBlank DMA
            // only schedules a future task, so the capture state cannot
            // change between this check and the capture below. Be
            // conservative for any active/requested capture and threaded 3D.
            const bool rawRequired = displayCapture ||
                (vCount == 0 && (dispCapCnt & BIT(31))) ||
                Settings::getThreaded3D();
            core->gpu2D[0].drawScanline(vCount, rawRequired);
#ifdef NOODS_PROFILE
            endProfilePhase(GPU_PROFILE_2D_A, phaseStart, phaseSampled);
            phaseStart = 0;
            phaseSampled = beginProfilePhase(GPU_PROFILE_2D_B, phaseStart);
#endif
            core->gpu2D[1].drawScanline(vCount);
#ifdef NOODS_PROFILE
            endProfilePhase(GPU_PROFILE_2D_B, phaseStart, phaseSampled);
#endif
        }

        // Trigger H-blank DMA transfers for visible scanlines (ARM9 only)
        core->dma[0].trigger(2);

        // Start a display capture at the beginning of the frame if one was requested
        if (vCount == 0 && (dispCapCnt & BIT(31)))
            displayCapture = true;

        // Perform a display capture
        if (displayCapture)
        {
#ifdef NOODS_PROFILE
            clock_t captureStart = 0;
            bool captureSampled = beginProfilePhase(GPU_PROFILE_CAPTURE, captureStart);
#endif
            // Determine the capture size
            int width, height;
            switch ((dispCapCnt & 0x00300000) >> 20) // Capture size
            {
                case 0: width = 128; height = 128; break;
                case 1: width = 256; height =  64; break;
                case 2: width = 256; height = 128; break;
                case 3: width = 256; height = 192; break;
            }

            // Get the VRAM destination address for the current scanline
            uint32_t base = 0x6800000 + ((dispCapCnt & 0x00030000) >> 16) * 0x20000;
            uint32_t writeOffset = ((dispCapCnt & 0x000C0000) >> 3) + vCount * width * 2;

            // Copy the source contents to memory as a 15-bit bitmap
            switch ((dispCapCnt & 0x60000000) >> 29) // Capture source
            {
                case 0: // Source A
                {
                    // Choose from 2D engine A or the 3D engine
                    uint32_t *source = (dispCapCnt & BIT(24)) ? core->gpu3DRenderer.getLine(vCount) : core->gpu2D[0].getRawLine();

                    // Copy a scanline to memory
                    for (int i = 0; i < width; i++)
                        core->memory.write<uint16_t>(0, base + (writeOffset + i * 2) % 0x20000, rgb6ToRgb5(source[i]));

                    break;
                }

                case 1: // Source B
                {
                    if (dispCapCnt & BIT(25))
                    {
                        LOG("Unimplemented display capture source: display FIFO\n");
                        break;
                    }

                    // Get the VRAM source address for the current scanline
                    uint32_t readOffset = ((dispCapCnt & 0x0C000000) >> 11) + vCount * width * 2;

                    // Copy a scanline to memory
                    for (int i = 0; i < width; i++)
                    {
                        uint16_t color = core->memory.read<uint16_t>(0, base + (readOffset + i * 2) % 0x20000);
                        core->memory.write<uint16_t>(0, base + (writeOffset + i * 2) % 0x20000, color);
                    }

                    break;
                }

                default: // Blended
                {
                    if (dispCapCnt & BIT(25))
                    {
                        LOG("Unimplemented display capture source: display FIFO\n");
                        break;
                    }

                    // Choose from 2D engine A or the 3D engine
                    uint32_t *source = (dispCapCnt & BIT(24)) ? core->gpu3DRenderer.getLine(vCount) : core->gpu2D[0].getRawLine();

                    // Get the VRAM source address for the current scanline
                    uint32_t readOffset = ((dispCapCnt & 0x0C000000) >> 11) + vCount * width * 2;

                    // Copy a scanline to memory
                    for (int i = 0; i < width; i++)
                    {
                        // Get colors from the two sources
                        uint16_t c1 = rgb6ToRgb5(source[i]);
                        uint16_t c2 = core->memory.read<uint16_t>(0, base + (readOffset + i * 2) % 0x20000);

                        // Get the blending factors for the two sources
                        int eva = (dispCapCnt & 0x0000001F) >> 0; if (eva > 16) eva = 16;
                        int evb = (dispCapCnt & 0x00001F00) >> 8; if (evb > 16) evb = 16;

                        // Blend the color values
                        uint8_t r = (((c1 >>  0) & 0x1F) * eva + ((c2 >>  0) & 0x1F) * evb) / 16;
                        uint8_t g = (((c1 >>  5) & 0x1F) * eva + ((c2 >>  5) & 0x1F) * evb) / 16;
                        uint8_t b = (((c1 >> 10) & 0x1F) * eva + ((c2 >> 10) & 0x1F) * evb) / 16;

                        uint16_t color = BIT(15) | (b << 10) | (g << 5) | r;
                        core->memory.write<uint16_t>(0, base + (writeOffset + i * 2) % 0x20000, color);
                    }

                    break;
                }
            }

            // End the display capture
            if (vCount + 1 == height)
            {
                displayCapture = false;
                dispCapCnt &= ~BIT(31);
            }
#ifdef NOODS_PROFILE
            endProfilePhase(GPU_PROFILE_CAPTURE, captureStart, captureSampled);
#endif
        }
    }

    // Draw 3D scanlines 48 lines in advance, if the current 3D is dirty
    // If the 3D parameters haven't changed since the last frame, there's no need to draw it again
    // Bit 0 of the dirty variable represents invalidation, and bit 1 represents a frame currently drawing
    if (dirty3D && (core->gpu2D[0].readDispCnt() & BIT(3)) && ((vCount + 48) % 263) < 192)
    {
        if (vCount == 215) dirty3D = BIT(1);
#ifdef NOODS_PROFILE
        clock_t render3DStart = 0;
        bool render3DSampled = beginProfilePhase(GPU_PROFILE_3D_RENDER, render3DStart);
#endif
        core->gpu3DRenderer.drawScanline((vCount + 48) % 263);
#ifdef NOODS_PROFILE
        endProfilePhase(GPU_PROFILE_3D_RENDER, render3DStart, render3DSampled);
#endif
        if (vCount == 143) dirty3D &= ~BIT(1);
    }

    for (int i = 0; i < 2; i++)
    {
        // Set the H-blank flag
        dispStat[i] |= BIT(1);

        // Trigger an H-blank IRQ if enabled
        if (dispStat[i] & BIT(4))
            core->interpreter[i].sendInterrupt(1);
    }

    // Reschedule the task for the next scanline
    core->schedule(Task(&scanline256Task, 355 * 6, TASK_PROFILE_GPU_DRAW));
}

void Gpu::scanline355()
{
    // Move to the next scanline
    switch (++vCount)
    {
        case 192: // End of visible scanlines
        {
#ifdef NOODS_PROFILE
            clock_t vblankStart = 0;
            bool vblankSampled = beginProfilePhase(GPU_PROFILE_VBLANK, vblankStart);
#endif
            // Stop the thread now that the frame has been drawn
            if (thread)
            {
                running = false;
                thread->join();
                delete thread;
                thread = nullptr;
            }

            for (int i = 0; i < 2; i++)
            {
                // Set the V-blank flag
                dispStat[i] |= BIT(0);

                // Trigger a V-blank IRQ if enabled
                if (dispStat[i] & BIT(3))
                    core->interpreter[i].sendInterrupt(0);

                // Trigger V-blank DMA transfers
                core->dma[i].trigger(1);
            }

            // Swap the buffers of the 3D engine if needed
            if (core->gpu3D.shouldSwap())
                core->gpu3D.swapBuffers();

#ifdef NOODS_PS2
            if (output16)
            {
                if (uint16_t *buffer = allocateFrame16())
                {
                    if (powCnt1 & BIT(0))
                    {
                        int top = (powCnt1 & BIT(15)) ? 0 : 1;
                        gpuConvertRgb6ToGsCt16(core->gpu2D[top].getFramebuffer(), buffer, 256 * 192);
                        gpuConvertRgb6ToGsCt16(core->gpu2D[1 - top].getFramebuffer(), buffer + 256 * 192, 256 * 192);
                    }
                    else
                        memset(buffer, 0, 256 * 192 * 2 * sizeof(uint16_t));
                    queueFrame16(buffer);
                }
            }
            else
#endif
            if (framebuffers.size() < 2)
            {
                uint32_t *framebuffer = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!recycledFramebuffers.empty())
                    {
                        framebuffer = recycledFramebuffers.front();
                        recycledFramebuffers.pop();
                    }
                }
                if (!framebuffer)
                    framebuffer = new uint32_t[256 * 192 * 2];
                if (powCnt1 & BIT(0))
                {
                    int top = (powCnt1 & BIT(15)) ? 0 : 1;
                    memcpy(framebuffer, core->gpu2D[top].getFramebuffer(), 256 * 192 * sizeof(uint32_t));
                    memcpy(framebuffer + 256 * 192, core->gpu2D[1 - top].getFramebuffer(), 256 * 192 * sizeof(uint32_t));
                }
                else
                    memset(framebuffer, 0, 256 * 192 * 2 * sizeof(uint32_t));
                std::lock_guard<std::mutex> lock(mutex);
                framebuffers.push(framebuffer);
                ready.store(true);
            }

#ifdef NOODS_PROFILE
            endProfilePhase(GPU_PROFILE_VBLANK, vblankStart, vblankSampled);
#endif

            break;
        }

        case 262: // Last scanline
        {
            // Clear the V-blank flag
            for (int i = 0; i < 2; i++)
                dispStat[i] &= ~BIT(0);
            break;
        }

        case 263: // End of frame
        {
            // Start the next frame
            vCount = 0;

            // Start the 2D thread if enabled
            if (Settings::getThreaded2D() && !thread)
            {
                running = true;
                thread = new std::thread(&Gpu::drawThreaded, this);
            }

            break;
        }
    }

    // Signal that the next scanline should start drawing
    if (vCount < 192 && thread)
        drawing.store(1);

    for (int i = 0; i < 2; i++)
    {
        // Check if the current scanline matches the V-counter
        if (vCount == ((dispStat[i] >> 8) | ((dispStat[i] & BIT(7)) << 1)))
        {
            // Set the V-counter flag
            dispStat[i] |= BIT(2);

            // Trigger a V-counter IRQ if enabled
            if (dispStat[i] & BIT(5))
                core->interpreter[i].sendInterrupt(2);
        }
        else if (dispStat[i] & BIT(2))
        {
            // Clear the V-counter flag on the next line
            dispStat[i] &= ~BIT(2);
        }

        // Clear the H-blank flag
        dispStat[i] &= ~BIT(1);
    }

    // Reschedule the task for the next scanline
    core->schedule(Task(&scanline355Task, 355 * 6, TASK_PROFILE_GPU_TIMING));
}

void Gpu::drawGbaThreaded()
{
    while (running)
    {
        // Wait until the next scanline should start
        while (drawing.load() != 1)
        {
            if (!running) return;
            std::this_thread::yield();
        }

        // Draw the current scanline
        core->gpu2D[0].drawGbaScanline(vCount);

        // Signal that the scanline is finished
        drawing.store(0);
    }
}

void Gpu::drawThreaded()
{
    while (running)
    {
        // Wait until the next scanline should start
        while (drawing.load() != 1)
        {
            if (!running) return;
            std::this_thread::yield();
        }

        // Draw engine A's scanline
        drawing.store(2);
        core->gpu2D[0].drawScanline(vCount);

        // Draw engine B's scanline if it hasn't started yet
        if (drawing.exchange(3) == 2)
            core->gpu2D[1].drawScanline(vCount);

        // Signal that the scanlines are finished
        drawing.store(0);
    }
}

void Gpu::writeDispStat(bool cpu, uint16_t mask, uint16_t value)
{
    // Write to one of the DISPSTAT registers
    mask &= 0xFFB8;
    dispStat[cpu] = (dispStat[cpu] & ~mask) | (value & mask);
}

void Gpu::writeDispCapCnt(uint32_t mask, uint32_t value)
{
    // Write to the DISPCAPCNT register
    mask &= 0xEF3F1F1F;
    dispCapCnt = (dispCapCnt & ~mask) | (value & mask);
}

void Gpu::writePowCnt1(uint16_t mask, uint16_t value)
{
    // Write to the POWCNT1 register
    mask &= 0x820F;
    powCnt1 = (powCnt1 & ~mask) | (value & mask);
}
