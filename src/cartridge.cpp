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
#include <ctime>
#include <new>
#include <algorithm>
#include <climits>
#include <memory>

#include "cartridge.h"
#include "core.h"
#include "settings.h"
#ifdef NOODS_PS2
#include "ps2/ps2_file.h"
#endif

#ifdef NOODS_PROFILE
namespace
{
int latencyBucket(uint64_t ticks)
{
    const uint64_t milliseconds[] = { 1, 5, 10, 50, 100, 250 };
    for (int i = 0; i < 6; i++)
        if (ticks * 1000u < milliseconds[i] * CLOCKS_PER_SEC)
            return i;
    return 6;
}

int sizeBucket(size_t size)
{
    if (size <= 2 * 1024u) return 0;
    if (size <= 16 * 1024u) return 1;
    if (size <= 64 * 1024u) return 2;
    if (size <= 256 * 1024u) return 3;
    return 4;
}
}
#endif

Cartridge::~Cartridge()
{
    // Update the save file before exiting
    writeSave();

    // Free the ROM and save memory
#ifdef NOODS_PS2
    if (romFileFd >= 0) Ps2File::close(romFileFd);
#endif
    if (romFile) fclose(romFile);
    if (rom)  delete[] rom;
    if (save) delete[] save;
    if (romCache) delete[] romCache;
    if (romCacheEntries) delete[] romCacheEntries;
    delete[] romCacheHeads;
}

void Cartridge::loadRom(std::string path)
{
#ifdef NOODS_PROFILE
    resetRomIoProfile();
#endif
    // Attempt to open a ROM file. HostFS on PS2 uses fileXio directly;
    // stdio remains unchanged for CDFS and every non-PS2 build.
    romName = path;
#ifdef NOODS_PS2
    if (Ps2File::isHostPath(romName.c_str()))
    {
        romFileFd = Ps2File::openRead(romName.c_str());
        if (romFileFd < 0) throw 2;
        const long length = Ps2File::size(romFileFd);
        if (length <= 0 || length > INT_MAX ||
            Ps2File::seek(romFileFd, 0, SEEK_SET) != 0)
        {
            Ps2File::close(romFileFd);
            romFileFd = -1;
            throw 2;
        }
        romSize = static_cast<int>(length);
        romFilePosition = 0;
    }
    else
#endif
    {
        romFile = fopen(romName.c_str(), "rb");
        if (!romFile) throw 2;
        const bool atEnd = seekRomFile(0, SEEK_END) == 0;
        const long length = atEnd ? ftell(romFile) : -1;
        if (length <= 0 || length > INT_MAX || seekRomFile(0, SEEK_SET) != 0)
        {
            fclose(romFile);
            romFile = nullptr;
            throw 2;
        }
        romSize = static_cast<int>(length);
        romFilePosition = 0;
    }

    // A dot in a directory/device name is not a ROM extension.
    const size_t slash = path.find_last_of("/\\:");
    const size_t dot = path.rfind('.');
    if (saveName.empty())
        saveName = (dot != std::string::npos &&
            (slash == std::string::npos || dot > slash) ? path.substr(0, dot) : path) + ".sav";

    // Never treat an incomplete existing save as a new blank save. Close
    // the handle even on allocation/seek failure, and report a load error.
    // Largest save type supported by the DS cartridge implementation: 8 MiB.
#ifdef NOODS_PS2
    if (Ps2File::isHostPath(saveName.c_str()))
    {
        int saveFd = Ps2File::openRead(saveName.c_str());
        if (saveFd >= 0)
        {
            const long length = Ps2File::size(saveFd);
            if (length < 0 || length > 0x800000 ||
                Ps2File::seek(saveFd, 0, SEEK_SET) != 0)
            {
                Ps2File::close(saveFd);
                throw 2;
            }
            std::unique_ptr<uint8_t[]> data(length ? new (std::nothrow) uint8_t[length] : nullptr);
            if (length && !data)
            {
                Ps2File::close(saveFd);
                throw std::bad_alloc();
            }
            const bool complete = !length || Ps2File::read(saveFd, data.get(), length) == length;
            Ps2File::close(saveFd);
            if (!complete) throw 2;
            save = data.release();
            saveSize = static_cast<int>(length);
        }
    }
    else
#endif
    {
        FILE *saveFile = fopen(saveName.c_str(), "rb");
        if (saveFile)
        {
            const long length = fseek(saveFile, 0, SEEK_END) == 0 ? ftell(saveFile) : -1;
            if (length < 0 ||
#ifdef NOODS_PS2
                length > 0x800000 ||
#else
                length > INT_MAX ||
#endif
                fseek(saveFile, 0, SEEK_SET) != 0)
            {
                fclose(saveFile);
                throw 2;
            }
            std::unique_ptr<uint8_t[]> data(length ? new (std::nothrow) uint8_t[length] : nullptr);
            if (length && !data)
            {
                fclose(saveFile);
                throw std::bad_alloc();
            }
            const bool complete = !length ||
                fread(data.get(), 1, length, saveFile) == static_cast<size_t>(length);
            fclose(saveFile);
            if (!complete) throw 2;
            save = data.release();
            saveSize = static_cast<int>(length);
        }
    }
}

int Cartridge::seekRomFile(long offset, int origin)
{
#ifdef NOODS_PROFILE
    clock_t start = clock();
#endif
#ifdef NOODS_PS2
    int result;
    if (romFileFd >= 0)
        result = Ps2File::seek(romFileFd, offset, origin) >= 0 ? 0 : -1;
    else
        result = fseek(romFile, offset, origin);
#else
    int result = fseek(romFile, offset, origin);
#endif
#ifdef NOODS_PROFILE
    uint64_t ticks = static_cast<uint64_t>(clock() - start);
    romIoProfile.seekCalls++;
    romIoProfile.seekTicks += ticks;
    if (ticks > romIoProfile.maxSeekTicks)
        romIoProfile.maxSeekTicks = ticks;
#endif
    return result;
}

size_t Cartridge::readRomFile(void *buffer, size_t size, RomIoCaller caller,
    bool seekNeeded, uint64_t seekTicks, bool cacheMiss)
{
#ifdef NOODS_PROFILE
    long positionBefore = romFilePosition;
    clock_t start = clock();
#endif
#ifdef NOODS_PS2
    size_t got = 0;
    if (romFileFd >= 0)
    {
        int result = Ps2File::read(romFileFd, buffer, size);
        if (result > 0)
            got = static_cast<size_t>(result);
    }
    else
    {
        got = fread(buffer, sizeof(uint8_t), size, romFile);
    }
#else
    size_t got = fread(buffer, sizeof(uint8_t), size, romFile);
#endif
#ifdef NOODS_PROFILE
    uint64_t ticks = static_cast<uint64_t>(clock() - start);
    romIoProfile.readCalls++;
    romIoProfile.readTicks += ticks;
    if (ticks > romIoProfile.maxReadTicks)
        romIoProfile.maxReadTicks = ticks;
    romIoProfile.requestedBytes += size;
    romIoProfile.readBytes += got;
    if (got != size)
        romIoProfile.shortReads++;

    romIoProfile.latencyHistogram[latencyBucket(ticks + seekTicks)]++;
    romIoProfile.sizeHistogram[sizeBucket(size)]++;
    if (caller < ROM_IO_CALLER_COUNT)
    {
        romIoProfile.callerReads[caller]++;
        romIoProfile.callerTicks[caller] += ticks + seekTicks;
    }

    // Keep a bounded one-shot trace for reads that block at least 25 ms. The
    // frontend prints it after the window so the timed path performs no I/O.
    if ((ticks + seekTicks) * 40u >= CLOCKS_PER_SEC &&
        romIoProfile.slowReadCount < 8)
    {
        RomSlowRead &slow = romIoProfile.slowReads[romIoProfile.slowReadCount++];
        slow.caller = caller;
        slow.offset = positionBefore;
        slow.requested = size;
        slow.got = got;
        slow.seekTicks = seekTicks;
        slow.readTicks = ticks;
        slow.seekNeeded = seekNeeded;
        slow.cacheMiss = cacheMiss;
        slow.sequential = !seekNeeded && positionBefore >= 0;
    }
#endif
    return got;
}

