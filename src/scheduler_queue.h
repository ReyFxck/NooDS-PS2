#ifndef SCHEDULER_QUEUE_H
#define SCHEDULER_QUEUE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <utility>
#include <vector>

struct SchedulerInsertResult
{
    size_t compactedMoves = 0;
    uint64_t compactionTicks = 0;
    bool tiedWithExisting = false;
};

// Stable sorted queue with an amortized O(1) front pop. std::vector::erase at
// begin shifts every pending event on every scheduler tick; retaining a cursor
// performs that compaction only once per batch while preserving upper_bound's
// deterministic FIFO ordering for equal cycle values.
template <typename T>
class SchedulerQueue
{
    public:
        bool empty() const { return head == entries.size(); }
        size_t size() const { return entries.size() - head; }
        size_t storageSize() const { return entries.size(); }

        T &front() { return entries[head]; }
        const T &front() const { return entries[head]; }

        // Returns the number of live entries moved by an occasional prefix
        // compaction. This lets PROFILE builds quantify the work that replaced
        // per-event erase(begin()) shifts without timing every event.
        SchedulerInsertResult insert(T value, bool measure = false)
        {
            SchedulerInsertResult result;
            // Strictly earlier events can reuse a dead entry before
            // considering prefix compaction. Equal events remain FIFO.
            if (head && !empty() && value < entries[head])
            {
                entries[--head] = std::move(value);
                return result;
            }
            result.compactedMoves = compactConsumedPrefix(measure,
                &result.compactionTicks);
            // Periodic events most often append. Preserve FIFO for equal cycles.
            if (empty() || !(value < entries.back()))
            {
                if (measure && !empty())
                    result.tiedWithExisting = !(entries.back() < value);
                entries.push_back(std::move(value));
                return result;
            }
            typename std::vector<T>::iterator first =
                entries.begin() + static_cast<std::ptrdiff_t>(head);
            // Inserting just before the last pending event needs no
            // binary search, including a tie with the penultimate event.
            typename std::vector<T>::iterator position = entries.end() - 1;
            if (position != first && value < *(position - 1))
                position = std::upper_bound(first, position, value);
            if (measure && position != first)
            {
                const T &previous = *(position - 1);
                result.tiedWithExisting = !(previous < value) && !(value < previous);
            }
            entries.insert(position, std::move(value));
            return result;
        }

        void popFront()
        {
            head++;
            if (head == entries.size())
            {
                entries.clear();
                head = 0;
            }
        }

        void clear()
        {
            entries.clear();
            head = 0;
        }

        template <typename Function>
        void forEachPending(Function function)
        {
            for (size_t i = head; i < entries.size(); i++)
                function(entries[i]);
        }

    private:
        std::vector<T> entries;
        size_t head = 0;

        size_t compactConsumedPrefix(bool measure, uint64_t *ticks)
        {
            // With the observed PS2 maximum depth of 13, batching 64 pops
            // replaces roughly 64 front shifts with one short compaction.
            if (head < 64 || head * 2 < entries.size())
                return 0;

            size_t live = size();
            clock_t start = measure ? clock() : 0;
            entries.erase(entries.begin(),
                entries.begin() + static_cast<std::ptrdiff_t>(head));
            if (measure && ticks)
                *ticks = static_cast<uint64_t>(clock() - start);
            head = 0;
            return live;
        }
};

#endif
