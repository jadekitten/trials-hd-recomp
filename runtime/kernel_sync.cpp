// Dispatcher objects, waits, handles, critical sections and spinlocks.
#include "kernel.h"
#include <chrono>
#include <unordered_map>
#include <windows.h>

namespace Kernel
{
    std::mutex g_lock;
    std::condition_variable_any g_cv;

    namespace
    {
        struct MutantState { uint32_t owner = 0; uint32_t count = 0; };
        std::unordered_map<uint32_t, MutantState> g_mutants;   // guarded by g_lock

        std::mutex g_handleLock;
        std::unordered_map<uint32_t, std::shared_ptr<Object>> g_handles;
        uint32_t g_nextHandle = 0x00100000;

        uint8_t Type(uint32_t o) { return Load8(o); }
        int32_t State(uint32_t o) { return int32_t(Load32(o + 4)); }
        void SetState(uint32_t o, int32_t s) { Store32(o + 4, uint32_t(s)); }

        bool IsSignaled(uint32_t o, uint32_t me)
        {
            if (Type(o) == kMutant)
            {
                auto it = g_mutants.find(o);
                if (it != g_mutants.end() && it->second.count && it->second.owner == me) return true;
            }
            return State(o) > 0;
        }

        void Consume(uint32_t o, uint32_t me)
        {
            switch (Type(o))
            {
            case kSynchronizationEvent:
            case kSynchronizationTimer:
                SetState(o, 0);
                break;
            case kSemaphore:
                SetState(o, State(o) - 1);
                break;
            case kMutant:
            {
                auto& m = g_mutants[o];
                m.owner = me;
                m.count++;
                SetState(o, 0);
                break;
            }
            default:
                break; // notification events, threads: stay signaled
            }
        }
    }

    void InitDispatcher(uint32_t obj, uint8_t type, int32_t signalState)
    {
        Store8(obj + 0, type);
        Store8(obj + 1, 0);
        Store8(obj + 2, 0);
        Store8(obj + 3, 0);
        SetState(obj, signalState);
        Store32(obj + 8, obj + 8);
        Store32(obj + 12, obj + 8);
    }

    int32_t SetEvent(uint32_t obj)
    {
        std::lock_guard lock(g_lock);
        int32_t prev = State(obj);
        SetState(obj, 1);
        g_cv.notify_all();
        return prev;
    }

    int32_t ResetEvent(uint32_t obj)
    {
        std::lock_guard lock(g_lock);
        int32_t prev = State(obj);
        SetState(obj, 0);
        return prev;
    }

    int32_t PulseEvent(uint32_t obj)
    {
        // Approximation: signal and let waiters observe it before resetting.
        int32_t prev = SetEvent(obj);
        std::this_thread::yield();
        ResetEvent(obj);
        return prev;
    }

    int32_t ReleaseSemaphore(uint32_t obj, int32_t count)
    {
        std::lock_guard lock(g_lock);
        int32_t prev = State(obj);
        SetState(obj, prev + count);
        g_cv.notify_all();
        return prev;
    }

    int32_t ReleaseMutant(uint32_t obj)
    {
        std::lock_guard lock(g_lock);
        auto& m = g_mutants[obj];
        int32_t prev = State(obj);
        if (m.count && --m.count == 0)
        {
            m.owner = 0;
            SetState(obj, 1);
            g_cv.notify_all();
        }
        return prev;
    }

    uint32_t WaitMultiple(const uint32_t* objs, uint32_t count, bool waitAll, const int64_t* timeout)
    {
        using clock = std::chrono::steady_clock;
        clock::time_point deadline = clock::time_point::max();
        if (timeout)
        {
            int64_t t = *timeout;
            int64_t relative100ns = t < 0 ? -t : (std::max<int64_t>)(0, t - NowNt());
            deadline = clock::now() + std::chrono::microseconds(relative100ns / 10);
        }

        uint32_t me = CurrentThreadObject();
        std::unique_lock lock(g_lock);
        for (;;)
        {
            if (waitAll)
            {
                bool all = true;
                for (uint32_t i = 0; i < count && all; i++) all = IsSignaled(objs[i], me);
                if (all)
                {
                    for (uint32_t i = 0; i < count; i++) Consume(objs[i], me);
                    return STATUS_SUCCESS;
                }
            }
            else
            {
                for (uint32_t i = 0; i < count; i++)
                {
                    if (IsSignaled(objs[i], me))
                    {
                        Consume(objs[i], me);
                        return STATUS_SUCCESS + i;
                    }
                }
            }

            if (deadline == clock::time_point::max())
                g_cv.wait(lock);
            else if (clock::now() >= deadline)
                return STATUS_TIMEOUT;
            else
                g_cv.wait_until(lock, deadline);   // loop re-checks state, then the deadline
        }
    }

