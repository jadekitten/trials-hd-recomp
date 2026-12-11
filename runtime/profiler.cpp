// Sampling profiler: TRIALS_PROFILE="<start s>,<duration s>" (default "20,30").
// A background thread wakes every millisecond, suspends each other thread of the process
// that used CPU since the last tick, and records its instruction pointer. After the
// duration it writes userdata/profile_report.txt: busy share per thread, then the hottest
// functions overall and per thread (self time, resolved from the debug info). Works with
// TRIALS_HEADLESS=1 (then the renderer's cost is not included).
#include <windows.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#include <timeapi.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

extern std::filesystem::path g_profileReportPath;   // main.cpp sets it

void LogF(const char* fmt, ...);

namespace
{
    struct ThreadInfo
    {
        HANDLE h = nullptr;
        ULONG64 cycles = 0;
        std::wstring name;
        uint64_t samples = 0;
        std::unordered_map<uint64_t, uint32_t> rips;
    };

    std::string Narrow(const std::wstring& w)
    {
        std::string s;
        for (wchar_t c : w) s += c < 128 ? char(c) : '?';
        return s;
    }

    std::string FunctionName(uint64_t rip, uint64_t& start)
    {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* sym = (SYMBOL_INFO*)buf;
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (SymFromAddr(GetCurrentProcess(), rip, &disp, sym))
        {
            start = sym->Address;
            return sym->Name;
        }
        HMODULE mod = nullptr;
        char path[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)rip, &mod))
            GetModuleFileNameA(mod, path, MAX_PATH);
        start = (uint64_t)mod;
        return std::string(strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path) + "!?";
    }

    // Samples that land in a wait/sleep system call are a thread blocking, not working.
    bool IsWait(const std::string& n)
    {
        static const char* kWaits[] = { "NtWaitFor", "ZwWaitFor", "NtDelayExecution", "ZwDelayExecution",
            "NtRemoveIoCompletion", "ZwRemoveIoCompletion", "NtWaitForAlertByThreadId", "NtSignalAndWaitForSingleObject" };
        for (const char* w : kWaits) if (n.rfind(w, 0) == 0) return true;
        return false;
    }

    void Run(double startSec, double durSec)
    {
        std::this_thread::sleep_for(std::chrono::duration<double>(startSec));
        LogF("profile: sampling for %.0f s\n", durSec);
        const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
        std::map<DWORD, ThreadInfo> threads;
        uint64_t ticks = 0;
        auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(durSec);
        timeBeginPeriod(1);
        auto lastScan = std::chrono::steady_clock::time_point{};
        while (std::chrono::steady_clock::now() < end)
        {
            auto now = std::chrono::steady_clock::now();
            if (now - lastScan > std::chrono::milliseconds(500))   // pick up new threads
            {
                lastScan = now;
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                THREADENTRY32 te{ sizeof(te) };
                for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                {
                    if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || threads.count(te.th32ThreadID)) continue;
                    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
                    if (!h) continue;
                    ThreadInfo& t = threads[te.th32ThreadID];
                    t.h = h;
                    QueryThreadCycleTime(h, &t.cycles);
                    PWSTR desc = nullptr;
                    if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc) { t.name = desc; LocalFree(desc); }
                    t.name = (t.name.empty() ? L"thread" : t.name) + L" #" + std::to_wstring(te.th32ThreadID);
                }
                CloseHandle(snap);
            }
            ticks++;
            for (auto& [tid, t] : threads)
            {
                ULONG64 cyc = 0;
                // Idle since the last tick? Suspending a thread makes it run a little kernel
                // code itself, so require real work (~0.1 ms of cycles) before sampling it.
                if (!QueryThreadCycleTime(t.h, &cyc)) continue;
                ULONG64 used = cyc - t.cycles;
                t.cycles = cyc;
                if (used < 400000) continue;
                if (SuspendThread(t.h) == (DWORD)-1) continue;
                CONTEXT c{};
                c.ContextFlags = CONTEXT_CONTROL;
                if (GetThreadContext(t.h, &c)) { t.samples++; t.rips[c.Rip]++; }
                ResumeThread(t.h);
            }
            Sleep(1);
        }
        timeEndPeriod(1);

        // Resolve to functions.
        struct Fn { std::string name; uint64_t total = 0; std::map<std::string, uint64_t> byThread; };
        std::unordered_map<uint64_t, Fn> fns;
        std::unordered_map<uint64_t, uint64_t> ripToFn;
        uint64_t all = 0;
        for (auto& [tid, t] : threads)
            for (auto& [rip, n] : t.rips)
            {
                auto it = ripToFn.find(rip);
                uint64_t start;
                if (it == ripToFn.end())
                {
                    std::string name = FunctionName(rip, start);
                    ripToFn[rip] = start;
                    if (!fns.count(start)) fns[start].name = name;
                }
                else start = it->second;
                if (IsWait(fns[start].name)) { t.samples -= n; continue; }
                fns[start].total += n;
                fns[start].byThread[Narrow(t.name)] += n;
                all += n;
            }

        FILE* f = _wfopen(g_profileReportPath.c_str(), L"w");
        if (!f) return;
        fprintf(f, "Sampling profile: %llu ticks (~%.1f ms apart), %llu samples of busy threads.\n"
                   "A thread at 100%% was busy on every tick (one full core).\n\n",
            (unsigned long long)ticks, durSec * 1000.0 / double(ticks ? ticks : 1), (unsigned long long)all);
        std::vector<std::pair<uint64_t, std::string>> th;
        for (auto& [tid, t] : threads) if (t.samples) th.push_back({ t.samples, Narrow(t.name) });
        std::sort(th.rbegin(), th.rend());
        fprintf(f, "Threads (share of ticks busy; samples in wait calls excluded):\n");
        for (auto& [n, name] : th) fprintf(f, "  %6.1f%%  %s\n", 100.0 * n / ticks, name.c_str());
        std::vector<Fn*> order;
        for (auto& [a, fn] : fns) order.push_back(&fn);
        std::sort(order.begin(), order.end(), [](Fn* a, Fn* b) { return a->total > b->total; });
        fprintf(f, "\nHottest functions (self time; share of all samples):\n");
        for (size_t i = 0; i < order.size() && i < 60; i++)
        {
            std::string where;
            for (auto& [tn, n] : order[i]->byThread) if (n * 10 >= order[i]->total) where += (where.empty() ? "" : ", ") + tn;
            fprintf(f, "  %6.2f%%  %-40s %s\n", 100.0 * order[i]->total / all, order[i]->name.c_str(), where.c_str());
        }
        for (size_t k = 0; k < th.size() && k < 4; k++)
        {
            fprintf(f, "\nThread %s:\n", th[k].second.c_str());
            std::vector<std::pair<uint64_t, std::string>> v;
            for (auto* fn : order) { auto it = fn->byThread.find(th[k].second); if (it != fn->byThread.end()) v.push_back({ it->second, fn->name }); }
            std::sort(v.rbegin(), v.rend());
            for (size_t i = 0; i < v.size() && i < 20; i++) fprintf(f, "  %6.2f%%  %s\n", 100.0 * v[i].first / th[k].first, v[i].second.c_str());
        }
        fclose(f);
        LogF("profile: report written\n");
        for (auto& [tid, t] : threads) CloseHandle(t.h);
    }
}

void StartProfiler()
{
    const char* s = getenv("TRIALS_PROFILE");
    if (!s) return;
    double start = 20, dur = 30;
    sscanf(s, "%lf,%lf", &start, &dur);
    std::thread(Run, start, dur).detach();
}