void Cartridge::configureRomCache(uint32_t bytes)
{
    if (romCache) delete[] romCache;
    if (romCacheEntries) delete[] romCacheEntries;
    delete[] romCacheHeads;

    romCache = nullptr;
    romCacheEntries = nullptr;
    romCacheHeads = nullptr;
    romCacheOldest = romCacheNewest = -1;
    romCachePageCount = 0;
    romCacheBytes = 0;
    romCacheHits = 0;
    romCacheMisses = 0;
    romCacheReadBytes = 0;
    romCacheSeekCount = 0;
    romCacheSequentialMisses = 0;
    romCacheSequentialRun = 0;
    romCacheSequentialRunMax = 0;
    romCacheLastMissTag = 0xFFFFFFFFu;

    bytes = (bytes / romCachePageSize) * romCachePageSize;
    if (!bytes)
        return;

#ifdef NOODS_PS2
    bytes = std::min<uint32_t>(bytes, 2u * 1024u * 1024u);
#endif
    uint32_t pages;
    uint8_t *data;
    RomCacheEntry *entries;
    int32_t *heads;
    for (;;)
    {
        pages = bytes / romCachePageSize;
        data = new (std::nothrow) uint8_t[bytes];
        entries = data ? new (std::nothrow) RomCacheEntry[pages] : nullptr;
        heads = entries ? new (std::nothrow) int32_t[pages] : nullptr;
        if (data && entries && heads) break;
        delete[] data;
        delete[] entries;
        delete[] heads;
#ifdef NOODS_PS2
        // Cache is optional; try a smaller set of pages before disabling it.
        bytes = (pages / 2u) * romCachePageSize;
        if (!bytes) return;
#else
        return;
#endif
    }

    romCache = data;
    romCacheEntries = entries;
    romCacheHeads = heads;
    romCacheOldest = 0;
    romCacheNewest = static_cast<int32_t>(pages - 1);
    for (uint32_t i = 0; i < pages; ++i)
    {
        heads[i] = -1;
        entries[i].prev = static_cast<int32_t>(i) - 1;
        entries[i].next = i + 1 < pages ? static_cast<int32_t>(i + 1) : -1;
    }
    romCachePageCount = pages;
    romCacheBytes = bytes;
}

void Cartridge::touchRomCache(int32_t slot)
{
    if (slot == romCacheNewest) return;
    RomCacheEntry &entry = romCacheEntries[slot];
    if (entry.prev >= 0) romCacheEntries[entry.prev].next = entry.next;
    else romCacheOldest = entry.next;
    if (entry.next >= 0) romCacheEntries[entry.next].prev = entry.prev;
    entry.prev = romCacheNewest;
    entry.next = -1;
    romCacheEntries[romCacheNewest].next = slot;
    romCacheNewest = slot;
}

bool Cartridge::loadRomSection(uint32_t offset, uint32_t size, bool useCache,
    RomIoCaller caller)
{
    // Do not leave a dangling buffer if a larger allocation fails.
    if (size > static_cast<uint32_t>(INT_MAX)) throw 2;
    if (size > static_cast<uint32_t>(romCapacity))
    {
        auto *replacement = new uint8_t[size];
        delete[] rom;
        rom = replacement;
        romCapacity = size;
    }
    romSectionBytes = size;
    if (!size) return true;

    bool complete = true;
    // Offset is unsigned on the DS but PS2 file positions are signed 32-bit.
    // Entirely out-of-range reads return filler without seeking/wrapping.
    if (offset >= static_cast<uint32_t>(romSize))
    {
        std::memset(rom, 0xFF, size);
        return false;
    }

    if (!useCache || !romCache || !romCachePageCount)
    {
        bool seekNeeded = romFilePosition != static_cast<long>(offset);
#ifdef NOODS_PROFILE
        uint64_t seekTicksBefore = romIoProfile.seekTicks;
#endif
        if (seekNeeded)
        {
            if (seekRomFile(offset, SEEK_SET) != 0)
            {
                romFilePosition = -1;
                std::memset(rom, 0xFF, size);
                return false;
            }
            romFilePosition = offset;
        }
#ifdef NOODS_PROFILE
        uint64_t seekTicks = romIoProfile.seekTicks - seekTicksBefore;
#else
        uint64_t seekTicks = 0;
#endif
        const size_t expected = std::min(size, static_cast<uint32_t>(romSize) - offset);
        size_t got = readRomFile(rom, expected, caller, seekNeeded, seekTicks, false);
        if (got == expected) romFilePosition += static_cast<long>(got);
        else romFilePosition = -1; // force a fresh seek on retry
        if (got < size) std::memset(rom + got, 0xFF, size - got);
        return got == size;
    }

    uint32_t copied = 0;
    while (copied < size)
    {
        const uint64_t absolute64 = uint64_t(offset) + copied;
        if (absolute64 >= static_cast<uint32_t>(romSize))
        {
            std::memset(rom + copied, 0xFF, size - copied);
            return false;
        }
        uint32_t absolute = static_cast<uint32_t>(absolute64);
        uint32_t tag = absolute / romCachePageSize;
        uint32_t inPage = absolute % romCachePageSize;
        uint32_t chunk = std::min(size - copied, romCachePageSize - inPage);

        const uint32_t bucket = romCacheBucket(tag);
        int32_t slot = romCacheHeads[bucket];
        while (slot >= 0 && romCacheEntries[slot].tag != tag)
            slot = romCacheEntries[slot].hashNext;
        if (slot >= 0) romCacheHits++;

        if (slot < 0)
        {
            romCacheMisses++;

            if (romCacheLastMissTag != 0xFFFFFFFFu &&
                tag == romCacheLastMissTag + 1)
            {
                romCacheSequentialMisses++;
                romCacheSequentialRun++;
            }
            else
            {
                romCacheSequentialRun = 1;
            }
            romCacheLastMissTag = tag;
            if (romCacheSequentialRun > romCacheSequentialRunMax)
                romCacheSequentialRunMax = romCacheSequentialRun;

            // Invalid slots start at the head of the LRU list. Eviction
            // needs no linear age scan and does not depend on a wrapping clock.
            const int32_t victim = romCacheOldest;
            RomCacheEntry &entry = romCacheEntries[victim];
            if (entry.valid)
            {
                int32_t *link = &romCacheHeads[romCacheBucket(entry.tag)];
                while (*link != victim) link = &romCacheEntries[*link].hashNext;
                *link = entry.hashNext;
            }
            slot = victim;
            uint32_t pageOffset = tag * romCachePageSize;
            uint32_t readable = (pageOffset < static_cast<uint32_t>(romSize))
                ? std::min(romCachePageSize, static_cast<uint32_t>(romSize) - pageOffset)
                : 0;

            uint8_t *page = &romCache[victim * romCachePageSize];
            const uint32_t expected = readable;
            if (readable)
            {
                bool seekNeeded = romFilePosition != static_cast<long>(pageOffset);
#ifdef NOODS_PROFILE
                uint64_t seekTicksBefore = romIoProfile.seekTicks;
#endif
                if (seekNeeded)
                {
                    romCacheSeekCount++;
                    romFilePosition = seekRomFile(pageOffset, SEEK_SET) == 0 ?
                        static_cast<long>(pageOffset) : -1;
                }

#ifdef NOODS_PROFILE
                uint64_t seekTicks = romIoProfile.seekTicks - seekTicksBefore;
#else
                uint64_t seekTicks = 0;
#endif
                size_t got = romFilePosition >= 0
                    ? readRomFile(page, readable, caller, seekNeeded, seekTicks, true) : 0;
                romCacheReadBytes += got;
                if (got == expected && romFilePosition >= 0) romFilePosition += static_cast<long>(got);
                else romFilePosition = -1;
                readable = static_cast<uint32_t>(got);
            }
            if (readable < romCachePageSize)
                memset(page + readable, 0xFF, romCachePageSize - readable);

            entry.tag = tag;
            entry.valid = readable == expected;
            entry.hashNext = -1;
            if (entry.valid)
            {
                entry.hashNext = romCacheHeads[bucket];
                romCacheHeads[bucket] = victim;
            }
        }

        if (romCacheEntries[slot].valid) touchRomCache(slot);
        else complete = false;
        if (uint64_t(absolute) + chunk > static_cast<uint32_t>(romSize)) complete = false;
        memcpy(rom + copied,
            &romCache[slot * romCachePageSize + inPage], chunk);
        copied += chunk;
    }
    return complete;
}

