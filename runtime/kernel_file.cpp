// File system exports (Nt*File, symbolic links) over the host file system.
#include "kernel.h"
#include "vfs.h"
#include <algorithm>
#include <map>
#include <vector>
#include <windows.h>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// VFS
// ---------------------------------------------------------------------------
namespace
{
    std::mutex g_vfsLock;
    fs::path g_gameDir, g_userDir;
    std::map<std::string, fs::path> g_mounts;          // "save:" -> host dir (lowercase key)
    std::map<std::string, std::string> g_symlinks;     // lowercase link -> target

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)tolower(c); });
        return s;
    }

    std::string Normalize(std::string p)
    {
        std::replace(p.begin(), p.end(), '/', '\\');
        return p;
    }

    bool StartsWithI(const std::string& s, const std::string& prefix)
    {
        return s.size() >= prefix.size() && Lower(s.substr(0, prefix.size())) == Lower(prefix);
    }

    fs::path Join(const fs::path& root, std::string rest)
    {
        while (!rest.empty() && rest.front() == '\\') rest.erase(rest.begin());
        return rest.empty() ? root : root / fs::path(rest);
    }
}

namespace Vfs
{
    void Init(const fs::path& gameDir, const fs::path& userDir)
    {
        g_gameDir = gameDir;
        g_userDir = userDir;
        fs::create_directories(userDir);
    }

    const fs::path& UserDir() { return g_userDir; }

    void Mount(const std::string& device, const fs::path& host)
    {
        std::lock_guard lock(g_vfsLock);
        fs::create_directories(host);
        g_mounts[Lower(device)] = host;
    }

    void Unmount(const std::string& device)
    {
        std::lock_guard lock(g_vfsLock);
        g_mounts.erase(Lower(device));
    }

    void CreateSymlink(const std::string& link, const std::string& target)
    {
        std::lock_guard lock(g_vfsLock);
        g_symlinks[Lower(Normalize(link))] = Normalize(target);
    }

    void DeleteSymlink(const std::string& link)
    {
        std::lock_guard lock(g_vfsLock);
        g_symlinks.erase(Lower(Normalize(link)));
    }

    fs::path Resolve(const std::string& guestPath)
    {
        std::string p = Normalize(guestPath);
        std::lock_guard lock(g_vfsLock);

        for (int depth = 0; depth < 8; depth++)
        {
            bool changed = false;
            for (auto& [link, target] : g_symlinks)
            {
                if (StartsWithI(p, link))
                {
                    p = target + p.substr(link.size());
                    changed = true;
                    break;
                }
            }
            if (StartsWithI(p, "\\??\\")) { p = p.substr(4); changed = true; }
            if (!changed) break;
        }

        static const char* gamePrefixes[] = { "game:", "d:", "\\device\\cdrom0" };
        for (auto prefix : gamePrefixes)
            if (StartsWithI(p, prefix)) return Join(g_gameDir, p.substr(strlen(prefix)));
        if (StartsWithI(p, "\\device\\harddisk0\\partition1"))
            return Join(g_userDir / "hdd", p.substr(strlen("\\device\\harddisk0\\partition1")));

        for (auto& [dev, host] : g_mounts)
            if (StartsWithI(p, dev)) return Join(host, p.substr(dev.size()));

        // Any other "name:" device gets its own folder under the user dir.
        size_t colon = p.find(':');
        if (colon != std::string::npos && colon < 16 && p.find('\\') > colon)
        {
            fs::path dir = g_userDir / Lower(p.substr(0, colon));
            fs::create_directories(dir);
            return Join(dir, p.substr(colon + 1));
        }
        return {};
    }
}

// ---------------------------------------------------------------------------
// File objects
// ---------------------------------------------------------------------------
namespace
{
    struct FileObject
    {
        HANDLE h = INVALID_HANDLE_VALUE;
        fs::path path;
        std::string guestPath;
        bool isDirectory = false;
        bool deleteOnClose = false;
        // directory enumeration
        std::vector<fs::directory_entry> entries;
        size_t nextEntry = 0;
        bool enumerated = false;

        ~FileObject()
        {
            if (h != INVALID_HANDLE_VALUE) ::CloseHandle(h);
            if (deleteOnClose) { std::error_code ec; fs::remove(path, ec); }
        }
    };

    std::shared_ptr<FileObject> GetFile(uint32_t handle)
    {
        auto obj = Kernel::GetKernelObject(handle);
        if (!obj || obj->kind != Kernel::ObjectKind::File) return nullptr;
        return std::static_pointer_cast<FileObject>(obj->data);
    }

