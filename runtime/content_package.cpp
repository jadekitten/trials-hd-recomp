// Downloadable content: Xbox 360 STFS packages (LIVE/PIRS/CON) of content type 00000002
// (marketplace content) for this title. Packages are found in the usual console layout
// <root>/5841095A/00000002/<package file> under a few roots (see Dlc::Init). When the title
// opens one with XamContentCreateEx, its files are extracted once to userdata/dlc/<package
// file>/ and that folder is mounted as the content device. The package files themselves are
// only read.
#include "dlc.h"
#include "kernel.h"
#include "vfs.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <mutex>
#include <windows.h>

namespace fs = std::filesystem;

namespace
{
    constexpr uint32_t kTitleId = 0x5841095A, kMarketplace = 0x00000002;
    std::vector<Dlc::Package> g_packages;
    std::mutex g_extractLock;

    uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
    uint32_t Le24(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16; }

    // STFS layout: data blocks of 4 KiB after the header, with hash tables interleaved:
    // one level-0 table per 170 data blocks, one level-1 table per 170 level-0 tables, ...
    // Read-only ("female") packages keep one copy of each table, others two.
    struct Stfs
    {
        std::ifstream file;
        uint64_t base = 0;          // first block, after the header
        uint32_t perTable = 1;      // hash table copies
        uint32_t activeShift = 0;

        uint64_t Backing(uint64_t block) const
        {
            uint64_t b = block, level = 0xAA;
            for (int i = 0; i < 3; i++)
            {
                b += ((block + level) / level) * perTable;
                if (block < level) break;
                level *= 0xAA;
            }
            return b;
        }
        uint64_t Offset(uint64_t block) const { return base + Backing(block) * 0x1000; }

        // Level-0 hash table holding the entry of `block`, as a backing block number.
        uint64_t HashTable(uint64_t block) const
        {
            if (block < 0xAA) return 0;
            uint64_t n = (block / 0xAA) * (perTable == 1 ? 0xAB : 0xAC);
            n += ((block / 0x70E4) + 1) << activeShift;
            if (block / 0x70E4 == 0) return n;
            return n + (uint64_t(1) << activeShift);
        }

        bool Read(uint64_t at, void* out, size_t n)
        {
            file.seekg(std::streamoff(at));
            file.read((char*)out, std::streamsize(n));
            return size_t(file.gcount()) == n;
        }

        uint32_t Next(uint32_t block)
        {
            uint8_t e[0x18];
            if (!Read(base + HashTable(block) * 0x1000 + (block % 0xAA) * 0x18, e, sizeof(e))) return 0xFFFFFF;
            return uint32_t(e[0x15]) << 16 | e[0x16] << 8 | e[0x17];
        }

        // The blocks of a chain: consecutive, or linked through the hash tables.
        std::vector<uint32_t> Chain(uint32_t start, uint32_t count, bool consecutive)
        {
            std::vector<uint32_t> out;
            uint32_t b = start;
            for (uint32_t i = 0; i < count && b < 0xFFFFFF; i++)
            {
                out.push_back(b);
                b = consecutive ? b + 1 : Next(b);
            }
            return out;
        }
    };

    struct Entry { std::string name; uint8_t flags; uint32_t start, blocks; int16_t parent; uint32_t size; };

    bool Extract(const fs::path& package, const fs::path& out)
    {
        Stfs s;
        s.file.open(package, std::ios::binary);
        uint8_t h[0x3A0];
        if (!s.file || !s.Read(0, h, sizeof(h))) return false;
        uint32_t headerSize = Be32(h + 0x340);
        const uint8_t* vd = h + 0x379;
        s.perTable = (vd[2] & 1) ? 1 : 2;
        s.activeShift = s.perTable == 1 ? 0 : 1;
        s.base = (uint64_t(headerSize) + 0xFFF) & ~0xFFFull;
        uint32_t tableBlocks = vd[3] | vd[4] << 8, tableStart = Le24(vd + 5);

        std::vector<uint8_t> table;
        for (uint32_t b : s.Chain(tableStart, tableBlocks, false))
        {
            size_t at = table.size();
            table.resize(at + 0x1000);
            if (!s.Read(s.Offset(b), table.data() + at, 0x1000)) return false;
        }
        std::vector<Entry> entries;
        for (size_t i = 0; i + 0x40 <= table.size(); i += 0x40)
        {
            const uint8_t* e = table.data() + i;
            uint8_t flags = e[0x28];
            if (!(flags & 0x3F)) break;
            entries.push_back({ std::string((const char*)e, flags & 0x3F), flags, Le24(e + 0x2F), Le24(e + 0x29),
                int16_t(e[0x32] << 8 | e[0x33]), Be32(e + 0x34) });
        }
        auto pathOf = [&](size_t i) {
            std::vector<std::string> parts;
            for (int depth = 0, k = int(i); k >= 0 && k < int(entries.size()) && depth < 32; depth++)
            {
                parts.push_back(entries[k].name);
                k = entries[k].parent;
            }
            fs::path p;
            for (auto it = parts.rbegin(); it != parts.rend(); ++it) p /= *it;
            return p;
        };
        std::vector<uint8_t> block(0x1000);
        for (size_t i = 0; i < entries.size(); i++)
        {
            const Entry& e = entries[i];
            fs::path dest = out / pathOf(i);
            if (e.name.find("..") != std::string::npos) return false;
            if (e.flags & 0x80) { fs::create_directories(dest); continue; }
            fs::create_directories(dest.parent_path());
            std::ofstream f(dest, std::ios::binary);
            uint32_t left = e.size;
            for (uint32_t b : s.Chain(e.start, e.blocks, (e.flags & 0x40) != 0))
            {
                uint32_t n = (std::min)(left, 0x1000u);
                if (!n) break;
                if (!s.Read(s.Offset(b), block.data(), n)) return false;
                f.write((const char*)block.data(), n);
                left -= n;
            }
            if (left) return false;
        }
        return true;
    }

