/*
    NooDS-PS2 deterministic lab protocol (host and portable tests).
    GPLv3 or later.
*/
#ifndef NOODS_PS2_LAB_CONFIG_H
#define NOODS_PS2_LAB_CONFIG_H

#include <cstdint>
#include <cerrno>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace Ps2Lab
{
struct Event
{
    int frame, keys, x, y;
};
struct Config
{
    int frames = 0, warmup = 0;
    std::vector<Event> events;
};

// Complete input states at absolute NDS frame numbers, not wall-clock times.
inline bool parse(const std::string &text, Config &out)
{
    constexpr char magic[] = "NOODS_LAB_V1";
    if (text.size() > 16384 || text.find('\0') != std::string::npos) return false;
    const char *cursor = text.c_str();
    auto whitespace = [&]()
    {
        while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
    };
    whitespace();
    if (strncmp(cursor, magic, sizeof(magic) - 1) != 0) return false;
    cursor += sizeof(magic) - 1;
    auto integer = [&](int &v)
    {
        if (!std::isspace(static_cast<unsigned char>(*cursor))) return false;
        whitespace();
        char *end;
        errno = 0;
        long n = std::strtol(cursor, &end, 10);
        if (end == cursor || errno == ERANGE || n < INT_MIN || n > INT_MAX)
            return false;
        cursor = end;
        v = static_cast<int>(n);
        return true;
    };
    Config c;
    int count;
    if (!integer(c.frames) || !integer(c.warmup) || !integer(count) ||
        c.frames > 36000 ||
        c.warmup < 60 || c.frames <= c.warmup ||
        c.frames % 60 || c.warmup % 60 || count < 0 || count > 256)
        return false;
    int previous = 0;
    for (int i = 0; i < count; ++i)
    {
        Event e;
        if (!integer(e.frame) || !integer(e.keys) || !integer(e.x) || !integer(e.y) ||
            e.frame <= previous || e.frame > c.frames ||
            e.keys < 0 || e.keys > 4095 ||
            !((e.x == -1 && e.y == -1) ||
              (e.x >= 0 && e.x < 256 && e.y >= 0 && e.y < 192)))
            return false;
        c.events.push_back(e);
        previous = e.frame;
    }
    whitespace();
    if (*cursor) return false;
    out = c;
    return true;
}

struct Timing
{
    uint64_t ticks = 0;
    uint32_t maximum = 0;
    unsigned samples = 0;
    int worstFrame = 0;
    void add(int frame, uint32_t elapsed)
    {
        ticks += elapsed;
        if (!samples || elapsed > maximum)
        {
            maximum = elapsed;
            worstFrame = frame;
        }
        ++samples;
    }
};
}
#endif
