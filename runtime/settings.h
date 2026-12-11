#pragma once
// userdata/settings.ini: player settings, one "name = value" per line ('#' starts a comment).
// Written with defaults and comments on first run. An environment variable TRIALS_<NAME>
// (upper case, e.g. TRIALS_VSYNC=0) overrides the file, as the debug switches always did.
#include <filesystem>
#include <string>

namespace Settings
{
    void Load(const std::filesystem::path& userDir);
    std::string Get(const char* name, const char* def = "");
    int GetInt(const char* name, int def);
    bool GetBool(const char* name, bool def);
}
