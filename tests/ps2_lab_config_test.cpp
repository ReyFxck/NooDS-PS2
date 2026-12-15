#include "ps2/lab_config.h"
#include <cassert>
#include <iostream>

int main()
{
    Ps2Lab::Config c;
    assert(Ps2Lab::parse("NOODS_LAB_V1 600 120 3\n1 1 -1 -1\n2 0 255 191\n3 0 -1 -1\n", c));
    assert(c.frames == 600 && c.warmup == 120 && c.events.size() == 3);
    assert(c.events[1].x == 255 && c.events[1].y == 191);
    const char *bad[] = {
        "NOODS_LAB_V2 600 120 0",
        "NOODS_LAB_V1 60 60 0",
        "NOODS_LAB_V1 601 120 0",
        "NOODS_LAB_V1 600 0 0",
        "NOODS_LAB_V1 36060 120 0",
        "NOODS_LAB_V1 600 120 257",
        "NOODS_LAB_V1 600 120 1 0 0 -1 -1",
        "NOODS_LAB_V1 600 120 1 601 0 -1 -1",
        "NOODS_LAB_V1 600 120 1 60 4096 -1 -1",
        "NOODS_LAB_V1 600 120 1 60 0 256 0",
        "NOODS_LAB_V1 600 120 1 60 0 -1 0",
        "NOODS_LAB_V1 600 120 2 60 0 -1 -1 60 0 -1 -1",
        "NOODS_LAB_V1 600 120 1 60 0 -1",
        "NOODS_LAB_V1 600 120 0 extra"
    };
    for (auto value : bad) assert(!Ps2Lab::parse(value, c));
    assert(c.events.size() == 3); // Invalid parse cannot alter live config.
    Ps2Lab::Timing timing;
    timing.add(121, 10);
    timing.add(122, 20);
    timing.add(123, 15);
    assert(timing.samples == 3 && timing.ticks == 45 && timing.maximum == 20 && timing.worstFrame == 122);
    timing = Ps2Lab::Timing{};
    timing.add(124, 0);
    assert(timing.worstFrame == 124 && timing.samples == 1);
    std::cout << "PS2 lab config and timing tests passed\n";
}
