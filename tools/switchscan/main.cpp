// SwitchScan: order-independent jump table detector for XenonRecomp.
//
// XenonAnalyse matches fixed instruction sequences, which fails on binaries
// whose compiler interleaves nops or reorders the index scaling. Instead,
// starting from every `mtctr rX; bctr`, this walks backwards and resolves
// how rX was computed (data-flow over registers, nops ignored):
//
//   absolute : rX = lwzx(T, rlwinm(i, 2))                 labels = u32[T + 4i]
//   computed : rX = add(B, rlwinm(lbzx(T, i), sh))        labels = B + (u8[T+i] << sh)
//   byte ofs : rX = add(B, lbzx(T, i))                    labels = B + u8[T+i]
//   short ofs: rX = add(B, lhzx(T, rlwinm(i, 1)))         labels = B + u16[T + 2i]
//
// where T and B are lis/addi/ori constants, and the case count comes from
// the `cmplwi crN, rI, N; bgt crN, default` guard.
//
// Usage: SwitchScan <xex> <out.toml> [hints.txt]
//   hints.txt: lines of "<bctr address hex> <case count>" for switches whose
//   bounds check is not in straight-line code before the bctr.
#include <cstdio>
#include <fstream>
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include <file.h>
#include <image.h>
#include <disasm.h>
#include <byteswap.h>
#include <xbox.h>

struct Insn
{
    size_t addr;
    ppc_insn in;
    uint32_t id() const { return in.opcode ? in.opcode->id : 0; }
    uint32_t op(int i) const { return in.operands[i]; }
};

static const Section* gText;

static bool Decode(size_t addr, Insn& out)
{
    if (addr < gText->base || addr + 4 > gText->base + gText->size) return false;
    out.addr = addr;
    ppc::Disassemble(gText->data + (addr - gText->base), 4, addr, out.in);
    return out.in.opcode != nullptr;
}

// Instructions that write rD as operand 0.
static bool WritesReg(const Insn& i, uint32_t reg)
{
    switch (i.id())
    {
    case PPC_INST_LIS: case PPC_INST_LI: case PPC_INST_ADDI: case PPC_INST_ADDIS:
    case PPC_INST_ORI: case PPC_INST_ORIS: case PPC_INST_ADD: case PPC_INST_RLWINM:
    case PPC_INST_LWZX: case PPC_INST_LHZX: case PPC_INST_LBZX: case PPC_INST_LWZ:
    case PPC_INST_LHZ: case PPC_INST_LBZ: case PPC_INST_MR: case PPC_INST_CLRLWI:
    case PPC_INST_EXTSW: case PPC_INST_SUBF: case PPC_INST_ADDIC:
    case PPC_INST_RLDICL: case PPC_INST_MFLR: case PPC_INST_OR: case PPC_INST_AND:
    case PPC_INST_ANDI: case PPC_INST_EXTSB: case PPC_INST_EXTSH: case PPC_INST_MULLI:
    case PPC_INST_SUBFIC: case PPC_INST_NEG: case PPC_INST_LWZU:
    case PPC_INST_ROTLWI:
        return i.op(0) == reg;
    default:
        return false;
    }
}

static bool IsBranch(const Insn& i)
{
    const char* n = i.in.opcode->name;
    return n[0] == 'b';
}

// Find the closest instruction before `addr` (within `window`) writing `reg`.
// Stops at unconditional control flow, other than the switch guard itself.
static std::optional<Insn> FindDef(size_t addr, uint32_t reg, int window = 24)
{
    Insn i;
    for (int k = 1; k <= window; k++)
    {
        if (!Decode(addr - 4 * k, i)) return std::nullopt;
        if (i.id() == PPC_INST_B || i.id() == PPC_INST_BLR || i.id() == PPC_INST_BCTR)
            return std::nullopt;
        if (WritesReg(i, reg)) return i;
    }
    return std::nullopt;
}

