/*
    Copyright 2026 NooDS-PS2 contributors

    This file is part of NooDS-PS2 and is distributed under GPLv3 or later.
*/

#include <algorithm>
#include <cstring>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include <string>
#include <unistd.h>
#include <cstdlib>

#include "cartridge.h"
#include "ps2/storage_path.h"

class TestCartridge: public Cartridge
{
    public:
        TestCartridge(): Cartridge(nullptr) {}

        void configure(uint32_t bytes) { configureRomCache(bytes); }
        bool read(uint32_t offset, uint32_t size) { return loadRomSection(offset, size); }
        const uint8_t *data() const { return rom; }
        uint8_t *saveData() { return save; }
};

int main()
{
    using namespace Ps2StoragePath;
    assert(bootDirectory("host:content://document/test.elf").empty());
    assert(bootDirectory("cdrom0:\\NOODS.ELF;1").empty());
    assert(bootDirectory("mass:/Apps/NooDS.elf")=="mass:/Apps/");
    assert(bootDirectory("pfs0:/emu/noods.elf")=="pfs0:/emu/");
    assert(bootDirectory("mc0:noods.elf")=="mc0:");
    assert(resolveArgument("game.nds","mass:/Apps/")=="mass:/Apps/game.nds");
    assert(resolveArgument("mass:/saves/game.sav","pfs0:/emu/")=="mass:/saves/game.sav");
    assert(resolveArgument("game.nds","")=="host:game.nds");
    static const char *path = "cartridge_io_test.nds";
    static const uint32_t pageSize = 0x4000;

    std::vector<uint8_t> expected(pageSize * 4);
    for (size_t i = 0; i < expected.size(); i++)
        expected[i] = static_cast<uint8_t>((i * 37u + (i >> 8)) & 0xFFu);

    FILE *file = fopen(path, "wb");
    assert(file);
    assert(fwrite(expected.data(), 1, expected.size(), file) == expected.size());
    fclose(file);

    {
        TestCartridge cartridge;
        cartridge.loadRom(path);
        cartridge.configure(pageSize * 2);
        cartridge.resetRomIoProfile();

        cartridge.read(0, 64);
        assert(cartridge.getRomCacheMisses() == 1);
        assert(cartridge.getRomIoProfile().readCalls == 1);
        assert(cartridge.getRomIoProfile().seekCalls == 0);
        for (uint32_t i = 0; i < 64; i++)
            assert(cartridge.data()[i] == expected[i]);

        cartridge.read(pageSize, 64);
        assert(cartridge.getRomCacheMisses() == 2);
        assert(cartridge.getRomCacheSequentialMisses() == 1);
        assert(cartridge.getRomIoProfile().readCalls == 2);
        assert(cartridge.getRomIoProfile().seekCalls == 0);
        for (uint32_t i = 0; i < 64; i++)
            assert(cartridge.data()[i] == expected[pageSize + i]);

        // Re-reading page zero must be a cache hit with no physical I/O.
        cartridge.read(0, 64);
        assert(cartridge.getRomCacheHits() == 1);
        assert(cartridge.getRomIoProfile().readCalls == 2);

        // Jumping to page three must seek once and read one complete page.
        cartridge.read(pageSize * 3, 64);
        const RomIoProfile &profile = cartridge.getRomIoProfile();
        assert(cartridge.getRomCacheMisses() == 3);
        assert(profile.readCalls == 3);
        assert(profile.seekCalls == 1);
        assert(profile.requestedBytes == pageSize * 3);
        assert(profile.readBytes == pageSize * 3);
        assert(profile.shortReads == 0);
        assert(profile.callerReads[ROM_IO_CACHE_MISS] == 3);
        assert(profile.sizeHistogram[1] == 3); // Three physical 16 KiB pages.
        uint64_t latencySamples = 0;
        for (int i = 0; i < 7; i++)
            latencySamples += profile.latencyHistogram[i];
        assert(latencySamples == 3);
    }

    {
        TestCartridge cartridge;
        cartridge.loadRom(path);
        cartridge.configure(pageSize * 3);

        // A caller spanning two pages must still receive an uninterrupted,
        // byte-exact result with one physical read per cache page.
        cartridge.read(pageSize - 32, 64);
        for (uint32_t i = 0; i < 64; i++)
            assert(cartridge.data()[i] == expected[pageSize - 32 + i]);
        assert(cartridge.getRomIoProfile().readCalls == 2);
    }

    // Model exact LRU over repeated hash collisions and reconfiguration.
    // Pages 0/2 and 1/3 collide with two buckets.
    for (uint32_t capacity = 1; capacity <= 4; ++capacity)
    {
        TestCartridge cartridge;
        cartridge.loadRom(path);
        cartridge.configure(pageSize * capacity);
        std::vector<uint32_t> lru;
        uint32_t misses = 0, hits = 0, rng = 17;
        for (unsigned i = 0; i < 512; ++i)
        {
            rng = rng * 1664525u + 1013904223u;
            uint32_t tag = (rng >> 16) % 4;
            auto it = std::find(lru.begin(), lru.end(), tag);
            if (it == lru.end())
            {
                ++misses;
                if (lru.size() == capacity) lru.erase(lru.begin());
            }
            else { ++hits; lru.erase(it); }
            lru.push_back(tag);
            cartridge.read(tag * pageSize + 31, 32);
            assert(std::memcmp(cartridge.data(), &expected[tag * pageSize + 31], 32) == 0);
            assert(cartridge.getRomCacheMisses() == misses);
            assert(cartridge.getRomCacheHits() == hits);
        }
    }

    // Large sparse ROMs exercise real file offsets without allocating
    // hundreds of megabytes of host/PS2 RAM or requiring a copyrighted ROM.
    for (uint32_t size : {200u * 1024u * 1024u, 512u * 1024u * 1024u})
    {
        FILE *large = fopen(path, "wb");
        assert(large);
        const uint32_t offsets[] = {0u, 0x02000000u, 0x08003FF0u, size-32u};
        uint8_t marker[32];
        for (unsigned i=0;i<sizeof(marker);i++) marker[i]=static_cast<uint8_t>(i*13u+7u);
        for (uint32_t offset : offsets)
        {
            assert(fseek(large,offset,SEEK_SET)==0);
            assert(fwrite(marker,1,sizeof(marker),large)==sizeof(marker));
        }
        fclose(large);
        TestCartridge cartridge;
        cartridge.loadRom(path);
        assert(static_cast<uint32_t>(cartridge.getRomSize())==size);
        cartridge.configure(2u*1024u*1024u);
        assert(cartridge.getRomCacheBytes()<=2u*1024u*1024u);
        cartridge.resetRomIoProfile();
        for (uint32_t offset : offsets)
        {
            cartridge.read(offset,sizeof(marker));
            assert(std::memcmp(cartridge.data(),marker,sizeof(marker))==0);
        }
        assert(cartridge.getRomIoProfile().shortReads==0);
        assert(cartridge.getRomIoProfile().readBytes<=5*pageSize);
        // The final marker and prior cross-page marker survive a reread.
        const auto misses=cartridge.getRomCacheMisses();
        cartridge.read(size-32,sizeof(marker));
        assert(std::memcmp(cartridge.data(),marker,sizeof(marker))==0);
        assert(cartridge.getRomCacheMisses()==misses);
    }

    // End-of-ROM reads pad with FF without wrapping unsigned offsets.
    {
        TestCartridge cartridge;
        cartridge.loadRom(path);
        cartridge.configure(pageSize);
        const uint32_t length=cartridge.getRomSize();
        assert(!cartridge.read(length-4,32));
        for(unsigned i=4;i<32;i++) assert(cartridge.data()[i]==0xff);
        assert(!cartridge.read(0xFFFFFFF8u,32));
        for(unsigned i=0;i<32;i++) assert(cartridge.data()[i]==0xff);
    }
    // A truncated backend read is not cached as a valid ROM page.
    {
        TestCartridge cartridge;
        cartridge.loadRom(path);
        cartridge.configure(pageSize);
        const unsigned length=cartridge.getRomSize();
        assert(truncate(path,length-pageSize)==0);
        assert(!cartridge.read(length-32,32));
        const auto misses=cartridge.getRomCacheMisses();
        assert(!cartridge.read(length-32,32));
        assert(cartridge.getRomCacheMisses()==misses+1);
    }
    // Explicit .sav path on another directory and retry after a buffered
    // write failure (fwrite may succeed, but fflush/fclose fails).
    {
        char directory[]="/tmp/noods-save.XXXXXX";
        assert(mkdtemp(directory));
        const std::string file=std::string(directory)+"/custom.sav";
        assert(symlink("/dev/full",file.c_str())==0);
        {
            TestCartridge cartridge;
            // Load before installing a failing output; /dev/full is not a
            // real input save and must not be interpreted as one.
            assert(unlink(file.c_str())==0);
            cartridge.setSavePath(file);
            cartridge.loadRom(path);
            assert(cartridge.getSavePath()==file);
            cartridge.resizeSave(512);
            for(unsigned i=0;i<512;i++) cartridge.saveData()[i]=i^0x5A;
            assert(symlink("/dev/full",file.c_str())==0);
            cartridge.writeSave();
            assert(cartridge.hasDirtySave());
            assert(unlink(file.c_str())==0);
            cartridge.writeSave();
            assert(!cartridge.hasDirtySave());
        }
        {
            TestCartridge cartridge;
            cartridge.setSavePath(file);
            cartridge.loadRom(path);
            assert(cartridge.getSaveSize()==512);
            for(unsigned i=0;i<512;i++) assert(cartridge.saveData()[i]==static_cast<uint8_t>(i^0x5A));
        }
#ifdef NOODS_PS2
        assert(truncate(file.c_str(),0x800001)==0);
        bool rejected=false;
        try
        {
            TestCartridge cartridge;
            cartridge.setSavePath(file);
            cartridge.loadRom(path);
        }
        catch(int code) { rejected=code==2; }
        assert(rejected);
        FILE *f=fopen(file.c_str(),"rb"); assert(f);
        assert(fseek(f,0,SEEK_END)==0 && ftell(f)==0x800001); fclose(f);
#endif
        unlink(file.c_str());
        rmdir(directory);
    }

    std::remove(path);
    std::remove("cartridge_io_test.sav");
    return 0;
}
