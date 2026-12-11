// Guest threads (one host thread each), the processor control region (r13),
// thread-local storage and timing.
#include "kernel.h"
#include <array>
#include <bitset>
#include <chrono>
#include <intrin.h>
#include <windows.h>

struct GuestThread
{
    PPCContext* ctx = nullptr;
    uint32_t kthread = 0;      // guest KTHREAD (dispatcher type 6)
    uint32_t pcr = 0;          // guest processor control region (r13)
    uint32_t stackBase = 0, stackSize = 0;
    uint32_t id = 0;
    std::array<uint32_t, 64> tls{};
    std::mutex suspendLock;
    std::condition_variable suspendCv;
    int suspendCount = 0;
};

namespace
{
    thread_local GuestThread* t_thread = nullptr;
    std::atomic<uint32_t> g_nextThreadId{ 1 };
    std::mutex g_threadMapLock;
    std::unordered_map<uint32_t, std::shared_ptr<GuestThread>> g_threadsByObject;

    std::mutex g_tlsLock;
    std::bitset<64> g_tlsUsed;

    // PCR fields read by the game: +0x000 TLS block, +0x100 current KTHREAD,
    // +0x10C current processor number (u8), +0x150 (DPC/interrupt state).
    constexpr uint32_t kPcrSize = 0x2D8 + 0x100;
    constexpr uint32_t kKThreadSize = 0x200;
    constexpr uint32_t kDefaultStack = 256 * 1024;

    std::shared_ptr<GuestThread> NewThread(uint32_t stackSize)
    {
        auto t = std::make_shared<GuestThread>();
        t->id = g_nextThreadId++;
        t->stackSize = (std::max)(stackSize, kDefaultStack);
        t->stackBase = Memory::AllocVirtual(t->stackSize, 0x10000);
        t->pcr = Memory::AllocKernel(kPcrSize, 0x100);
        t->kthread = Memory::AllocKernel(kKThreadSize, 0x10);
        Kernel::InitDispatcher(t->kthread, kThreadObject, 0);
        // KTHREAD+0x14C is the thread id (GetCurrentThreadId reads it). D3D compares it with the
        // device's owner thread: other threads must queue work instead of writing the device's
        // command buffer, so every thread needs a distinct value.
        Store32(t->kthread + 0x14C, t->id);
        Store32(t->pcr + 0x100, t->kthread);
        Store8(t->pcr + 0x10C, uint8_t(t->id % 6));

        t->ctx = new PPCContext();
        t->ctx->r1.u64 = t->stackBase + t->stackSize - 0x100;
        t->ctx->r13.u64 = t->pcr;
        t->ctx->fpscr.csr = t->ctx->fpscr.getcsr();

        std::lock_guard lock(g_threadMapLock);
        g_threadsByObject[t->kthread] = t;
        return t;
    }

    void ThreadMain(std::shared_ptr<GuestThread> t, Kernel::ThreadStart start)
    {
        t_thread = t.get();
        if (start.name)
        {
            std::wstring w(start.name, start.name + strlen(start.name));
            SetThreadDescription(GetCurrentThread(), w.c_str());
        }
        {
            std::unique_lock lock(t->suspendLock);
            t->suspendCv.wait(lock, [&] { return t->suspendCount == 0; });
        }

        PPCContext& ctx = *t->ctx;
        uint32_t status = 0;
        try
        {
            if (start.xapiStartup)
            {
                ctx.r3.u64 = start.startAddress;
                ctx.r4.u64 = start.startContext;
                GuestCall(ctx, start.xapiStartup);
            }
            else
            {
                ctx.r3.u64 = start.startContext;
                GuestCall(ctx, start.startAddress);
            }
            status = ctx.r3.u32;
        }
        catch (const Kernel::ThreadExit& e)
        {
            status = e.status;
        }
        TRACE("thread %u exited (%08X)\n", t->id, status);
        {
            std::lock_guard lock(Kernel::g_lock);
            Store32(t->kthread + 4, 1);   // signal the thread object
            Kernel::g_cv.notify_all();
        }
    }
}

GuestThread* CurrentThread() { return t_thread; }
PPCContext* CurrentGuestContext() { return t_thread ? t_thread->ctx : nullptr; }
uint32_t CurrentThreadObject() { return t_thread ? t_thread->kthread : 0; }

PPCContext* NewGuestContext(uint32_t stackSize, uint32_t& stackBase)
{
    auto t = NewThread(stackSize);
    stackBase = t->stackBase;
    return t->ctx;
}

namespace Kernel
{
    uint32_t CreateThread(const ThreadStart& start, uint32_t* threadId)
    {
        auto t = NewThread(start.stackSize);
        t->suspendCount = start.suspended ? 1 : 0;
        if (threadId) *threadId = t->id;

        auto obj = std::make_shared<Object>();
        obj->kind = ObjectKind::Thread;
        obj->guestObject = t->kthread;
        obj->data = t;
        uint32_t h = CreateHandle(obj);

        std::thread(ThreadMain, t, start).detach();
        TRACE("created thread %u start=%08X ctx=%08X xapi=%08X%s\n", t->id, start.startAddress,
            start.startContext, start.xapiStartup, start.suspended ? " (suspended)" : "");
        return h;
    }

    void AdoptHostThread(const char* name)
    {
        auto t = NewThread(kDefaultStack);
        t_thread = t.get();
        if (name)
        {
            std::wstring w(name, name + strlen(name));
            SetThreadDescription(GetCurrentThread(), w.c_str());
        }
        // keep alive for the process lifetime (held by g_threadsByObject)
    }

