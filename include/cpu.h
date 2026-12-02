#ifndef CPU_H_
#define CPU_H_

#include <x86.h>
#include <fpu.h>
#include <mmx.h>

#define REGISTER_A(n)       \
union                       \
{                           \
    x86::reg32      e##n##x;\
    x86::reg16      n##x;   \
    struct                  \
    {                       \
        x86::reg8   n##l;   \
        x86::reg8   n##h;   \
    };                      \
}


#define REGISTER_P(n)       \
union                       \
{                           \
    x86::reg32  e##n;       \
    x86::reg16  n;          \
}

namespace x86
{

// An SSE register: four floats, or their bits (tools/recompiler/disasm/codegen/sse.py).
union regxmm
{
    float       f[4];
    uint32_t    u[4];
    int32_t     i[4];
    uint64_t    q[2];
};

struct XMM
{
    regxmm xmm0, xmm1, xmm2, xmm3, xmm4, xmm5, xmm6, xmm7;
};

struct CPU
{
    union Flags
    {
        reg32 eflags;
        struct
        {
            reg16 hiword;
            union
            {
                reg16 word;
                struct
                {
                    reg8 lo;
                    reg8 hi;
                };
                struct
                {
                    reg8 cf      : 1;
                    reg8 unused1 : 1;
                    reg8 pf      : 1;
                    reg8 unused2 : 1;
                    reg8 af      : 1;
                    reg8 unused3 : 1;
                    reg8 zf      : 1;
                    reg8 sf      : 1;
                    reg8 unused4 : 1;
                    reg8 unused5 : 1;
                    reg8 df      : 1;
                    reg8 of      : 1;
                    reg8 unused6 : 4;
                };
            };
        };
    };

    union
    {
        reg64 edx_eax;
        struct
        {
            REGISTER_A(a);
            REGISTER_A(d);
        };
    };
    REGISTER_A(c);
    REGISTER_A(b);
    REGISTER_P(sp);
    REGISTER_P(bp);
    REGISTER_P(si);
    REGISTER_P(di);

    REGISTER_P(cs);
    REGISTER_P(ds);
    REGISTER_P(es);
    REGISTER_P(fs);
    REGISTER_P(gs);
    REGISTER_P(ss);

    reg32 ip;

    Flags flags;

    inline void set_szp(reg8 v)
    {
        flags.zf = !v;
        flags.sf = 1 & (v >> 7);
    }
    inline void set_szp(reg16 v)
    {
        flags.zf = !v;
        flags.sf = 1 & (v >> 15);
    }
    inline void set_szp(reg32 v)
    {
        flags.zf = !v;
        flags.sf = 1 & (v >> 31);
    }
    inline void clear_co()
    {
        flags.cf = 0;
        flags.of = 0;
    }
    inline void init(reg32 fs, reg32 ip)
    {
        fpu.init();
        terminate = false;
        flagsUnknown = 0;
        this->flags.eflags = 0x00200202;
        this->flags.cf = 0;
        this->flags.zf = 0;
        this->flags.of = 0;
        this->flags.sf = 0;
        this->flags.df = 0;
        this->flags.pf = 0;
        this->ecs = 0;
        this->eds = 0;
        this->ees = 0;
        this->efs = fs;
        this->egs = 0;
        this->ess = 0;
        this->ip = ip;
    }

    void cpuid();
    void rdtsc();
    // rdtsc for code that reads only eax: the low word of the counter, edx unchanged.
    void rdtscLow();
    FPU fpu;
    MMX mmx;
    XMM xmm;
    bool terminate;
    // Relocation offsets per group (generate.py RELOC_GROUPS): added to the group's absolute addresses in the
    // relocated functions. 0 except on a CPU that runs a flush job on its own copies (src/nfsc/flush_offload.cpp).
    reg32 reloc[8] = {};
    // Flag audit builds: flags cpu.flags and cpu.fpu.status do not hold (cf 1, pf 2, af 4, zf 8, sf 16, of 32,
    // x87 C0/C2/C3 64).
    reg32 flagsUnknown;
};

}

#endif /* !CPU_H_ */
