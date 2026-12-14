#ifndef NOODS_TEST_R5900_LEAF_SIM_H
#define NOODS_TEST_R5900_LEAF_SIM_H
#include <cassert>
#include <cstdint>

// Execute the emitted R5900 leaf in a portable 64-bit GPR architectural
// simulator. Each JR delay slot is included in the word stream, including early exits.
static void executeNativeLeaf(const uint32_t *code, unsigned words, uint32_t *state)
{
    uint64_t r[32]={};
    auto word=[](uint32_t x)->uint64_t { return static_cast<int64_t>(static_cast<int32_t>(x)); };
    for(unsigned i=0;i<words;++i)
    {
        uint32_t w=code[i];
        unsigned op=w>>26, rs=(w>>21)&31, rt=(w>>16)&31, rd=(w>>11)&31;
        unsigned sh=(w>>6)&31, fn=w&63;
        uint16_t imm=w; int16_t si=imm;
        switch(op)
        {
            case 0:
                switch(fn)
                {
                    case 0: r[rd]=word(static_cast<uint32_t>(r[rt])<<sh);break;
                    case 2: r[rd]=word(static_cast<uint32_t>(r[rt])>>sh);break;
                    case 3: r[rd]=word(static_cast<int32_t>(r[rt])>>sh);break;
                    case 4: r[rd]=word(static_cast<uint32_t>(r[rt])<<(r[rs]&31));break;
                    case 6: r[rd]=word(static_cast<uint32_t>(r[rt])>>(r[rs]&31));break;
                    case 7: r[rd]=word(static_cast<int32_t>(r[rt])>>(r[rs]&31));break;
                    case 0x0B: if (r[rt]) r[rd]=r[rs];break;
                    case 8:
                    {
                        assert(i+1<words && rs==31);
                        const uint32_t delay=code[i+1];
                        // Generated leaves return with SW guestExecuted in
                        // the JR delay slot. Execute it even on early exits.
                        assert((delay>>26)==0x2B && ((delay>>21)&31)==4 &&
                            (delay&0xFFFF)==100);
                        state[25]=static_cast<uint32_t>(r[(delay>>16)&31]);
                        return;
                    }
                    case 0x21:r[rd]=word(r[rs]+r[rt]);break;
                    case 0x23:r[rd]=word(r[rs]-r[rt]);break;
                    case 0x24:r[rd]=r[rs]&r[rt];break;
                    case 0x25:r[rd]=r[rs]|r[rt];break;
                    case 0x26:r[rd]=r[rs]^r[rt];break;
                    case 0x27:r[rd]=~(r[rs]|r[rt]);break;
                    case 0x2B:r[rd]=r[rs]<r[rt];break;
                    default:assert(false);
                }break;
            case 4: case 5:
                assert(i+1<words && code[i+1]==0); // guarded NOP delay slot
                if ((r[rs]==r[rt])==(op==4)) i+=si;
                break;
            case 9:r[rt]=word(r[rs]+si);break;
            case 11:r[rt]=r[rs]<static_cast<uint64_t>(static_cast<int64_t>(si));break;
            case 12:r[rt]=r[rs]&imm;break;
            case 13:r[rt]=r[rs]|imm;break;
            case 14:r[rt]=r[rs]^imm;break;
            case 15:r[rt]=word(static_cast<uint32_t>(imm)<<16);break;
            case 0x23:assert(rs==4 && si>=0 && (si<=100 || si==372 || si==376) && !(si&3));r[rt]=word(state[si/4]);break;
            case 0x2B:assert(rs==4 && si>=0 && (si<=100 || si==372 || si==376) && !(si&3));state[si/4]=r[rt];break;
            default:assert(false);
        }
        r[0]=0;
    }
    assert(false && "native leaf did not return");
}

#endif
