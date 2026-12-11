#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace Loader
{
    // Maps default.xex into guest memory, fills the indirect-call table and
    // resolves variable imports.
    void Load(const std::filesystem::path& xexPath);

    uint32_t EntryPoint();
    uint32_t DefaultStackSize();

    uint32_t XexHeaderField(uint32_t headerBase, uint32_t key);
    uint32_t XexHeader();                              // guest copy of the XEX header
    uint32_t ModuleHandle(const std::string& name);   // "" = the title
    bool FindSection(const std::string& name, uint32_t& addr, uint32_t& size);

    // KeTimeStampBundle is refreshed by a background thread.
    void StartTimeStampThread();
}