    void ResumeThreadObject(uint32_t kthread)
    {
        std::shared_ptr<GuestThread> t;
        {
            std::lock_guard lock(g_threadMapLock);
            auto it = g_threadsByObject.find(kthread);
            if (it == g_threadsByObject.end()) return;
            t = it->second;
        }
        std::lock_guard lock(t->suspendLock);
        if (t->suspendCount > 0) t->suspendCount--;
        t->suspendCv.notify_all();
    }

    int64_t NowNt()
    {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        return (int64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }

    uint64_t TimebaseFrequency()
    {
        // Generated code implements mftb with __rdtsc, so report the TSC rate.
        static uint64_t freq = []
        {
            LARGE_INTEGER qf, q0, q1;
            QueryPerformanceFrequency(&qf);
            QueryPerformanceCounter(&q0);
            uint64_t t0 = __rdtsc();
            Sleep(50);
            QueryPerformanceCounter(&q1);
            uint64_t t1 = __rdtsc();
            return uint64_t(double(t1 - t0) * double(qf.QuadPart) / double(q1.QuadPart - q0.QuadPart));
        }();
        return freq;
    }
}

using namespace Kernel;

GUEST_EXPORT(ExCreateThread)
{
    uint32_t pHandle = ARG(0), stackSize = ARG(1), pThreadId = ARG(2);
    ThreadStart s;
    s.xapiStartup = ARG(3);
    s.startAddress = ARG(4);
    s.startContext = ARG(5);
    s.suspended = (ARG(6) & 1) != 0;
    s.stackSize = stackSize;
    s.name = "Guest thread";
    uint32_t id;
    uint32_t h = CreateThread(s, &id);
    if (pHandle) Store32(pHandle, h);
    if (pThreadId) Store32(pThreadId, id);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(ExTerminateThread)
{
    throw ThreadExit{ ARG(0) };
}

GUEST_EXPORT(NtResumeThread)
{
    auto obj = GetKernelObject(ARG(0));
    if (!obj || obj->kind != ObjectKind::Thread) RETURN(STATUS_INVALID_HANDLE);
    auto t = std::static_pointer_cast<GuestThread>(obj->data);
    int prev;
    {
        std::lock_guard lock(t->suspendLock);
        prev = t->suspendCount;
        if (t->suspendCount > 0) t->suspendCount--;
        t->suspendCv.notify_all();
    }
    if (ARG(1)) Store32(ARG(1), uint32_t(prev));
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtSuspendThread)
{
    // Suspending a running host thread safely is not supported; report success.
    LOG("NtSuspendThread(%08X) ignored\n", ARG(0));
    if (ARG(1)) Store32(ARG(1), 0);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(KeSetBasePriorityThread) { RETURN(0); }
GUEST_EXPORT(KeQueryBasePriorityThread) { RETURN(0); }
GUEST_EXPORT(KeSetAffinityThread)
{
    if (ARG(2)) Store32(ARG(2), 0x3F);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(KeGetCurrentProcessType) { RETURN(1); }   // title process
GUEST_EXPORT(KeEnableFpuExceptions) { RETURN(0); }

// TLS
GUEST_EXPORT(KeTlsAlloc)
{
    std::lock_guard lock(g_tlsLock);
    for (uint32_t i = 0; i < 64; i++)
        if (!g_tlsUsed[i]) { g_tlsUsed[i] = true; RETURN(i); }
    RETURN(0xFFFFFFFF);
}
GUEST_EXPORT(KeTlsFree)
{
    std::lock_guard lock(g_tlsLock);
    if (ARG(0) < 64) g_tlsUsed[ARG(0)] = false;
    RETURN(1);
}
GUEST_EXPORT(KeTlsGetValue)
{
    uint32_t i = ARG(0);
    RETURN(i < 64 && t_thread ? t_thread->tls[i] : 0);
}
GUEST_EXPORT(KeTlsSetValue)
{
    uint32_t i = ARG(0);
    if (i >= 64 || !t_thread) RETURN(0);
    t_thread->tls[i] = ARG(1);
    RETURN(1);
}

// Time
GUEST_EXPORT(KeQueryPerformanceFrequency) { RETURN(TimebaseFrequency()); }
GUEST_EXPORT(KeQuerySystemTime) { if (ARG(0)) Store64(ARG(0), uint64_t(NowNt())); RETURN(0); }

// TIME_FIELDS: Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday (u16 each)
GUEST_EXPORT(RtlTimeToTimeFields)
{
    uint64_t t = Load64(ARG(0));
    FILETIME ft{ DWORD(t), DWORD(t >> 32) };
    SYSTEMTIME st;
    FileTimeToSystemTime(&ft, &st);
    uint32_t p = ARG(1);
    Store16(p + 0, st.wYear); Store16(p + 2, st.wMonth); Store16(p + 4, st.wDay);
    Store16(p + 6, st.wHour); Store16(p + 8, st.wMinute); Store16(p + 10, st.wSecond);
    Store16(p + 12, st.wMilliseconds); Store16(p + 14, st.wDayOfWeek);
    RETURN(0);
}

GUEST_EXPORT(RtlTimeFieldsToTime)
{
    uint32_t p = ARG(0);
    SYSTEMTIME st{};
    st.wYear = Load16(p + 0); st.wMonth = Load16(p + 2); st.wDay = Load16(p + 4);
    st.wHour = Load16(p + 6); st.wMinute = Load16(p + 8); st.wSecond = Load16(p + 10);
    st.wMilliseconds = Load16(p + 12);
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) RETURN(0);
    Store64(ARG(1), (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
    RETURN(1);
}