    uint32_t CreateHandle(std::shared_ptr<Object> obj)
    {
        std::lock_guard lock(g_handleLock);
        uint32_t h = g_nextHandle;
        g_nextHandle += 4;
        g_handles[h] = std::move(obj);
        return h;
    }

    std::shared_ptr<Object> GetKernelObject(uint32_t handle)
    {
        std::lock_guard lock(g_handleLock);
        auto it = g_handles.find(handle);
        return it == g_handles.end() ? nullptr : it->second;
    }

    bool CloseHandle(uint32_t handle)
    {
        std::lock_guard lock(g_handleLock);
        return g_handles.erase(handle) != 0;
    }

    uint32_t ResolveWaitable(uint32_t h)
    {
        if (h == 0xFFFFFFFE) return CurrentThreadObject();
        if (auto obj = GetKernelObject(h)) return obj->guestObject;
        // Not a handle: some callers pass object pointers directly.
        return h >= 0x40000000 ? h : 0;
    }

    uint32_t CreateDispatcherHandle(uint8_t type, int32_t signalState, uint32_t extraSize, uint32_t* outObject)
    {
        uint32_t o = Memory::AllocKernel(0x10 + extraSize);
        InitDispatcher(o, type, signalState);
        auto obj = std::make_shared<Object>();
        obj->kind = ObjectKind::Dispatcher;
        obj->guestObject = o;
        if (outObject) *outObject = o;
        return CreateHandle(obj);
    }

    void CompleteOverlapped(uint32_t ov, uint32_t result, uint32_t length)
    {
        // XOVERLAPPED: +0 InternalLow (result), +4 InternalHigh (length),
        // +8 InternalContext, +0xC hEvent, +0x10 pCompletionRoutine, ...
        if (!ov) return;
        Store32(ov + 0, result);
        Store32(ov + 4, length);
        Store32(ov + 0x18, result);   // dwExtendedError
        uint32_t ev = Load32(ov + 0xC);
        if (ev)
            if (uint32_t o = ResolveWaitable(ev)) SetEvent(o);
    }
}

using namespace Kernel;

static const int64_t* ReadTimeout(uint32_t p, int64_t& storage)
{
    if (!p) return nullptr;
    storage = int64_t(Load64(p));
    return &storage;
}

// ---------------------------------------------------------------------------
// Ke* (object pointers)
// ---------------------------------------------------------------------------
GUEST_EXPORT(KeSetEvent) { RETURN(Kernel::SetEvent(ARG(0))); }
GUEST_EXPORT(KeResetEvent) { RETURN(Kernel::ResetEvent(ARG(0))); }

GUEST_EXPORT(KeWaitForSingleObject)
{
    int64_t t;
    RETURN(WaitSingle(ARG(0), ReadTimeout(ARG(4), t)));
}

GUEST_EXPORT(KeWaitForMultipleObjects)
{
    uint32_t count = ARG(0), arr = ARG(1), waitType = ARG(2);
    uint32_t objs[64];
    for (uint32_t i = 0; i < count && i < 64; i++) objs[i] = Load32(arr + 4 * i);
    int64_t t;
    RETURN(WaitMultiple(objs, count, waitType == 0, ReadTimeout(ARG(6), t)));
}

