// Shared runtime definitions: guest memory access, calling convention helpers,
// logging, and the export macro used to implement Xbox 360 system imports.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <ppc_context.h>
#include <ppc_config.h>

// ---------------------------------------------------------------------------
// Guest memory. The whole 32-bit guest address space is reserved at g_base;
// guest pointers are 32-bit big-endian values.
// ---------------------------------------------------------------------------
extern uint8_t* g_base;

template<class T = uint8_t>
inline T* GuestPtr(uint32_t addr) { return reinterpret_cast<T*>(g_base + addr); }

inline uint32_t HostToGuest(const void* p) { return uint32_t((const uint8_t*)p - g_base); }

inline uint8_t  Load8(uint32_t a)  { return *GuestPtr<uint8_t>(a); }
inline uint16_t Load16(uint32_t a) { return __builtin_bswap16(*GuestPtr<uint16_t>(a)); }
inline uint32_t Load32(uint32_t a) { return __builtin_bswap32(*GuestPtr<uint32_t>(a)); }
inline uint64_t Load64(uint32_t a) { return __builtin_bswap64(*GuestPtr<uint64_t>(a)); }
inline void Store8(uint32_t a, uint8_t v)   { *GuestPtr<uint8_t>(a) = v; }
inline void Store16(uint32_t a, uint16_t v) { *GuestPtr<uint16_t>(a) = __builtin_bswap16(v); }
inline void Store32(uint32_t a, uint32_t v) { *GuestPtr<uint32_t>(a) = __builtin_bswap32(v); }
inline void Store64(uint32_t a, uint64_t v) { *GuestPtr<uint64_t>(a) = __builtin_bswap64(v); }
inline float LoadF32(uint32_t a) { uint32_t u = Load32(a); float f; memcpy(&f, &u, 4); return f; }
inline void StoreF32(uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); Store32(a, u); }

// Guest strings
std::string ReadGuestString(uint32_t addr, size_t maxLen = SIZE_MAX);
std::u16string ReadGuestWString(uint32_t addr, size_t maxLen = SIZE_MAX);  // BE UTF-16
std::string ReadAnsiString(uint32_t ansiStringPtr);                         // ANSI_STRING*
std::string Utf16ToUtf8(const std::u16string& s);

// ---------------------------------------------------------------------------
// Guest memory allocation (memory.cpp)
// ---------------------------------------------------------------------------
namespace Memory
{
    void Init();
    bool Commit(uint32_t addr, uint32_t size);

    // Virtual heap (0x40000000-0x7EFFFFFF): kernel objects, stacks, Nt/Xam allocations.
    uint32_t AllocVirtual(uint32_t size, uint32_t align = 0x1000);
    uint32_t AllocVirtualAt(uint32_t addr, uint32_t size);   // 0 if not free
    bool FreeVirtual(uint32_t addr);
    uint32_t VirtualSize(uint32_t addr);                     // allocation containing addr
    uint32_t VirtualRegionBase(uint32_t addr);

    // Physical memory, exposed at 0xA0000000/0xC0000000/0xE0000000 views
    // (each allocation uses a unique physical offset, so views never alias).
    uint32_t AllocPhysical(uint32_t size, uint32_t align, uint32_t protect);
    bool FreePhysical(uint32_t addr);
    uint32_t PhysicalSize(uint32_t addr);
    uint32_t PhysicalBase(uint32_t addr);        // start of the allocation, in addr's view
    // Guest virtual address of a physical address (the view it was allocated in).
    uint32_t PhysicalToVirtual(uint32_t phys);   // GPU/physical address -> guest VA
    uint32_t VirtualToPhysical(uint32_t va);     // guest VA -> GPU/physical address

    // Small zeroed kernel allocation that is never freed.
    uint32_t AllocKernel(uint32_t size, uint32_t align = 16);
}

// ---------------------------------------------------------------------------
// Calling convention: arguments in r3..r10, then 8-byte stack slots at
// r1 + 0x50 (32-bit values in the low word), result in r3.
// ---------------------------------------------------------------------------
inline uint64_t GuestArg(PPCContext& ctx, int i)
{
    switch (i)
    {
    case 0: return ctx.r3.u64; case 1: return ctx.r4.u64; case 2: return ctx.r5.u64;
    case 3: return ctx.r6.u64; case 4: return ctx.r7.u64; case 5: return ctx.r8.u64;
    case 6: return ctx.r9.u64; case 7: return ctx.r10.u64;
    default: return Load64(ctx.r1.u32 + 0x50 + 8 * (i - 8));
    }
}
#define ARG(i)  uint32_t(GuestArg(ctx, i))
#define ARG64(i) GuestArg(ctx, i)
#define RETURN(v) do { ctx.r3.u64 = uint64_t(v); return; } while (0)

// Implementation of an imported function. Signature matches the generated
// code's declarations (PPC_EXTERN_FUNC(__imp__Name)).
#define GUEST_EXPORT(name) PPC_FUNC(__imp__##name)

// Call guest code from the host.
PPCFunc* LookupGuestFunction(uint32_t addr);
void GuestCall(PPCContext& ctx, uint32_t addr);

// ---------------------------------------------------------------------------
// Per-thread state (kernel_thread.cpp)
// ---------------------------------------------------------------------------
struct GuestThread;
GuestThread* CurrentThread();
uint32_t CurrentThreadObject();     // guest KTHREAD address
PPCContext* NewGuestContext(uint32_t stackSize, uint32_t& stackBase);
PPCContext* CurrentGuestContext();   // nullptr on non-guest host threads

// ---------------------------------------------------------------------------
// Logging. TRIALS_LOG=0 silences, 1 = warnings + unimplemented (default),
// 2 = trace every implemented import call.
// ---------------------------------------------------------------------------
extern int g_logLevel;
void LogF(const char* fmt, ...);
#define LOG(...) LogF(__VA_ARGS__)
#define TRACE(...) do { if (g_logLevel >= 2) LogF(__VA_ARGS__); } while (0)
[[noreturn]] void Fatal(const char* fmt, ...);

// Common NTSTATUS / Win32 codes
constexpr uint32_t STATUS_SUCCESS = 0;
constexpr uint32_t STATUS_TIMEOUT = 0x102;
constexpr uint32_t STATUS_PENDING = 0x103;
constexpr uint32_t STATUS_UNSUCCESSFUL = 0xC0000001;
constexpr uint32_t STATUS_NOT_IMPLEMENTED = 0xC0000002;
constexpr uint32_t STATUS_INVALID_HANDLE = 0xC0000008;
constexpr uint32_t STATUS_INVALID_PARAMETER = 0xC000000D;
constexpr uint32_t STATUS_NO_MEMORY = 0xC0000017;
constexpr uint32_t STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034;
constexpr uint32_t STATUS_OBJECT_NAME_COLLISION = 0xC0000035;
constexpr uint32_t STATUS_OBJECT_PATH_NOT_FOUND = 0xC000003A;
constexpr uint32_t STATUS_END_OF_FILE = 0xC0000011;
constexpr uint32_t STATUS_NO_MORE_FILES = 0x80000006;
constexpr uint32_t STATUS_NOT_FOUND = 0xC0000225;
constexpr uint32_t STATUS_BUFFER_TOO_SMALL = 0xC0000023;
constexpr uint32_t ERROR_SUCCESS = 0;
constexpr uint32_t ERROR_IO_PENDING = 997;
constexpr uint32_t ERROR_NO_MORE_FILES = 18;
constexpr uint32_t ERROR_DEVICE_NOT_CONNECTED = 1167;
constexpr uint32_t ERROR_NOT_FOUND = 1168;
