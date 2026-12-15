#include "../src/ps2/r5900_code_cache.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

int main()
{
    R5900CodeCache cache;
    assert(cache.init(1024));
    auto alloc = [&](size_t reserve, size_t words, uint32_t value) {
        uint32_t *p = cache.reserveWords(reserve);
        assert(p);
        for (size_t i=0;i<words;++i) p[i]=value;
        cache.commitWords(words);
        return p;
    };
    auto *probe=alloc(4,4,1);
    auto *hot=alloc(64,32,2);
    auto *old=alloc(64,32,3);
    auto *prefix=alloc(32,16,4);
    auto *tail=alloc(32,16,5);
    JitCodeArena::Span p,h,o,f,t;
    assert(cache.spanFor(probe,4,p) && cache.spanFor(hot,32,h));
    assert(cache.spanFor(old,32,o) && cache.spanFor(prefix,16,f));
    assert(cache.spanFor(tail,16,t));
    assert(cache.usedBytes()==400);
    assert(cache.rebuild({t,p,f,h}));
    assert(cache.usedBytes()==272);
    assert(cache.reserveWords(64)); // Tentative reservation is not committed.
    assert(cache.usedBytes()==272);
    assert(alloc(32,32,6)==old); // Best fit reuses the exact dead interval.
    assert(cache.usedBytes()==400);
    for(size_t i=0;i<4;++i) assert(probe[i]==1);
    for(size_t i=0;i<32;++i) assert(hot[i]==2);
    for(size_t i=0;i<16;++i) assert(prefix[i]==4 && tail[i]==5);
    const auto largest=cache.largestFreeBytes();
    assert(!cache.rebuild({p,h,h}) && !cache.rebuild({{0,1028}}));
    assert(!cache.rebuild({{1,4}}) && !cache.rebuild({{4,4}}));
    assert(cache.usedBytes()==400 && cache.largestFreeBytes()==largest);
    JitCodeArena::Span chosen;
    assert(JitCodeArena::chooseWindow(1024,256,
        {{{256,512},64},{{512,768},4},{{768,1024},16}},p,chosen));
    assert(chosen.begin==512 && chosen.end==768);
    assert(!JitCodeArena::chooseWindow(256,256,{},p,chosen));

    // Deterministic allocation/retirement stress with an independent
    // bitmap oracle, including fragmented free space and failed reserves.
    JitCodeArena arena;
    constexpr size_t n=1024;
    arena.reset(n*4);
    std::vector<JitCodeArena::Span> live;
    std::mt19937 rng(0x5900);
    for (unsigned step=0;step<10000;++step)
    {
        if (step%5==0)
        {
            for(auto it=live.begin();it!=live.end();)
                if (rng()%4==0) it=live.erase(it); else ++it;
            assert(arena.rebuild(live));
        }
        std::vector<bool> occupied(n);
        size_t used=0;
        for(auto s:live)
            for(size_t i=s.begin/4;i<s.end/4;++i)
            { assert(!occupied[i]); occupied[i]=true; ++used; }
        size_t longest=0, run=0;
        for(bool usedWord:occupied)
        { run=usedWord?0:run+1; if(run>longest) longest=run; }
        assert(arena.usedBytes()==used*4);
        assert(arena.freeBytes()==(n-used)*4);
        assert(arena.largestFreeBytes()==longest*4);
        size_t request=1+rng()%96;
        size_t offset=arena.reserve(request*4);
        if(request>longest) { assert(offset==JitCodeArena::invalid); continue; }
        assert(offset!=JitCodeArena::invalid && offset%4==0);
        for(size_t i=offset/4;i<offset/4+request;++i) assert(!occupied[i]);
        if(step%13==0) continue; // Abandoned emission.
        size_t commit=1+rng()%request;
        assert(arena.commit(commit*4));
        live.push_back({offset,offset+commit*4});
    }
    cache.reset();
    assert(cache.usedBytes()==0 && cache.largestFreeBytes()==1024);
    std::puts("JIT code arena: pointer preservation and 10000 randomized allocations passed");
}
