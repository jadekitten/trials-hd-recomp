// Achievements: the title's table (XDBF), DLC tables (spa.bin), and unlocks kept on disk.
//
// XDBF: "XDBF", version, entry table max/count, free table max/count (BE u32 each), then
// entries {namespace u16, id u64, offset u32, length u32} and the data. Namespace 1 holds
// records by tag ("XACH" achievements, "XTHD" title header), 2 images (PNG) by id, 3 string
// tables ("XSTR") by language (1 = English). An XACH entry (0x24 bytes): id, label string,
// description string, unachieved string (u16 each), image id u32, gamerscore u16, pad u16,
// flags u32 (type in bits 0-2; bit 3 = show the description before it is unlocked).
#include "achievements.h"
#include "kernel.h"
#include "loader.h"
#include "vfs.h"
#include "dlc.h"
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <windows.h>

namespace fs = std::filesystem;

namespace
{
    uint16_t Be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
    uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
    uint64_t Be64(const uint8_t* p) { return uint64_t(Be32(p)) << 32 | Be32(p + 4); }

    struct Table
    {
        std::vector<Achievements::Entry> entries;
        std::map<uint32_t, std::vector<uint8_t>> images;
        std::u16string title;
    };

    std::u16string Utf8To16(const std::string& s)
    {
        std::u16string out;
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
        out.resize(n);
        MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), (wchar_t*)out.data(), n);
        return out;
    }

    bool ParseXdbf(const uint8_t* d, size_t size, Table& t)
    {
        if (size < 24 || memcmp(d, "XDBF", 4) != 0) return false;
        uint32_t entryMax = Be32(d + 8), entryCount = Be32(d + 12), freeMax = Be32(d + 16);
        size_t base = 24 + size_t(entryMax) * 18 + size_t(freeMax) * 8;
        if (base > size || entryCount > entryMax) return false;
        const uint8_t* ach = nullptr; size_t achLen = 0;
        std::map<uint32_t, std::string> strings;
        for (uint32_t i = 0; i < entryCount; i++)
        {
            const uint8_t* e = d + 24 + i * 18;
            uint16_t ns = Be16(e);
            uint64_t id = Be64(e + 2);
            size_t off = base + Be32(e + 10), len = Be32(e + 14);
            if (off + len > size) continue;
            const uint8_t* p = d + off;
            if (ns == 1 && id == 0x58414348) { ach = p; achLen = len; }
            else if (ns == 2) t.images[uint32_t(id)].assign(p, p + len);
            else if (ns == 3 && id == 1 && len >= 14 && memcmp(p, "XSTR", 4) == 0)
            {
                uint32_t n = Be16(p + 12);
                size_t q = 14;
                for (uint32_t k = 0; k < n && q + 4 <= len; k++)
                {
                    uint16_t sid = Be16(p + q), sl = Be16(p + q + 2);
                    q += 4;
                    if (q + sl > len) break;
                    strings[sid].assign((const char*)p + q, sl);
                    q += sl;
                }
            }
        }
        if (!ach || achLen < 14) return false;
        uint32_t n = Be16(ach + 12);
        for (uint32_t k = 0; k < n && 14 + (k + 1) * 0x24 <= achLen; k++)
        {
            const uint8_t* e = ach + 14 + k * 0x24;
            Achievements::Entry a;
            a.id = Be16(e);
            a.label = Utf8To16(strings[Be16(e + 2)]);
            a.description = Utf8To16(strings[Be16(e + 4)]);
            a.unachieved = Utf8To16(strings[Be16(e + 6)]);
            a.imageId = Be32(e + 8);
            a.gamerscore = Be16(e + 12);
            a.flags = Be32(e + 16);
            t.entries.push_back(std::move(a));
        }
        t.title = Utf8To16(strings[0x8000]);
        return true;
    }

    std::once_flag g_once;
    std::mutex g_lock;
    Table g_table;
    std::map<uint32_t, uint64_t> g_unlocked;    // id -> FILETIME
    const uint32_t kTitleId = 0x5841095A;

    fs::path StoreFile()
    {
        char name[32];
        snprintf(name, sizeof(name), "%08X.txt", kTitleId);
        return Vfs::UserDir() / "achievements" / name;
    }

    void Save()
    {
        std::error_code ec;
        fs::create_directories(StoreFile().parent_path(), ec);
        fs::path tmp = StoreFile();
        tmp += ".tmp";
        {
            std::ofstream f(tmp, std::ios::trunc);
            f << "# Unlocked achievements: id, then the time (Windows FILETIME, hex)\n";
            for (auto& [id, ft] : g_unlocked)
            {
                char line[48];
                snprintf(line, sizeof(line), "%u %016llX\n", id, (unsigned long long)ft);
                f << line;
            }
        }
        fs::rename(tmp, StoreFile(), ec);
        if (ec) LOG("achievements: could not save %s (%s)\n", StoreFile().string().c_str(), ec.message().c_str());
    }

    void Init()
    {
        // The title's own table, from the XEX resource section.
        uint32_t addr = 0, size = 0;
        if (Loader::FindSection("5841095A", addr, size) && ParseXdbf(GuestPtr<uint8_t>(addr), size, g_table))
            LOG("achievements: %zu in the title's table\n", g_table.entries.size());
        else
            LOG("achievements: title table not found\n");

        // DLC tables: each package's spa.bin is a full replacement; the largest one wins,
        // and its images are added to the title's.
        for (auto& pkg : Dlc::Packages())
        {
            fs::path dir = Dlc::Open(pkg);
            if (dir.empty()) continue;
            std::ifstream f(dir / "spa.bin", std::ios::binary);
            if (!f) continue;
            std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), {});
            Table t;
            if (!ParseXdbf(data.data(), data.size(), t)) continue;
            LOG("achievements: %zu in %s\n", t.entries.size(), pkg.fileName.c_str());
            for (auto& [id, png] : t.images) g_table.images.emplace(id, png);
            if (t.entries.size() > g_table.entries.size())
            {
                g_table.entries = std::move(t.entries);
                if (!t.title.empty()) g_table.title = t.title;
            }
        }

        std::ifstream f(StoreFile());
        std::string line;
        while (std::getline(f, line))
        {
            unsigned id; unsigned long long ft;
            if (line.empty() || line[0] == '#') continue;
            if (sscanf(line.c_str(), "%u %llx", &id, &ft) == 2) g_unlocked[id] = ft;
        }
        LOG("achievements: %zu unlocked so far\n", g_unlocked.size());
    }

    void EnsureInit() { std::call_once(g_once, Init); }
}