void Cartridge::writeSave()
{
    // Update the save file if the data changed
    if (saveDirty)
    {
#ifdef NOODS_PS2
        if (Ps2File::isHostPath(saveName.c_str()))
        {
            int saveFd = Ps2File::openWrite(saveName.c_str());
            if (saveFd >= 0)
            {
                int wrote = saveSize > 0 ? Ps2File::write(saveFd, save, saveSize) : 0;
                const bool closed = Ps2File::close(saveFd) >= 0;
                if (closed && (saveSize == 0 || wrote == saveSize))
                    saveDirty = false;
            }
            return;
        }
#endif
        FILE *saveFile = fopen(saveName.c_str(), "wb");
        if (saveFile)
        {
            const bool complete = saveSize <= 0 ||
                fwrite(save, 1, saveSize, saveFile) == static_cast<size_t>(saveSize);
            const bool flushed = fflush(saveFile) == 0;
            const bool closed = fclose(saveFile) == 0;
            if (complete && flushed && closed) saveDirty = false;
        }
    }
}

void Cartridge::trimRom()
{
    if (isRomFileBacked() || !rom || romSectionBytes < static_cast<uint32_t>(romSize))
        return;
    // Starting from the end, reduce the ROM size until a non-filler word is found
    int newSize;
    for (newSize = romSize & ~3; newSize > 0; newSize -= 4)
    {
        if (U8TO32(rom, newSize - 4) != 0xFFFFFFFF)
            break;
    }

    if (newSize < romSize)
    {
        // Update the ROM in memory
        romSize = newSize;
        uint8_t *newRom = new uint8_t[newSize];
        memcpy(newRom, rom, newSize * sizeof(uint8_t));
        delete[] rom;
        rom = newRom;
        romCapacity = newSize;
        romSectionBytes = newSize;

        // Update the ROM file
#ifdef NOODS_PS2
        if (Ps2File::isHostPath(romName.c_str()))
        {
            int fd = Ps2File::openWrite(romName.c_str());
            if (fd >= 0)
            {
                if (newSize > 0)
                    Ps2File::write(fd, rom, newSize);
                Ps2File::close(fd);
            }
        }
        else
#endif
        {
            FILE *romOut = fopen(romName.c_str(), "wb");
            if (romOut)
            {
                if (newSize > 0)
                    fwrite(rom, sizeof(uint8_t), newSize, romOut);
                fclose(romOut);
            }
        }
    }
}

void Cartridge::resizeSave(int newSize, bool dirty)
{
    // Resize the save
    if (newSize > 0)
    {
        uint8_t *newSave = new uint8_t[newSize];

        if (saveSize < newSize) // New save is larger
        {
            // Copy all of the old save and fill the rest with 0xFF
            if (saveSize < 0) saveSize = 0;
            if (saveSize && save) memcpy(newSave, save, saveSize * sizeof(uint8_t));
            memset(&newSave[saveSize], 0xFF, (newSize - saveSize) * sizeof(uint8_t));
        }
        else // New save is smaller
        {
            // Copy as much of the old save as possible
            if (save) memcpy(newSave, save, newSize * sizeof(uint8_t));
        }

        delete[] save;
        save = newSave;
    }

    else
    {
        delete[] save;
        save = nullptr;
    }
    saveSize = newSize;
    if (dirty)
        saveDirty = true;
}

void CartridgeNds::loadRom(std::string path)
{
    Cartridge::loadRom(path);
    if (romSize < 0x170) throw 2;

#ifdef NOODS_PS2
    // The PS2 only has 32MB of main RAM. Keep NDS ROMs file-backed, but cache
    // recently used 16 KiB pages. Profiling showed 64 KiB CDVD reads were
    // substantially slower per byte on the PS2 path.
    configureRomCache(std::min<uint32_t>(2u * 1024u * 1024u,
        (static_cast<uint32_t>(romSize) + 0x3FFFu) & ~0x3FFFu));
    if (!loadRomSection(0, std::min(romSize, 0x5000), true, ROM_IO_HEADER))
        throw 2;
#else
    // If the ROM is 512MB or smaller, try to load it into memory; otherwise fall back to file-based loading
    if (romSize <= 0x20000000) // 512MB
    {
        try
        {
            if (!loadRomSection(0, romSize, true, ROM_IO_HEADER)) throw 2;
            fclose(romFile);
            romFile = nullptr;
        }
        catch (std::bad_alloc &ba)
        {
            loadRomSection(0, 0x5000, true, ROM_IO_HEADER);
        }
    }
    else
    {
        loadRomSection(0, 0x5000, true, ROM_IO_HEADER);
    }
#endif

    // Save the ROM code, which is mainly used for encryption
    romCode = U8TO32(rom, 0x0C);

    // Check if the ROM is encrypted
    if (romSize >= 0x8000) // ROM has secure area
    {
        // Decrypt the 'encryObj' string
        uint64_t data = U8TO64(rom, 0x4000);
        initKeycode(2);
        data = decrypt64(data);
        initKeycode(3);
        data = decrypt64(data);

        // If decryption was successful, the ROM is encrypted
        if (data == 0x6A624F7972636E65) // encryObj
        {
            LOG("Detected an encrypted ROM!\n");
            romEncrypted = true;
        }
    }

    // If the save size is unknown, it must be guessed based on how the game uses it
    if (!save)
        saveSize = -1;
}

