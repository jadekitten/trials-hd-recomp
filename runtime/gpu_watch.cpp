// Diagnostic write watches (slow; off unless TRIALS_WATCH is set).
//
// TRIALS_WATCH=1    guards the D3D command buffer pool. Each guest write faults, is
//                   single-stepped, and the dwords it changed are recorded with the writing
//                   host function (= recompiled guest function) and thread. When the command
//                   processor meets a packet that runs past its buffer, the writers of the
//                   surrounding dwords are logged.
// TRIALS_WATCH=ptr  watches the D3D device's command write pointer (device+48) and logs a
//                   backtrace whenever it moves backwards, which means two threads appended
//                   to the same command buffer.
// The command processor reads watched memory through the 0xC0000000 alias, which is not guarded.
#include "kernel.h"
#include <windows.h>
#include <dbghelp.h>
#include <vector>

uint32_t WatchPointerAddress();

namespace
{
    struct WriteRec { uint64_t rip, prevRip; uint32_t seq, prevSeq, tid, ibCount, value, prevValue; };

    uint32_t g_watchBegin = 0, g_watchEnd = 0;        // guest VA range
    std::vector<WriteRec> g_recs;
    std::atomic<uint32_t> g_seq{ 0 };
    bool g_enabled = false;

    struct Pending { uintptr_t page = 0; uint32_t addr = 0; uint64_t rip = 0; uint32_t before[8]{}; bool ptr = false; };
    thread_local Pending t_pending;

    uint32_t WatchedIBCount();
    std::string Sym(uint64_t rip);
    std::string ThreadName(uint32_t tid);

    // Pointer watch: one guest dword whose backwards moves are reported with a backtrace.
    uint32_t g_ptrAddr = 0;
    int g_ptrReports = 0;

    void ReportPointerMove(uint32_t oldV, uint32_t newV, uint64_t rip)
    {
        if (g_ptrReports >= 12) return;
        g_ptrReports++;
        LOG("watch: pointer %08X moved back %08X -> %08X at %s (thread %s, ib %u)\n", g_ptrAddr, oldV, newV,
            Sym(rip).c_str(), ThreadName(GetCurrentThreadId()).c_str(), WatchedIBCount());
        void* frames[40];
        USHORT n = CaptureStackBackTrace(0, 40, frames, nullptr);
        for (USHORT i = 0; i < n; i++)
        {
            std::string s = Sym((uint64_t)frames[i]);
            if (s.find("__imp__sub_") != std::string::npos || s.find("Guest") != std::string::npos || s.find("Export") != std::string::npos || s.find("Vd") != std::string::npos)
                LOG("watch:     %s\n", s.c_str());
        }
    }

    LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* ep)
    {
        auto* rec = ep->ExceptionRecord;
        if (rec->ExceptionCode == STATUS_GUARD_PAGE_VIOLATION && g_ptrAddr)
        {
            uintptr_t host = rec->ExceptionInformation[1];
            uintptr_t page = uintptr_t(g_base) + (g_ptrAddr & ~0xFFFu);
            if (host >= page && host < page + 0x1000)
            {
                auto& p = t_pending;
                p.page = page;
                p.ptr = true;
                p.rip = rec->ExceptionInformation[0] == 1 ? ep->ContextRecord->Rip : 0;
                p.before[0] = Load32(g_ptrAddr);
                ep->ContextRecord->EFlags |= 0x100;
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
        if (rec->ExceptionCode == STATUS_GUARD_PAGE_VIOLATION && g_watchEnd)
        {
            uintptr_t host = rec->ExceptionInformation[1];
            if (host < uintptr_t(g_base) + g_watchBegin || host >= uintptr_t(g_base) + g_watchEnd)
                return EXCEPTION_CONTINUE_SEARCH;
            uint32_t guest = uint32_t(host - uintptr_t(g_base));
            auto& p = t_pending;
            p.page = host & ~uintptr_t(0xFFF);
            p.addr = (guest & ~31u);
            if (p.addr + 32 > g_watchEnd) p.addr = g_watchEnd - 32;
            p.rip = rec->ExceptionInformation[0] == 1 ? ep->ContextRecord->Rip : 0;
            memcpy(p.before, GuestPtr(p.addr), 32);
            ep->ContextRecord->EFlags |= 0x100;   // single-step the access
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (rec->ExceptionCode == EXCEPTION_SINGLE_STEP && t_pending.page)
        {
            auto& p = t_pending;
            if (p.ptr)
            {
                uint32_t now = Load32(g_ptrAddr);
                if (p.rip && now < p.before[0] && p.before[0] - now < 0x100000)
                    ReportPointerMove(p.before[0], now, p.rip);
                p.ptr = false;
            }
            else if (p.rip)
            {
                uint32_t after[8];
                memcpy(after, GuestPtr(p.addr), 32);
                for (int i = 0; i < 8; i++)
                {
                    if (after[i] == p.before[i]) continue;
                    auto& r = g_recs[(p.addr - g_watchBegin) / 4 + i];
                    r.prevRip = r.rip; r.prevSeq = r.seq; r.prevValue = r.value;
                    r.rip = p.rip; r.seq = ++g_seq; r.tid = GetCurrentThreadId();
                    r.ibCount = WatchedIBCount();
                    r.value = __builtin_bswap32(after[i]);
                }
            }
            DWORD old;
            VirtualProtect((void*)p.page, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
            p.page = 0;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    std::string ThreadName(uint32_t tid)
    {
        std::string out = std::to_string(tid);
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
        if (!h) return out;
        wchar_t* name = nullptr;
        if (SUCCEEDED(GetThreadDescription(h, &name)) && name && *name)
        {
            out += "/";
            for (wchar_t* c = name; *c; c++) out += char(*c);
        }
        if (name) LocalFree(name);
        CloseHandle(h);
        return out;
    }

    std::string Sym(uint64_t rip)
    {
        if (!rip) return "-";
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* sym = (SYMBOL_INFO*)buf;
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (SymFromAddr(GetCurrentProcess(), rip, &disp, sym))
        {
            std::string s = std::string(sym->Name) + "+" + std::to_string(disp);
            IMAGEHLP_LINE64 line{ sizeof(line) };
            DWORD ld = 0;
            if (SymGetLineFromAddr64(GetCurrentProcess(), rip, &ld, &line))
            {
                const char* f = strrchr(line.FileName, '\\');
                s += std::string(" ") + (f ? f + 1 : line.FileName) + ":" + std::to_string(line.LineNumber);
            }
            return s;
        }
        char s[32];
        snprintf(s, sizeof(s), "%llX", (unsigned long long)rip);
        return s;
    }
}

uint32_t g_watchIBCount = 0;
namespace { uint32_t WatchedIBCount() { return g_watchIBCount; } }

namespace Watch
{
    bool Enabled() { return g_enabled; }

    void Start(uint32_t begin, uint32_t size)
    {
        if (g_enabled || !getenv("TRIALS_WATCH")) return;
        if (!strcmp(getenv("TRIALS_WATCH"), "ptr"))
        {

            g_ptrAddr = WatchPointerAddress();
            AddVectoredExceptionHandler(1, WatchHandler);
            DWORD old;
            VirtualProtect(GuestPtr(g_ptrAddr & ~0xFFFu), 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
            g_enabled = true;
            LOG("watch: pointer %08X\n", g_ptrAddr);
            return;
        }
        g_watchBegin = begin;
        g_watchEnd = begin + size;
        g_recs.assign(size / 4, {});
        AddVectoredExceptionHandler(1, WatchHandler);
        DWORD old;
        VirtualProtect(GuestPtr(begin), size, PAGE_READWRITE | PAGE_GUARD, &old);
        g_enabled = true;
        LOG("watch: guarding %08X-%08X\n", g_watchBegin, g_watchEnd);
    }

    // Reads that should not trip the guard go through the 0xC0000000 alias of the same memory.
    uint32_t Alias(uint32_t va)
    {
        if (g_enabled && g_watchEnd && va >= g_watchBegin && va < g_watchEnd && va >= 0xA0000000 && va < 0xC0000000)
            return va - 0xA0000000 + 0xC0000000;
        return va;
    }

    void Dump(uint32_t va, uint32_t dwords)
    {
        if (!g_enabled || !g_watchEnd) return;
        if (va >= 0xC0000000 && va < 0xE0000000) va = va - 0xC0000000 + 0xA0000000;
        LOG("watch: writers of %08X (%u dwords), seq now %u, ib count %u:\n", va, dwords, g_seq.load(), g_watchIBCount);
        for (uint32_t i = 0; i < dwords; i++)
        {
            uint32_t a = va + i * 4;
            if (a < g_watchBegin || a >= g_watchEnd) continue;
            auto& r = g_recs[(a - g_watchBegin) / 4];
            LOG("watch:   +%03X %08X seq %u ib %u thr %s %s | prev %08X seq %u %s\n", i * 4, r.value, r.seq, r.ibCount, ThreadName(r.tid).c_str(),
                Sym(r.rip).c_str(), r.prevValue, r.prevSeq, Sym(r.prevRip).c_str());
        }
    }
}
