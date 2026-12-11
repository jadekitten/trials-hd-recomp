// Trials HD runtime entry point.
//
//   Trials.exe [game folder]
//
// The game folder must contain default.xex and data\ (the unpacked package);
// defaults to "game" next to the executable or in the working directory.
// Saves and other written files go to "userdata" next to the executable.
#include "kernel.h"
#include "loader.h"
#include "vfs.h"
#include "dlc.h"
#include <csignal>
#include <cstdarg>
#include <exception>
#include <typeinfo>
#include <windows.h>
#include <dbghelp.h>
#include "settings.h"
#include <deque>
#include <tlhelp32.h>
#include <atomic>
#include <set>
#include <thread>

namespace fs = std::filesystem;
namespace Window { void Start(); }

int g_logLevel = 1;

namespace
{
    std::mutex g_logLock;
    FILE* g_logFile = nullptr;
}

// Crash reports: on a crash, abort or fatal error the runtime writes
// userdata/crash_<date>_<time>.txt with the report lines and the last log lines before it.
static fs::path g_userDirForCrash;
static FILE* g_crashFile = nullptr;
static std::deque<std::string> g_recentLog;   // last kRecentLines log lines (under g_logLock)
static constexpr size_t kRecentLines = 300;
static std::atomic<bool> g_crashReported{ false };

