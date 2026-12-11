#include "loader.h"
#include "kernel.h"
#include <file.h>
#include <image.h>
#include <xex.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <windows.h>

extern std::unordered_map<size_t, const char*> XboxKernelExports;
extern std::unordered_map<size_t, const char*> XamExports;

// Every lookup-table slot without a recompiled function points here, so a bad
// indirect call reports its target (ctr) and call site (lr) instead of jumping to null.
static void UnresolvedCall(PPCContext& ctx, uint8_t*)
{
    Fatal("indirect call to %08X (not a recompiled function), from lr=%08X",
        ctx.ctr.u32, uint32_t(ctx.lr));
}

namespace
{
    Image g_image;
    uint32_t g_entry = 0, g_stackSize = 0x40000;
    uint32_t g_xexHeader = 0, g_ldrEntry = 0;
    uint32_t g_timeStampBundle = 0;

    uint32_t AllocString(const std::string& s)
    {
        uint32_t p = Memory::AllocKernel(uint32_t(s.size() + 1));
        memcpy(GuestPtr(p), s.c_str(), s.size() + 1);
        return p;
    }

    // Returns the guest address to store in a variable import slot.
    uint32_t KernelVariable(std::string name)
    {
        if (name.rfind("__imp__", 0) == 0) name = name.substr(7);
        uint32_t v = Memory::AllocKernel(0x200);
        if (name == "XboxHardwareInfo")
        {
            Store32(v + 0, 0x00000020);   // flags
            Store8(v + 4, 6);             // processors
        }
        else if (name == "KeTimeStampBundle")
            g_timeStampBundle = v;
        else if (name == "XexExecutableModuleHandle")
            Store32(v, g_ldrEntry);
        else if (name == "ExLoadedImageName")
            memcpy(GuestPtr(v), "\\Device\\Cdrom0\\default.xex", 27);
        else if (name == "VdGpuClockInMHz")
            Store32(v, 500);
        else if (name == "ExConsoleGameRegion")
            Store32(v, 0xFFFFFFFF);
        else if (name == "XboxKrnlVersion")
        {
            Store16(v + 0, 2); Store16(v + 2, 0); Store16(v + 4, 17559); Store16(v + 6, 0);
        }
        else
            LOG("variable import %s: zero-filled stand-in\n", name.c_str());
        return v;
    }

    void ResolveVariableImports(const std::vector<uint8_t>& file)
    {
        auto* imports = (const Xex2ImportHeader*)getOptHeaderPtr(file.data(), XEX_HEADER_IMPORT_LIBRARIES);
        if (!imports) return;

        std::vector<std::string> names;
        const char* strTable = (const char*)(imports + 1);
        size_t off = 0;
        for (uint32_t i = 0; i < imports->numImports; i++)
        {
            names.emplace_back(strTable + off);
            off += ((names.back().size() + 1) + 3) & ~size_t(3);
        }

        std::unordered_set<std::string> functionNames;
        for (auto& sym : g_image.symbols) functionNames.insert(sym.name);

        auto* lib = (const Xex2ImportLibrary*)((const char*)imports + sizeof(Xex2ImportHeader) + imports->sizeOfStringTable);
        for (uint32_t i = 0; i < names.size(); i++)
        {
            auto* table = names[i] == "xam.xex" ? &XamExports : names[i] == "xboxkrnl.exe" ? &XboxKernelExports : nullptr;
            auto* desc = (const Xex2ImportDescriptor*)(lib + 1);
            for (uint32_t k = 0; k < lib->numberOfImports; k++)
            {
                uint32_t thunk = desc[k].firstThunk;
                // Function code thunks were overwritten with "nop; nop; nop; blr".
                if (Load32(thunk) == 0x60000000 && Load32(thunk + 12) == 0x4E800020) continue;
                // Remaining records were byte-swapped in place by the image loader:
                // type in the top byte, ordinal in the low 16 bits.
                uint32_t raw = __builtin_bswap32(Load32(thunk));
                uint32_t type = raw >> 24, ordinal = raw & 0xFFFF;
                if (type != 0) continue;
                std::string name = "ordinal_" + std::to_string(ordinal);
                if (table)
                    if (auto it = table->find(ordinal); it != table->end()) name = it->second;
                // Import-table slots of functions also have type 0; the function
                // itself is called directly by the recompiled code.
                if (functionNames.count("__imp__" + name) || functionNames.count(name)) continue;
                uint32_t var = KernelVariable(name);
                Store32(thunk, var);
                TRACE("variable import %s!%s -> %08X\n", names[i].c_str(), name.c_str(), var);
            }
            lib = (const Xex2ImportLibrary*)((const char*)(lib + 1) + lib->numberOfImports * sizeof(Xex2ImportDescriptor));
        }
    }
}

