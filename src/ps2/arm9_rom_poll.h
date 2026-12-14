#ifndef NOODS_ARM9_ROM_POLL_H
#define NOODS_ARM9_ROM_POLL_H
#include <cstdint>

// Recognize the SDK-style card status loop without assuming a game or PC:
// LDR status,[base,#imm]; ANDS ready,status,#0x00800000; BEQ skip;
// ... card data transfer (only the guarded copy helper can batch it) ...
// skip: ANDS busy,status,#0x80000000; BNE loop.
// Only the side-effect-free status path or a prefix prior to the data
// transfer is eligible. The caller fences execution at scheduler deadlines.
namespace Arm9RomPoll
{
constexpr uint32_t ROMCTRL = 0x040001A4u;
struct Decoded
{
    bool valid = false;
    uint8_t base = 0, status = 0, ready = 0, busy = 0, tail = 0;
    uint16_t offset = 0;
    bool add = true;
};
inline bool isCandidate(uint32_t load, uint32_t test)
{
    return (load & 0xFF700000u) == 0xE5100000u &&
           (test & 0xFFF00FFFu) == 0xE2100502u;
}
template<class Fetch>
Decoded decode(uint32_t pc, uint32_t load, uint32_t test, Fetch fetch)
{
    Decoded d;
    if (!isCandidate(load, test)) return d;
    d.base = (load >> 16) & 15u;
    d.status = (load >> 12) & 15u;
    d.ready = (test >> 12) & 15u;
    if (d.base == 15 || d.status == 15 || d.ready == 15 ||
        d.base == d.status || d.ready == d.base || d.ready == d.status ||
        ((test >> 16) & 15u) != d.status) return {};
    d.offset = load & 4095u; d.add = (load & 0x00800000u) != 0;
    uint32_t skip, tail, back;
    if (!fetch(pc + 8u, skip) || (skip & 0xFF000000u) != 0x0A000000u)
        return {};
    // Only a short forward branch over at least one real instruction.
    const uint32_t words = 4u + (skip & 0xFFFFFFu);
    if (words < 4 || words > 12) return {};
    d.tail = static_cast<uint8_t>(words * 4);
    if (!fetch(pc + d.tail, tail) || !fetch(pc + d.tail + 4u, back) ||
        (tail & 0xFFF00FFFu) != 0xE2100102u ||
        ((tail >> 16) & 15u) != d.status ||
        (back & 0xFF000000u) != 0x1A000000u ||
        ((back & 0xFFFFFFu) != ((0u - (words + 3u)) & 0xFFFFFFu))) return {};
    d.busy = (tail >> 12) & 15u;
    if (d.busy == 15 || d.busy == d.base || d.busy == d.status) return {};
    d.valid = true;
    return d;
}
inline uint32_t address(const Decoded &d, uint32_t base)
{
    return d.add ? base + d.offset : base - d.offset;
}
inline void testBit(uint32_t bit, uint32_t status, uint32_t &dest, uint32_t &cpsr)
{
    dest = status & bit;
    cpsr = (cpsr & 0x1FFFFFFFu) | (dest & 0x80000000u) |
        (!dest ? 0x40000000u : 0u) | (bit == 0x80000000u ? 0x20000000u : 0u);
}
// Exact nine-instruction card-to-RAM loop with an immediate destination
// limit. The body is checked in full, independent of game or guest PC.
// The callback must consume only event-free card words, stopping before
// the final word, and must validate/limit the destination before writing.
inline bool isCopyBody(uint32_t load, uint32_t cmp)
{
    return load == 0xE5951000u && (cmp & 0xFFFFF000u) == 0xE3500000u;
}

template<class Fetch>
bool isCopyLoop(uint32_t pc, Fetch fetch, uint32_t *limit = nullptr)
{
    constexpr uint32_t ops[] = {0xE5962000u, 0xE2121502u, 0x0A000003u,
        0xE5951000u, 0xE3500C02u, 0x37881100u, 0x32800001u,
        0xE2121102u, 0x1AFFFFF6u};
    for (unsigned i = 0; i < 9; ++i)
    {
        uint32_t op;
        if (!fetch(pc + i * 4u, op)) return false;
        if (i == 4)
        {
            if (!isCopyBody(ops[3], op)) return false;
            unsigned shift = ((op >> 8) & 15u) * 2u;
            uint32_t imm = op & 255u;
            if (limit) *limit = shift ? (imm >> shift) | (imm << (32u - shift)) : imm;
        }
        else if (op != ops[i]) return false;
    }
    return true;
}

template<class Copy>
unsigned runCopy(uint32_t status, uint32_t *r, uint32_t &cpsr,
    uint32_t &cycles, uint32_t budget, Copy copy,
    uint32_t limit = 512u, bool body = false)
{
    const unsigned prefix = body ? 3u : 0u;
    if (budget < 11u - prefix || (body && r[2] != status) || r[6] != ROMCTRL || r[5] != 0x04100010u ||
        (status & 0x80800000u) != 0x80800000u) return 0;
    unsigned count = 1u + (budget - (11u - prefix)) / 11u;
    if (count > 32u) count = 32u;
    const bool store = r[0] < limit;
    if (store && count > limit - r[0]) count = limit - r[0];
    // If full, the guest still consumes card words, but discards the
    // values. CMP's overflow flag is preserved by the final ANDS.
    const uint32_t index = r[0];
    const unsigned n = copy(store, r[8] + (index << 2), count);
    if (!n || n > count) return 0;
    if (store) r[0] += n;
    r[2] = status;
    r[1] = 0x80000000u;
    const uint32_t cmp = (store ? r[0] - 1u : index);
    const uint32_t sub = cmp - limit;
    const uint32_t overflow = ((cmp ^ limit) & (cmp ^ sub) & 0x80000000u) >> 3;
    cpsr = (cpsr & 0x0FFFFFFFu) | 0xA0000000u | overflow;
    cycles = n * 11u - prefix;
    return n * 9u - prefix;
}

inline unsigned run(const Decoded &d, uint32_t status, uint32_t *r,
    uint32_t &cpsr, uint32_t pc, uint32_t &nextPc, uint32_t &cycles, uint32_t budget)
{
    if (!d.valid || budget < 2) return 0;
    const bool ready = status & 0x00800000u, busy = status & 0x80000000u;
    unsigned full = 0;
    if (!ready && busy)
    {
        full = budget / 9u;
        if (full > 256u) full = 256u;
    }
    unsigned count = full * 5u;
    cycles = full * 9u;
    nextPc = pc;
    if (full)
    {
        r[d.status] = status;
        testBit(0x00800000u, status, r[d.ready], cpsr);
        testBit(0x80000000u, status, r[d.busy], cpsr);
        if (full == 256u) return count;
    }
    unsigned left = budget - cycles;
    if (!left) return count;
    r[d.status] = status; ++cycles; ++count; nextPc = pc + 4u;
    if (left == 1) return count;
    testBit(0x00800000u, status, r[d.ready], cpsr);
    ++cycles; ++count; nextPc = pc + 8u;
    if (ready)
    {
        if (left >= 3) { ++cycles; ++count; nextPc = pc + 12u; }
        return count; // ROMDATAIN stays in the interpreter
    }
    if (left < 5) return count;
    cycles += 3; ++count; nextPc = pc + d.tail;
    if (left < 6) return count;
    testBit(0x80000000u, status, r[d.busy], cpsr);
    ++cycles; ++count; nextPc += 4u;
    if (!busy && left >= 7) { ++cycles; ++count; nextPc += 4u; }
    return count;
}
}
#endif