static std::optional<uint32_t> ResolveConst(size_t addr, uint32_t reg, int depth = 0)
{
    if (depth > 6) return std::nullopt;
    auto d = FindDef(addr, reg);
    if (!d) return std::nullopt;
    switch (d->id())
    {
    case PPC_INST_LIS: return d->op(1) << 16;
    case PPC_INST_LI: return d->op(1);
    case PPC_INST_ADDI:
    {
        if (d->op(1) == 0) return d->op(2);
        auto b = ResolveConst(d->addr, d->op(1), depth + 1);
        if (!b) return std::nullopt;
        return *b + d->op(2);
    }
    case PPC_INST_ADDIS:
    {
        auto b = ResolveConst(d->addr, d->op(1), depth + 1);
        if (!b) return std::nullopt;
        return *b + (d->op(2) << 16);
    }
    case PPC_INST_ORI:
    {
        auto b = ResolveConst(d->addr, d->op(1), depth + 1);
        if (!b) return std::nullopt;
        return *b | (d->op(2) & 0xFFFF);
    }
    case PPC_INST_MR: return ResolveConst(d->addr, d->op(1), depth + 1);
    default: return std::nullopt;
    }
}

// rlwinm rA, rS, sh, 0, 31-sh  (i.e. slwi) -> returns (rS, sh)
static std::optional<std::pair<uint32_t, uint32_t>> AsShift(const Insn& i)
{
    if (i.id() == PPC_INST_RLWINM && i.op(3) == 0 && i.op(4) == 31 - i.op(2))
        return std::make_pair(i.op(1), i.op(2));
    return std::nullopt;
}

struct Table
{
    size_t bctr{};
    uint32_t r{};
    size_t def{};
    std::vector<uint32_t> labels;
    const char* kind{};
    bool inferred{};
    bool hinted{};
};

// .pdata: { begin, (prologLen:8 | fnLen:22 | flags:2) } big-endian, length in instructions.
static std::vector<std::pair<uint32_t, uint32_t>> gFunctions;

