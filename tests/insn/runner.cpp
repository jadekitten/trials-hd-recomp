// Phase 6 instruction test runner. Links the code XenonRecomp --insn-tests generated
// (build/insn_code.cpp) with the expectations gen_tests.py wrote (build/insn_expect.inc).
// No game code or data is involved.
#define PPC_CONFIG_H_INCLUDED
#include <ppc_context.h>
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>

struct InsnTestEntry { const char* name; PPCFunc* fn; };
extern const InsnTestEntry g_insnTests[];

struct StateEntry
{
    char kind;          // r f v c(cr field) x(xer.ca) t(ctr) m(memory); 0 ends the list
    uint32_t index;     // register number, or memory address
    uint32_t len;
    uint8_t data[16];   // big-endian / PowerPC element order
    uint8_t mask[16];   // compared bytes (vectors)
};
struct TestCase { const char* name; const StateEntry* init; const StateEntry* exp; };
#include "insn_expect.inc"

#define REG_LIST(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
#define VREG_LIST(X) REG_LIST(X) \
    X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39) X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) \
    X(48) X(49) X(50) X(51) X(52) X(53) X(54) X(55) X(56) X(57) X(58) X(59) X(60) X(61) X(62) X(63) \
    X(64) X(65) X(66) X(67) X(68) X(69) X(70) X(71) X(72) X(73) X(74) X(75) X(76) X(77) X(78) X(79) \
    X(80) X(81) X(82) X(83) X(84) X(85) X(86) X(87) X(88) X(89) X(90) X(91) X(92) X(93) X(94) X(95) \
    X(96) X(97) X(98) X(99) X(100) X(101) X(102) X(103) X(104) X(105) X(106) X(107) X(108) X(109) X(110) X(111) \
    X(112) X(113) X(114) X(115) X(116) X(117) X(118) X(119) X(120) X(121) X(122) X(123) X(124) X(125) X(126) X(127)

static PPCRegister* GprPtr(PPCContext& c, int i)
{
    switch (i) {
#define X(n) case n: return &c.r##n;
    REG_LIST(X)
#undef X
    }
    return nullptr;
}
static PPCRegister* FprPtr(PPCContext& c, int i)
{
    switch (i) {
#define X(n) case n: return &c.f##n;
    REG_LIST(X)
#undef X
    }
    return nullptr;
}
static PPCVRegister* VprPtr(PPCContext& c, int i)
{
    switch (i) {
#define X(n) case n: return &c.v##n;
    VREG_LIST(X)
#undef X
    }
    return nullptr;
}
static PPCCRRegister* CrPtr(PPCContext& c, int i)
{
    switch (i) {
    case 0: return &c.cr0; case 1: return &c.cr1; case 2: return &c.cr2; case 3: return &c.cr3;
    case 4: return &c.cr4; case 5: return &c.cr5; case 6: return &c.cr6; case 7: return &c.cr7;
    }
    return nullptr;
}

static uint64_t Be64(const uint8_t* d) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | d[i]; return v; }
static std::string Hex(const uint8_t* d, int n) { std::string s; char b[4]; for (int i = 0; i < n; i++) { snprintf(b, 4, "%02X", d[i]); s += b; } return s; }

static void Apply(PPCContext& c, uint8_t* base, const StateEntry* e)
{
    for (; e->kind; e++)
    {
        switch (e->kind)
        {
        case 'r': GprPtr(c, e->index)->u64 = Be64(e->data); break;
        case 'f': FprPtr(c, e->index)->u64 = Be64(e->data); break;
        case 'v': for (int i = 0; i < 16; i++) VprPtr(c, e->index)->u8[15 - i] = e->data[i]; break;
        case 'c': { auto* cr = CrPtr(c, e->index); cr->lt = e->data[0]; cr->gt = e->data[1]; cr->eq = e->data[2]; cr->so = e->data[3]; break; }
        case 'x': c.xer.ca = e->data[0]; break;
        case 't': c.ctr.u64 = Be64(e->data); break;
        case 'm': memcpy(base + e->index, e->data, e->len); break;
        }
    }
}

