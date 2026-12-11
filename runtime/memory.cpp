// Guest address space: one 4 GiB reservation, committed on demand, with
// simple first-fit allocators for the virtual and physical guest ranges.
#include "guest.h"
#include <map>
#include <mutex>
#include <windows.h>

uint8_t* g_base = nullptr;

namespace
{
    class RangeAllocator
    {
    public:
        RangeAllocator(uint32_t begin, uint32_t end) { free_[begin] = end - begin; }

        uint32_t Alloc(uint32_t size, uint32_t align)
        {
            std::lock_guard lock(mutex_);
            for (auto it = free_.begin(); it != free_.end(); ++it)
            {
                uint64_t start = (uint64_t(it->first) + align - 1) & ~uint64_t(align - 1);
                uint64_t end = uint64_t(it->first) + it->second;
                if (start + size > end) continue;
                Carve(it, uint32_t(start), size);
                return uint32_t(start);
            }
            return 0;
        }

        uint32_t AllocAt(uint32_t addr, uint32_t size)
        {
            std::lock_guard lock(mutex_);
            auto it = free_.upper_bound(addr);
            if (it == free_.begin()) return 0;
            --it;
            if (uint64_t(addr) + size > uint64_t(it->first) + it->second) return 0;
            Carve(it, addr, size);
            return addr;
        }

        uint32_t Free(uint32_t addr)
        {
            std::lock_guard lock(mutex_);
            auto it = used_.find(addr);
            if (it == used_.end()) return 0;
            uint32_t size = it->second;
            used_.erase(it);
            // insert and coalesce
            auto [f, _] = free_.emplace(addr, size);
            auto next = std::next(f);
            if (next != free_.end() && f->first + f->second == next->first)
            {
                f->second += next->second;
                free_.erase(next);
            }
            if (f != free_.begin())
            {
                auto prev = std::prev(f);
                if (prev->first + prev->second == f->first)
                {
                    prev->second += f->second;
                    free_.erase(f);
                }
            }
            return size;
        }

        // Allocation containing addr: returns {base, size} or {0, 0}.
        std::pair<uint32_t, uint32_t> Find(uint32_t addr)
        {
            std::lock_guard lock(mutex_);
            auto it = used_.upper_bound(addr);
            if (it == used_.begin()) return { 0, 0 };
            --it;
            if (addr < it->first + it->second) return *it;
            return { 0, 0 };
        }

    private:
        void Carve(std::map<uint32_t, uint32_t>::iterator it, uint32_t start, uint32_t size)
        {
            uint32_t fStart = it->first, fSize = it->second;
            free_.erase(it);
            if (start > fStart) free_[fStart] = start - fStart;
            uint32_t tail = (fStart + fSize) - (start + size);
            if (tail) free_[start + size] = tail;
            used_[start] = size;
        }

        std::mutex mutex_;
        std::map<uint32_t, uint32_t> free_, used_;
    };

    // Guest layout
    constexpr uint32_t kVirtualBegin = 0x40000000, kVirtualEnd = 0x7F000000;
    constexpr uint32_t kPhysicalSize = 0x20000000; // 512 MiB

    RangeAllocator g_virtual(kVirtualBegin, kVirtualEnd);
    RangeAllocator g_physical(0x00010000, kPhysicalSize);

    uint32_t PhysicalViewBase(uint32_t protect)
    {
        // MEM_LARGE_PAGES (64 KiB) -> 0xA0000000, MEM_16MB_PAGES -> 0xC0000000,
        // 4 KiB pages -> 0xE0000000 (matches the console's views).
        if (protect & 0x80000000) return 0xC0000000;
        if (protect & 0x20000000) return 0xA0000000;
        return 0xE0000000;
    }

    // The 4 KiB-page view is offset on the console: VA 0xE0000000 + x is physical x + 0x1000,
    // and titles bake that into the addresses they give the GPU. The E view is mapped at
    // section offset 0x1000 so it aliases the other two views exactly as on hardware.
    constexpr uint32_t kEViewShift = 0x1000;
    std::mutex g_physViewMutex;
    std::map<uint32_t, uint32_t> g_physView;   // allocation offset -> view base

