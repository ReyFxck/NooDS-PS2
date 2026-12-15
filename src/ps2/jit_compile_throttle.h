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
    void beginFrame(unsigned limit, uint64_t tickBudget = 0)
    {
        ++frame;
        remaining = limit;
        // Optional trace/prefix compilation must never consume more than
        // a quarter of the primary block admission quota.
        optionalRemaining = limit / 4u;
        budget = tickBudget;
        spent = 0;
    }
    bool canRetry(uint32_t key) const
    {
        const Slot &s = failed[slot(key)];
        return s.key != key || !s.valid ||
            static_cast<uint32_t>(frame - s.frame) >= 60u;
    }
    // Cold emission normally needs a second admission token for its
    // interpreter gate. Do not strand fresh code on the last token.
    bool acquire(unsigned minRemaining = 1)
    {
        if (!minRemaining || remaining < minRemaining || timeLimited()) return false;
        --remaining;
        return true;
    }
    bool acquireOptional()
    {
        // Also preserve half the time allowance for the ordinary block path.
        // An atomic validation may run past that point; the next offer defers.
        if (!optionalRemaining || (budget && spent >= budget / 2u + budget % 2u))
            return false;
        if (!acquire()) return false;
        --optionalRemaining;
        return true;
    }
    // A single validation is atomic; defer subsequent offers rather than
    // interrupting transactional guest execution midway through it.
    bool timeLimited() const { return budget && spent >= budget; }
    void chargeTicks(uint64_t ticks)
    {
        if (budget && spent < budget)
            spent += ticks > budget - spent ? budget - spent : ticks;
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
    unsigned remaining = 0, optionalRemaining = 0;
    uint64_t budget = 0;
    uint64_t spent = 0;
};
#endif
