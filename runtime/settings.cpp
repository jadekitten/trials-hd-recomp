// userdata/settings.ini (see settings.h).
#include "settings.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

void LogF(const char* fmt, ...);

namespace
{
    std::map<std::string, std::string> g_values;
    std::mutex g_lock;

    const char* kDefaultFile =
        "# Trials HD settings. Edit while the game is closed. Delete this file to restore the\n"
        "# defaults. Key bindings are in keys.ini, next to this file.\n"
        "\n"
        "# Folder with the unpacked game (the one holding default.xex). Empty: the folder given\n"
        "# on the command line, else a folder named \"game\" next to Trials.exe or one level up.\n"
        "game_path =\n"
        "\n"
        "# Start in borderless fullscreen (Alt+Enter or F11 toggles it while playing).\n"
        "fullscreen = 0\n"
        "\n"
        "# Window size when not fullscreen. The game renders at the Xbox 360's 1280x720 and is\n"
        "# scaled to fit.\n"
        "window_width = 1280\n"
        "window_height = 720\n"
        "\n"
        "# 1: wait for the display's refresh (no tearing). 0: present immediately.\n"
        "vsync = 1\n"
        "\n"
        "# Sound output: part of the device name as Windows shows it (e.g. Headphones), or\n"
        "# empty for the default device. trials.log lists the device names.\n"
        "audio_device =\n"
        "\n"
        "# Master volume, 0-100.\n"
        "volume = 100\n"
        "\n"
        "# 1: no sound at all.\n"
        "mute = 0\n"
        "\n"
        "# 1: play a sound when an achievement unlocks.\n"
        "achievement_sound = 1\n";

    std::string Trim(const std::string& s)
    {
        size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    }
}

namespace Settings
{
    void Load(const std::filesystem::path& userDir)
    {
        auto path = userDir / "settings.ini";
        if (!std::filesystem::exists(path))
        {
            std::ofstream out(path);
            out << kDefaultFile;
        }
        std::ifstream in(path);
        std::string line;
        std::unique_lock lock(g_lock);
        while (std::getline(in, line))
        {
            size_t hash = line.find('#');
            if (hash != std::string::npos) line.resize(hash);
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = Trim(line.substr(0, eq)), value = Trim(line.substr(eq + 1));
            for (char& c : key) c = char(tolower((unsigned char)c));
            if (!key.empty()) g_values[key] = value;
        }
        in.close();
        // Add any setting the file lacks (an older or hand-written file), with its comment.
        std::string missing, comment;
        std::istringstream defaults(kDefaultFile);
        while (std::getline(defaults, line))
        {
            if (line.empty()) { comment.clear(); continue; }
            if (line[0] == '#') { comment += line + "\n"; continue; }
            std::string key = Trim(line.substr(0, line.find('=')));
            if (!g_values.count(key)) missing += "\n" + comment + line + "\n";
            comment.clear();
        }
        if (!missing.empty() && missing.find("# Trials HD settings") == std::string::npos)
        {
            std::ofstream out(path, std::ios::app);
            out << missing;
        }
        LogF("settings: %zu values from %s\n", g_values.size(), path.string().c_str());
    }

    std::string Get(const char* name, const char* def)
    {
        std::string env = "TRIALS_";
        for (const char* p = name; *p; p++) env += char(toupper((unsigned char)*p));
        if (const char* v = getenv(env.c_str())) return v;
        std::lock_guard lock(g_lock);
        auto it = g_values.find(name);
        return it == g_values.end() || it->second.empty() ? def : it->second;
    }

    int GetInt(const char* name, int def)
    {
        std::string v = Get(name, "");
        return v.empty() ? def : atoi(v.c_str());
    }

    bool GetBool(const char* name, bool def)
    {
        std::string v = Get(name, "");
        if (v.empty()) return def;
        // A set environment switch with no number (TRIALS_MUTE=yes) counts as on.
        return !(v == "0" || v == "false" || v == "off" || v == "no");
    }
}
