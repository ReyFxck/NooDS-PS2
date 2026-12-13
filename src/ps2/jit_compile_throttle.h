#ifndef NOODS_JIT_COMPILE_THROTTLE_H
#define NOODS_JIT_COMPILE_THROTTLE_H
#include <cstdint>

// Frame-scoped work budget, independent of the executable cache. A rejected
// dynamic memory state is retried after 60 guest frames, never hundreds of
// times in one hot loop. Hash collisions only shorten the cooldown; the hard
// frame budget always bounds total work, including after cache recycling.
class JitCompileThrottle
{
public:
    void beginFrame(unsigned limit)
    {
        ++frame;
        remaining = limit;
    }
    bool canRetry(uint32_t key) const
    {
        const Slot &s = failed[slot(key)];
        return s.key != key || !s.valid ||
            static_cast<uint32_t>(frame - s.frame) >= 60u;
    }
    bool acquire()
    {
        if (!remaining) return false;
        --remaining;
        return true;
    }
    void defer(uint32_t key)
    {
        Slot &s = failed[slot(key)];
        s.key = key;
        s.frame = frame;
        s.valid = true;
    }
private:
    static unsigned slot(uint32_t key)
    {
        return ((key >> 1) ^ (key >> 12) ^ key) & 1023u;
    }
    struct Slot
    {
        uint32_t key = 0;
        uint32_t frame = 0;
        bool valid = false;
    };
    Slot failed[1024] = {};
    uint32_t frame = 0;
    unsigned remaining = 0;
};
#endif