// ---------------------------------------------------------------------------
// Nt* (handles)
// ---------------------------------------------------------------------------
GUEST_EXPORT(NtCreateEvent)
{
    uint32_t pHandle = ARG(0), type = ARG(2), initial = ARG(3);
    uint32_t h = CreateDispatcherHandle(type == 0 ? kNotificationEvent : kSynchronizationEvent, initial ? 1 : 0);
    Store32(pHandle, h);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtSetEvent)
{
    uint32_t o = ResolveWaitable(ARG(0));
    if (!o) RETURN(STATUS_INVALID_HANDLE);
    int32_t prev = Kernel::SetEvent(o);
    if (ARG(1)) Store32(ARG(1), uint32_t(prev));
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtClearEvent)
{
    uint32_t o = ResolveWaitable(ARG(0));
    if (!o) RETURN(STATUS_INVALID_HANDLE);
    Kernel::ResetEvent(o);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtCreateSemaphore)
{
    uint32_t pHandle = ARG(0), initial = ARG(2), maximum = ARG(3);
    uint32_t obj;
    uint32_t h = CreateDispatcherHandle(kSemaphore, int32_t(initial), 4, &obj);
    Store32(obj + 0x10, maximum);
    Store32(pHandle, h);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtReleaseSemaphore)
{
    uint32_t o = ResolveWaitable(ARG(0));
    if (!o) RETURN(STATUS_INVALID_HANDLE);
    int32_t prev = Kernel::ReleaseSemaphore(o, int32_t(ARG(1)));
    if (ARG(2)) Store32(ARG(2), uint32_t(prev));
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtCreateMutant)
{
    uint32_t pHandle = ARG(0), initialOwner = ARG(2);
    uint32_t obj;
    uint32_t h = CreateDispatcherHandle(kMutant, 1, 0x10, &obj);
    if (initialOwner)
    {
        int64_t zero = 0;
        WaitSingle(obj, &zero);
    }
    Store32(pHandle, h);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtReleaseMutant)
{
    uint32_t o = ResolveWaitable(ARG(0));
    if (!o) RETURN(STATUS_INVALID_HANDLE);
    int32_t prev = Kernel::ReleaseMutant(o);
    if (ARG(1)) Store32(ARG(1), uint32_t(prev));
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtWaitForSingleObjectEx)
{
    uint32_t o = ResolveWaitable(ARG(0));
    if (!o) RETURN(STATUS_INVALID_HANDLE);
    int64_t t;
    RETURN(WaitSingle(o, ReadTimeout(ARG(3), t)));
}

GUEST_EXPORT(NtWaitForMultipleObjectsEx)
{
    uint32_t count = ARG(0), arr = ARG(1), waitType = ARG(2);
    uint32_t objs[64];
    for (uint32_t i = 0; i < count && i < 64; i++)
    {
        objs[i] = ResolveWaitable(Load32(arr + 4 * i));
        if (!objs[i]) RETURN(STATUS_INVALID_HANDLE);
    }
    int64_t t;
    RETURN(WaitMultiple(objs, count, waitType == 0, ReadTimeout(ARG(5), t)));
}

GUEST_EXPORT(NtClose)
{
    RETURN(CloseHandle(ARG(0)) ? STATUS_SUCCESS : STATUS_INVALID_HANDLE);
}