void CartridgeNds::directBoot()
{
    // Load the ROM header from file if needed
    if (isRomFileBacked() && !loadRomSection(0, 0x170, true, ROM_IO_HEADER))
        throw 2;

    // Extract some information about the initial ARM9 code from the header
    uint32_t offset9    = U8TO32(rom, 0x20);
    uint32_t entryAddr9 = U8TO32(rom, 0x24);
    uint32_t ramAddr9   = U8TO32(rom, 0x28);
    uint32_t size9      = U8TO32(rom, 0x2C);
    LOG("ARM9 code ROM offset:    0x%X\n", offset9);
    LOG("ARM9 code entry address: 0x%X\n", entryAddr9);
    LOG("ARM9 RAM address:        0x%X\n", ramAddr9);
    LOG("ARM9 code size:          0x%X\n", size9);

    // Extract some information about the initial ARM7 code from the header
    uint32_t offset7    = U8TO32(rom, 0x30);
    uint32_t entryAddr7 = U8TO32(rom, 0x34);
    uint32_t ramAddr7   = U8TO32(rom, 0x38);
    uint32_t size7      = U8TO32(rom, 0x3C);
    LOG("ARM7 code ROM offset:    0x%X\n", offset7);
    LOG("ARM7 code entry address: 0x%X\n", entryAddr7);
    LOG("ARM7 RAM address:        0x%X\n", ramAddr7);
    LOG("ARM7 code size:          0x%X\n", size7);

    // Load the ROM header into memory
    for (uint32_t i = 0; i < 0x170; i += 4)
        core->memory.write<uint32_t>(0, 0x27FFE00 + i, U8TO32(rom, i));

#ifdef NOODS_PS2
    if (isRomFileBacked())
    {
        auto loadBinary = [&](bool cpu, uint32_t fileOffset, uint32_t destination, uint32_t size)
        {
            // Normal DS binaries are word-aligned. Reject invalid headers
            // rather than allocating or writing unchecked guest ranges.
            if ((fileOffset | destination | size) & 3u ||
                uint64_t(fileOffset) + size > static_cast<uint32_t>(romSize) ||
                uint64_t(destination) + size > 0x100000000ull)
                throw 2;
            for (uint32_t done = 0; done < size;)
            {
                const uint32_t count = std::min<uint32_t>(0x4000u, size - done);
                if (!loadRomSection(fileOffset + done, count, false,
                    cpu ? ROM_IO_DIRECT_ARM7 : ROM_IO_DIRECT_ARM9)) throw 2;
                const bool secure = romEncrypted && fileOffset + done < 0x4800 &&
                    uint64_t(fileOffset) + done + count > 0x4000;
                for (uint32_t i = 0; i < count;)
                {
                    const uint32_t address = destination + done + i;
                    // At boot no CPU or event is running; direct writable
                    // pages have the same semantics as individual writes.
                    // Keep the secure-area decryption and special MMIO paths scalar.
                    if (!secure)
                        if (uint8_t *page = core->memory.getDirectWritePage(cpu, address))
                        {
                            const unsigned span = std::min<uint32_t>(count - i, 4096u - (address & 4095u));
                            std::memcpy(page + (address & 4095u), rom + i, span);
                            i += span;
                            continue;
                        }
                    const uint32_t absolute = fileOffset + done + i;
                    uint32_t word = U8TO32(rom, i);
                    if (romEncrypted && absolute >= 0x4000 && absolute < 0x4800)
                    {
                        if (absolute < 0x4008) word = 0xE7FFDEFF;
                        else
                        {
                            // The original secure-area code uses 8-byte blocks
                            // relative to the segment start. Chunk sizes are
                            // multiples of eight except the final tail.
                            if ((i & ~7u) + 8u > count) throw 2;
                            initKeycode(3);
                            uint64_t data = decrypt64(U8TO64(rom, i & ~7u));
                            word = static_cast<uint32_t>(data >> ((i & 4u) ? 32 : 0));
                        }
                    }
                    core->memory.write<uint32_t>(cpu, address, word);
                    i += 4;
                }
                done += count;
            }
        };
        loadBinary(0, offset9, ramAddr9, size9);
        loadBinary(1, offset7, ramAddr7, size7);
    }
    else
#endif
    {
        uint32_t offset;

        // Load the initial ARM9 code from file if needed
        if (isRomFileBacked())
        {
            loadRomSection(offset9, size9, false, ROM_IO_DIRECT_ARM9);
            offset = 0;
        }
        else
        {
            offset = offset9;
        }

        // Load the initial ARM9 code into memory
        for (uint32_t i = 0; i < size9; i += 4)
        {
            if (romEncrypted && offset9 + i >= 0x4000 && offset9 + i < 0x4800)
            {
                if (offset9 + i < 0x4008)
                {
                    // Overwrite the 'encryObj' string
                    core->memory.write<uint32_t>(0, ramAddr9 + i, 0xE7FFDEFF);
                }
                else
                {
                    // Decrypt the first 2KB of the secure area
                    initKeycode(3);
                    uint64_t data = decrypt64(U8TO64(rom, (offset + i) & ~7));
                    core->memory.write<uint32_t>(0, ramAddr9 + i, data >> (((offset + i) & 4) ? 32 : 0));
                }
            }
            else
            {
                core->memory.write<uint32_t>(0, ramAddr9 + i, U8TO32(rom, offset + i));
            }
        }

        // Load the initial ARM7 code from file if needed
        if (isRomFileBacked())
        {
            loadRomSection(offset7, size7, false, ROM_IO_DIRECT_ARM7);
            offset = 0;
        }
        else
        {
            offset = offset7;
        }

        // Load the initial ARM7 code into memory
        for (uint32_t i = 0; i < size7; i += 4)
        {
            if (romEncrypted && offset7 + i >= 0x4000 && offset7 + i < 0x4800)
            {
                if (offset7 + i < 0x4008)
                {
                    // Overwrite the 'encryObj' string
                    core->memory.write<uint32_t>(1, ramAddr7 + i, 0xE7FFDEFF);
                }
                else
                {
                    // Decrypt the first 2KB of the secure area
                    initKeycode(3);
                    uint64_t data = decrypt64(U8TO64(rom, (offset + i) & ~7));
                    core->memory.write<uint32_t>(1, ramAddr7 + i, data >> (((offset + i) & 4) ? 32 : 0));
                }
            }
            else
            {
                core->memory.write<uint32_t>(1, ramAddr7 + i, U8TO32(rom, offset + i));
            }
        }

    }

    // Scan the initial ARM9 binary for a DLDI header and patch the driver if found
    for (int i = ramAddr9; i < ramAddr9 + size9; i += 0x40)
    {
        if (core->memory.read<uint32_t>(0, i) == 0xBF8DA5ED)
        {
            core->dldi.patchDriver(i);
            break;
        }
    }
}

uint64_t CartridgeNds::encrypt64(uint64_t value)
{
    // Encrypt a 64-bit value using the Blowfish algorithm
    // This is a translation of the pseudocode from GBATEK to C++

    uint32_t y = value;
    uint32_t x = value >> 32;

    for (int i = 0x00; i <= 0x0F; i++)
    {
        uint32_t z = encTable[i] ^ x;
        x = encTable[0x012 + ((z >> 24) & 0xFF)];
        x = encTable[0x112 + ((z >> 16) & 0xFF)] + x;
        x = encTable[0x212 + ((z >>  8) & 0xFF)] ^ x;
        x = encTable[0x312 + ((z >>  0) & 0xFF)] + x;
        x ^= y;
        y = z;
    }

    return ((uint64_t)(y ^ encTable[0x11]) << 32) | (x ^ encTable[0x10]);
}