    std::string GuestPathFromAttributes(uint32_t objAttrs)
    {
        // OBJECT_ATTRIBUTES: +0 RootDirectory, +4 ObjectName (ANSI_STRING*), +8 Attributes
        uint32_t root = Load32(objAttrs + 0);
        std::string name = ReadAnsiString(Load32(objAttrs + 4));
        if (root && root != 0xFFFFFFFD)
            if (auto dir = GetFile(root))
                return dir->guestPath + (dir->guestPath.empty() || dir->guestPath.back() == '\\' ? "" : "\\") + name;
        return name;
    }

    void SetIoStatus(uint32_t ioStatus, uint32_t status, uint32_t info)
    {
        if (!ioStatus) return;
        Store32(ioStatus + 0, status);
        Store32(ioStatus + 4, info);
    }

    uint64_t FileTimeToU64(const FILETIME& ft) { return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; }

    struct HostInfo
    {
        uint64_t creation = 0, access = 0, write = 0, size = 0;
        uint32_t attributes = 0;
    };

    bool QueryPath(const fs::path& p, HostInfo& out)
    {
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return false;
        out.creation = FileTimeToU64(d.ftCreationTime);
        out.access = FileTimeToU64(d.ftLastAccessTime);
        out.write = FileTimeToU64(d.ftLastWriteTime);
        out.size = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        out.attributes = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 0x10 : 0x80; // DIRECTORY : NORMAL
        if (d.dwFileAttributes & FILE_ATTRIBUTE_READONLY) out.attributes |= 0x01;
        return true;
    }

    // FILE_NETWORK_OPEN_INFORMATION (0x38)
    void WriteNetworkOpenInfo(uint32_t p, const HostInfo& i)
    {
        Store64(p + 0x00, i.creation);
        Store64(p + 0x08, i.access);
        Store64(p + 0x10, i.write);
        Store64(p + 0x18, i.write);
        Store64(p + 0x20, (i.size + 0xFFF) & ~0xFFFull);
        Store64(p + 0x28, i.size);
        Store32(p + 0x30, i.attributes);
        Store32(p + 0x34, 0);
    }

    uint32_t OpenFile(uint32_t pHandle, uint32_t access, uint32_t objAttrs, uint32_t ioStatus,
        uint32_t disposition, uint32_t options)
    {
        std::string guestPath = GuestPathFromAttributes(objAttrs);
        fs::path host = Vfs::Resolve(guestPath);
        if (host.empty())
        {
            LOG("NtCreateFile: unmapped path '%s'\n", guestPath.c_str());
            SetIoStatus(ioStatus, STATUS_OBJECT_PATH_NOT_FOUND, 0);
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }

        auto file = std::make_shared<FileObject>();
        file->path = host;
        file->guestPath = guestPath;

        std::error_code ec;
        bool exists = fs::exists(host, ec);
        bool wantDir = (options & 0x1) != 0;           // FILE_DIRECTORY_FILE
        uint32_t info = 1;                             // FILE_OPENED

        if ((exists && fs::is_directory(host, ec)) || (wantDir && !exists))
        {
            if (!exists)
            {
                if (disposition == 1 /*OPEN*/)
                {
                    SetIoStatus(ioStatus, STATUS_OBJECT_NAME_NOT_FOUND, 0);
                    return STATUS_OBJECT_NAME_NOT_FOUND;
                }
                fs::create_directories(host, ec);
                info = 2; // FILE_CREATED
            }
            file->isDirectory = true;
        }
        else
        {
            bool write = (access & (0x40000000 | 0x10000000 | 0x2 | 0x4 | 0x100)) != 0 || disposition != 1;
            DWORD creation;
            switch (disposition)
            {
            case 0: case 5: creation = CREATE_ALWAYS; info = exists ? 3 : 2; break; // SUPERSEDE / OVERWRITE_IF
            case 1: creation = OPEN_EXISTING; break;
            case 2: creation = CREATE_NEW; info = 2; break;
            case 3: creation = OPEN_ALWAYS; info = exists ? 1 : 2; break;
            case 4: creation = TRUNCATE_EXISTING; info = 3; break;
            default: creation = OPEN_EXISTING; break;
            }
            if (write) fs::create_directories(host.parent_path(), ec);
            file->h = CreateFileW(host.c_str(), GENERIC_READ | (write ? GENERIC_WRITE : 0),
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, creation, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file->h == INVALID_HANDLE_VALUE && write && disposition == 1)
                file->h = CreateFileW(host.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file->h == INVALID_HANDLE_VALUE)
            {
                DWORD err = GetLastError();
                uint32_t status = err == ERROR_FILE_EXISTS ? STATUS_OBJECT_NAME_COLLISION
                    : err == ERROR_PATH_NOT_FOUND ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;
                TRACE("NtCreateFile('%s') failed: %lu\n", guestPath.c_str(), err);
                SetIoStatus(ioStatus, status, 0);
                return status;
            }
        }
        if (options & 0x1000) file->deleteOnClose = true;  // FILE_DELETE_ON_CLOSE

        auto obj = std::make_shared<Kernel::Object>();
        obj->kind = Kernel::ObjectKind::File;
        obj->data = file;
        uint32_t h = Kernel::CreateHandle(obj);
        Store32(pHandle, h);
        SetIoStatus(ioStatus, STATUS_SUCCESS, info);
        TRACE("open '%s' -> %08X\n", guestPath.c_str(), h);
        return STATUS_SUCCESS;
    }