GUEST_EXPORT(NtDuplicateObject)
{
    uint32_t src = ARG(0), pTarget = ARG(1), options = ARG(2);
    auto obj = GetKernelObject(src);
    if (!obj) RETURN(STATUS_INVALID_HANDLE);
    uint32_t h = CreateHandle(obj);
    if (pTarget) Store32(pTarget, h);
    if (options & 1) CloseHandle(src);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(ObReferenceObjectByHandle)
{
    uint32_t h = ARG(0), pObject = ARG(2);
    uint32_t o = 0;
    if (h == 0xFFFFFFFE)
        o = CurrentThreadObject();
    else if (auto obj = GetKernelObject(h))
    {
        if (!obj->guestObject)
            obj->guestObject = Memory::AllocKernel(0x20);   // stand-in body for non-dispatcher objects
        o = obj->guestObject;
    }
    if (!o) RETURN(STATUS_INVALID_HANDLE);
    if (pObject) Store32(pObject, o);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(ObDereferenceObject) { RETURN(0); }

// ---------------------------------------------------------------------------
// Critical sections. RTL_CRITICAL_SECTION (0x1C bytes): dispatcher header
// (0x10), +0x10 LockCount, +0x14 RecursionCount, +0x18 OwningThread.
// Ownership is a compare-and-swap on OwningThread (guest KTHREAD address).
// ---------------------------------------------------------------------------
static volatile LONG* CsOwner(uint32_t cs) { return GuestPtr<volatile LONG>(cs + 0x18); }

static void CsInit(uint32_t cs)
{
    InitDispatcher(cs, kSynchronizationEvent, 0);
    Store32(cs + 0x10, 0xFFFFFFFF);
    Store32(cs + 0x14, 0);
    Store32(cs + 0x18, 0);
}

GUEST_EXPORT(RtlInitializeCriticalSection) { CsInit(ARG(0)); RETURN(0); }
GUEST_EXPORT(RtlInitializeCriticalSectionAndSpinCount) { CsInit(ARG(0)); RETURN(STATUS_SUCCESS); }

static bool CsTryAcquire(uint32_t cs, uint32_t me)
{
    LONG meBE = LONG(__builtin_bswap32(me));
    LONG cur = InterlockedCompareExchange(CsOwner(cs), meBE, 0);
    if (cur == 0 || cur == meBE)
    {
        Store32(cs + 0x14, Load32(cs + 0x14) + 1);
        Store32(cs + 0x10, Load32(cs + 0x10) + 1);
        return true;
    }
    return false;
}

GUEST_EXPORT(RtlEnterCriticalSection)
{
    uint32_t cs = ARG(0), me = CurrentThreadObject();
    for (uint32_t spin = 0; !CsTryAcquire(cs, me); spin++)
    {
        if (spin < 64) YieldProcessor();
        else if (spin < 256) std::this_thread::yield();
        else Sleep(0);
    }
    RETURN(0);
}

GUEST_EXPORT(RtlTryEnterCriticalSection)
{
    RETURN(CsTryAcquire(ARG(0), CurrentThreadObject()) ? 1 : 0);
}

GUEST_EXPORT(RtlLeaveCriticalSection)
{
    uint32_t cs = ARG(0);
    Store32(cs + 0x10, Load32(cs + 0x10) - 1);
    uint32_t rec = Load32(cs + 0x14) - 1;
    Store32(cs + 0x14, rec);
    if (rec == 0) InterlockedExchange(CsOwner(cs), 0);
    RETURN(0);
}

// ---------------------------------------------------------------------------
// Spinlocks (u32 in guest memory; holds the owning thread while locked)
// ---------------------------------------------------------------------------
static void SpinAcquire(uint32_t lock)
{
    LONG meBE = LONG(__builtin_bswap32(CurrentThreadObject()));
    volatile LONG* p = GuestPtr<volatile LONG>(lock);
    for (uint32_t spin = 0; InterlockedCompareExchange(p, meBE, 0) != 0; spin++)
        if (spin > 64) std::this_thread::yield(); else YieldProcessor();
}
static void SpinRelease(uint32_t lock) { InterlockedExchange(GuestPtr<volatile LONG>(lock), 0); }

GUEST_EXPORT(KfAcquireSpinLock) { SpinAcquire(ARG(0)); RETURN(0); }   // returns old IRQL
GUEST_EXPORT(KfReleaseSpinLock) { SpinRelease(ARG(0)); RETURN(0); }
GUEST_EXPORT(KeAcquireSpinLockAtRaisedIrql) { SpinAcquire(ARG(0)); RETURN(0); }
GUEST_EXPORT(KeReleaseSpinLockFromRaisedIrql) { SpinRelease(ARG(0)); RETURN(0); }

GUEST_EXPORT(KeEnterCriticalRegion) { RETURN(0); }
GUEST_EXPORT(KeLeaveCriticalRegion) { RETURN(0); }
GUEST_EXPORT(KeLockL2) { RETURN(0); }
GUEST_EXPORT(KeUnlockL2) { RETURN(0); }

// ---------------------------------------------------------------------------
// Delays
// ---------------------------------------------------------------------------
GUEST_EXPORT(KeDelayExecutionThread)
{
    uint32_t pInterval = ARG(2);
    int64_t t = pInterval ? int64_t(Load64(pInterval)) : 0;
    int64_t rel = t < 0 ? -t : (std::max<int64_t>)(0, t - NowNt());
    if (rel == 0) std::this_thread::yield();
    else std::this_thread::sleep_for(std::chrono::microseconds(rel / 10));
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtYieldExecution) { std::this_thread::yield(); RETURN(STATUS_SUCCESS); }