uint64_t CartridgeNds::decrypt64(uint64_t value)
{
    // Decrypt a 64-bit value using the Blowfish algorithm
    // This is a translation of the pseudocode from GBATEK to C++

    uint32_t y = value;
    uint32_t x = value >> 32;

    for (int i = 0x11; i >= 0x02; i--)
    {
        uint32_t z = encTable[i] ^ x;
        x = encTable[0x012 + ((z >> 24) & 0xFF)];
        x = encTable[0x112 + ((z >> 16) & 0xFF)] + x;
        x = encTable[0x212 + ((z >>  8) & 0xFF)] ^ x;
        x = encTable[0x312 + ((z >>  0) & 0xFF)] + x;
        x ^= y;
        y = z;
    }

    return ((uint64_t)(y ^ encTable[0x00]) << 32) | (x ^ encTable[0x01]);
}

void CartridgeNds::initKeycode(int level)
{
    // Initialize the Blowfish encryption table
    // This is a translation of the pseudocode from GBATEK to C++

    for (int i = 0; i < 0x412; i++)
        encTable[i] = core->memory.read<uint32_t>(1, 0x30 + i * 4);

    encCode[0] = romCode;
    encCode[1] = romCode / 2;
    encCode[2] = romCode * 2;

    if (level >= 1) applyKeycode();
    if (level >= 2) applyKeycode();

    encCode[1] *= 2;
    encCode[2] /= 2;

    if (level >= 3) applyKeycode();
}

void CartridgeNds::applyKeycode()
{
    // Apply a keycode to the Blowfish encryption table
    // This is a translation of the pseudocode from GBATEK to C++
    
    uint64_t enc1 = encrypt64(((uint64_t)encCode[2] << 32) | encCode[1]);
    encCode[1] = enc1;
    encCode[2] = enc1 >> 32;

    uint64_t enc2 = encrypt64(((uint64_t)encCode[1] << 32) | encCode[0]);
    encCode[0] = enc2;
    encCode[1] = enc2 >> 32;

    for (int i = 0; i <= 0x11; i++)
    {
        uint32_t byteReverse = 0;
        for (int j = 0; j < 4; j++)
            byteReverse |= ((encCode[i % 2] >> (j * 8)) & 0xFF) << ((3 - j) * 8);

        encTable[i] ^= byteReverse;
    }

    uint64_t scratch = 0;

    for (int i = 0; i <= 0x410; i += 2)
    {
        scratch = encrypt64(scratch);
        encTable[i + 0] = scratch >> 32;
        encTable[i + 1] = scratch;
    }
}

void CartridgeNds::writeAuxSpiCnt(bool cpu, uint16_t mask, uint16_t value)
{
    // Write to one of the AUXSPICNT registers
    mask &= 0xE043;
    auxSpiCnt[cpu] = (auxSpiCnt[cpu] & ~mask) | (value & mask);
}

void CartridgeNds::writeRomCmdOutL(bool cpu, uint32_t mask, uint32_t value)
{
    // Write to one of the ROMCMDOUT registers (low)
    romCmdOut[cpu] = (romCmdOut[cpu] & ~((uint64_t)mask)) | (value & mask);
}

void CartridgeNds::writeRomCmdOutH(bool cpu, uint32_t mask, uint32_t value)
{
    // Write to one of the ROMCMDOUT registers (high)
    romCmdOut[cpu] = (romCmdOut[cpu] & ~((uint64_t)mask << 32)) | ((uint64_t)(value & mask) << 32);
}