    void Scan(const fs::path& root, int depth)
    {
        std::error_code ec;
        for (auto& entry : fs::directory_iterator(root, ec))
        {
            if (!entry.is_directory(ec)) continue;
            char want[16];
            snprintf(want, sizeof(want), "%08X", kTitleId);
            if (_stricmp(entry.path().filename().string().c_str(), want) == 0)
            {
                snprintf(want, sizeof(want), "%08X", kMarketplace);
                for (auto& file : fs::directory_iterator(entry.path() / want, ec))
                {
                    if (!file.is_regular_file(ec)) continue;
                    uint8_t h[0x412 + 0x100] = {};
                    std::ifstream f(file.path(), std::ios::binary);
                    f.read((char*)h, sizeof(h));
                    if (f.gcount() != std::streamsize(sizeof(h))) continue;
                    if (memcmp(h, "LIVE", 4) && memcmp(h, "PIRS", 4) && memcmp(h, "CON ", 4)) continue;
                    if (Be32(h + 0x344) != kMarketplace || Be32(h + 0x360) != kTitleId) continue;
                    Dlc::Package p;
                    p.path = file.path();
                    p.fileName = file.path().filename().string();
                    for (int i = 0; i < 0x80; i++)
                    {
                        char16_t c = char16_t(h[0x411 + i * 2] << 8 | h[0x412 + i * 2]);
                        if (!c) break;
                        p.displayName.push_back(c);
                    }
                    bool dup = std::any_of(g_packages.begin(), g_packages.end(),
                        [&](const Dlc::Package& q) { return _stricmp(q.fileName.c_str(), p.fileName.c_str()) == 0; });
                    if (dup || p.fileName.size() > 42) continue;
                    LOG("dlc: %ls (%s)\n", std::wstring(p.displayName.begin(), p.displayName.end()).c_str(),
                        p.path.string().c_str());
                    g_packages.push_back(std::move(p));
                }
            }
            else if (depth > 0)
                Scan(entry.path(), depth - 1);
        }
    }
}

namespace Dlc
{
    void Init(const fs::path& gameDir, const fs::path& exeDir)
    {
        // Roots, each searched two folders deep for 5841095A\00000002: TRIALS_DLC (folders
        // separated by ';'), dlc\ beside Trials.exe or the game, and the game folder's parent
        // and grandparent (packages copied next to the game).
        if (getenv("TRIALS_NO_DLC")) { LOG("dlc: disabled (TRIALS_NO_DLC)\n"); return; }
        std::vector<fs::path> roots;
        if (const char* env = getenv("TRIALS_DLC"))
        {
            std::string s = env;
            for (size_t at = 0; at <= s.size();)
            {
                size_t end = s.find(';', at);
                if (end == std::string::npos) end = s.size();
                if (end > at) roots.push_back(s.substr(at, end - at));
                at = end + 1;
            }
        }
        roots.push_back(exeDir / "dlc");
        roots.push_back(gameDir / "dlc");
        fs::path abs = fs::absolute(gameDir);
        roots.push_back(abs.parent_path());
        roots.push_back(abs.parent_path().parent_path());
        for (auto& r : roots) Scan(r, 2);
        if (g_packages.empty()) LOG("dlc: no packages found\n");
    }

    const std::vector<Package>& Packages() { return g_packages; }

    const Package* Find(const std::string& fileName)
    {
        for (auto& p : g_packages)
            if (_stricmp(p.fileName.c_str(), fileName.c_str()) == 0) return &p;
        return nullptr;
    }

    fs::path Open(const Package& p)
    {
        std::lock_guard lock(g_extractLock);
        fs::path dir = Vfs::UserDir() / "dlc" / p.fileName;
        // The marker records which package (size, time) the folder was extracted from.
        std::error_code ec;
        auto stamp = "v2 " + std::to_string(fs::file_size(p.path, ec)) + " " +
            std::to_string(fs::last_write_time(p.path, ec).time_since_epoch().count());
        fs::path marker = dir.string() + ".extracted";
        std::string old;
        std::getline(std::ifstream(marker), old);
        if (old == stamp && fs::exists(dir)) return dir;
        fs::path tmp = dir.string() + ".tmp";
        fs::remove_all(tmp, ec);
        if (!Extract(p.path, tmp))
        {
            LOG("dlc: extracting %s failed\n", p.path.string().c_str());
            fs::remove_all(tmp, ec);
            return {};
        }
        fs::remove_all(dir, ec);
        fs::rename(tmp, dir, ec);
        if (ec) return {};
        std::ofstream(marker) << stamp;
        LOG("dlc: extracted %s to %s\n", p.fileName.c_str(), dir.string().c_str());
        return dir;
    }
}
