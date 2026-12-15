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
        used = 0;
        holes.clear();
        if (size) holes.push_back({0, size});
        pending = invalid;
        reserved = 0;
        largest = size;
    }

    size_t reserve(size_t bytes)
    {
        pending = invalid;
        reserved = 0;
        if (!bytes || (bytes & 3u) || bytes > largest) return invalid;
        // Best fit preserves larger contiguous intervals for large blocks.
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
        return holes[best].begin;
    }

    bool commit(size_t bytes)
    {
        if (pending == invalid || bytes > reserved || !bytes || (bytes & 3u))
            return false;
        const bool wasLargest = holes[pending].end - holes[pending].begin == largest;
        holes[pending].begin += bytes;
        used += bytes;
        if (holes[pending].begin == holes[pending].end)
            holes.erase(holes.begin() + pending);
        pending = invalid; reserved = 0;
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
            if (s.begin < cursor || s.begin >= s.end || s.end > size ||
                ((s.begin | s.end) & 3u)) return false;
            if (cursor < s.begin) next.push_back({cursor, s.begin});
            liveBytes += s.end - s.begin;
            cursor = s.end;
        }
        if (cursor < size) next.push_back({cursor, size});
        holes.swap(next);
        used = liveBytes;
        pending = invalid; reserved = 0;
        refreshLargest();
        return true;
    }

    size_t usedBytes() const { return used; }
    size_t freeBytes() const { return size - used; }
    size_t largestFreeBytes() const { return largest; }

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
    size_t pending = invalid, reserved = 0;
};

#endif