static void BeginCrashReport(const char* kind)
{
    if (g_crashReported.exchange(true) || g_userDirForCrash.empty()) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"crash_%04u%02u%02u_%02u%02u%02u.txt", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::lock_guard lock(g_logLock);
    g_crashFile = _wfopen((g_userDirForCrash / name).c_str(), L"w");
    if (!g_crashFile) return;
    fprintf(g_crashFile, "Trials HD %s report, %04u-%02u-%02u %02u:%02u:%02u\n", kind, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    fprintf(g_crashFile, "Please include this file (and trials.log) when reporting the problem.\n\n");
}

static void EndCrashReport()
{
    std::lock_guard lock(g_logLock);
    if (!g_crashFile) return;
    fprintf(g_crashFile, "\nLast %zu log lines before the report:\n", g_recentLog.size());
    for (auto& l : g_recentLog) fputs(l.c_str(), g_crashFile);
    fclose(g_crashFile);
    g_crashFile = nullptr;
}

void LogF(const char* fmt, ...)
{
    if (g_logLevel <= 0) return;
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard lock(g_logLock);
    fputs(buf, stderr);
    if (g_logFile) { fputs(buf, g_logFile); fflush(g_logFile); }
    if (g_crashFile) { fputs(buf, g_crashFile); fflush(g_crashFile); return; }
    g_recentLog.emplace_back(buf);
    if (g_recentLog.size() > kRecentLines) g_recentLog.pop_front();
}

void Fatal(const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    BeginCrashReport("fatal error");
    LogF("FATAL: %s\n", buf);
    EndCrashReport();
    ExitProcess(1);
}

static bool g_symInit = false;

// Host backtrace of the calling thread (for abort/terminate, which raise no exception).
static void LogCurrentBacktrace()
{
    void* frames[48];
    USHORT n = CaptureStackBackTrace(1, 48, frames, nullptr);
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = (SYMBOL_INFO*)buf;
    for (USHORT i = 0; i < n; i++)
    {
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (g_symInit && SymFromAddr(GetCurrentProcess(), (DWORD64)frames[i], &disp, sym))
            LOG("    %s+0x%llX\n", sym->Name, (unsigned long long)disp);
        else
            LOG("    %p\n", frames[i]);
    }
}

// TRIALS_HWWATCH=<guest hex address>: a CPU data breakpoint (DR0, 4-byte write; reads too with
// TRIALS_HWWATCH_RW=1) on every thread.
// Each write is logged with the new value and the host backtrace (first 20 writes).
void XmaInit();   // audio.cpp
void AudioInit();

static uint32_t g_hwWatch = 0;
static std::atomic<int> g_hwReports{ 0 };

static LONG CALLBACK HwWatchHandler(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Dr6 = 0;
    if (g_hwReports++ < 20)
    {
        wchar_t* name = nullptr;
        GetThreadDescription(GetCurrentThread(), &name);
        static const bool rw = getenv("TRIALS_HWWATCH_RW") != nullptr;   // reading it here would trap again
        LOG("hwwatch: %08X = %08X on thread '%ls' (tid %lu)\n", g_hwWatch, rw ? 0u : Load32(g_hwWatch),
            name ? name : L"?", GetCurrentThreadId());
        IMAGEHLP_LINE64 line{ sizeof(line) };
        DWORD disp = 0;
        if (SymGetLineFromAddr64(GetCurrentProcess(), ep->ContextRecord->Rip, &disp, &line))
            LOG("hwwatch:   at %s:%lu\n", line.FileName, line.LineNumber);
        LogCurrentBacktrace();
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

std::filesystem::path g_profileReportPath;
void StartProfiler();   // profiler.cpp

static void StartHwWatch()
{
    const char* s = getenv("TRIALS_HWWATCH");
    if (!s) return;
    g_hwWatch = strtoul(s, nullptr, 16);
    AddVectoredExceptionHandler(1, HwWatchHandler);
    std::thread([] {
        std::set<DWORD> done;
        DWORD self = GetCurrentThreadId();
        uintptr_t host = (uintptr_t)GuestPtr<uint8_t>(g_hwWatch);
        for (;;)
        {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te{ sizeof(te) };
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
            {
                if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self || done.count(te.th32ThreadID))
                    continue;
                HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
                if (!h) continue;
                if (SuspendThread(h) != (DWORD)-1)
                {
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                    if (GetThreadContext(h, &c))
                    {
                        c.Dr0 = host;
                        // L0, 4 bytes, on writes (or reads and writes with TRIALS_HWWATCH_RW)
                        uint64_t rw = getenv("TRIALS_HWWATCH_RW") ? 3 : 1;
                        c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1 | (rw << 16) | (3ull << 18);
                        if (SetThreadContext(h, &c)) done.insert(te.th32ThreadID);
                    }
                    ResumeThread(h);
                }
                CloseHandle(h);
            }
            CloseHandle(snap);
            Sleep(20);
        }
    }).detach();
    LOG("hwwatch: %08X (host %p)\n", g_hwWatch, GuestPtr<uint8_t>(g_hwWatch));
}

static void OnAbort(int)
{
    wchar_t* threadName = nullptr;
    GetThreadDescription(GetCurrentThread(), &threadName);
    BeginCrashReport("abort");
    LOG("ABORT on thread '%ls'\n", threadName ? threadName : L"?");
    LogCurrentBacktrace();
    EndCrashReport();
    fflush(nullptr);
    _exit(3);
}

static void OnTerminate()
{
    const char* what = "unknown";
    try { if (auto e = std::current_exception()) std::rethrow_exception(e); }
    catch (const std::exception& e) { what = e.what(); }
    catch (...) {}
    LOG("std::terminate: uncaught exception (%s)\n", what);
    OnAbort(0);
}

LONG CALLBACK CrashHandler(EXCEPTION_POINTERS* ep)
{
    auto* rec = ep->ExceptionRecord;
    DWORD code = rec->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_INT_DIVIDE_BY_ZERO &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;

    // Name the host function (recompiled functions are named sub_<guest address>).
    static std::mutex symLock;
    char symName[256] = "?";
    {
        std::lock_guard lock(symLock);
        static bool init = g_symInit;
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* sym = (SYMBOL_INFO*)buf;
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (init && SymFromAddr(GetCurrentProcess(), (DWORD64)rec->ExceptionAddress, &disp, sym))
            snprintf(symName, sizeof(symName), "%s+0x%llX", sym->Name, (unsigned long long)disp);
    }
    wchar_t* threadName = nullptr;
    GetThreadDescription(GetCurrentThread(), &threadName);
    BeginCrashReport("crash");
    LOG("CRASH in %s on thread '%ls'\n", symName, threadName ? threadName : L"?");

    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCWSTR)rec->ExceptionAddress, &mod);
    uintptr_t rva = (uintptr_t)rec->ExceptionAddress - (uintptr_t)mod;

    if (code == EXCEPTION_ACCESS_VIOLATION)
    {
        uintptr_t addr = rec->ExceptionInformation[1];
        bool write = rec->ExceptionInformation[0] == 1;
        if (addr >= (uintptr_t)g_base && addr < (uintptr_t)g_base + 0x100000000ull)
        {
            uint32_t ga = uint32_t(addr - (uintptr_t)g_base);
            LOG("CRASH: guest %s at %08X (unmapped), host code +%zX\n", write ? "write" : "read", ga, rva);
            if (ga < 0xA0000000)
                LOG("  guest region %08X+%X\n", Memory::VirtualRegionBase(ga), Memory::VirtualSize(ga));
            if (ga >= 0xA0000000)
                for (uint32_t view : { 0xA0000000u, 0xC0000000u, 0xE0000000u })
                {
                    MEMORY_BASIC_INFORMATION mbi{};
                    VirtualQuery(g_base + (view | (ga & 0x1FFFFFFF)), &mbi, sizeof(mbi));
                    LOG("  view %08X: state %lX protect %lX region %p+%zX\n", view | (ga & 0x1FFFFFFF),
                        mbi.State, mbi.Protect, mbi.BaseAddress, mbi.RegionSize);
                }
        }
        else
            LOG("CRASH: host access violation at %p, host code +%zX\n", (void*)addr, rva);
    }
    else
        LOG("CRASH: exception %08lX at host code +%zX\n", code, rva);

    // Host stack walk: each recompiled guest function is a host frame named __imp__sub_XXXXXXXX.
    {
        std::lock_guard lock(symLock);
        CONTEXT c = *ep->ContextRecord;
        STACKFRAME64 sf{};
        sf.AddrPC.Offset = c.Rip;    sf.AddrPC.Mode = AddrModeFlat;
        sf.AddrFrame.Offset = c.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrStack.Offset = c.Rsp; sf.AddrStack.Mode = AddrModeFlat;
        LOG("  host backtrace:\n");
        for (int i = 0; i < 32; i++)
        {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &sf, &c,
                    nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !sf.AddrPC.Offset)
                break;
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
            auto* sym = (SYMBOL_INFO*)buf;
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (SymFromAddr(GetCurrentProcess(), sf.AddrPC.Offset, &disp, sym))
                LOG("    %s+0x%llX\n", sym->Name, (unsigned long long)disp);
            else
                LOG("    %p\n", (void*)sf.AddrPC.Offset);
        }
    }

    if (PPCContext* ctx = CurrentGuestContext())
        LOG("  guest (stale) lr=%08X r1=%08X r3=%08X r4=%08X r5=%08X r31=%08X\n", uint32_t(ctx->lr), ctx->r1.u32,
            ctx->r3.u32, ctx->r4.u32, ctx->r5.u32, ctx->r31.u32);

    EndCrashReport();
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char** argv)
{
    if (const char* lvl = getenv("TRIALS_LOG")) g_logLevel = atoi(lvl);

    wchar_t exeBuf[MAX_PATH];
    GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    fs::path exeDir = fs::path(exeBuf).parent_path();

    fs::path userDir = exeDir / "userdata";
    fs::create_directories(userDir);
    g_logFile = _wfopen((userDir / "trials.log").c_str(), L"w");
    g_userDirForCrash = userDir;
    Settings::Load(userDir);

    fs::path gameDir;
    if (argc > 1) gameDir = argv[1];
    else if (std::string p = Settings::Get("game_path"); !p.empty()) gameDir = fs::u8path(p);
    else
    {
        for (auto candidate : { exeDir / "game", fs::current_path() / "game", exeDir.parent_path() / "game" })
            if (fs::exists(candidate / "default.xex")) { gameDir = candidate; break; }
    }
    if (gameDir.empty() || !fs::exists(gameDir / "default.xex"))
    {
        const char* msg = "Trials HD could not find the game files (a folder containing default.xex).\n\n"
                          "Put the unpacked game in a folder named \"game\" next to Trials.exe, set game_path in "
                          "userdata\\settings.ini, or pass the folder on the command line.";
        LOG("%s\n", msg);
        if (!getenv("TRIALS_HEADLESS")) MessageBoxA(nullptr, msg, "Trials HD", MB_OK | MB_ICONERROR);
        return 1;
    }

    // Load symbols up front so a crash report is written right at the fault, not seconds later.
    g_symInit = SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    signal(SIGABRT, OnAbort);
    std::set_terminate(OnTerminate);
    AddVectoredExceptionHandler(1, CrashHandler);

    Memory::Init();
    StartHwWatch();
    g_profileReportPath = userDir / "profile_report.txt";
    StartProfiler();
    if (getenv("TRIALS_CRASH_TEST"))   // check the crash report: crash a host thread after 5 s
        std::thread([] {
            SetThreadDescription(GetCurrentThread(), L"Crash test");
            Sleep(5000);
            *(volatile int*)nullptr = 1;
        }).detach();
    XmaInit();
    AudioInit();
    Vfs::Init(gameDir, userDir);
    Dlc::Init(gameDir, exeDir);
    Loader::Load(gameDir / "default.xex");
    Loader::StartTimeStampThread();
    Window::Start();

    Kernel::ThreadStart start;
    start.startAddress = Loader::EntryPoint();
    start.stackSize = Loader::DefaultStackSize();
    start.name = "Main";
    uint32_t id;
    uint32_t h = Kernel::CreateThread(start, &id);
    LOG("started main thread %u (entry %08X)\n", id, start.startAddress);

    // Wait for the title's main thread to exit.
    uint32_t obj = Kernel::ResolveWaitable(h);
    Kernel::WaitSingle(obj, nullptr);
    LOG("main thread exited\n");
    return 0;
}
