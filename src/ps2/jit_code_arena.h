#ifndef NOODS_JIT_CODE_ARENA_H
#define NOODS_JIT_CODE_ARENA_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

// Non-moving executable arena. Only cold scheduler boundaries may rebuild
// the free intervals from an exhaustive list of surviving allocations.
// reserve() is tentative: failed emitters do not consume space.
class JitCodeArena
{
public:
    struct Span
    {
        size_t begin, end; // half-open byte offsets
    };
    static constexpr size_t invalid = static_cast<size_t>(-1);

    void reset(size_t capacity)
    {
        size = capacity;
        highWater = 0;
        reused = 0;
        clear();
    }

    // Invalidating guest maps frees every block, but already emitted EE
    // addresses can remain in a hosting emulator's recompilation cache.
    // Preserve the committed high-water mark across such logical resets.
    void clear()
    {
        used = 0;
        holes.clear();
        if (size) holes.push_back({0, size});
        pending = invalid;
        pendingOffset = reserved = 0;
        largest = size;
    }

    size_t reserve(size_t bytes)
    {
        pending = invalid;
        pendingOffset = reserved = 0;
        if (!bytes || (bytes & 3u) || bytes > largest) return invalid;
        // Prefer addresses never committed in this arena lifetime. This
        // delays rewriting executable addresses in nested emulators and
        // retains a linear emission path when ample untouched space exists.
        if (!holes.empty() && bytes <= size-highWater &&
            holes.back().end==size && holes.back().begin<=highWater)
        {
            pending=holes.size()-1;
            pendingOffset=highWater;
            reserved=bytes;
            return pendingOffset;
        }
        // Once untouched space cannot satisfy the reservation, best fit
        // preserves larger contiguous intervals for large blocks.
        size_t best = invalid, bestSize = invalid;
        for (size_t i = 0; i < holes.size(); ++i)
        {
            const size_t length = holes[i].end - holes[i].begin;
            if (length >= bytes && length < bestSize)
            {
                best = i; bestSize = length;
                if (length == bytes) break;
            }
        }
        if (best == invalid) return invalid;
        pending = best; reserved = bytes;
        pendingOffset=holes[best].begin;
        return pendingOffset;
    }

    bool commit(size_t bytes)
    {
        if (pending == invalid || bytes > reserved || !bytes || (bytes & 3u))
            return false;
        const Span hole=holes[pending];
        const size_t end=pendingOffset+bytes;
        const bool wasLargest = hole.end-hole.begin == largest;
        if(pendingOffset==hole.begin)
        {
            holes[pending].begin=end;
            if(end==hole.end) holes.erase(holes.begin()+pending);
        }
        else
        {
            // A logical reset/rebuild may merge the virgin tail with a
            // previously used hole. Keep that prefix available.
            holes[pending].end=pendingOffset;
            if(end<hole.end) holes.insert(holes.begin()+pending+1,{end,hole.end});
        }
        if(pendingOffset<highWater)
            reused+=std::min(bytes,highWater-pendingOffset);
        highWater=std::max(highWater,end);
        used += bytes;
        pending = invalid; pendingOffset=reserved=0;
        if (wasLargest) refreshLargest();
        return true;
    }

    // Sort and validate before publication. Invalid/overlapping ranges leave
    // the original allocation state untouched rather than freeing live code.
    bool rebuild(std::vector<Span> live)
    {
        std::sort(live.begin(), live.end(), [](Span a, Span b) {
            return a.begin < b.begin;
        });
        std::vector<Span> next;
        next.reserve(live.size() + 1);
        size_t cursor = 0, liveBytes = 0;
        for (Span s : live)
        {
            if (s.begin < cursor || s.begin >= s.end || s.end > highWater ||
                ((s.begin | s.end) & 3u)) return false;
            if (cursor < s.begin) next.push_back({cursor, s.begin});
            liveBytes += s.end - s.begin;
            cursor = s.end;
        }
        if (cursor < size) next.push_back({cursor, size});
        holes.swap(next);
        used = liveBytes;
        pending = invalid; pendingOffset=reserved=0;
        refreshLargest();
        return true;
    }

    size_t usedBytes() const { return used; }
    size_t freeBytes() const { return size - used; }
    size_t largestFreeBytes() const { return largest; }
    size_t virginBytes() const { return size-highWater; }
    uint64_t reusedBytesTotal() const { return reused; }

    static bool overlaps(Span a, Span b)
    {
        return a.begin < b.end && b.begin < a.end;
    }

    struct WeightedSpan { Span span; unsigned cost; };
    // Choose a bounded contiguous region to retire, preferring cold code.
    // The probe is pinned. Code crossing a window is charged once per window.
    static bool chooseWindow(size_t capacity, size_t width,
        const std::vector<WeightedSpan> &live, Span pinned, Span &result)
    {
        if (!width || width > capacity || (width & 3u)) return false;
        uint64_t best = std::numeric_limits<uint64_t>::max();
        bool found = false;
        for (size_t begin = 0; begin <= capacity - width; begin += width)
        {
            Span s{begin, begin + width};
            if (pinned.begin < pinned.end && overlaps(s,pinned)) continue;
            uint64_t cost = 0;
            for (const auto &entry : live)
                if (overlaps(s,entry.span)) cost += entry.cost;
            if (!found || cost < best)
            {
                best = cost; result = s; found = true;
                if (!cost) break;
            }
        }
        return found;
    }

private:
    void refreshLargest()
    {
        largest = 0;
        for (Span s : holes) largest = std::max(largest,s.end-s.begin);
    }

    std::vector<Span> holes;
    size_t size = 0, used = 0, largest = 0;
    size_t pending = invalid, pendingOffset = 0, reserved = 0;
    size_t highWater = 0;
    uint64_t reused = 0;
};

#endif