// Returns the number of mismatches, printing each.
static bool g_selftest;
static int FirstMasked(const StateEntry* e) { for (int i = 0; i < int(e->len); i++) if (e->mask[i]) return i; return -1; }   // --selftest: flip one bit of every expected value; every test must then fail

static int Check(const char* name, PPCContext& c, uint8_t* base, const StateEntry* e)
{
    int bad = 0;
    auto fail = [&](const char* what, const std::string& want, const std::string& got) {
        printf("FAIL %-22s %-6s want %s got %s\n", name, what, want.c_str(), got.c_str());
        bad++;
    };
    char what[16];
    for (; e->kind; e++)
    {
        uint8_t got[16] = {};
        int n = e->len;
        switch (e->kind)
        {
        case 'r': case 'f': case 't':
        {
            uint64_t v = e->kind == 'r' ? GprPtr(c, e->index)->u64 : e->kind == 'f' ? FprPtr(c, e->index)->u64 : c.ctr.u64;
            for (int i = 0; i < 8; i++) got[i] = uint8_t(v >> (56 - 8 * i));
            break;
        }
        case 'v': for (int i = 0; i < 16; i++) got[i] = VprPtr(c, e->index)->u8[15 - i]; break;
        case 'c': { auto* cr = CrPtr(c, e->index); got[0] = cr->lt; got[1] = cr->gt; got[2] = cr->eq; got[3] = cr->so; break; }
        case 'x': got[0] = c.xer.ca; break;
        case 'm': memcpy(got, base + e->index, n); break;
        }
        bool same = true;
        uint8_t want[16];
        for (int i = 0; i < n; i++)
        {
            want[i] = e->data[i] & e->mask[i];
            if (g_selftest && e->mask[i] && i == FirstMasked(e)) want[i] ^= e->mask[i] & -e->mask[i];
            got[i] &= e->mask[i];
            same &= want[i] == got[i];
        }
        if (!same)
        {
            if (e->kind == 'm') snprintf(what, sizeof(what), "m%X", e->index);
            else if (e->kind == 'x') snprintf(what, sizeof(what), "ca");
            else if (e->kind == 't') snprintf(what, sizeof(what), "ctr");
            else if (e->kind == 'c') snprintf(what, sizeof(what), "cr%u", e->index);
            else snprintf(what, sizeof(what), "%c%u", e->kind, e->index);
            fail(what, Hex(want, n), Hex(got, n));
        }
    }
    return bad;
}

int main(int argc, char** argv)
{
    // Guest memory: reserve 4 GB like the runtime, commit the first 1 MB for test data.
    uint8_t* base = (uint8_t*)VirtualAlloc(nullptr, 0x100000000ull, MEM_RESERVE, PAGE_NOACCESS);
    if (!base || !VirtualAlloc(base, 0x100000, MEM_COMMIT, PAGE_READWRITE))
    {
        printf("cannot allocate guest memory\n");
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "--selftest")) { g_selftest = true; argc = 1; }
    int failed = 0, run = 0, missing = 0;
    for (const TestCase& t : k_tests)
    {
        if (argc > 1 && !strstr(t.name, argv[1])) continue;
        PPCFunc* fn = nullptr;
        for (const InsnTestEntry* e = g_insnTests; e->name; e++)
            if (!strcmp(e->name, t.name)) fn = e->fn;
        if (!fn)
        {
            printf("MISSING %s (not recompiled)\n", t.name);
            missing++;
            continue;
        }
        memset(base, 0, 0x100000);
        alignas(64) static PPCContext ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.fpscr.csr = ctx.fpscr.getcsr();   // as the runtime does for each thread
        Apply(ctx, base, t.init);
        fn(ctx, base);
        run++;
        if (Check(t.name, ctx, base, t.exp)) failed++;
        else if (g_selftest) printf("SELFTEST: %s did not detect a wrong value\n", t.name);
    }
    printf("%d run, %d failed, %d missing\n", run, failed, missing);
    if (g_selftest) return failed == run && !missing ? 0 : 1;
    return failed || missing ? 1 : 0;
}
