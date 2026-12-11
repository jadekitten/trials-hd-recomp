// XAM: users/profiles, input, notifications, content (saves), system UI.
#include "kernel.h"
#include "loader.h"
#include "vfs.h"
#include "dlc.h"
#include "achievements.h"
#include "keymap.h"
#include <functional>
#include <atomic>
#include <deque>
#include <mutex>
#include <fstream>
#include <vector>
#include <windows.h>
#include <xinput.h>

namespace fs = std::filesystem;
using namespace Kernel;

constexpr uint64_t kXuid = 0xB13EBABEBABEBABEull;
constexpr const char* kGamertag = "Player";
constexpr uint32_t ERROR_INSUFFICIENT_BUFFER_ = 122;
constexpr uint32_t ERROR_CANCELLED_ = 1223;
constexpr uint32_t ERROR_EMPTY_ = 4306;
constexpr uint32_t ERROR_PATH_NOT_FOUND_ = 3;
constexpr uint32_t ERROR_ALREADY_EXISTS_ = 183;

// Async XAM calls: complete the XOVERLAPPED immediately and report pending.
static uint32_t Finish(uint32_t overlapped, uint32_t result, uint32_t length = 0)
{
    if (!overlapped) return result;
    CompleteOverlapped(overlapped, result, length);
    return ERROR_IO_PENDING;
}

// ---------------------------------------------------------------------------
// Memory
// ---------------------------------------------------------------------------
GUEST_EXPORT(XamAlloc)
{
    uint32_t size = ARG(1), pOut = ARG(2);
    uint32_t p = Memory::AllocVirtual(size);
    if (pOut) Store32(pOut, p);
    RETURN(p ? ERROR_SUCCESS : 8 /*ERROR_NOT_ENOUGH_MEMORY*/);
}

GUEST_EXPORT(XamFree) { Memory::FreeVirtual(ARG(0)); RETURN(ERROR_SUCCESS); }

// ---------------------------------------------------------------------------
// System info
// ---------------------------------------------------------------------------
GUEST_EXPORT(XGetLanguage) { RETURN(1); }          // English
GUEST_EXPORT(XGetAVPack) { RETURN(6); }            // HDMI
GUEST_EXPORT(XGetGameRegion) { RETURN(0xFFFF); }
GUEST_EXPORT(XamGetSystemVersion) { RETURN(0x20446700); }

void WriteVideoMode(uint32_t p);   // video.cpp
GUEST_EXPORT(XGetVideoMode) { WriteVideoMode(ARG(0)); RETURN(0); }

GUEST_EXPORT(XamGetExecutionId)
{
    uint32_t info = Loader::XexHeaderField(Loader::XexHeader(), 0x00040006);
    if (ARG(0)) Store32(ARG(0), info);
    RETURN(info ? STATUS_SUCCESS : STATUS_NOT_FOUND);
}

GUEST_EXPORT(XamLoaderLaunchTitle) { LOG("XamLoaderLaunchTitle: exiting\n"); ExitProcess(0); }
GUEST_EXPORT(XamLoaderTerminateTitle) { LOG("XamLoaderTerminateTitle: exiting\n"); ExitProcess(0); }

// ---------------------------------------------------------------------------
// Offline warning
// ---------------------------------------------------------------------------
// sub_820F0568 returns the game's online-state object, whose byte 8 is set while
// not connected to Xbox LIVE; about 40 places read it. One of them (returning to
// 0x8263BB08, in the bike selection screen) opens the "Offline warning" dialog
// before every track. That caller alone gets a copy with the flag clear, so the
// dialog is skipped and the rest of the game still knows it is offline.
extern "C" PPC_FUNC(__imp__sub_820F0568);
PPC_FUNC(sub_820F0568)
{
    uint32_t lr = uint32_t(ctx.lr);
    __imp__sub_820F0568(ctx, base);
    static const bool keepWarning = getenv("TRIALS_OFFLINE_WARNING") != nullptr;
    if (lr != 0x8263BB08 || !ctx.r3.u32 || keepWarning) return;
    static const uint32_t copy = Memory::AllocKernel(16);
    memcpy(GuestPtr<uint8_t>(copy), GuestPtr<uint8_t>(ctx.r3.u32), 12);
    Store8(copy + 8, 0);
    ctx.r3.u64 = copy;
}

// ---------------------------------------------------------------------------
// Testing: TRIALS_UNLOCK_ALL=1 opens every track without earning it. Before starting a
// track the game asks the progress record (game object + 108) two questions:
// sub_825E5A78(progress, track, -1), is the track unlocked, and sub_825E5AF8(progress,
// difficulty), is the difficulty unlocked; either answering 0 gives "Track locked". The
// switch makes both answer yes, and lets every bike be picked. Nothing is written to the
// progress data. (The list still labels such tracks "Locked".)
// ---------------------------------------------------------------------------
static bool UnlockAll() { static const bool on = getenv("TRIALS_UNLOCK_ALL") != nullptr; return on; }
extern "C" PPC_FUNC(__imp__sub_825E5A78);
PPC_FUNC(sub_825E5A78)
{
    __imp__sub_825E5A78(ctx, base);
    if (UnlockAll()) ctx.r3.u64 = 1;
}
extern "C" PPC_FUNC(__imp__sub_825E5AF8);
PPC_FUNC(sub_825E5AF8)
{
    __imp__sub_825E5AF8(ctx, base);
    if (UnlockAll()) ctx.r3.u64 = 1;
}
// The bike screen's "is this bike locked" method (bit <bike> of progress word +76): no bike is.
// sub_8263A490 says whether a bike is barred from the track's class; the switch bars none,
// so automated runs can start any track with whatever bike is highlighted.
extern "C" PPC_FUNC(__imp__sub_8263A490);
PPC_FUNC(sub_8263A490)
{
    __imp__sub_8263A490(ctx, base);
    if (UnlockAll()) ctx.r3.u64 = 0;
}
extern "C" PPC_FUNC(__imp__sub_8263A858);
PPC_FUNC(sub_8263A858)
{
    __imp__sub_8263A858(ctx, base);
    if (UnlockAll()) ctx.r3.u64 = 0;
}