    void SignalEvent(uint32_t ev)
    {
        if (ev)
            if (uint32_t o = Kernel::ResolveWaitable(ev)) Kernel::SetEvent(o);
    }

    bool SeekIfGiven(FileObject& f, uint32_t pOffset)
    {
        if (!pOffset) return true;
        uint64_t off = Load64(pOffset);
        if (off == 0xFFFFFFFFFFFFFFFEull) return true;   // FILE_USE_FILE_POINTER_POSITION
        LARGE_INTEGER li;
        li.QuadPart = int64_t(off);
        return SetFilePointerEx(f.h, li, nullptr, FILE_BEGIN) != 0;
    }

    bool WildcardMatch(const char* pat, const char* s)
    {
        if (!*pat) return !*s;
        if (*pat == '*') return WildcardMatch(pat + 1, s) || (*s && WildcardMatch(pat, s + 1));
        if (*s && (*pat == '?' || tolower(*pat) == tolower(*s))) return WildcardMatch(pat + 1, s + 1);
        return false;
    }
}

// ---------------------------------------------------------------------------
// Exports
// ---------------------------------------------------------------------------
GUEST_EXPORT(NtCreateFile)
{
    RETURN(OpenFile(ARG(0), ARG(1), ARG(2), ARG(3), ARG(7), ARG(8)));
}

GUEST_EXPORT(NtOpenFile)
{
    RETURN(OpenFile(ARG(0), ARG(1), ARG(2), ARG(3), 1 /*FILE_OPEN*/, ARG(5)));
}

