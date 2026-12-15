#ifndef NOODS_LIVE_DECODE_CACHE_H
#define NOODS_LIVE_DECODE_CACHE_H

#include <cstdint>

// Tiny, per-backend memo of pure instruction decoders. Callers must read
// live code and check the pipeline before lookup. Never cache a page,
// register value, scheduling decision, or memory permission.
template<typename Decoded, unsigned Words>
class LiveDecodeCache
{
    struct Entry
    {
        uint32_t key = 1;
        uint32_t words[Words] = {};
        Decoded decoded = {};
        bool occupied = false;
    };
    Entry entries[4];

public:
    template<typename Decode>
    const Decoded &get(uint32_t key, const uint32_t *words, Decode decode, bool &reuse)
    {
        Entry &e = entries[((key >> 2) ^ (key >> 8) ^ key) & 3u];
        reuse = e.occupied && e.key == key;
        for (unsigned i = 0; i < Words && reuse; ++i)
            reuse = e.words[i] == words[i];
        if (!reuse)
        {
            e.decoded = decode();
            e.key = key;
            for (unsigned i = 0; i < Words; ++i) e.words[i] = words[i];
            e.occupied = true;
        }
        return e.decoded;
    }
};

#endif