namespace Achievements
{
    uint32_t TitleId() { return kTitleId; }

    std::u16string TitleName()
    {
        EnsureInit();
        return g_table.title.empty() ? u"Trials HD" : g_table.title;
    }

    std::vector<Entry> List()
    {
        EnsureInit();
        std::lock_guard lock(g_lock);
        std::vector<Entry> out = g_table.entries;
        for (auto& e : out)
        {
            auto it = g_unlocked.find(e.id);
            e.unlocked = it != g_unlocked.end();
            e.filetime = e.unlocked ? it->second : 0;
        }
        return out;
    }

    std::vector<uint8_t> Image(uint32_t imageId)
    {
        EnsureInit();
        auto it = g_table.images.find(imageId);
        return it == g_table.images.end() ? std::vector<uint8_t>{} : it->second;
    }

    bool Unlock(uint32_t id)
    {
        EnsureInit();
        const Entry* entry = nullptr;
        {
            std::lock_guard lock(g_lock);
            for (auto& e : g_table.entries)
                if (e.id == id) entry = &e;
            if (!entry)
            {
                LOG("achievements: unknown achievement %u\n", id);
                return false;
            }
            if (g_unlocked.count(id)) return false;
            FILETIME ft;
            GetSystemTimeAsFileTime(&ft);
            g_unlocked[id] = uint64_t(ft.dwHighDateTime) << 32 | ft.dwLowDateTime;
            Save();
        }
        std::string name(entry->label.begin(), entry->label.end());
        LOG("achievements: unlocked %u \"%s\" (%uG)\n", id, name.c_str(), entry->gamerscore);
        std::u16string text = Utf8To16(std::to_string(entry->gamerscore)) + u"G – " + entry->label;
        Overlay::Toast(u"Achievement unlocked", text, Image(entry->imageId));
        return true;
    }
}
