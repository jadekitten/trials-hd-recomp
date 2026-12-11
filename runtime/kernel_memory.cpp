// Nt*/Mm* memory management exports.
#include "kernel.h"

constexpr uint32_t MEM_COMMIT_ = 0x1000, MEM_RESERVE_ = 0x2000, MEM_DECOMMIT_ = 0x4000, MEM_RELEASE_ = 0x8000;
constexpr uint32_t MEM_LARGE_PAGES_ = 0x20000000;
constexpr uint32_t PAGE_READWRITE_ = 0x04;

GUEST_EXPORT(NtAllocateVirtualMemory)
{
    uint32_t pBase = ARG(0), pSize = ARG(1), type = ARG(2);
    uint32_t want = Load32(pBase), size = Load32(pSize);
    uint32_t align = (type & MEM_LARGE_PAGES_) ? 0x10000 : 0x1000;
    size = (size + align - 1) & ~(align - 1);

    uint32_t result = 0;
    if (want)
    {
        // Committing inside an existing reservation is a no-op (all allocations are committed).
        if (Memory::VirtualRegionBase(want))
            result = want & ~0xFFFu;
        else
            result = Memory::AllocVirtualAt(want, size);
    }
    else
        result = Memory::AllocVirtual(size, align == 0x10000 ? 0x10000 : 0x10000);

    TRACE("NtAllocateVirtualMemory(%08X, %X, %X) -> %08X\n", want, size, type, result);
    if (!result) RETURN(STATUS_NO_MEMORY);
    Store32(pBase, result);
    Store32(pSize, size);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtFreeVirtualMemory)
{
    uint32_t pBase = ARG(0), type = ARG(2);
    uint32_t addr = Load32(pBase);
    TRACE("NtFreeVirtualMemory(%08X, type %X)\n", addr, type);
    if (type & MEM_RELEASE_)
    {
        uint32_t region = Memory::VirtualRegionBase(addr);
        uint32_t size = Memory::VirtualSize(addr);
        if (!region || !Memory::FreeVirtual(region)) RETURN(STATUS_INVALID_PARAMETER);
        if (ARG(1)) Store32(ARG(1), size);
    }
    RETURN(STATUS_SUCCESS);   // MEM_DECOMMIT: memory stays committed
}

GUEST_EXPORT(NtQueryVirtualMemory)
{
    uint32_t addr = ARG(0), mbi = ARG(1);
    uint32_t region = Memory::VirtualRegionBase(addr);
    uint32_t size = Memory::VirtualSize(addr);
    if (!region && addr >= 0x82000000 && addr < 0x82000000 + PPC_IMAGE_SIZE)
    {
        region = 0x82000000;
        size = uint32_t(PPC_IMAGE_SIZE);
    }
    // MEMORY_BASIC_INFORMATION: BaseAddress, AllocationBase, AllocationProtect,
    // RegionSize, State, Protect, Type
    Store32(mbi + 0x00, addr & ~0xFFFu);
    Store32(mbi + 0x04, region);
    Store32(mbi + 0x08, region ? PAGE_READWRITE_ : 0);
    Store32(mbi + 0x0C, region ? region + size - (addr & ~0xFFFu) : 0x1000);
    Store32(mbi + 0x10, region ? MEM_COMMIT_ : 0x10000 /*MEM_FREE*/);
    Store32(mbi + 0x14, region ? PAGE_READWRITE_ : 0x01);
    Store32(mbi + 0x18, region ? 0x20000 /*MEM_PRIVATE*/ : 0);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(MmAllocatePhysicalMemoryEx)
{
    uint32_t size = ARG(1), protect = ARG(2), alignment = ARG(5);
    uint32_t align = (std::max)(alignment, (protect & 0x20000000) ? 0x10000u : 0x1000u);
    uint32_t va = Memory::AllocPhysical(size, align, protect);
    TRACE("MmAllocatePhysicalMemoryEx(%X, prot %X, align %X) -> %08X\n", size, protect, alignment, va);
    RETURN(va);
}

GUEST_EXPORT(MmFreePhysicalMemory)
{
    Memory::FreePhysical(ARG(1));
    RETURN(0);
}

GUEST_EXPORT(MmQueryAllocationSize)
{
    uint32_t a = ARG(0);
    uint32_t s = a >= 0xA0000000 ? Memory::PhysicalSize(a) : Memory::VirtualSize(a);
    RETURN(s);
}

GUEST_EXPORT(MmQueryAddressProtect) { RETURN(PAGE_READWRITE_); }
GUEST_EXPORT(MmGetPhysicalAddress) { RETURN(Memory::VirtualToPhysical(ARG(0))); }

GUEST_EXPORT(MmMapIoSpace)
{
    // (unknown, PhysicalAddress, NumberOfBytes, Protect) -> virtual address of the mapping.
    // Physical RAM is already visible through the aliased views; use the 4 KiB-page one.
    uint32_t phys = ARG(1) & 0x1FFFFFFF, size = ARG(2);
    uint32_t va = Memory::PhysicalToVirtual(phys);
    Memory::Commit(va, size);
    TRACE("MmMapIoSpace(%08X, %X, protect %X) -> %08X\n", ARG(1), size, ARG(3), va);
    RETURN(va);
}

GUEST_EXPORT(MmQueryStatistics)
{
    uint32_t p = ARG(0);
    uint32_t len = Load32(p);
    memset(GuestPtr(p + 4), 0, len > 4 ? len - 4 : 0);
    // MM_STATISTICS: Length, TotalPhysicalPages, KernelPages, TitleAvailablePages,
    // TitleTotalVirtualMemoryBytes, TitleReservedVirtualMemoryBytes, ...
    Store32(p + 0x04, 0x20000);           // 512 MiB in 4 KiB pages
    Store32(p + 0x08, 0x1000);
    Store32(p + 0x0C, 0x18000);
    Store32(p + 0x10, 0x3F000000);
    Store32(p + 0x14, 0x01000000);
    RETURN(STATUS_SUCCESS);
}