namespace Loader
{
    void Load(const std::filesystem::path& xexPath)
    {
        std::vector<uint8_t> file = LoadFile(xexPath);
        if (file.empty()) Fatal("cannot read %s", xexPath.string().c_str());

        g_image = Image::ParseImage(file.data(), file.size());
        if (!g_image.data) Fatal("cannot load %s", xexPath.string().c_str());
        if (g_image.base != PPC_IMAGE_BASE || g_image.size != PPC_IMAGE_SIZE)
            Fatal("XEX layout (%zX, %X) does not match the recompiled code", g_image.base, g_image.size);

        // Image
        Memory::Commit(uint32_t(g_image.base), g_image.size);
        memcpy(GuestPtr(uint32_t(g_image.base)), g_image.data.get(), g_image.size);
        g_entry = uint32_t(g_image.entry_point);

        // Indirect-call table right after the image.
        uint32_t tableBase = uint32_t(PPC_IMAGE_BASE + PPC_IMAGE_SIZE);
        Memory::Commit(tableBase, uint32_t(PPC_CODE_SIZE * 2));
        for (uint32_t a = uint32_t(PPC_CODE_BASE); a < PPC_CODE_BASE + PPC_CODE_SIZE; a += 4)
            PPC_LOOKUP_FUNC(g_base, a) = UnresolvedCall;
        size_t mapped = 0;
        for (PPCFuncMapping* m = PPCFuncMappings; m->host; m++, mapped++)
            PPC_LOOKUP_FUNC(g_base, m->guest) = m->host;
        LOG("loaded %s: entry %08X, %zu functions\n", xexPath.filename().string().c_str(), g_entry, mapped);

        // Guest copy of the XEX header and a loader entry for the module handle.
        uint32_t headerSize = __builtin_bswap32(*(const uint32_t*)(file.data() + 8));
        g_xexHeader = Memory::AllocKernel(headerSize, 0x10);
        memcpy(GuestPtr(g_xexHeader), file.data(), headerSize);
        g_ldrEntry = Memory::AllocKernel(0x100, 0x10);
        Store32(g_ldrEntry + 0x18, uint32_t(g_image.base));
        Store32(g_ldrEntry + 0x1C, uint32_t(g_image.base));
        Store32(g_ldrEntry + 0x20, g_image.size);
        Store32(g_ldrEntry + 0x3C, g_entry);
        Store32(g_ldrEntry + 0x58, g_xexHeader);

        if (auto* stack = (const be<uint32_t>*)getOptHeaderPtr(file.data(), XEX_HEADER_DEFAULT_STACK_SIZE))
            g_stackSize = *stack;

        ResolveVariableImports(file);
    }

    uint32_t EntryPoint() { return g_entry; }
    uint32_t XexHeader() { return g_xexHeader; }
    uint32_t DefaultStackSize() { return g_stackSize; }

    uint32_t XexHeaderField(uint32_t headerBase, uint32_t key)
    {
        uint32_t count = Load32(headerBase + 0x14);
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t e = headerBase + 0x18 + i * 8;
            if (Load32(e) != key) continue;
            if ((key & 0xFF) == 0) return Load32(e + 4);    // value
            if ((key & 0xFF) == 1) return e + 4;            // address of value
            return headerBase + Load32(e + 4);              // offset into header
        }
        return 0;
    }

    uint32_t ModuleHandle(const std::string& name)
    {
        if (name.empty() || _stricmp(name.c_str(), "default.xex") == 0) return g_ldrEntry;
        LOG("XexGetModuleHandle('%s'): unknown module\n", name.c_str());
        return 0;
    }

    bool FindSection(const std::string& name, uint32_t& addr, uint32_t& size)
    {
        for (auto& s : g_image.sections)
        {
            if (s.name == name)
            {
                addr = uint32_t(s.base);
                size = s.size;
                return true;
            }
        }
        // XEX resources (header field 0x2FF: total size, then {name[8], address, size}),
        // e.g. the title's XDBF "5841095A".
        if (uint32_t info = g_xexHeader ? XexHeaderField(g_xexHeader, 0x000002FF) : 0)
        {
            uint32_t total = Load32(info);
            for (uint32_t e = info + 4; e + 16 <= info + total; e += 16)
            {
                char n[9] = {};
                memcpy(n, GuestPtr<char>(e), 8);
                if (name == n)
                {
                    addr = Load32(e + 8);
                    size = Load32(e + 12);
                    return true;
                }
            }
        }
        return false;
    }

    void StartTimeStampThread()
    {
        if (!g_timeStampBundle) return;
        std::thread([]
        {
            SetThreadDescription(GetCurrentThread(), L"KeTimeStampBundle");
            uint64_t start = GetTickCount64();
            for (;;)
            {
                // KTIME_STAMP_BUNDLE: InterruptTime u64, SystemTime u64, TickCount u32
                uint64_t ms = GetTickCount64() - start;
                Store64(g_timeStampBundle + 0, ms * 10000);
                Store64(g_timeStampBundle + 8, uint64_t(Kernel::NowNt()));
                Store32(g_timeStampBundle + 16, uint32_t(ms));
                Sleep(1);
            }
        }).detach();
    }
}

PPCFunc* LookupGuestFunction(uint32_t addr)
{
    if (addr < PPC_CODE_BASE || addr >= PPC_CODE_BASE + PPC_CODE_SIZE) return nullptr;
    PPCFunc* f = PPC_LOOKUP_FUNC(g_base, addr);
    return f == UnresolvedCall ? nullptr : f;
}

void GuestCall(PPCContext& ctx, uint32_t addr)
{
    PPCFunc* f = LookupGuestFunction(addr);
    if (!f) Fatal("call to unknown guest function %08X", addr);
    f(ctx, g_base);
}
