// Guest path -> host path mapping.
#pragma once
#include <filesystem>
#include <string>

namespace Vfs
{
    // gameDir: read-only game files (default.xex, data\...).
    // userDir: writable root for saves, cache and anything the game creates.
    void Init(const std::filesystem::path& gameDir, const std::filesystem::path& userDir);

    // Maps a device prefix such as "save:" to a host directory.
    void Mount(const std::string& device, const std::filesystem::path& host);
    void Unmount(const std::string& device);

    void CreateSymlink(const std::string& link, const std::string& target);
    void DeleteSymlink(const std::string& link);

    // Resolves a guest path (any of game:\x, d:\x, \Device\Cdrom0\x, \??\x,
    // a mounted device, or a symlink). Returns an empty path if unknown.
    std::filesystem::path Resolve(const std::string& guestPath);

    const std::filesystem::path& UserDir();
}