void CartridgeNds::writeAuxSpiData(bool cpu, uint8_t value)
{
    // Do nothing if there is no save
    if (saveSize == 0) return;

    if (auxWriteCount[cpu] == 0)
    {
        // On the first write, set the command byte
        if (value == 0) return;
        auxCommand[cpu] = value;
        auxAddress[cpu] = 0;
        auxSpiData[cpu] = 0;
    }
    else
    {
        // Incredibly naive save type detection, based on commands that might be sent
        if (saveSize == -1)
        {
            switch (auxCommand[cpu])
            {
                case 0x0B: // EEPROM 0.5KB: Read from upper memory
                    LOG("Detected EEPROM 0.5KB save type\n");
                    resizeSave(0x200, false);
                    break;

                case 0x02: // EEPROM 64KB: Write to memory
                    LOG("Detected EEPROM 64KB save type\n");
                    resizeSave(0x10000, false);
                    break;

                case 0x0A: // FLASH 512KB: Page write
                    LOG("Detected FLASH 512KB save type\n");
                    resizeSave(0x80000, false);
                    break;

                default:
                    // Deselect chip
                    if (!(auxSpiCnt[cpu] & BIT(6)))
                        auxWriteCount[cpu] = 0;
                    return;
            }
        }

        switch (saveSize)
        {
            case 0x200: // EEPROM 0.5KB
            {
                switch (auxCommand[cpu])
                {
                    case 0x03: // Read from lower memory
                    {
                        if (auxWriteCount[cpu] < 2)
                        {
                            // On the second write, set the 1 byte address to read from
                            auxAddress[cpu] = value;
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 3+, read data from the save and send it back
                            auxSpiData[cpu] = (auxAddress[cpu] < 0x200) ? save[auxAddress[cpu]] : 0;
                            auxAddress[cpu]++;
                        }
                        break;
                    }

                    case 0x0B: // Read from upper memory
                    {
                        if (auxWriteCount[cpu] < 2)
                        {
                            // On the second write, set the 1 byte address to read from
                            auxAddress[cpu] = 0x100 + value;
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 3+, read data from the save and send it back
                            auxSpiData[cpu] = (auxAddress[cpu] < 0x200) ? save[auxAddress[cpu]] : 0;
                            auxAddress[cpu]++;
                        }
                        break;
                    }

                    case 0x02: // Write to lower memory
                    {
                        if (auxWriteCount[cpu] < 2)
                        {
                            // On the second write, set the 1 byte address to write to
                            auxAddress[cpu] = value;
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 3+, write data to the save
                            if (auxAddress[cpu] < 0x200)
                            {
                                if (save[auxAddress[cpu]] != value)
                                {
                                    save[auxAddress[cpu]] = value;
                                    saveDirty = true;
                                }
                            }

                            auxAddress[cpu]++;
                            auxSpiData[cpu] = 0;
                        }
                        break;
                    }

                    case 0x0A: // Write to upper memory
                    {
                        if (auxWriteCount[cpu] < 2)
                        {
                            // On the second write, set the 1 byte address to write to
                            auxAddress[cpu] = 0x100 + value;
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 3+, write data to the save
                            if (auxAddress[cpu] < 0x200)
                            {
                                if (save[auxAddress[cpu]] != value)
                                {
                                    save[auxAddress[cpu]] = value;
                                    saveDirty = true;
                                }
                            }

                            auxAddress[cpu]++;
                            auxSpiData[cpu] = 0;
                        }
                        break;
                    }

                    default:
                    {
                        LOG("Write to AUX SPI with unknown EEPROM 0.5KB command: 0x%X\n", auxCommand[cpu]);
                        auxSpiData[cpu] = 0;
                        break;
                    }
                }
                break;
            }

            case 0x2000: case 0x8000: case 0x10000: case 0x20000: // EEPROM 8KB, 64KB, 128KB; FRAM 32KB
            {
                switch (auxCommand[cpu])
                {
                    case 0x03: // Read from memory
                    {
                        if (auxWriteCount[cpu] < ((saveSize == 0x20000) ? 4 : 3))
                        {
                            // On writes 2-3, set the 2 byte address to read from (not EEPROM 128KB)
                            // EEPROM 128KB uses a 3 byte address, so it's set on writes 2-4
                            auxAddress[cpu] |= value << ((((saveSize == 0x20000) ? 3 : 2) - auxWriteCount[cpu]) * 8);
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 4+, read data from the save and send it back
                            auxSpiData[cpu] = (auxAddress[cpu] < saveSize) ? save[auxAddress[cpu]] : 0;
                            auxAddress[cpu]++;
                        }
                        break;
                    }

                    case 0x02: // Write to memory
                    {
                        if (auxWriteCount[cpu] < ((saveSize == 0x20000) ? 4 : 3))
                        {
                            // On writes 2-3, set the 2 byte address to write to (not EEPROM 128KB)
                            // EEPROM 128KB uses a 3 byte address, so it's set on writes 2-4
                            auxAddress[cpu] |= value << ((((saveSize == 0x20000) ? 3 : 2) - auxWriteCount[cpu]) * 8);
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 4+, write data to the save
                            if (auxAddress[cpu] < saveSize)
                            {
                                if (save[auxAddress[cpu]] != value)
                                {
                                    save[auxAddress[cpu]] = value;
                                    saveDirty = true;
                                }
                            }

                            auxAddress[cpu]++;
                            auxSpiData[cpu] = 0;
                        }
                        break;
                    }

                    case 0x05: // RDSR - Read Status Register
                    {
                        // No busy timing or WEL state is modeled yet. Report ready,
                        // write-disabled, and unprotected: WIP=0, WEL=0, WP=0.
                        // RDSR repeats the same status byte for every transfer.
                        auxSpiData[cpu] = 0;
                        break;
                    }

                    default:
                    {
                        LOG("Write to AUX SPI with unknown EEPROM/FRAM command: 0x%X\n", auxCommand[cpu]);
                        auxSpiData[cpu] = 0;
                        break;
                    }
                }
                break;
            }

            case 0x40000: case 0x80000: case 0x100000: case 0x800000: // FLASH 256KB, 512KB, 1024KB, 8192KB
            {
                switch (auxCommand[cpu])
                {
                    case 0x03: // Read data bytes
                    {
                        if (auxWriteCount[cpu] < 4)
                        {
                            // On writes 2-4, set the 3 byte address to read from
                            auxAddress[cpu] |= value << ((3 - auxWriteCount[cpu]) * 8);
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 5+, read data from the save and send it back
                            auxSpiData[cpu] = (auxAddress[cpu] < saveSize) ? save[auxAddress[cpu]] : 0;
                            auxAddress[cpu]++;
                        }
                        break;
                    }

                    case 0x0A: // Page write
                    {
                        if (auxWriteCount[cpu] < 4)
                        {
                            // On writes 2-4, set the 3 byte address to write to
                            auxAddress[cpu] |= value << ((3 - auxWriteCount[cpu]) * 8);
                            auxSpiData[cpu] = 0;
                        }
                        else
                        {
                            // On writes 5+, write data to the save
                            if (auxAddress[cpu] < saveSize)
                            {
                                if (save[auxAddress[cpu]] != value)
                                {
                                    save[auxAddress[cpu]] = value;
                                    saveDirty = true;
                                }
                            }

                            auxAddress[cpu]++;
                            auxSpiData[cpu] = 0;
                        }
                        break;
                    }

                    case 0x08: // IR-related
                    {
                        // If a gamecode starts with 'I', the game has an infrared port in its cartridge
                        // This shares the same SPI as FLASH memory
                        // Some games check this command as an anti-piracy measure
                        auxSpiData[cpu] = ((romCode & 0xFF) == 'I') ? 0xAA : 0;
                        break;
                    }

                    default:
                    {
                        LOG("Write to AUX SPI with unknown FLASH command: 0x%X\n", auxCommand[cpu]);
                        auxSpiData[cpu] = 0;
                        break;
                    }
                }
                break;
            }

            default:
            {
                LOG("Write to AUX SPI with unknown save size: 0x%X\n", saveSize);
                break;
            }
        }
    }

    // Keep track of the write count
    if (auxSpiCnt[cpu] & BIT(6)) // Keep chip selected
        auxWriteCount[cpu]++;
    else // Deselect chip
        auxWriteCount[cpu] = 0;
}

void CartridgeNds::writeRomCtrl(bool cpu, uint32_t mask, uint32_t value)
{
    bool transfer = false;

    // Set the release reset bit, but never clear it
    romCtrl[cpu] |= (value & BIT(29));

    // Start a transfer if the start bit changes from 0 to 1
    if (!(romCtrl[cpu] & BIT(31)) && (value & BIT(31)))
        transfer = true;

    // Write to one of the ROMCTRL registers
    mask &= 0xDF7F7FFF;
    romCtrl[cpu] = (romCtrl[cpu] & ~mask) | (value & mask);

    if (!transfer) return;

    // Determine the size of the block to transfer
    uint8_t size = (romCtrl[cpu] & 0x07000000) >> 24;
    switch (size)
    {
        case 0:  blockSize[cpu] = 0;             break;
        case 7:  blockSize[cpu] = 4;             break;
        default: blockSize[cpu] = 0x100 << size; break;
    }

    // Reverse the byte order of the ROM command
    uint64_t command = 0;
    for (int i = 0; i < 8; i++)
        command |= ((romCmdOut[cpu] >> (i * 8)) & 0xFF) << ((7 - i) * 8);

    // Decrypt the ROM command if encryption is enabled
    if (encrypted[cpu])
    {
        initKeycode(2);
        command = decrypt64(command);
    }

    cmdMode = CMD_NONE;

    // Interpret the ROM command
    if (rom)
    {
        if (command == 0x0000000000000000) // Get header
        {
            cmdMode = CMD_HEADER;

            // Load the header from file if needed
            if (isRomFileBacked())
                loadRomSection(0, blockSize[cpu]);
        }
        else if (command == 0x9000000000000000 || (command >> 60) == 0x1 || command == 0xB800000000000000) // Get chip ID
        {
            cmdMode = CMD_CHIP;
        }
        else if ((command >> 56) == 0x3C) // Activate KEY1 encryption mode
        {
            // Initialize KEY1 encryption
            encrypted[cpu] = true;
        }
        else if ((command >> 60) == 0x2) // Get secure area
        {
            cmdMode = CMD_SECURE;
            romAddrReal[cpu] = ((command & 0x0FFFF00000000000) >> 44) * 0x1000;

            // Load the secure area block from file if needed
            if (isRomFileBacked())
            {
                loadRomSection(romAddrReal[cpu], blockSize[cpu]);
                romAddrVirt[cpu] = 0;
            }
            else
            {
                romAddrVirt[cpu] = romAddrReal[cpu];
            }
        }
        else if (((command >> 56) & 0xF0) == 0xA0) // Enter main data mode
        {
            // Disable KEY1 encryption
            // On hardware, this is where KEY2 encryption would start
            encrypted[cpu] = false;
        }
        else if ((command & 0xFF00000000FFFFFF) == 0xB700000000000000) // Get data
        {
            cmdMode = CMD_DATA;
            romAddrReal[cpu] = (command & 0x00FFFFFFFF000000) >> 24;

            // Load the ROM data from file if needed
            if (isRomFileBacked())
            {
                if (romAddrReal[cpu] < 0x8000)
                {
                    // Workaround for address redirection when loading from file
                    loadRomSection(0, 0x8200 + blockSize[cpu]);
                    romAddrVirt[cpu] = romAddrReal[cpu];
                }
                else
                {
                    loadRomSection(romAddrReal[cpu], blockSize[cpu]);
                    romAddrVirt[cpu] = 0;
                }
            }
            else
            {
                romAddrVirt[cpu] = romAddrReal[cpu];
            }
        }
        else if (command != 0x9F00000000000000) // Unknown (not dummy)
        {
            LOG("ROM transfer with unknown command: 0x%llX\n", command);
        }
    }

    if (blockSize[cpu] == 0)
    {
        // End the transfer right away if the block size is 0
        romCtrl[cpu] &= ~BIT(23); // Word not ready
        romCtrl[cpu] &= ~BIT(31); // Block ready

        // Trigger a block ready IRQ if enabled
        if (auxSpiCnt[cpu] & BIT(14))
            core->interpreter[cpu].sendInterrupt(19);
    }
    else
    {
        // Indicate that a word is ready
        romCtrl[cpu] |= BIT(23);

        // Trigger DS cartridge DMA transfers
        core->dma[cpu].trigger((cpu == 0) ? 5 : 2);

        readCount[cpu] = 0;
    }
}

