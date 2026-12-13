#ifndef NOODS_ARM9_BRANCH_H
#define NOODS_ARM9_BRANCH_H
#include <cstdint>
namespace Arm9Branch
{
inline bool isBlxImmediate(uint32_t opcode)
{
    return (opcode & 0xFE000000u) == 0xFA000000u;
}
inline uint32_t blxTarget(uint32_t opcode, uint32_t pc)
{
    uint32_t offset = ((opcode & 0x00FFFFFFu) << 2) |
        ((opcode & 0x01000000u) >> 23);
    if (opcode & 0x00800000u) offset |= 0xFC000000u;
    return pc + 8u + offset;
}
}
#endif
