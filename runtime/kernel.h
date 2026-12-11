// Kernel internals shared between runtime modules.
#pragma once

#include "guest.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

// ---------------------------------------------------------------------------
// Dispatcher objects live in guest memory (the game allocates many of them
// itself, e.g. KEVENTs embedded in structures). Layout, big-endian:
//   +0 u8 Type, +1 Absolute, +2 Size, +3 Inserted, +4 s32 SignalState,
//   +8 LIST_ENTRY WaitListHead
// All waits and signals go through one kernel lock + condition variable.
// ---------------------------------------------------------------------------
enum DispatcherType : uint8_t
{
    kNotificationEvent = 0,
    kSynchronizationEvent = 1,
    kMutant = 2,
    kSemaphore = 5,
    kThreadObject = 6,
    kNotificationTimer = 8,
    kSynchronizationTimer = 9,
};

namespace Kernel
{
    extern std::mutex g_lock;                  // guards all dispatcher state
    extern std::condition_variable_any g_cv;   // notified on every signal

    void InitDispatcher(uint32_t obj, uint8_t type, int32_t signalState);
    // Signal helpers (take the lock themselves).
    int32_t SetEvent(uint32_t obj);
    int32_t ResetEvent(uint32_t obj);
    int32_t PulseEvent(uint32_t obj);
    int32_t ReleaseSemaphore(uint32_t obj, int32_t count);
    int32_t ReleaseMutant(uint32_t obj);

    // timeout: nullptr = infinite, else NT 100ns units (negative = relative).
    uint32_t WaitMultiple(const uint32_t* objs, uint32_t count, bool waitAll, const int64_t* timeout);
    inline uint32_t WaitSingle(uint32_t obj, const int64_t* timeout) { return WaitMultiple(&obj, 1, false, timeout); }

    // Handles
    enum class ObjectKind { Dispatcher, File, Thread, Misc };
    struct Object
    {
        ObjectKind kind = ObjectKind::Misc;
        uint32_t guestObject = 0;              // dispatcher header (or 0)
        std::shared_ptr<void> data;            // kind-specific host data
        std::atomic<int> refs{ 1 };
    };
    uint32_t CreateHandle(std::shared_ptr<Object> obj);
    std::shared_ptr<Object> GetKernelObject(uint32_t handle);
    bool CloseHandle(uint32_t handle);
    // Waitable guest object for a handle (or the object address itself).
    uint32_t ResolveWaitable(uint32_t handleOrObject);

    // Allocates a dispatcher object in guest memory and returns a handle to it.
    uint32_t CreateDispatcherHandle(uint8_t type, int32_t signalState, uint32_t extraSize = 0, uint32_t* outObject = nullptr);

    // Overlapped completion for XAM-style async calls (XOVERLAPPED in guest memory).
    void CompleteOverlapped(uint32_t overlapped, uint32_t result, uint32_t length = 0);

    // Threads
    struct ThreadStart
    {
        uint32_t startAddress = 0, startContext = 0, xapiStartup = 0;
        uint32_t stackSize = 0;
        bool suspended = false;
        const char* name = nullptr;
    };
    // Creates a guest thread; returns its handle, writes its id.
    uint32_t CreateThread(const ThreadStart& start, uint32_t* threadId);
    // Runs `fn` on the calling host thread as a guest thread (for main and
    // host-driven callbacks such as vblank/audio). Not joinable.
    void AdoptHostThread(const char* name);
    void ResumeThreadObject(uint32_t kthread);

    // Called when guest code invokes ExTerminateThread.
    struct ThreadExit { uint32_t status; };

    int64_t NowNt();    // current time as FILETIME (100ns since 1601)
    uint64_t TimebaseFrequency();
}