namespace
{
// The card transfer buffer is little-endian. On EE, a naturally aligned
// word can be loaded directly rather than assembled from four byte loads.
// Preserve unaligned access and pad a truncated tail with open-bus bytes.
inline uint32_t cardReadWord(const uint8_t *data, size_t size, uint32_t address)
{
    if (data && address < size && size - address >= 4)
    {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
        uint32_t result;
        std::memcpy(&result, data + address, sizeof(result));
        return result;
#endif
    }
    uint32_t result = 0xFFFFFFFFu;
    if (data && address < size)
    {
        const size_t count = std::min<size_t>(4, size - address);
        for (size_t i = 0; i < count; ++i)
            result = (result & ~(0xFFu << (i * 8))) |
                (static_cast<uint32_t>(data[address + i]) << (i * 8));
    }
    return result;
}
}

unsigned CartridgeNds::copyDataWordsNoEvents(bool cpu, uint8_t *destination, unsigned words)
{
    // Only the ordinary B7 transfer has a contiguous plain byte buffer.
    // Secure/header/chip commands and the protected area keep the exact
    // per-word handlers. A null destination discards the consumed words.
    if (!words || cmdMode != CMD_DATA || (romCtrl[cpu] & 0x80800000u) != 0x80800000u ||
        romAddrReal[cpu] < 0x8000u || !rom ||
        core->dma[cpu].hasTrigger(cpu ? 2 : 5) ||
        readCount[cpu] >= blockSize[cpu]) return 0;
    // Leave the final word for the standard DMA/IRQ/status transition.
    const unsigned remaining = (blockSize[cpu] - readCount[cpu]) / 4u;
    if (remaining <= 1) return 0;
    const uint64_t address = uint64_t(romAddrVirt[cpu]) + readCount[cpu];
    if (address >= static_cast<uint64_t>(romSectionBytes) ||
        address >= static_cast<uint64_t>(romSize)) return 0;
    words = std::min(words, remaining - 1u);
    words = std::min<uint64_t>(words, (static_cast<uint64_t>(romSectionBytes) - address) / 4u);
    words = std::min<uint64_t>(words, (static_cast<uint64_t>(romSize) - address) / 4u);
    if (!words) return 0;
    if (destination) std::memcpy(destination, rom + address, words * 4u);
    readCount[cpu] += words * 4u;
    return words;
}

uint32_t CartridgeNds::readRomDataIn(bool cpu)
{
    // Don't transfer if the word ready bit isn't set
    if (!(romCtrl[cpu] & BIT(23)))
        return 0;

    // Increment the read counter
    if ((readCount[cpu] += 4) == blockSize[cpu])
    {
        // End the transfer when the block size has been reached
        romCtrl[cpu] &= ~BIT(23); // Word not ready
        romCtrl[cpu] &= ~BIT(31); // Block ready

        // Trigger a block ready IRQ if enabled
        if (auxSpiCnt[cpu] & BIT(14))
            core->interpreter[cpu].sendInterrupt(19);
    }
    else
    {
        // Trigger DS cartridge DMA transfers until the block size is reached
        core->dma[cpu].trigger((cpu == 0) ? 5 : 2);
    }

    // Return a value from the cart depending on the current command
    switch (cmdMode)
    {
        case CMD_HEADER:
        {
            // Read the ROM header, repeated every 0x1000 bytes
            return cardReadWord(rom, romSectionBytes, (readCount[cpu] - 4) & 0xFFF);
        }

        case CMD_CHIP:
        {
            // Read the chip ID, repeated every 4 bytes
            // ROM dumps don't provide a chip ID, so use a fake one
            return 0x00001FC2;
        }

        case CMD_SECURE:
        {
            // Encrypt the first 2KB of the secure area
            if (!romEncrypted && romAddrReal[cpu] == 0x4000 && readCount[cpu] <= 0x800)
            {
                // Supply the 'encryObj' string for the first 8 bytes (overwritten during decryption)
                const uint32_t offset = (romAddrVirt[cpu] + readCount[cpu] - 4) & ~7u;
                uint64_t data = (readCount[cpu] <= 8) ? 0x6A624F7972636E65 :
                    (uint64_t(cardReadWord(rom, romSectionBytes, offset + 4)) << 32) |
                        cardReadWord(rom, romSectionBytes, offset);

                // Encrypt the data
                initKeycode(3);
                data = encrypt64(data);

                // Double-encrypt the 'encryObj' string
                if (readCount[cpu] <= 8)
                {
                    initKeycode(2);
                    data = encrypt64(data);
                }

                return data >> (((romAddrReal[cpu] + readCount[cpu]) & 4) ? 0 : 32);
            }

            // Read data from the selected secure area block
            return cardReadWord(rom, romSectionBytes, romAddrVirt[cpu] + readCount[cpu] - 4);
        }

        case CMD_DATA:
        {
            // Read ROM data from the given address
            // This command can't read the first 32KB of a ROM, so it redirects the address
            // Some games verify that the first 32KB are unreadable as an anti-piracy measure
            uint32_t address = romAddrVirt[cpu] + readCount[cpu] - 4;
            if (romAddrReal[cpu] + readCount[cpu] <= 0x8000) address = 0x8000 + (address & 0x1FF);
            if (address < romSize) return cardReadWord(rom, romSectionBytes, address);
        }
    }

    // Default to endless 0xFFs if there's no actual data to read
    return 0xFFFFFFFF;
}