    std::mutex g_kernelMutex;
    uint32_t g_kernelCur = 0, g_kernelEnd = 0;
}

namespace Memory
{
    void Init()
    {
        // The console exposes physical RAM through three aliased views (0xA0000000 64 KiB pages,
        // 0xC0000000 16 MiB pages, 0xE0000000 4 KiB pages) and titles convert between them freely.
        // Back them with one pagefile section mapped three times into a placeholder reservation.
        // The section is fully committed: titles read past the ends of their physical buffers,
        // which is harmless on the console where all of RAM is always mapped.
        // The rest of the 4 GiB stays an ordinary reservation committed on demand.
        constexpr uint64_t kSpace = 0x100000000ull, kViews = 0xA0000000ull;
        g_base = (uint8_t*)VirtualAlloc2(nullptr, nullptr, kSpace, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
            PAGE_NOACCESS, nullptr, 0);
        if (!g_base) Fatal("could not reserve 4 GiB of address space for the guest");

        // Split the placeholder into [0, 0xA0000000) and one placeholder per view.
        auto split = [](uint64_t at, uint64_t size) {
            if (!VirtualFree(g_base + at, size_t(size), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
                Fatal("placeholder split at %llX failed (%lu)", (unsigned long long)at, GetLastError());
        };
        split(0, kViews);
        split(0xA0000000ull, kPhysicalSize);
        split(0xC0000000ull, kPhysicalSize);
        if (!VirtualAlloc2(nullptr, g_base, size_t(kViews), MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                PAGE_NOACCESS, nullptr, 0))
            Fatal("could not reserve guest virtual space (%lu)", GetLastError());

        HANDLE section = CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, SECTION_ALL_ACCESS, PAGE_READWRITE,
            SEC_COMMIT, kPhysicalSize + 0x10000, nullptr, nullptr, 0);
        if (!section) Fatal("could not create guest physical memory (%lu)", GetLastError());
        for (uint64_t view : { 0xA0000000ull, 0xC0000000ull, 0xE0000000ull })
        {
            uint64_t offset = view == 0xE0000000ull ? kEViewShift : 0;
            if (!MapViewOfFile3(section, nullptr, g_base + view, offset, kPhysicalSize, MEM_REPLACE_PLACEHOLDER,
                    PAGE_READWRITE, nullptr, 0))
                Fatal("could not map physical view at %llX (%lu)", (unsigned long long)view, GetLastError());
        }
        // Hardware register blocks the game accesses directly:
        // GPU at 0x7FC80000, XMA audio decoder at 0x7FEA0000.
        Commit(0x7FC00000, 0x400000);
    }

    bool Commit(uint32_t addr, uint32_t size)
    {
        if (!size) return true;
        uint32_t start = addr & ~0xFFFu;
        uint64_t end = (uint64_t(addr) + size + 0xFFF) & ~0xFFFull;
        return VirtualAlloc(g_base + start, size_t(end - start), MEM_COMMIT, PAGE_READWRITE) != nullptr;
    }

    static void Decommit(uint32_t addr, uint32_t size)
    {
        VirtualFree(g_base + addr, size, MEM_DECOMMIT);
    }

    uint32_t AllocVirtual(uint32_t size, uint32_t align)
    {
        size = (size + 0xFFF) & ~0xFFFu;
        if (align < 0x1000) align = 0x1000;
        uint32_t a = g_virtual.Alloc(size, align);
        if (a && !Commit(a, size)) Fatal("commit failed at %08X (%X bytes)", a, size);
        return a;
    }

    uint32_t AllocVirtualAt(uint32_t addr, uint32_t size)
    {
        size = (size + 0xFFF) & ~0xFFFu;
        uint32_t a = g_virtual.AllocAt(addr & ~0xFFFu, size);
        if (a && !Commit(a, size)) Fatal("commit failed at %08X (%X bytes)", a, size);
        return a;
    }

    bool FreeVirtual(uint32_t addr)
    {
        // Decommit before handing the range back: once it is free another thread may
        // allocate and commit it, and a late decommit would wipe that new allocation.
        auto [region, size] = g_virtual.Find(addr);
        if (region != addr || !size) return false;
        Decommit(addr, size);
        return g_virtual.Free(addr) != 0;
    }

    uint32_t VirtualSize(uint32_t addr) { return g_virtual.Find(addr).second; }
    uint32_t VirtualRegionBase(uint32_t addr) { return g_virtual.Find(addr).first; }

    uint32_t AllocPhysical(uint32_t size, uint32_t align, uint32_t protect)
    {
        size = (size + 0xFFF) & ~0xFFFu;
        if (align < 0x1000) align = 0x1000;
        uint32_t view = PhysicalViewBase(protect);
        uint32_t off = g_physical.Alloc(size, align);   // physical offset (always >= 0x10000)
        if (!off) return 0;
        {
            std::lock_guard lock(g_physViewMutex);
            g_physView[off] = view;
        }
        return PhysicalToVirtual(off);
    }

    bool FreePhysical(uint32_t addr)
    {
        // Pages stay committed: a view of a section cannot be decommitted page by page.
        uint32_t off = VirtualToPhysical(addr);
        {
            std::lock_guard lock(g_physViewMutex);
            g_physView.erase(off);
        }
        return g_physical.Free(off) != 0;
    }

    uint32_t PhysicalSize(uint32_t addr) { return g_physical.Find(VirtualToPhysical(addr)).second; }

    uint32_t PhysicalBase(uint32_t addr)
    {
        uint32_t phys = VirtualToPhysical(addr);
        uint32_t base = g_physical.Find(phys).first;
        return base ? addr - (phys - base) : 0;
    }

    uint32_t PhysicalToVirtual(uint32_t phys)
    {
        // All views alias the same memory; answer in the view the allocation was made in.
        phys &= 0x1FFFFFFF;
        auto [base, size] = g_physical.Find(phys);
        if (base)
        {
            std::lock_guard lock(g_physViewMutex);
            auto it = g_physView.find(base);
            if (it != g_physView.end() && it->second == 0xE0000000 && phys >= kEViewShift)
                return 0xE0000000 | (phys - kEViewShift);
            if (it != g_physView.end())
                return it->second | phys;
        }
        return 0xA0000000 | phys;
    }

    uint32_t VirtualToPhysical(uint32_t va)
    {
        uint32_t phys = va & 0x1FFFFFFF;
        return va >= 0xE0000000 ? phys + kEViewShift : phys;
    }


    uint32_t AllocKernel(uint32_t size, uint32_t align)
    {
        std::lock_guard lock(g_kernelMutex);
        uint32_t a = (g_kernelCur + align - 1) & ~(align - 1);
        if (!g_kernelCur || a + size > g_kernelEnd)
        {
            uint32_t chunk = size > 0x100000 ? (size + 0xFFFF) & ~0xFFFFu : 0x100000;
            g_kernelCur = AllocVirtual(chunk);
            g_kernelEnd = g_kernelCur + chunk;
            a = (g_kernelCur + align - 1) & ~(align - 1);
        }
        g_kernelCur = a + size;
        return a;
    }
}

std::string ReadGuestString(uint32_t addr, size_t maxLen)
{
    std::string s;
    if (!addr) return s;
    for (size_t i = 0; i < maxLen; i++)
    {
        char c = (char)Load8(addr + uint32_t(i));
        if (!c) break;
        s += c;
    }
    return s;
}

std::u16string ReadGuestWString(uint32_t addr, size_t maxLen)
{
    std::u16string s;
    if (!addr) return s;
    for (size_t i = 0; i < maxLen; i++)
    {
        char16_t c = (char16_t)Load16(addr + uint32_t(i * 2));
        if (!c) break;
        s += c;
    }
    return s;
}

std::string ReadAnsiString(uint32_t p)
{
    if (!p) return {};
    uint16_t len = Load16(p);
    uint32_t buf = Load32(p + 4);
    return ReadGuestString(buf, len);
}

std::string Utf16ToUtf8(const std::u16string& s)
{
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}
