#ifndef NOODS_ARM_WORD_BATCH_H
#define NOODS_ARM_WORD_BATCH_H
#include <cstdint>
#include <cstring>

// Resolve all pages before touching memory. At most sixteen aligned words
// can span two 4 KiB pages; MMIO and tiny mirrored regions use the old path.
namespace ArmWordBatch
{
struct Span
{
    uint8_t *first, *second;
    unsigned firstWords;
};
template<class Lookup>
bool resolve(uint32_t address,unsigned count,Lookup lookup,Span &s)
{
    if (!count || count>16 || (address&3u)) return false;
    const unsigned offset=address&4095u;
    s.firstWords=(4096u-offset)/4;
    if (s.firstWords>count) s.firstWords=count;
    s.first=lookup(address);
    if (!s.first) return false;
    s.first+=offset;
    s.second=nullptr;
    if (s.firstWords<count)
    {
        s.second=lookup(address+s.firstWords*4u);
        if (!s.second) return false;
    }
    return true;
}
template<class Lookup>
bool read(uint32_t address,unsigned count,uint32_t *values,Lookup lookup)
{
    Span s;
    if (!resolve(address,count,lookup,s)) return false;
    std::memcpy(values,s.first,s.firstWords*4);
    if (s.second) std::memcpy(values+s.firstWords,s.second,(count-s.firstWords)*4);
    return true;
}
template<class Entry,class Lookup>
bool write(uint32_t address,unsigned count,const uint32_t *values,
    Entry *journal,uint32_t &used,unsigned capacity,Lookup lookup)
{
    Span s;
    if (used>capacity || count>capacity-used || !resolve(address,count,lookup,s)) return false;
    // Preserve individual word journal entries for code invalidation and
    // rollback, but resolve pages and copy the data only once per span.
    for (unsigned i=0;i<count;++i)
    {
        auto &e=journal[used+i];
        auto *data=i<s.firstWords?s.first+i*4:s.second+(i-s.firstWords)*4;
        e.address=address+i*4; e.size=4; e.after=values[i];
        std::memcpy(&e.before,data,4);
    }
    used+=count;
    std::memcpy(s.first,values,s.firstWords*4);
    if (s.second) std::memcpy(s.second,values+s.firstWords,(count-s.firstWords)*4);
    return true;
}
}
#endif
