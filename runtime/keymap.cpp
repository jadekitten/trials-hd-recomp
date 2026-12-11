// User-definable keyboard bindings.
//
// userdata/keys.ini holds one line per action: "name = key, key, ...". It is written with
// the defaults when missing and read again whenever it changes, so edits apply while the
// game runs. Key names are listed in the file's header; 0x41-style virtual-key codes work
// too. An empty value leaves the action unbound.
#include "keymap.h"
#include "kernel.h"
#include "vfs.h"
#include <windows.h>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace Keymap
{
    namespace
    {
        struct ActionInfo { const char* name; const char* defaults; const char* help; };
        const ActionInfo kActions[Count] = {
            { "throttle", "Up", "right trigger + left stick up (also moves up in menus)" },
            { "brake", "Down", "left trigger + left stick down (also moves down in menus)" },
            { "lean_back", "Left", "left stick left" },
            { "lean_forward", "Right", "left stick right" },
            { "a", "Space", "A: confirm" },
            { "b", "Backspace", "B: back; return to the last checkpoint" },
            { "x", "X", "X" },
            { "y", "Y", "Y: leaderboards in the track list" },
            { "start", "Enter", "Start: pause" },
            { "back", "Escape", "Back: restart the track" },
            { "left_bumper", "Q", "LB" },
            { "right_bumper", "E", "RB" },
            { "dpad_up", "W", "d-pad up" },
            { "dpad_down", "S", "d-pad down" },
            { "dpad_left", "A", "d-pad left" },
            { "dpad_right", "D", "d-pad right" },
            { "fullscreen", "F11", "window: toggle fullscreen (Alt+Enter always works too)" },
            { "achievements", "F9", "window: open or close the achievement list" },
            { "capture", "F12", "window: debug frame capture to userdata\\capture" },
            { "list_up", "Up, W", "achievement list: scroll up" },
            { "list_down", "Down, S", "achievement list: scroll down" },
            { "list_page_up", "PageUp", "achievement list: page up" },
            { "list_page_down", "PageDown", "achievement list: page down" },
            { "list_close", "Escape, Backspace", "achievement list: close" },
        };

        struct KeyName { const char* name; int vk; };
        const KeyName kNames[] = {
            { "Up", VK_UP }, { "Down", VK_DOWN }, { "Left", VK_LEFT }, { "Right", VK_RIGHT },
            { "Space", VK_SPACE }, { "Enter", VK_RETURN }, { "Escape", VK_ESCAPE }, { "Esc", VK_ESCAPE },
            { "Backspace", VK_BACK }, { "Tab", VK_TAB }, { "Shift", VK_SHIFT }, { "Ctrl", VK_CONTROL },
            { "Alt", VK_MENU }, { "CapsLock", VK_CAPITAL }, { "Home", VK_HOME }, { "End", VK_END },
            { "PageUp", VK_PRIOR }, { "PageDown", VK_NEXT }, { "Insert", VK_INSERT }, { "Delete", VK_DELETE },
            { "NumpadAdd", VK_ADD }, { "NumpadSubtract", VK_SUBTRACT }, { "NumpadMultiply", VK_MULTIPLY },
            { "NumpadDivide", VK_DIVIDE }, { "NumpadDecimal", VK_DECIMAL },
            { "Semicolon", VK_OEM_1 }, { "Equals", VK_OEM_PLUS }, { "Comma", VK_OEM_COMMA },
            { "Minus", VK_OEM_MINUS }, { "Period", VK_OEM_PERIOD }, { "Slash", VK_OEM_2 },
            { "Backquote", VK_OEM_3 }, { "LeftBracket", VK_OEM_4 }, { "Backslash", VK_OEM_5 },
            { "RightBracket", VK_OEM_6 }, { "Quote", VK_OEM_7 },
        };

        std::mutex g_lock;
        std::array<std::vector<int>, Count> g_keys;
        bool g_loaded = false;
        std::filesystem::file_time_type g_stamp{};
        ULONGLONG g_lastCheck = 0;

        std::string Lower(std::string s)
        {
            for (auto& c : s) c = char(std::tolower((unsigned char)c));
            return s;
        }

        std::string Trim(const std::string& s)
        {
            size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        }

        int ParseKey(const std::string& raw)
        {
            std::string k = Trim(raw), l = Lower(k);
            if (l.empty()) return 0;
            if (l.size() == 1 && std::isalnum((unsigned char)l[0])) return std::toupper((unsigned char)l[0]);
            if (l.size() > 2 && l[0] == '0' && l[1] == 'x')
            {
                int v = int(strtol(l.c_str() + 2, nullptr, 16));
                return v > 0 && v < 256 ? v : -1;
            }
            if (l[0] == 'f' && l.size() <= 3 && std::isdigit((unsigned char)l[1]))
            {
                int n = atoi(l.c_str() + 1);
                return n >= 1 && n <= 24 ? VK_F1 + n - 1 : -1;
            }
            if (l.rfind("numpad", 0) == 0 && l.size() == 7 && std::isdigit((unsigned char)l[6])) return VK_NUMPAD0 + (l[6] - '0');
            for (auto& n : kNames)
                if (Lower(n.name) == l) return n.vk;
            return -1;
        }

        std::wstring KeyLabel(int vk)
        {
            if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::wstring(1, wchar_t(vk));
            if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
            if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Numpad" + std::to_wstring(vk - VK_NUMPAD0);
            switch (vk)
            {
            case VK_UP: return L"↑";
            case VK_DOWN: return L"↓";
            case VK_LEFT: return L"←";
            case VK_RIGHT: return L"→";
            case VK_ESCAPE: return L"Esc";
            }
            for (auto& n : kNames)
                if (n.vk == vk) return std::wstring(n.name, n.name + strlen(n.name));
            wchar_t b[8];
            swprintf(b, 8, L"0x%02X", vk);
            return b;
        }

        std::filesystem::path File() { return Vfs::UserDir() / "keys.ini"; }

        void WriteDefaults(const std::filesystem::path& p)
        {
            std::ofstream f(p);
            if (!f) return;
            f << "# Trials HD keyboard bindings. The keyboard acts as controller 1 (merged with a pad\n"
                 "# if one is connected).\n"
                 "#\n"
                 "# One action per line:  name = key, key, ...   (an empty value unbinds it)\n"
                 "# Changes apply while the game runs. Delete this file to get the defaults back.\n"
                 "#\n"
                 "# Key names: A-Z, 0-9, F1-F24, Up, Down, Left, Right, Space, Enter, Escape,\n"
                 "# Backspace, Tab, Shift, Ctrl, Alt, CapsLock, Home, End, PageUp, PageDown, Insert,\n"
                 "# Delete, Numpad0-Numpad9, NumpadAdd, NumpadSubtract, NumpadMultiply, NumpadDivide,\n"
                 "# NumpadDecimal, Semicolon, Equals, Comma, Minus, Period, Slash, Backquote,\n"
                 "# LeftBracket, Backslash, RightBracket, Quote, or a virtual-key code such as 0x41.\n"
                 "# A key may be bound to several actions.\n\n";
            for (int i = 0; i < Count; i++)
            {
                if (i == Fullscreen) f << "\n";
                if (i == ListUp) f << "\n";
                f << "# " << kActions[i].help << "\n" << kActions[i].name << " = " << kActions[i].defaults << "\n";
            }
        }

        void SetDefaults()
        {
            for (int i = 0; i < Count; i++)
            {
                g_keys[i].clear();
                std::stringstream ss(kActions[i].defaults);
                std::string k;
                while (std::getline(ss, k, ','))
                    if (int vk = ParseKey(k); vk > 0) g_keys[i].push_back(vk);
            }
        }

        void Load(const std::filesystem::path& p)
        {
            SetDefaults();
            std::ifstream f(p);
            if (!f) return;
            std::string line;
            int lineNo = 0;
            while (std::getline(f, line))
            {
                lineNo++;
                line = Trim(line);
                if (line.empty() || line[0] == '#' || line[0] == ';') continue;
                size_t eq = line.find('=');
                if (eq == std::string::npos) { LOG("keys: line %d has no '=': %s\n", lineNo, line.c_str()); continue; }
                std::string name = Lower(Trim(line.substr(0, eq)));
                int a = -1;
                for (int i = 0; i < Count; i++)
                    if (name == kActions[i].name) a = i;
                if (a < 0) { LOG("keys: line %d: unknown action '%s'\n", lineNo, name.c_str()); continue; }
                std::vector<int> keys;
                std::stringstream ss(line.substr(eq + 1));
                std::string k;
                while (std::getline(ss, k, ','))
                {
                    int vk = ParseKey(k);
                    if (vk < 0) LOG("keys: line %d: unknown key '%s'\n", lineNo, Trim(k).c_str());
                    else if (vk > 0) keys.push_back(vk);
                }
                g_keys[a] = keys;
            }
            LOG("keys: loaded %ls\n", p.c_str());
        }

        // Loads on first use and again when the file changes (checked at most once a second).
        void Refresh()
        {
            ULONGLONG now = GetTickCount64();
            if (g_loaded && now - g_lastCheck < 1000) return;
            g_lastCheck = now;
            auto p = File();
            std::error_code ec;
            if (!std::filesystem::exists(p, ec))
            {
                if (!g_loaded) WriteDefaults(p);
                else return;
            }
            auto stamp = std::filesystem::last_write_time(p, ec);
            if (g_loaded && !ec && stamp == g_stamp) return;
            g_stamp = stamp;
            Load(p);
            g_loaded = true;
        }
    }

    std::vector<int> Keys(Action a)
    {
        std::lock_guard<std::mutex> l(g_lock);
        Refresh();
        return g_keys[a];
    }

    bool Down(Action a, bool (*keyDown)(int vk))
    {
        for (int vk : Keys(a))
            if (keyDown(vk)) return true;
        return false;
    }

    bool Is(Action a, int vk)
    {
        for (int k : Keys(a))
            if (k == vk) return true;
        return false;
    }

    std::vector<int> AllKeys()
    {
        std::lock_guard<std::mutex> l(g_lock);
        Refresh();
        std::vector<int> all;
        for (auto& k : g_keys) all.insert(all.end(), k.begin(), k.end());
        return all;
    }

    std::wstring Names(Action a)
    {
        std::wstring s;
        for (int vk : Keys(a)) s += (s.empty() ? L"" : L" / ") + KeyLabel(vk);
        return s.empty() ? L"(unbound)" : s;
    }
}
