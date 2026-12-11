// Downloadable content packages (content_package.cpp).
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace Dlc
{
    struct Package
    {
        std::filesystem::path path;     // the STFS package file
        std::string fileName;           // XCONTENT_DATA FileName (the package file's name)
        std::u16string displayName;
    };

    void Init(const std::filesystem::path& gameDir, const std::filesystem::path& exeDir);
    const std::vector<Package>& Packages();
    const Package* Find(const std::string& fileName);
    // Extracts the package (once) and returns the folder holding its files, or empty.
    std::filesystem::path Open(const Package& p);
}