// ---------------------------------------------------------------------------
// Users
// ---------------------------------------------------------------------------
GUEST_EXPORT(XamUserGetSigninState) { RETURN(ARG(0) == 0 ? 1 : 0); }   // signed in locally

GUEST_EXPORT(XamUserGetSigninInfo)
{
    uint32_t user = ARG(0), info = ARG(2);
    memset(GuestPtr(info), 0, 0x28);
    if (user != 0) RETURN(1525 /*ERROR_NO_SUCH_USER*/);
    Store64(info + 0x00, kXuid);
    Store32(info + 0x08, 0);
    Store32(info + 0x0C, 1);
    memcpy(GuestPtr(info + 0x18), kGamertag, strlen(kGamertag));
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamUserGetXUID)
{
    if (ARG(0) != 0) RETURN(1525);
    if (ARG(2)) Store64(ARG(2), kXuid);
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamUserCheckPrivilege)
{
    if (ARG(2)) Store32(ARG(2), 1);
    RETURN(ERROR_SUCCESS);
}

// Profile settings. X_USER_PROFILE_SETTING (0x28): source (0 no value, 1 default, 2 title),
// user index at 0x08, setting id at 0x10, X_USER_DATA at 0x18 (type byte; value or
// cbData/pbData at 0x20/0x24). The id holds the type (bits 28-31) and maximum size (16-27).
// Written settings persist in userdata/profile/<title>_<id>.bin: the type byte, then the
// 8-byte value or the binary/string bytes. Trials keeps its progress in the three
// title-specific binary settings (63E83FFF/FE/FD).
namespace
{
    fs::path ProfileFile(uint32_t titleId, uint32_t id)
    {
        char name[32];
        snprintf(name, sizeof(name), "%08X_%08X.bin", titleId, id);
        return Vfs::UserDir() / "profile" / name;
    }
    std::mutex g_profileLock;
}

// XamUserReadProfileSettings(titleId, userIndex, xuidCount, xuids, settingCount,
//   settingIds, pcbResults, results, overlapped)
GUEST_EXPORT(XamUserReadProfileSettings)
{
    uint32_t titleId = ARG(0), settingCount = ARG(4), settingIds = ARG(5), pcb = ARG(6), results = ARG(7), ov = ARG(8);
    uint32_t xuidCount = (std::max)(ARG(2), 1u);
    uint32_t total = settingCount * xuidCount;
    std::lock_guard lock(g_profileLock);
    std::vector<std::vector<uint8_t>> stored(total);
    uint32_t need = 8 + total * 0x28;
    for (uint32_t i = 0; i < total; i++)
    {
        uint32_t id = Load32(settingIds + (i % settingCount) * 4);
        std::ifstream f(ProfileFile(titleId, id), std::ios::binary);
        if (f) stored[i].assign(std::istreambuf_iterator<char>(f), {});
        uint8_t type = stored[i].empty() ? 0 : stored[i][0];
        if (type == 4 || type == 6) need += (uint32_t(stored[i].size() - 1) + 7) & ~7u;
    }
    if (!results || Load32(pcb) < need)
    {
        Store32(pcb, need);
        RETURN(ERROR_INSUFFICIENT_BUFFER_);
    }
    memset(GuestPtr(results), 0, need);
    Store32(results + 0, total);
    Store32(results + 4, results + 8);
    uint32_t extra = results + 8 + total * 0x28;
    for (uint32_t i = 0; i < total; i++)
    {
        uint32_t s = results + 8 + i * 0x28;
        uint32_t id = Load32(settingIds + (i % settingCount) * 4);
        Store32(s + 0x08, ARG(1));                        // user index
        Store32(s + 0x10, id);
        auto& v = stored[i];
        if (v.empty()) continue;                          // no value: the game uses its defaults
        Store32(s + 0x00, 2);                             // XSOURCE_TITLE
        uint8_t type = v[0];
        *GuestPtr<uint8_t>(s + 0x18) = type;
        if (type == 4 || type == 6)
        {
            uint32_t n = uint32_t(v.size() - 1);
            memcpy(GuestPtr(extra), v.data() + 1, n);
            Store32(s + 0x20, n);
            Store32(s + 0x24, extra);
            extra += (n + 7) & ~7u;
        }
        else if (v.size() >= 9)
            memcpy(GuestPtr(s + 0x20), v.data() + 1, 8);
    }
    RETURN(Finish(ov, ERROR_SUCCESS));
}

// XamUserWriteProfileSettings(titleId, userIndex, settingCount, settings, overlapped)
GUEST_EXPORT(XamUserWriteProfileSettings)
{
    uint32_t titleId = ARG(0), count = ARG(2), settings = ARG(3);
    std::lock_guard lock(g_profileLock);
    std::error_code ec;
    fs::create_directories(Vfs::UserDir() / "profile", ec);
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t s = settings + i * 0x28;
        uint32_t id = Load32(s + 0x10);
        uint8_t type = *GuestPtr<uint8_t>(s + 0x18);
        if (!type) type = uint8_t(id >> 28);              // titles may leave it to the id
        std::vector<uint8_t> v{ type };
        if (type == 4 || type == 6)
        {
            uint32_t n = (std::min)(Load32(s + 0x20), 0x10000u), p = Load32(s + 0x24);
            if (p && n) v.insert(v.end(), GuestPtr<uint8_t>(p), GuestPtr<uint8_t>(p) + n);
        }
        else
            v.insert(v.end(), GuestPtr<uint8_t>(s + 0x20), GuestPtr<uint8_t>(s + 0x20) + 8);
        // Write to a temporary file first so a crash never leaves a half-written setting.
        fs::path f = ProfileFile(titleId, id), tmp = f.string() + ".tmp";
        std::ofstream(tmp, std::ios::binary).write((const char*)v.data(), std::streamsize(v.size()));
        fs::rename(tmp, f, ec);
        LOG("XamUserWriteProfileSettings: %08X type %u, %zu bytes\n", id, type, v.size() - 1);
        if (getenv("TRIALS_PROFILE_LOG"))
        {
            char hex[0x28 * 3 + 1];
            for (int k = 0; k < 0x28; k++) snprintf(hex + k * 3, 4, "%02X ", *GuestPtr<uint8_t>(s + k));
            LOG("  args %08X %08X %08X %08X %08X raw %s\n", ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), hex);
        }
    }
    RETURN(Finish(ARG(4), ERROR_SUCCESS));
}