GUEST_EXPORT(NtReadFile)
{
    uint32_t event = ARG(1), apc = ARG(2), ioStatus = ARG(4), buffer = ARG(5), length = ARG(6), pOffset = ARG(7);
    auto f = GetFile(ARG(0));
    if (!f || f->isDirectory) RETURN(STATUS_INVALID_HANDLE);
    if (apc) LOG("NtReadFile: APC completion not supported\n");
    SeekIfGiven(*f, pOffset);
    // Debug: TRIALS_READ_LOG=<text> logs reads of files whose guest path contains it.
    if (static const char* watch = getenv("TRIALS_READ_LOG"); watch && f->guestPath.find(watch) != std::string::npos)
    {
        LARGE_INTEGER pos{}, zero{};
        SetFilePointerEx(f->h, zero, &pos, FILE_CURRENT);
        LOG("read '%s' at %llX, %X bytes -> %08X (t=%.2f s)\n", f->guestPath.c_str(), (unsigned long long)pos.QuadPart, length,
            buffer, GetTickCount64() / 1000.0);
    }
    DWORD read = 0;
    BOOL ok = ReadFile(f->h, GuestPtr(buffer), length, &read, nullptr);
    uint32_t status = !ok ? STATUS_UNSUCCESSFUL : (read == 0 && length > 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    SetIoStatus(ioStatus, status, read);
    SignalEvent(event);
    RETURN(status);
}

GUEST_EXPORT(NtReadFileScatter)
{
    // segments: FILE_SEGMENT_ELEMENT[] (8 bytes each, buffer in the low word), one 4 KiB page per segment
    uint32_t event = ARG(1), ioStatus = ARG(4), segments = ARG(5), length = ARG(6), pOffset = ARG(7);
    auto f = GetFile(ARG(0));
    if (!f || f->isDirectory) RETURN(STATUS_INVALID_HANDLE);
    SeekIfGiven(*f, pOffset);
    uint32_t total = 0;
    for (uint32_t i = 0; total < length; i++)
    {
        uint32_t page = Load32(segments + i * 8 + 4);
        uint32_t chunk = (std::min)(0x1000u, length - total);
        DWORD read = 0;
        if (!ReadFile(f->h, GuestPtr(page), chunk, &read, nullptr) || read == 0) break;
        total += read;
        if (read < chunk) break;
    }
    uint32_t status = (total == 0 && length > 0) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    SetIoStatus(ioStatus, status, total);
    SignalEvent(event);
    RETURN(status);
}

GUEST_EXPORT(NtWriteFile)
{
    uint32_t event = ARG(1), ioStatus = ARG(4), buffer = ARG(5), length = ARG(6), pOffset = ARG(7);
    auto f = GetFile(ARG(0));
    if (!f || f->isDirectory) RETURN(STATUS_INVALID_HANDLE);
    SeekIfGiven(*f, pOffset);
    DWORD written = 0;
    BOOL ok = WriteFile(f->h, GuestPtr(buffer), length, &written, nullptr);
    uint32_t status = ok ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
    SetIoStatus(ioStatus, status, written);
    SignalEvent(event);
    RETURN(status);
}

GUEST_EXPORT(NtFlushBuffersFile)
{
    auto f = GetFile(ARG(0));
    if (f && f->h != INVALID_HANDLE_VALUE) FlushFileBuffers(f->h);
    SetIoStatus(ARG(1), STATUS_SUCCESS, 0);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtQueryInformationFile)
{
    uint32_t ioStatus = ARG(1), info = ARG(2), length = ARG(3), cls = ARG(4);
    auto f = GetFile(ARG(0));
    if (!f) RETURN(STATUS_INVALID_HANDLE);
    HostInfo hi;
    QueryPath(f->path, hi);
    if (f->h != INVALID_HANDLE_VALUE)
    {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(f->h, &sz)) hi.size = uint64_t(sz.QuadPart);
    }
    memset(GuestPtr(info), 0, length);
    uint32_t written = 0;
    switch (cls)
    {
    case 4: // FileBasicInformation
        Store64(info + 0x00, hi.creation); Store64(info + 0x08, hi.access);
        Store64(info + 0x10, hi.write); Store64(info + 0x18, hi.write);
        Store32(info + 0x20, hi.attributes);
        written = 0x28;
        break;
    case 5: // FileStandardInformation
        Store64(info + 0x00, (hi.size + 0xFFF) & ~0xFFFull);
        Store64(info + 0x08, hi.size);
        Store32(info + 0x10, 1);
        Store8(info + 0x14, 0);
        Store8(info + 0x15, f->isDirectory ? 1 : 0);
        written = 0x18;
        break;
    case 14: // FilePositionInformation
    {
        LARGE_INTEGER zero{}, pos{};
        if (f->h != INVALID_HANDLE_VALUE) SetFilePointerEx(f->h, zero, &pos, FILE_CURRENT);
        Store64(info, uint64_t(pos.QuadPart));
        written = 8;
        break;
    }
    case 34: // FileNetworkOpenInformation
        WriteNetworkOpenInfo(info, hi);
        written = 0x38;
        break;
    default:
        LOG("NtQueryInformationFile: class %u not implemented\n", cls);
        SetIoStatus(ioStatus, STATUS_INVALID_PARAMETER, 0);
        RETURN(STATUS_INVALID_PARAMETER);
    }
    SetIoStatus(ioStatus, STATUS_SUCCESS, written);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtSetInformationFile)
{
    uint32_t ioStatus = ARG(1), info = ARG(2), cls = ARG(4);
    auto f = GetFile(ARG(0));
    if (!f) RETURN(STATUS_INVALID_HANDLE);
    switch (cls)
    {
    case 14: // FilePositionInformation
    {
        LARGE_INTEGER li;
        li.QuadPart = int64_t(Load64(info));
        SetFilePointerEx(f->h, li, nullptr, FILE_BEGIN);
        break;
    }
    case 20: // FileEndOfFileInformation
    case 19: // FileAllocationInformation
    {
        LARGE_INTEGER cur{}, zero{}, li;
        SetFilePointerEx(f->h, zero, &cur, FILE_CURRENT);
        li.QuadPart = int64_t(Load64(info));
        SetFilePointerEx(f->h, li, nullptr, FILE_BEGIN);
        SetEndOfFile(f->h);
        SetFilePointerEx(f->h, cur, nullptr, FILE_BEGIN);
        break;
    }
    case 13: // FileDispositionInformation
        f->deleteOnClose = Load8(info) != 0;
        break;
    default:
        LOG("NtSetInformationFile: class %u ignored\n", cls);
        break;
    }
    SetIoStatus(ioStatus, STATUS_SUCCESS, 0);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtQueryFullAttributesFile)
{
    std::string guestPath = GuestPathFromAttributes(ARG(0));
    fs::path host = Vfs::Resolve(guestPath);
    HostInfo hi;
    if (host.empty() || !QueryPath(host, hi))
    {
        TRACE("NtQueryFullAttributesFile('%s'): not found\n", guestPath.c_str());
        RETURN(STATUS_OBJECT_NAME_NOT_FOUND);
    }
    WriteNetworkOpenInfo(ARG(1), hi);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtQueryVolumeInformationFile)
{
    uint32_t ioStatus = ARG(1), info = ARG(2), length = ARG(3), cls = ARG(4);
    memset(GuestPtr(info), 0, length);
    uint32_t written = 0;
    switch (cls)
    {
    case 1: // FileFsVolumeInformation: CreationTime, SerialNumber, LabelLength, SupportsObjects, Label
        Store32(info + 8, 0x12345678);
        written = 0x18;
        break;
    case 3: // FileFsSizeInformation
        Store64(info + 0x00, 0x100000);   // total allocation units
        Store64(info + 0x08, 0x80000);    // available
        Store32(info + 0x10, 32);         // sectors per unit (16 KiB clusters)
        Store32(info + 0x14, 512);        // bytes per sector
        written = 0x18;
        break;
    case 5: // FileFsAttributeInformation
        Store32(info + 0x00, 0x2);
        Store32(info + 0x04, 255);
        Store32(info + 0x08, 4);
        memcpy(GuestPtr(info + 0x0C), "FATX", 4);
        written = 0x10;
        break;
    default:
        LOG("NtQueryVolumeInformationFile: class %u not implemented\n", cls);
        RETURN(STATUS_INVALID_PARAMETER);
    }
    SetIoStatus(ioStatus, STATUS_SUCCESS, written);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(NtQueryDirectoryFile)
{
    uint32_t event = ARG(1), ioStatus = ARG(4), info = ARG(5), length = ARG(6);
    // Xbox 360 signature has no FileInformationClass: (handle, event, apc, apcContext,
    // ioStatus, info, length, fileName, restartScan).
    uint32_t mask = ARG(7), restart = ARG(8);
    auto f = GetFile(ARG(0));
    if (!f || !f->isDirectory) RETURN(STATUS_INVALID_HANDLE);

    if (!f->enumerated || restart)
    {
        std::string pattern = mask ? ReadAnsiString(mask) : "*";
        f->entries.clear();
        f->nextEntry = 0;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(f->path, ec))
            if (WildcardMatch(pattern.c_str(), e.path().filename().string().c_str()))
                f->entries.push_back(e);
        f->enumerated = true;
    }

    if (f->nextEntry >= f->entries.size())
    {
        SetIoStatus(ioStatus, STATUS_NO_MORE_FILES, 0);
        SignalEvent(event);
        RETURN(STATUS_NO_MORE_FILES);
    }

    // FILE_DIRECTORY_INFORMATION (one entry per call)
    auto& e = f->entries[f->nextEntry++];
    std::string name = e.path().filename().string();
    HostInfo hi;
    QueryPath(e.path(), hi);
    uint32_t need = 0x40 + uint32_t(name.size());
    if (need > length) RETURN(STATUS_BUFFER_TOO_SMALL);
    memset(GuestPtr(info), 0, need);
    Store32(info + 0x00, 0);
    Store32(info + 0x04, uint32_t(f->nextEntry));
    Store64(info + 0x08, hi.creation); Store64(info + 0x10, hi.access);
    Store64(info + 0x18, hi.write); Store64(info + 0x20, hi.write);
    Store64(info + 0x28, hi.size);
    Store64(info + 0x30, (hi.size + 0xFFF) & ~0xFFFull);
    Store32(info + 0x38, hi.attributes);
    Store32(info + 0x3C, uint32_t(name.size()));
    memcpy(GuestPtr(info + 0x40), name.data(), name.size());
    SetIoStatus(ioStatus, STATUS_SUCCESS, need);
    SignalEvent(event);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(ObCreateSymbolicLink)
{
    std::string link = ReadAnsiString(ARG(0)), target = ReadAnsiString(ARG(1));
    LOG("symlink %s -> %s\n", link.c_str(), target.c_str());
    Vfs::CreateSymlink(link, target);
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(ObDeleteSymbolicLink)
{
    Vfs::DeleteSymlink(ReadAnsiString(ARG(0)));
    RETURN(STATUS_SUCCESS);
}

GUEST_EXPORT(FscSetCacheElementCount) { RETURN(STATUS_SUCCESS); }
