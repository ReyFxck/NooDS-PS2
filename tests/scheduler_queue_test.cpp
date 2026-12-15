#include <cassert>
#include <cstdint>
#include <deque>

#include "../src/scheduler_queue.h"

namespace
{
struct Event
{
    Event(uint32_t cycles, uint32_t id): cycles(cycles), id(id) {}

    uint32_t cycles;
    uint32_t id;

    bool operator<(const Event &event) const
    {
        return cycles < event.cycles;
    }
};
}

int main()
{
    SchedulerQueue<Event> ordered;
    ordered.insert(Event(10, 1));
    ordered.insert(Event(5, 2));
    ordered.insert(Event(10, 3));
    assert(ordered.front().id == 2);
    ordered.popFront();
    assert(ordered.front().id == 1);

    // A callback that schedules another event for the current cycle must go
    // after events that were already tied at that cycle.
    SchedulerInsertResult tied = ordered.insert(Event(10, 4), true);
    assert(tied.tiedWithExisting);
    ordered.popFront();
    assert(ordered.front().id == 3);
    ordered.popFront();
    assert(ordered.front().id == 4);
    ordered.popFront();
    assert(ordered.empty());

    // Inserting ahead of the first pending task may reuse dead storage;
    // insertion at an equal deadline must still follow the existing task.
    SchedulerQueue<Event> early;
    early.insert(Event(1, 1)); early.insert(Event(5, 2));
    early.insert(Event(6, 3)); early.popFront();
    const size_t storage = early.storageSize();
    early.insert(Event(4, 4));
    assert(early.storageSize() == storage && early.front().id == 4);
    early.popFront();
    assert(early.insert(Event(5, 5), true).tiedWithExisting);
    assert(early.front().id == 2);
    early.popFront(); assert(early.front().id == 5);
    early.popFront(); assert(early.front().id == 3);

    SchedulerQueue<Event> periodic;
    for (uint32_t i = 0; i < 13; i++)
        periodic.insert(Event(i, i));

    uint64_t legacyMoves = 0;
    uint64_t cursorMoves = 0;
    uint32_t lastCycle = 0;
    for (uint32_t i = 0; i < 100000; i++)
    {
        Event current = periodic.front();
        assert(i == 0 || current.cycles >= lastCycle);
        lastCycle = current.cycles;

        // Match Core callback ordering: reschedule while the current event is
        // still at the front, then consume it.
        legacyMoves += periodic.size();
        cursorMoves += periodic.insert(Event(current.cycles + 13, current.id)).compactedMoves;
        periodic.popFront();
        assert(periodic.size() == 13);
    }

    // The cursor should move less than 2% as many Event objects as the former
    // erase(begin()) path at the observed maximum queue depth.
    assert(cursorMoves * 50 < legacyMoves);
    assert(periodic.storageSize() < 80);

    // Random deadlines, frequent ties and head-slot reuse must produce
    // exactly the same stable sequence as the independent reference queue.
    SchedulerQueue<Event> randomQueue;
    std::deque<Event> reference;
    uint32_t rng=0xA41C7D2Bu;
    for (uint32_t i=0; i<100000; ++i)
    {
        rng=rng*1664525u+1013904223u;
        if (reference.empty() || (reference.size()<24 && (rng&3u)))
        {
            Event value((rng>>16)&31u,i);
            auto at=reference.begin();
            bool tied=false;
            while (at!=reference.end() && at->cycles<=value.cycles)
            {
                tied=at->cycles==value.cycles;
                ++at;
            }
            assert(randomQueue.insert(value,true).tiedWithExisting==tied);
            reference.insert(at,value);
        }
        else
        {
            assert(randomQueue.front().id==reference.front().id);
            randomQueue.popFront();
            reference.pop_front();
        }
        assert(randomQueue.size()==reference.size());
    }
    while (!reference.empty())
    {
        assert(randomQueue.front().id==reference.front().id);
        randomQueue.popFront(); reference.pop_front();
    }
    assert(randomQueue.empty());

    uint32_t pending = 0;
    periodic.forEachPending([&](Event &) { pending++; });
    assert(pending == periodic.size());
    return 0;
}