// ---------------------------------------------------------------------------
// Input: host XInput controllers, plus the keyboard as controller 0 (merged with the
// first pad). Keys come from userdata/keys.ini (runtime/keymap.cpp); by default Up =
// throttle, Down = brake, Left/Right = lean, Space = A, Backspace = B, X = X, Y = Y,
// Enter = Start, Escape = Back, Q/E = bumpers, W/A/S/D = d-pad.
// ---------------------------------------------------------------------------
namespace Window { bool Active(); bool KeyDown(int vk); }

static bool KeyboardKey(int vk)
{
    // Keys come from the game window's messages; headless, from the global key state.
    return Window::Active() ? Window::KeyDown(vk) : (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static bool KeyboardPad(XINPUT_STATE& s)
{
    using namespace Keymap;
    auto down = [](Action a) { return Keymap::Down(a, KeyboardKey); };
    memset(&s, 0, sizeof(s));
    // Throttle/brake also push the left stick, which moves through menus.
    if (down(Throttle)) { s.Gamepad.bRightTrigger = 255; s.Gamepad.sThumbLY = 32767; }
    if (down(Brake)) { s.Gamepad.bLeftTrigger = 255; s.Gamepad.sThumbLY = -32767; }
    if (down(LeanBack)) s.Gamepad.sThumbLX = -32767;
    if (down(LeanForward)) s.Gamepad.sThumbLX = 32767;
    static const struct { Action a; WORD button; } kButtons[] = {
        { ButtonA, XINPUT_GAMEPAD_A }, { ButtonB, XINPUT_GAMEPAD_B }, { ButtonX, XINPUT_GAMEPAD_X },
        { ButtonY, XINPUT_GAMEPAD_Y }, { Start, XINPUT_GAMEPAD_START }, { Back, XINPUT_GAMEPAD_BACK },
        { LeftBumper, XINPUT_GAMEPAD_LEFT_SHOULDER }, { RightBumper, XINPUT_GAMEPAD_RIGHT_SHOULDER },
        { DpadUp, XINPUT_GAMEPAD_DPAD_UP }, { DpadDown, XINPUT_GAMEPAD_DPAD_DOWN },
        { DpadLeft, XINPUT_GAMEPAD_DPAD_LEFT }, { DpadRight, XINPUT_GAMEPAD_DPAD_RIGHT },
    };
    for (auto& b : kButtons)
        if (down(b.a)) s.Gamepad.wButtons |= b.button;
    static DWORD packet = 0;
    s.dwPacketNumber = ++packet;
    return true;
}

bool PadScriptActive();          // sound_debug.cpp
uint16_t PadScriptState(uint8_t& lt, uint8_t& rt, int16_t& lx, int16_t& ly);

static bool PadLog() { static const bool on = getenv("TRIALS_PAD_LOG") != nullptr; return on; }
static bool GetPadRaw(uint32_t user, XINPUT_STATE& s);
bool RideScriptPad(uint8_t& rightTrigger, uint8_t& leftTrigger, int16_t& lx, int16_t& ly, uint16_t& buttons);   // sound_debug.cpp

// Controller state for XamInputGetState: GetPadRaw plus the TRIALS_RIDE script on controller 0.
static bool GetPad(uint32_t user, XINPUT_STATE& s)
{
    if (!GetPadRaw(user, s)) return false;
    uint8_t rt, lt;
    int16_t lx, ly;
    uint16_t buttons;
    if (user == 0 && RideScriptPad(rt, lt, lx, ly, buttons))
    {
        if (rt) s.Gamepad.bRightTrigger = rt;
        if (lt) s.Gamepad.bLeftTrigger = lt;
        if (lx) s.Gamepad.sThumbLX = lx;
        if (ly) s.Gamepad.sThumbLY = ly;
        s.Gamepad.wButtons |= buttons;
    }
    return true;
}

// Controller state for menu keystrokes: GetPadRaw plus only the buttons of the TRIALS_RIDE
// script (its held throttle and lean would otherwise navigate the menus).
static bool GetPadKeys(uint32_t user, XINPUT_STATE& s)
{
    if (!GetPadRaw(user, s)) return false;
    uint8_t rt, lt;
    int16_t lx, ly;
    uint16_t buttons;
    if (user == 0 && RideScriptPad(rt, lt, lx, ly, buttons)) s.Gamepad.wButtons |= buttons;
    return true;
}

static bool GetPadRaw(uint32_t user, XINPUT_STATE& s)
{
    // TRIALS_PADSCRIPT: controller 0 plays the script and ignores the real keyboard/pad.
    if (user == 0 && PadScriptActive())
    {
        memset(&s, 0, sizeof(s));
        static DWORD packet = 0x20000000;
        s.dwPacketNumber = ++packet;
        s.Gamepad.wButtons = PadScriptState(s.Gamepad.bLeftTrigger, s.Gamepad.bRightTrigger, s.Gamepad.sThumbLX, s.Gamepad.sThumbLY);
        return true;
    }
    // While the overlay's achievement list is open the game sees nothing pressed.
    if (Overlay::CapturesInput())
    {
        memset(&s, 0, sizeof(s));
        static DWORD packet = 0x40000000;
        s.dwPacketNumber = ++packet;
        if (user == 0) return true;
        bool connected = user < 4 && XInputGetState(user, &s) == ERROR_SUCCESS;
        memset(&s.Gamepad, 0, sizeof(s.Gamepad));
        return connected;
    }
    // Controller 0 is the first XInput pad merged with the keyboard.
    bool pad = user < 4 && XInputGetState(user, &s) == ERROR_SUCCESS;
    if (user != 0) return pad;
    XINPUT_STATE k;
    KeyboardPad(k);
    if (!pad) { s = k; return true; }
    auto& g = s.Gamepad;
    g.wButtons |= k.Gamepad.wButtons;
    g.bLeftTrigger = (std::max)(g.bLeftTrigger, k.Gamepad.bLeftTrigger);
    g.bRightTrigger = (std::max)(g.bRightTrigger, k.Gamepad.bRightTrigger);
    if (k.Gamepad.sThumbLX) g.sThumbLX = k.Gamepad.sThumbLX;
    if (k.Gamepad.sThumbLY) g.sThumbLY = k.Gamepad.sThumbLY;
    static bool logged = false;
    if (!logged) { logged = true; LOG("input: XInput controller 0 connected; keyboard merged into it\n"); }
    return true;
}

GUEST_EXPORT(XamInputGetCapabilities)
{
    uint32_t user = ARG(0), caps = ARG(2);
    static uint32_t seenUsers = 0;
    uint32_t bit = user < 31 ? 1u << user : 0x80000000u;
    if (!(seenUsers & bit))
    {
        seenUsers |= bit;
        LOG("XamInputGetCapabilities: first call for user %08X (flags %08X)\n", user, ARG(1));
    }
    XINPUT_STATE s;
    if (!GetPadRaw(user, s)) RETURN(ERROR_DEVICE_NOT_CONNECTED);
    memset(GuestPtr(caps), 0, 0x14);
    Store8(caps + 0, 1);          // XINPUT_DEVTYPE_GAMEPAD
    Store8(caps + 1, 1);          // XINPUT_DEVSUBTYPE_GAMEPAD
    Store16(caps + 4, 0xFFFF);    // all buttons
    Store8(caps + 6, 0xFF); Store8(caps + 7, 0xFF);
    Store16(caps + 8, 0xFFC0); Store16(caps + 10, 0xFFC0); Store16(caps + 12, 0xFFC0); Store16(caps + 14, 0xFFC0);
    Store16(caps + 16, 0xFFFF); Store16(caps + 18, 0xFFFF);
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamInputGetState)
{
    uint32_t user = ARG(0), state = ARG(2);
    static uint32_t seenUsers = 0;
    uint32_t bit = user < 31 ? 1u << user : 0x80000000u;
    if (!(seenUsers & bit))
    {
        seenUsers |= bit;
        LOG("XamInputGetState: first call for user %08X (flags %08X)\n", user, ARG(1));
    }
    XINPUT_STATE s;
    if (!GetPad(user, s)) RETURN(ERROR_DEVICE_NOT_CONNECTED);
    if (PadLog())   // TRIALS_PAD_LOG=1: log each change of the state the title reads
    {
        static XINPUT_GAMEPAD last[4] = {};
        if (user < 4 && memcmp(&last[user], &s.Gamepad, sizeof(s.Gamepad)))
        {
            last[user] = s.Gamepad;
            LOG("pad %u: buttons %04X LT %u RT %u LX %d LY %d RX %d RY %d (from %08X)\n", user, s.Gamepad.wButtons,
                s.Gamepad.bLeftTrigger, s.Gamepad.bRightTrigger, s.Gamepad.sThumbLX, s.Gamepad.sThumbLY,
                s.Gamepad.sThumbRX, s.Gamepad.sThumbRY, uint32_t(ctx.lr));
        }
    }
    Store32(state + 0, s.dwPacketNumber);
    Store16(state + 4, s.Gamepad.wButtons);
    Store8(state + 6, s.Gamepad.bLeftTrigger);
    Store8(state + 7, s.Gamepad.bRightTrigger);
    Store16(state + 8, uint16_t(s.Gamepad.sThumbLX));
    Store16(state + 10, uint16_t(s.Gamepad.sThumbLY));
    Store16(state + 12, uint16_t(s.Gamepad.sThumbRX));
    Store16(state + 14, uint16_t(s.Gamepad.sThumbRY));
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamInputSetState)
{
    uint32_t user = ARG(0), vib = ARG(2);
    XINPUT_VIBRATION v{ Load16(vib), Load16(vib + 2) };
    if (user < 4) XInputSetState(user, &v);
    RETURN(ERROR_SUCCESS);
}

// Keystrokes (used by XUI menus): pad state changes turned into VK_PAD_* key events, with
// auto-repeat for held buttons and stick directions.
namespace
{
    struct KeystrokeSource
    {
        uint32_t held = 0;                       // bit per entry of kPadKeys
        std::chrono::steady_clock::time_point repeatAt[32];
    };
    KeystrokeSource g_keystrokes[4];
    std::mutex g_keystrokeLock;

    struct PadKey { uint16_t vk; uint16_t button; int axis; };   // axis: 0 none, else stick/trigger test
    const PadKey kPadKeys[] = {
        { 0x5800, XINPUT_GAMEPAD_A, 0 }, { 0x5801, XINPUT_GAMEPAD_B, 0 }, { 0x5802, XINPUT_GAMEPAD_X, 0 },
        { 0x5803, XINPUT_GAMEPAD_Y, 0 }, { 0x5804, XINPUT_GAMEPAD_RIGHT_SHOULDER, 0 },
        { 0x5805, XINPUT_GAMEPAD_LEFT_SHOULDER, 0 }, { 0x5806, 0, 1 }, { 0x5807, 0, 2 },
        { 0x5810, XINPUT_GAMEPAD_DPAD_UP, 0 }, { 0x5811, XINPUT_GAMEPAD_DPAD_DOWN, 0 },
        { 0x5812, XINPUT_GAMEPAD_DPAD_LEFT, 0 }, { 0x5813, XINPUT_GAMEPAD_DPAD_RIGHT, 0 },
        { 0x5814, XINPUT_GAMEPAD_START, 0 }, { 0x5815, XINPUT_GAMEPAD_BACK, 0 },
        { 0x5816, XINPUT_GAMEPAD_LEFT_THUMB, 0 }, { 0x5817, XINPUT_GAMEPAD_RIGHT_THUMB, 0 },
        { 0x5820, 0, 3 }, { 0x5821, 0, 4 }, { 0x5822, 0, 5 }, { 0x5823, 0, 6 },
    };

    bool KeyActive(const PadKey& k, const XINPUT_GAMEPAD& g)
    {
        switch (k.axis)
        {
        case 1: return g.bLeftTrigger > 30;
        case 2: return g.bRightTrigger > 30;
        case 3: return g.sThumbLY > 16384;
        case 4: return g.sThumbLY < -16384;
        case 5: return g.sThumbLX > 16384;
        case 6: return g.sThumbLX < -16384;
        default: return (g.wButtons & k.button) != 0;
        }
    }

    // Next key event for `user`, or false.
    bool NextKeystroke(uint32_t user, uint16_t& vk, uint16_t& flags)
    {
        XINPUT_STATE s;
        if (!GetPadKeys(user, s)) return false;
        auto now = std::chrono::steady_clock::now();
        auto& src = g_keystrokes[user];
        for (uint32_t i = 0; i < std::size(kPadKeys); i++)
        {
            bool active = KeyActive(kPadKeys[i], s.Gamepad), was = (src.held >> i) & 1;
            if (active == was)
            {
                if (active && now >= src.repeatAt[i])
                {
                    src.repeatAt[i] = now + std::chrono::milliseconds(110);
                    vk = kPadKeys[i].vk;
                    flags = 1 | 4;   // KEYDOWN | REPEAT
                    return true;
                }
                continue;
            }
            src.held ^= 1u << i;
            src.repeatAt[i] = now + std::chrono::milliseconds(450);
            vk = kPadKeys[i].vk;
            flags = active ? 1 : 2;  // KEYDOWN or KEYUP
            return true;
        }
        return false;
    }
}

GUEST_EXPORT(XamInputGetKeystrokeEx)
{
    // (DWORD* userIndex (in: user or XUSER_INDEX_ANY, out: user), flags, XINPUT_KEYSTROKE*)
    uint32_t pUser = ARG(0), out = ARG(2);
    uint32_t want = pUser ? Load32(pUser) : 0xFF;
    static bool logged = false;
    if (!logged) { logged = true; LOG("XamInputGetKeystrokeEx: first call (user %08X, flags %08X)\n", want, ARG(1)); }
    std::lock_guard lock(g_keystrokeLock);
    bool any = false;
    for (uint32_t user = 0; user < 4; user++)
    {
        if (want != 0xFF && want != user) continue;
        XINPUT_STATE s;
        if (!GetPadKeys(user, s)) continue;
        any = true;
        uint16_t vk, flags;
        if (!NextKeystroke(user, vk, flags)) continue;
        static uint32_t logged = 0;
        if (logged++ < 20 || PadLog())
            LOG("XamInputGetKeystrokeEx: user %u key %04X flags %X (args %08X %08X %08X)\n", user, vk, flags, ARG(0),
                ARG(1), ARG(2));
        Store16(out + 0, vk);
        Store16(out + 2, 0);
        Store16(out + 4, flags);
        Store8(out + 6, uint8_t(user));
        Store8(out + 7, 0);
        if (pUser) Store32(pUser, user);
        RETURN(ERROR_SUCCESS);
    }
    RETURN(any ? ERROR_EMPTY_ : ERROR_DEVICE_NOT_CONNECTED);
}

// ---------------------------------------------------------------------------
// Notifications
// ---------------------------------------------------------------------------
namespace
{
    struct Listener
    {
        uint64_t mask = 0;
        std::deque<std::pair<uint32_t, uint32_t>> queue;
    };
    std::mutex g_notifyLock;
    std::vector<std::shared_ptr<Listener>> g_listeners;

    void Broadcast(uint32_t id, uint32_t param)
    {
        std::lock_guard lock(g_notifyLock);
        for (auto& l : g_listeners) l->queue.emplace_back(id, param);
    }
}

void XamBroadcastNotification(uint32_t id, uint32_t param) { Broadcast(id, param); }

GUEST_EXPORT(XamNotifyCreateListener)
{
    auto l = std::make_shared<Listener>();
    l->mask = ARG64(0);
    // Initial state the game expects to observe.
    l->queue.emplace_back(0x0000000A, 1);     // XN_SYS_SIGNINCHANGED (user 0)
    l->queue.emplace_back(0x00000012, 0);     // XN_SYS_INPUTDEVICESCHANGED
    l->queue.emplace_back(0x0000000B, 0);     // XN_SYS_STORAGEDEVICESCHANGED
    {
        std::lock_guard lock(g_notifyLock);
        g_listeners.push_back(l);
    }
    auto obj = std::make_shared<Object>();
    obj->data = l;
    uint32_t ev;
    // Listener handles are waitable: signaled while notifications are queued.
    obj->kind = ObjectKind::Dispatcher;
    obj->guestObject = Memory::AllocKernel(0x10);
    InitDispatcher(obj->guestObject, kNotificationEvent, 1);
    (void)ev;
    RETURN(CreateHandle(obj));
}

// The game's award function: sub_8262D870(manager, user, achievement id, force). The
// manager is *(game + 124), game = *(8276A3FC); it remembers awarded ids in a bit mask and
// queues them for XUserWriteAchievements. Logged here; TRIALS_ACHIEVEMENT_TEST=<id> makes
// the game award <id> through it about 25 s after start (to test the whole path).
extern "C" PPC_FUNC(__imp__sub_8262D870);
PPC_FUNC(sub_8262D870)
{
    LOG("achievements: game awards %u (user %u%s)\n", ctx.r5.u32, ctx.r4.u32, ctx.r6.u32 & 0xFF ? ", forced" : "");
    __imp__sub_8262D870(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_8262DBE0);
extern "C" PPC_FUNC(__imp__sub_8262DEB8);
PPC_FUNC(sub_8262DBE0)
{
    uint32_t m = ctx.r3.u32, arg = ctx.r4.u32;
    static int n = 0;
    bool log = getenv("TRIALS_ACH_LOG") && n < 400 && (Load32(m + 556) || Load32(m) || n < 5);
    if (log) { n++; LOG("ach update(%u): state %u ov %u count %u dirty %u 548=%u 564=%u 588=%u 592=%u\n", arg, Load32(m), Load32(m + 4),
        Load32(m + 556), Load8(m + 580), Load32(m + 548), Load32(m + 564), Load32(m + 588), Load32(m + 592)); }
    __imp__sub_8262DBE0(ctx, base);
}

static void AchievementTest(PPCContext& ctx, uint8_t* base)
{
    static const char* env = getenv("TRIALS_ACHIEVEMENT_TEST");
    static const uint64_t start = GetTickCount64();
    static bool done = false;
    if (!env || done || GetTickCount64() - start < 25000) return;
    uint32_t game = Load32(0x8276A3FC), mgr = game ? Load32(game + 124) : 0;
    if (!mgr) return;
    done = true;
    for (const char* p = env; *p;)
    {
        uint32_t id = uint32_t(strtoul(p, (char**)&p, 10));
        PPCContext saved = ctx;
        ctx.r3.u64 = mgr; ctx.r4.u64 = 0; ctx.r5.u64 = id; ctx.r6.u64 = 0;
        sub_8262D870(ctx, base);
        ctx = saved;
        // Send now, as the game does when it saves progress (sub_8262DEB8 sets the
        // manager's "write pending awards" flag).
        ctx.r3.u64 = mgr;
        __imp__sub_8262DEB8(ctx, base);
        ctx = saved;
        while (*p == ',' || *p == ' ') p++;
    }
}

GUEST_EXPORT(XNotifyGetNext)
{
    AchievementTest(ctx, base);
    uint32_t h = ARG(0), matchId = ARG(1), pId = ARG(2), pParam = ARG(3);
    auto obj = GetKernelObject(h);
    if (!obj || !obj->data) RETURN(0);
    auto l = std::static_pointer_cast<Listener>(obj->data);
    std::lock_guard lock(g_notifyLock);
    for (auto it = l->queue.begin(); it != l->queue.end(); ++it)
    {
        if (matchId && it->first != matchId) continue;
        LOG("XNotifyGetNext: %08X (param %08X)\n", it->first, it->second);
        if (pId) Store32(pId, it->first);
        if (pParam) Store32(pParam, it->second);
        l->queue.erase(it);
        if (l->queue.empty()) Store32(obj->guestObject + 4, 0);
        RETURN(1);
    }
    RETURN(0);
}

// ---------------------------------------------------------------------------
// System UI (no UI is shown; results are what a user dismissing it would give)
// ---------------------------------------------------------------------------
GUEST_EXPORT(XamShowSigninUI)
{
    Broadcast(0x00000009, 1);   // XN_SYS_UI shown
    Broadcast(0x0000000A, 1);   // signed in
    Broadcast(0x00000009, 0);   // XN_SYS_UI hidden
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamShowMessageBoxUI)
{
    // (user, title, text, buttonCount, buttons, focus, flags, pResult, overlapped)
    std::string text = Utf16ToUtf8(ReadGuestWString(ARG(2)));
    LOG("XamShowMessageBoxUI: %s\n", text.c_str());
    if (ARG(7)) Store32(ARG(7), ARG(5));
    RETURN(Finish(ARG(8), ERROR_SUCCESS));
}

GUEST_EXPORT(XamShowMessageBoxUIEx)
{
    std::string text = Utf16ToUtf8(ReadGuestWString(ARG(2)));
    LOG("XamShowMessageBoxUIEx: %s\n", text.c_str());
    if (ARG(7)) Store32(ARG(7), ARG(5));
    RETURN(Finish(ARG(8), ERROR_SUCCESS));
}

GUEST_EXPORT(XamShowKeyboardUI) { RETURN(Finish(ARG(7), ERROR_CANCELLED_)); }
GUEST_EXPORT(XamShowGamerCardUIForXUID) { RETURN(ERROR_SUCCESS); }
// The achievement list is the overlay's (overlay.cpp); it opens over the game and the call
// returns at once, as the console's guide does.
GUEST_EXPORT(XamShowAchievementsUI)
{
    LOG("XamShowAchievementsUI(user %u)\n", ARG(0));
    Overlay::ShowAchievements();
    RETURN(ERROR_SUCCESS);
}
GUEST_EXPORT(XamShowMarketplaceUI) { RETURN(ERROR_SUCCESS); }

GUEST_EXPORT(XamShowDeviceSelectorUI)
{
    // (user, contentType, flags, totalRequested(u64 in r6), pDeviceId, overlapped)
    LOG("XamShowDeviceSelectorUI(user %u, type %08X, flags %X)\n", ARG(0), ARG(1), ARG(2));
    if (ARG(4)) Store32(ARG(4), 1);
    RETURN(Finish(ARG(5), ERROR_SUCCESS));
}

GUEST_EXPORT(XamWriteGamerTile) { RETURN(Finish(ARG(5), ERROR_SUCCESS)); }

// ---------------------------------------------------------------------------
// Messages / sessions
// ---------------------------------------------------------------------------
// XMsgStartIORequest(app, message, overlapped, buffer, size). App 0xFB is XGI; message
// 0x000B0008 is XUserWriteAchievements, whose buffer is {count, XUSER_ACHIEVEMENT* list}
// with entries {user index, achievement id}.
GUEST_EXPORT(XMsgStartIORequest)
{
    uint32_t app = ARG(0), msg = ARG(1), buffer = ARG(3);
    if (app == 0xFB && msg == 0x000B0008 && buffer)
    {
        uint32_t count = Load32(buffer), list = Load32(buffer + 4);
        for (uint32_t k = 0; k < count && k < 64 && list; k++)
            Achievements::Unlock(Load32(list + k * 8 + 4));
    }
    else
        LOG("XMsgStartIORequest(app %08X, msg %08X)\n", app, msg);
    RETURN(Finish(ARG(2), ERROR_SUCCESS));
}
GUEST_EXPORT(XMsgInProcessCall)
{
    LOG("XMsgInProcessCall(app %08X, msg %08X)\n", ARG(0), ARG(1));
    RETURN(ERROR_SUCCESS);
}
GUEST_EXPORT(XMsgCancelIORequest) { RETURN(ERROR_SUCCESS); }

GUEST_EXPORT(XamSessionCreateHandle)
{
    uint32_t h = CreateDispatcherHandle(kNotificationEvent, 0, 0x40);
    if (ARG(0)) Store32(ARG(0), h);
    RETURN(ERROR_SUCCESS);
}
GUEST_EXPORT(XamSessionRefObjByHandle)
{
    uint32_t o = ResolveWaitable(ARG(0));
    if (ARG(1)) Store32(ARG(1), o);
    RETURN(o ? ERROR_SUCCESS : STATUS_INVALID_HANDLE);
}

// ---------------------------------------------------------------------------
// Enumerators (achievements, stats, content)
// ---------------------------------------------------------------------------
namespace
{
    struct Enumerator
    {
        uint32_t itemSize = 0;
        std::vector<std::vector<uint8_t>> items;
        size_t next = 0;
        // When set, writes items itself: (buffer, size) -> number written.
        std::function<uint32_t(uint32_t, uint32_t)> write;
    };

    uint32_t NewEnumerator(std::shared_ptr<Enumerator> e)
    {
        auto obj = std::make_shared<Object>();
        obj->data = e;
        return CreateHandle(obj);
    }
}

// Achievements: XACHIEVEMENT_DETAILS (0x24): id, label, description, unachieved (string
// pointers), image id, gamerscore, FILETIME unlocked (high, low), flags (type and
// "show unachieved" from the table, 0x20000 = achieved). Strings follow the items.
GUEST_EXPORT(XamUserCreateAchievementEnumerator)
{
    // (titleId, user, xuid(u64 r5), flags, offset, count, pBufferSize, pHandle)
    uint32_t offset = ARG(4), count = ARG(5);
    auto list = std::make_shared<std::vector<Achievements::Entry>>(Achievements::List());
    if (offset < list->size()) list->erase(list->begin(), list->begin() + offset); else list->clear();
    if (list->size() > count) list->resize(count);
    uint32_t need = 0;
    for (auto& a : *list)
        need += 0x24 + uint32_t((a.label.size() + a.description.size() + a.unachieved.size() + 3) * 2);
    auto e = std::make_shared<Enumerator>();
    e->itemSize = 0x24;
    e->write = [list, done = false](uint32_t buffer, uint32_t size) mutable -> uint32_t
    {
        if (done || list->empty()) return 0;
        uint32_t n = uint32_t(list->size()), strings = buffer + n * 0x24, end = buffer + size;
        auto put = [&](const std::u16string& s) -> uint32_t
        {
            uint32_t at = strings, bytes = uint32_t(s.size() + 1) * 2;
            if (at + bytes > end) return 0;
            for (size_t i = 0; i < s.size(); i++) Store16(at + uint32_t(i) * 2, s[i]);
            Store16(at + uint32_t(s.size()) * 2, 0);
            strings += bytes;
            return at;
        };
        for (uint32_t k = 0; k < n; k++)
        {
            auto& a = (*list)[k];
            uint32_t p = buffer + k * 0x24;
            Store32(p + 0x00, a.id);
            Store32(p + 0x04, put(a.label));
            Store32(p + 0x08, put(a.description));
            Store32(p + 0x0C, put(a.unachieved));
            Store32(p + 0x10, a.imageId);
            Store32(p + 0x14, a.gamerscore);
            Store32(p + 0x18, uint32_t(a.filetime >> 32));
            Store32(p + 0x1C, uint32_t(a.filetime));
            Store32(p + 0x20, a.flags | (a.unlocked ? 0x20000u : 0));
        }
        done = true;
        return n;
    };
    LOG("XamUserCreateAchievementEnumerator(title %08X, offset %u, count %u): %zu items\n", ARG(0), offset, count,
        list->size());
    if (ARG(6)) Store32(ARG(6), need);
    if (ARG(7)) Store32(ARG(7), NewEnumerator(e));
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamUserCreateStatsEnumerator)
{
    // (titleId, ?, ?, ?, count, ?, pBufferSize, pHandle) - empty enumerator
    auto e = std::make_shared<Enumerator>();
    if (ARG(6)) Store32(ARG(6), 0x100);
    if (ARG(7)) Store32(ARG(7), NewEnumerator(e));
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamEnumerate)
{
    uint32_t buffer = ARG(2), bufferSize = ARG(3), pReturned = ARG(4), ov = ARG(5);
    auto obj = GetKernelObject(ARG(0));
    if (!obj || !obj->data) RETURN(STATUS_INVALID_HANDLE);
    auto e = std::static_pointer_cast<Enumerator>(obj->data);
    uint32_t count = 0;
    if (e->write) count = e->write(buffer, bufferSize);
    else while (e->next < e->items.size() && (count + 1) * e->itemSize <= bufferSize)
    {
        auto& item = e->items[e->next++];
        memcpy(GuestPtr(buffer + count * e->itemSize), item.data(), item.size());
        count++;
    }
    uint32_t result = count ? ERROR_SUCCESS : ERROR_NO_MORE_FILES;
    if (pReturned) Store32(pReturned, count);
    RETURN(Finish(ov, result, count));
}

// ---------------------------------------------------------------------------
// Content (saves). XCONTENT_DATA (0x134): DeviceID, ContentType,
// DisplayName wchar[128], FileName char[42]. Each package is a folder
// userdata/content/<type>/<FileName>, with the XCONTENT_DATA kept beside it.
// ---------------------------------------------------------------------------
namespace
{
    constexpr uint32_t kContentDataSize = 0x134;
    constexpr uint32_t kMarketplaceContent = 0x00000002;

    fs::path ContentDir(uint32_t contentData)
    {
        char type[16];
        snprintf(type, sizeof(type), "%08X", Load32(contentData + 4));
        std::string name = ReadGuestString(contentData + 0x108, 42);
        return Vfs::UserDir() / "content" / type / name;
    }
}

GUEST_EXPORT(XamContentCreateEx)
{
    std::string root = ReadGuestString(ARG(1));
    uint32_t data = ARG(2), flags = ARG(3), pDisposition = ARG(4), pLicense = ARG(5);
    uint32_t ov = ARG(8);
    if (Load32(data + 4) == kMarketplaceContent)
    {
        // Downloadable content: read-only, opened from its package (content_package.cpp).
        std::string name = ReadGuestString(data + 0x108, 42);
        const Dlc::Package* pkg = Dlc::Find(name);
        fs::path dir = pkg ? Dlc::Open(*pkg) : fs::path();
        LOG("content '%s:' -> DLC %s: %s\n", root.c_str(), name.c_str(), dir.empty() ? "not found" : dir.string().c_str());
        if (dir.empty()) RETURN(Finish(ov, ERROR_PATH_NOT_FOUND_));
        Vfs::Mount(root + ":", dir);
        if (pDisposition) Store32(pDisposition, 2);   // opened existing
        if (pLicense) Store32(pLicense, 0xFFFFFFFF);
        RETURN(Finish(ov, ERROR_SUCCESS));
    }
    fs::path dir = ContentDir(data);
    bool exists = fs::exists(dir);
    uint32_t mode = flags & 0xF;

    if ((mode == 3 /*OPEN_EXISTING*/ || mode == 5 /*TRUNCATE_EXISTING*/) && !exists)
        RETURN(Finish(ov, ERROR_PATH_NOT_FOUND_));
    if (mode == 1 /*CREATE_NEW*/ && exists)
        RETURN(Finish(ov, ERROR_ALREADY_EXISTS_));
    if ((mode == 2 /*CREATE_ALWAYS*/ || mode == 5) && exists)
        fs::remove_all(dir);

    fs::create_directories(dir);
    std::ofstream(dir.string() + ".xcontent", std::ios::binary).write((const char*)GuestPtr(data), kContentDataSize);
    Vfs::Mount(root + ":", dir);
    LOG("content '%s:' -> %s\n", root.c_str(), dir.string().c_str());
    if (pDisposition) Store32(pDisposition, exists && mode != 2 ? 2 : 1);
    if (pLicense) Store32(pLicense, 0xFFFFFFFF);
    RETURN(Finish(ov, ERROR_SUCCESS));
}

GUEST_EXPORT(XamContentClose)
{
    Vfs::Unmount(ReadGuestString(ARG(0)) + ":");
    RETURN(Finish(ARG(1), ERROR_SUCCESS));
}

GUEST_EXPORT(XamContentDelete)
{
    if (Load32(ARG(1) + 4) == kMarketplaceContent) RETURN(Finish(ARG(2), ERROR_SUCCESS));   // never touch DLC
    fs::path dir = ContentDir(ARG(1));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::remove(dir.string() + ".xcontent", ec);
    RETURN(Finish(ARG(2), ERROR_SUCCESS));
}

GUEST_EXPORT(XamContentCreateEnumerator)
{
    // (user, deviceId, contentType, flags, itemCount, pBufferSize, pHandle)
    uint32_t contentType = ARG(2), itemCount = ARG(4);
    auto e = std::make_shared<Enumerator>();
    e->itemSize = kContentDataSize;
    char type[16];
    snprintf(type, sizeof(type), "%08X", contentType);
    std::error_code ec;
    if (contentType == kMarketplaceContent || contentType == 0)
        for (auto& p : Dlc::Packages())
        {
            std::vector<uint8_t> blob(kContentDataSize);
            auto put32 = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; i++) blob[at + i] = uint8_t(v >> (24 - 8 * i)); };
            put32(0, 1);                         // hard drive
            put32(4, kMarketplaceContent);
            for (size_t i = 0; i < p.displayName.size() && i < 127; i++)
            {
                blob[8 + i * 2] = uint8_t(p.displayName[i] >> 8);
                blob[9 + i * 2] = uint8_t(p.displayName[i]);
            }
            memcpy(blob.data() + 0x108, p.fileName.data(), (std::min<size_t>)(p.fileName.size(), 42));
            e->items.push_back(std::move(blob));
        }
    LOG("XamContentCreateEnumerator(type %08X, device %08X): %zu items (from %08X)\n", contentType, ARG(1), e->items.size(), uint32_t(ctx.lr));
    for (auto& entry : fs::directory_iterator(Vfs::UserDir() / "content" / type, ec))
    {
        if (entry.path().extension() != ".xcontent") continue;
        std::vector<uint8_t> blob(kContentDataSize);
        std::ifstream(entry.path(), std::ios::binary).read((char*)blob.data(), kContentDataSize);
        e->items.push_back(std::move(blob));
    }
    if (ARG(5)) Store32(ARG(5), (std::max)(itemCount, 1u) * kContentDataSize);
    if (ARG(6)) Store32(ARG(6), NewEnumerator(e));
    RETURN(ERROR_SUCCESS);
}

GUEST_EXPORT(XamContentGetCreator)
{
    if (ARG(2)) Store32(ARG(2), 1);
    if (ARG(3)) Store64(ARG(3), kXuid);
    RETURN(Finish(ARG(4), ERROR_SUCCESS));
}

GUEST_EXPORT(XamContentGetLicenseMask)
{
    if (ARG(0)) Store32(ARG(0), 0xFFFFFFFF);   // full game licensed
    RETURN(Finish(ARG(1), ERROR_SUCCESS));
}

GUEST_EXPORT(XamContentSetThumbnail) { RETURN(Finish(ARG(4), ERROR_SUCCESS)); }
GUEST_EXPORT(XamContentGetDeviceState)
{
    if (static int n = 0; n++ < 20) TRACE("XamContentGetDeviceState(device %08X)\n", ARG(0));
    RETURN(Finish(ARG(1), ERROR_SUCCESS));
}

GUEST_EXPORT(XamContentGetDeviceData)
{
    // XDEVICE_DATA: DeviceID, DeviceType, ulDeviceBytes(u64), ulDeviceFreeBytes(u64), wszFriendlyName[27]
    uint32_t p = ARG(1);
    memset(GuestPtr(p), 0, 0x50);
    Store32(p + 0x00, ARG(0));
    Store32(p + 0x04, 1);                       // hard drive
    Store64(p + 0x08, 20ull << 30);
    Store64(p + 0x10, 10ull << 30);
    const char16_t* name = u"Hard Drive";
    for (int i = 0; name[i]; i++) Store16(p + 0x18 + i * 2, name[i]);
    RETURN(ERROR_SUCCESS);
}