static std::optional<std::pair<uint32_t, uint32_t>> FindFunction(uint32_t addr)
{
    auto it = std::upper_bound(gFunctions.begin(), gFunctions.end(), std::make_pair(addr, UINT32_MAX));
    if (it == gFunctions.begin()) return std::nullopt;
    --it;
    if (addr >= it->first && addr < it->second) return *it;
    return std::nullopt;
}

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: SwitchScan <xex> <out.toml>\n"); return 1; }

    std::map<size_t, uint32_t> hints;
    if (argc >= 4)
    {
        std::ifstream hf(argv[3]);
        std::string line;
        while (std::getline(hf, line))
        {
            if (line.empty() || line[0] == '#') continue;
            size_t addr; uint32_t n;
            if (sscanf(line.c_str(), "%zx %u", &addr, &n) == 2) hints[addr] = n;
        }
    }

    auto file = LoadFile(argv[1]);
    Image image = Image::ParseImage(file.data(), file.size());
    gText = image.Find(".text");
    if (!gText) { fprintf(stderr, "no .text\n"); return 1; }

    std::vector<Table> tables;
    size_t bctrs = 0, mtctrIndirect = 0;
    std::vector<size_t> unresolved, outOfBounds, indirectTables;
    std::vector<std::pair<uint32_t, uint32_t>> gapFunctions;

    if (auto pdata = image.Find(".pdata"))
    {
        for (size_t o = 0; o + 8 <= pdata->size; o += 8)
        {
            uint32_t begin = ByteSwap(*(uint32_t*)(pdata->data + o));
            uint32_t info = ByteSwap(*(uint32_t*)(pdata->data + o + 4));
            uint32_t len = ((info >> 8) & 0x3FFFFF) * 4;
            if (begin && len) gFunctions.emplace_back(begin, begin + len);
        }
        std::sort(gFunctions.begin(), gFunctions.end());
    }
    printf("functions in .pdata: %zu\n", gFunctions.size());

    for (size_t a = gText->base; a + 4 <= gText->base + gText->size; a += 4)
    {
        uint32_t w = ByteSwap(*(uint32_t*)(gText->data + (a - gText->base)));
        if (w != 0x4E800420) continue; // bctr
        bctrs++;

        // mtctr rX, skipping nops
        Insn i; size_t p = a; bool ok = false;
        for (int k = 0; k < 4; k++)
        {
            p -= 4;
            if (!Decode(p, i)) break;
            if (i.id() == PPC_INST_NOP) continue;
            ok = i.id() == PPC_INST_MTCTR;
            break;
        }
        if (!ok) continue;
        uint32_t rx = i.op(0);

        auto target = FindDef(p, rx);
        if (!target) continue;

        Table t; t.bctr = a;
        uint32_t idxReg = UINT32_MAX;
        uint32_t tableAddr = 0;
        enum { ABS, COMP, BYTE, SHORT } kind;
        uint32_t base = 0, shift = 0;

        if (target->id() == PPC_INST_LWZX)
        {
            // operands: rD, rA, rB; one side is the table, the other the scaled index
            auto ta = ResolveConst(target->addr, target->op(1));
            uint32_t idx = target->op(2);
            if (!ta) { ta = ResolveConst(target->addr, target->op(2)); idx = target->op(1); }
            if (!ta) { mtctrIndirect++; continue; }
            auto sdef = FindDef(target->addr, idx);
            auto sh = sdef ? AsShift(*sdef) : std::nullopt;
            if (!sh || sh->second != 2) { unresolved.push_back(a); continue; }
            idxReg = sh->first; tableAddr = *ta; kind = ABS;
        }
        else if (target->id() == PPC_INST_ADD)
        {
            uint32_t ra = target->op(1), rb = target->op(2);
            auto cb = ResolveConst(target->addr, ra);
            uint32_t ofsReg = rb;
            if (!cb) { cb = ResolveConst(target->addr, rb); ofsReg = ra; }
            if (!cb) { unresolved.push_back(a); continue; }
            base = *cb;

            auto od = FindDef(target->addr, ofsReg);
            if (!od) { unresolved.push_back(a); continue; }

            auto loadIndexed = [&](const Insn& ld, uint32_t& tbl, uint32_t& idx) -> bool
            {
                auto t1 = ResolveConst(ld.addr, ld.op(1));
                idx = ld.op(2);
                if (!t1) { t1 = ResolveConst(ld.addr, ld.op(2)); idx = ld.op(1); }
                if (!t1) return false;
                tbl = *t1;
                return true;
            };

            if (od->id() == PPC_INST_LBZX)
            {
                uint32_t idx;
                if (!loadIndexed(*od, tableAddr, idx)) { unresolved.push_back(a); continue; }
                idxReg = idx; kind = BYTE;
            }
            else if (od->id() == PPC_INST_LHZX)
            {
                uint32_t idx;
                if (!loadIndexed(*od, tableAddr, idx)) { unresolved.push_back(a); continue; }
                auto sdef = FindDef(od->addr, idx);
                auto sh = sdef ? AsShift(*sdef) : std::nullopt;
                if (!sh || sh->second != 1) { unresolved.push_back(a); continue; }
                idxReg = sh->first; kind = SHORT;
            }
            else if (auto sh = AsShift(*od))
            {
                auto ld = FindDef(od->addr, sh->first);
                uint32_t idx;
                if (!ld || ld->id() != PPC_INST_LBZX || !loadIndexed(*ld, tableAddr, idx))
                { unresolved.push_back(a); continue; }
                idxReg = idx; shift = sh->second; kind = COMP;
            }
            else { unresolved.push_back(a); continue; }
        }
        else
        {
            mtctrIndirect++; // virtual call / function pointer, not a switch
            continue;
        }

        // Guard: walk back from the bctr for bgt/ble crN, then cmplwi crN, rI, N.
        uint32_t cr = UINT32_MAX; uint32_t count = 0; bool found = false;
        for (int k = 1; k <= 96 && !found; k++)
        {
            Insn g;
            if (!Decode(a - 4 * k, g)) break;
            uint32_t id = g.id();
            if (cr == UINT32_MAX && (id == PPC_INST_BGT || id == PPC_INST_BGTLR || id == PPC_INST_BLE || id == PPC_INST_BLELR))
            {
                cr = g.op(0);
                if (g.in.opcode->operands[1] != 0) t.def = g.op(1);
            }
            else if (cr != UINT32_MAX && id == PPC_INST_CMPLWI && g.op(0) == cr)
            {
                t.r = g.op(1); count = g.op(2) + 1; found = true;
            }
        }
        // The switch is emitted on the register that indexes the table: that is
        // the value live at the bctr (the guard may compare an earlier copy).
        t.r = idxReg;

        auto fn = FindFunction(a);
        bool gapFn = false;
        if (!fn)
        {
            // Not covered by .pdata (typical for functions with inline jump
            // tables): use the gap between the neighbouring .pdata entries.
            auto it = std::upper_bound(gFunctions.begin(), gFunctions.end(), std::make_pair(uint32_t(a), UINT32_MAX));
            if (it != gFunctions.begin() && it != gFunctions.end())
            {
                fn = std::make_pair(std::prev(it)->second, it->first);
                gapFn = true;
            }
        }
        const uint8_t* tp = (const uint8_t*)image.Find(tableAddr);
        if (!tp) { unresolved.push_back(a); continue; }

        auto labelAt = [&](uint32_t c) -> uint32_t
        {
            switch (kind)
            {
            case ABS:   t.kind = "absolute";     return ByteSwap(((const uint32_t*)tp)[c]);
            case COMP:  t.kind = "computed";     return base + (uint32_t(tp[c]) << shift);
            case BYTE:  t.kind = "byte offset";  return base + tp[c];
            default:    t.kind = "short offset"; return base + ByteSwap(((const uint16_t*)tp)[c]);
            }
        };
        auto inFn = [&](uint32_t l) { return fn && l >= fn->first && l < fn->second && (l & 3) == 0; };

        if (!found && hints.count(a))
        {
            count = hints[a];
            found = true;
            t.hinted = true;
        }
        if (!found)
        {
            // Unguarded: only trust absolute tables, bounded by the function.
            if (kind != ABS || !fn) { unresolved.push_back(a); continue; }
            uint32_t lowest = UINT32_MAX;
            while (count < 1024)
            {
                uint32_t cur = tableAddr + 4 * count;
                if (cur >= lowest) break; // ran into the first case's code
                uint32_t l = labelAt(count);
                if (!inFn(l)) break;
                lowest = (std::min)(lowest, l);
                count++;
            }
            if (count == 0) { indirectTables.push_back(a); continue; }
            t.inferred = true;
        }

        bool bad = false;
        for (uint32_t c = 0; c < count; c++)
        {
            uint32_t label = labelAt(c);
            if (fn && !inFn(label)) bad = true;
            t.labels.push_back(label);
        }
        if (bad) { outOfBounds.push_back(a); continue; }
        if (gapFn) gapFunctions.emplace_back(fn->first, fn->second);
        tables.push_back(std::move(t));
    }

    std::string out = "# Generated by SwitchScan (tools/switchscan)\n\n";
    char buf[128];
    for (auto& t : tables)
    {
        if (t.hinted) out += "# NOTE: case count from hints file\n";
        if (t.inferred) out += "# NOTE: no bounds check found; case count inferred from function bounds\n";
        snprintf(buf, sizeof(buf), "# %s, %zu cases\n[[switch]]\nbase = 0x%zX\nr = %u\ndefault = 0x%zX\nlabels = [\n",
            t.kind, t.labels.size(), t.bctr, t.r, t.def);
        out += buf;
        for (auto l : t.labels) { snprintf(buf, sizeof(buf), "    0x%X,\n", l); out += buf; }
        out += "]\n\n";
    }
    std::ofstream(argv[2], std::ios::binary).write(out.data(), out.size());

    size_t inferred = std::count_if(tables.begin(), tables.end(), [](auto& t) { return t.inferred; });
    printf("bctr sites: %zu\nswitch tables: %zu (%zu with inferred size)\nindirect calls (not switches): %zu\n"
        "function-pointer tables (not switches): %zu\nrejected, labels outside function: %zu\nunresolved: %zu\n",
        bctrs, tables.size(), inferred, mtctrIndirect, indirectTables.size(), outOfBounds.size(), unresolved.size());
    for (auto u : outOfBounds) printf("  out-of-bounds 0x%zX\n", u);
    std::sort(gapFunctions.begin(), gapFunctions.end());
    gapFunctions.erase(std::unique(gapFunctions.begin(), gapFunctions.end()), gapFunctions.end());
    // A .pdata gap can hold padding and several functions: skip leading zero
    // words and split it at bl call targets, keeping the piece with a switch.
    std::set<uint32_t> blTargets;
    for (size_t o = 0; o + 4 <= gText->size; o += 4)
    {
        uint32_t w = ByteSwap(*(uint32_t*)(gText->data + o));
        if ((w >> 26) == 18 && (w & 3) == 1) // bl (relative, link)
        {
            int32_t d = int32_t(w & 0x03FFFFFC);
            if (d & 0x02000000) d -= 0x04000000;
            blTargets.insert(uint32_t(gText->base + o + d));
        }
    }
    auto wordAt = [&](uint32_t addr) { return ByteSwap(*(uint32_t*)(gText->data + (addr - gText->base))); };
    std::vector<std::pair<uint32_t, uint32_t>> splitFunctions;
    // Also cover .pdata gaps containing CTR+condition branches (bdzf/bdnzt/...):
    // the compiler uses chains of them as small switches, which the
    // recompiler's own function analysis cuts short.
    std::vector<uint32_t> ctrCondBranches;
    for (size_t o = 0; o + 4 <= gText->size; o += 4)
    {
        uint32_t w = ByteSwap(*(uint32_t*)(gText->data + o));
        uint32_t bo = (w >> 21) & 31;
        if ((w >> 26) == 16 && (bo & 0x14) == 0 && !(w & 1))
        {
            uint32_t addr = uint32_t(gText->base + o);
            if (FindFunction(addr)) continue;
            auto it = std::upper_bound(gFunctions.begin(), gFunctions.end(), std::make_pair(addr, UINT32_MAX));
            if (it == gFunctions.begin() || it == gFunctions.end()) continue;
            gapFunctions.emplace_back(std::prev(it)->second, it->first);
            ctrCondBranches.push_back(addr);
        }
    }
    printf("ctr+condition branches outside .pdata: %zu\n", ctrCondBranches.size());

    for (auto [b, e] : gapFunctions)
    {
        while (b < e && wordAt(b) == 0) b += 4;
        std::vector<uint32_t> cuts{ b };
        for (auto it = blTargets.upper_bound(b); it != blTargets.end() && *it < e; ++it) cuts.push_back(*it);
        cuts.push_back(e);
        for (size_t c = 0; c + 1 < cuts.size(); c++)
        {
            bool hasSwitch = false;
            for (auto& t : tables) hasSwitch |= (t.bctr >= cuts[c] && t.bctr < cuts[c + 1]);
            for (auto br : ctrCondBranches) hasSwitch |= (br >= cuts[c] && br < cuts[c + 1]);
            if (hasSwitch) splitFunctions.emplace_back(cuts[c], cuts[c + 1]);
        }
    }
    std::sort(splitFunctions.begin(), splitFunctions.end());
    splitFunctions.erase(std::unique(splitFunctions.begin(), splitFunctions.end()), splitFunctions.end());
    gapFunctions = splitFunctions;
    printf("functions missing from .pdata (add to config 'functions'):\n");
    for (auto& [b, e] : gapFunctions) printf("    { address = 0x%X, size = 0x%X },\n", b, e - b);
    for (auto u : unresolved) printf("  unresolved 0x%zX\n", u);
    return 0;
}