void CartridgeGba::loadRom(std::string path)
{
    Cartridge::loadRom(path);

    // Load the ROM into memory
    if (!loadRomSection(0, romSize)) throw 2;
#ifdef NOODS_PS2
    if (romFileFd >= 0)
    {
        Ps2File::close(romFileFd);
        romFileFd = -1;
    }
#endif
    if (romFile)
    {
        fclose(romFile);
        romFile = nullptr;
    }

    // Update the memory maps at the GBA ROM locations
    core->memory.updateMap9(0x08000000, 0x0A000000);
    core->memory.updateMap7(0x08000000, 0x0D000000);

    // If the save size is unknown, try to detect it
    if (!save)
    {
        const std::string saveStrs[] = { "EEPROM_V", "SRAM_V", "FLASH_V", "FLASH512_V", "FLASH1M_V" };
        int match = -1;

        // Unlike the DS, a GBA cart's save type can be detected by searching for strings in the ROM
        // Search the ROM for a save string so a new save of that type can be created
        for (unsigned int i = 0; i < romSize; i += 4)
        {
            for (unsigned int j = 0; j < 5; j++)
            {
                match = j;
                for (unsigned int k = 0; k < saveStrs[j].length(); k++)
                {
                    if (i + k >= romSize || rom[i + k] != saveStrs[j][k])
                    {
                        match = -1;
                        break;
                    }
                }
                if (match != -1) break;
            }
            if (match != -1) break;
        }

        // Create a new GBA save of the detected type
        if (match != -1)
        {
            switch (match)
            {
                case 0: // EEPROM
                {
                    // EEPROM can be either 0.5KB or 8KB, so it must be guessed based on how the game uses it
                    saveSize = -1;
                    return;
                }

                case 1: // SRAM 32KB
                {
                    LOG("Detected SRAM 32KB save type\n");
                    resizeSave(0x8000, false);
                    return;
                }

                case 2: case 3: // FLASH 64KB
                {
                    LOG("Detected FLASH 64KB save type\n");
                    resizeSave(0x10000, false);
                    return;
                }

                case 4: // FLASH 128KB
                {
                    LOG("Detected FLASH 128KB save type\n");
                    resizeSave(0x20000, false);
                    return;
                }
            }
        }
    }
}

uint8_t CartridgeGba::eepromRead()
{
    if (saveSize == -1)
    {
        // Detect the save size based on how many command bits were sent before reading
        if (eepromCount == 9)
        {
            LOG("Detected EEPROM 0.5KB save type\n");
            resizeSave(0x200, false);
        }
        else
        {
            LOG("Detected EEPROM 8KB save type\n");
            resizeSave(0x2000, false);
        }
    }

    // EEPROM 0.5KB uses 8-bit commands, and EEPROM 8KB uses 16-bit commands
    int length = (saveSize == 0x200) ? 8 : 16;

    if (((eepromCmd & 0xC000) >> 14) == 0x3 && eepromCount >= length + 1) // Read
    {
        if (++eepromCount >= length + 6)
        {
            // Read the data bits, MSB first
            int bit = 63 - (eepromCount - (length + 6));
            uint16_t addr = (saveSize == 0x200) ? ((eepromCmd & 0x3F00) >> 8) : (eepromCmd & 0x03FF);
            uint8_t value = (save[addr * 8 + bit / 8] & BIT(bit % 8)) >> (bit % 8);

            // Reset the transfer at the end
            if (eepromCount >= length + 69)
            {
                eepromCount = 0;
                eepromCmd = 0;
                eepromData = 0;
            }

            return value;
        }
    }
    else if (eepromDone)
    {
        // Signal that a write has finished
        return 1;
    }

    return 0;
}

void CartridgeGba::eepromWrite(uint8_t value)
{
    eepromDone = false;

    // EEPROM 0.5KB uses 8-bit commands, and EEPROM 8KB uses 16-bit commands
    int length = (saveSize == 0x200) ? 8 : 16;

    if (eepromCount < length)
    {
        // Get the command bits
        eepromCmd |= (value & BIT(0)) << (16 - ++eepromCount);
    }
    else if (((eepromCmd & 0xC000) >> 14) == 0x3) // Read
    {
        // Accept the last bit to finish the read command
        if (eepromCount < length + 1)
            eepromCount++;
    }
    else if (((eepromCmd & 0xC000) >> 14) == 0x2) // Write
    {
        // Get the data bits, MSB first
        if (++eepromCount <= length + 64)
            eepromData |= (uint64_t)(value & BIT(0)) << (length + 64 - eepromCount);

        if (eepromCount >= length + 65)
        {
            // Games will probably read first, so the save size can be detected from that
            // If something decides to write first, it becomes a lot harder to detect the size
            // In this case, just assume EEPROM 8KB and create an empty save
            if (saveSize == -1)
            {
                LOG("Detected EEPROM 8KB save type\n");
                resizeSave(0x2000, false);
            }

            // Write the data after all the bits have been received
            uint16_t addr = (saveSize == 0x200) ? ((eepromCmd & 0x3F00) >> 8) : (eepromCmd & 0x03FF);
            for (unsigned int i = 0; i < 8; i++)
                save[addr * 8 + i] = eepromData >> (i * 8);
            saveDirty = true;

            // Reset the transfer
            eepromCount = 0;
            eepromCmd = 0;
            eepromData = 0;
            eepromDone = true;
        }
    }
}

uint8_t CartridgeGba::sramRead(uint32_t address)
{
    if (saveSize == 0x8000 && address < 0xE008000) // SRAM
    {
        // Read a single byte because the data bus is only 8 bits
        return save[address - 0xE000000];
    }
    else if ((saveSize == 0x10000 || saveSize == 0x20000) && address < 0xE010000) // FLASH
    {
        // Run a FLASH command
        if (flashCmd == 0x90 && address == 0xE000000)
        {
            // Read the chip manufacturer ID
            return 0xC2;
        }
        else if (flashCmd == 0x90 && address == 0xE000001)
        {
            // Read the chip device ID
            return (saveSize == 0x10000) ? 0x1C : 0x09;
        }
        else
        {
            // Read a single byte
            if (bankSwap) address += 0x10000;
            return save[address - 0xE000000];
        }
    }

    return 0xFF;
}

void CartridgeGba::sramWrite(uint32_t address, uint8_t value)
{
    if (saveSize == 0x8000 && address < 0xE008000) // SRAM
    {
        // Write a single byte because the data bus is only 8 bits
        save[address - 0xE000000] = value;
        saveDirty = true;
    }
    else if ((saveSize == 0x10000 || saveSize == 0x20000) && address < 0xE010000) // FLASH
    {
        // Run a FLASH command
        if (flashCmd == 0xA0)
        {
            // Write a single byte
            if (bankSwap) address += 0x10000;
            save[address - 0xE000000] = value;
            saveDirty = true;
            flashCmd = 0xF0;
        }
        else if (flashErase && (address & ~0x000F000) == 0xE000000 && (value & 0xFF) == 0x30)
        {
            // Erase a sector
            if (bankSwap) address += 0x10000;
            memset(&save[address - 0xE000000], 0xFF, 0x1000 * sizeof(uint8_t));
            saveDirty = true;
            flashErase = false;
        }
        else if (saveSize == 0x20000 && flashCmd == 0xB0 && address == 0xE000000)
        {
            // Swap the ROM banks on 128KB carts
            bankSwap = value;
            flashCmd = 0xF0;
        }
        else if (address == 0xE005555)
        {
            // Write the FLASH command byte
            flashCmd = value;

            // Handle erase commands
            if (flashCmd == 0x80)
            {
                flashErase = true;
            }
            else if (flashCmd != 0xAA)
            {
                flashErase = false;
            }
            else if (flashErase && flashCmd == 0x10)
            {
                memset(save, 0xFF, saveSize * sizeof(uint8_t));
                saveDirty = true;
            }
        }
    }
}
