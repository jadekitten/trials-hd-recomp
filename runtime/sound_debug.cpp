#include <chrono>
// Debug: TRIALS_CUE_LOG=1 logs the game's sound cue requests.
// sub_82105880(name) turns a name into the id the sound code uses (bank and cue
// names alike); sub_825ED820(manager, &bankId, &cueId, ...) plays a cue.
#include "guest.h"
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

// Debug ride script. TRIALS_RIDE="<from>-<to>:<keys>;..." holds controller 0's inputs by
// rider frame (calls of the per-frame rider update sub_8260D3F0 since the bike appeared):
// T throttle, F lean forward, B lean back, K brake. Frames outside every range press nothing.
// TRIALS_RIDE_LOG=1 logs the frame count once a second. Used for repeatable test rides.
#include <vector>
static std::atomic<uint32_t> g_riderFrames{0};
struct RideStep { uint32_t from, to; bool t, f, b, k, r; uint16_t buttons; };
static const std::vector<RideStep>& RideScript()
{
    static std::vector<RideStep> steps = [] {
        std::vector<RideStep> v;
        const char* e = getenv("TRIALS_RIDE");
        if (!e) return v;
        std::string s(e);
        size_t p = 0;
        while (p < s.size())
        {
            size_t q = s.find(';', p);
            std::string part = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
            unsigned a = 0, b = 0;
            char keys[16] = {};
            if (sscanf(part.c_str(), "%u-%u:%15s", &a, &b, keys) == 3)
            {
                std::string k(keys);
                uint16_t buttons = 0;
                if (k.find('P') != std::string::npos) buttons |= 0x0010;   // Start
                if (k.find('C') != std::string::npos) buttons |= 0x2000;   // B (return to checkpoint)
                if (k.find('Y') != std::string::npos) buttons |= 0x8000;
                if (k.find('X') != std::string::npos) buttons |= 0x4000;
                v.push_back({ a, b, k.find('T') != std::string::npos, k.find('F') != std::string::npos,
                    k.find('B') != std::string::npos, k.find('K') != std::string::npos,
                    k.find('R') != std::string::npos, buttons });
            }
            if (q == std::string::npos) break;
            p = q + 1;
        }
        return v;
    }();
    return steps;
}
// Called by XamInputGetState for controller 0. False when no script is set.
// TRIALS_PADSCRIPT="<seconds>:<buttons>;...": presses controller-0 buttons at times
// measured from process start, each held 150 ms, for menu navigation without a window
// (with TRIALS_HEADLESS=1). Buttons: A B X Y U(p) D(own) L(eft) R(ight) S(tart) K (back), 1 LB, 2 RB;
// 3 LT, 4 RT, u d l r = left stick.
// While it is set, controller 0 ignores the real keyboard and pad, so typing elsewhere
// cannot disturb a scripted run. Combine with TRIALS_RIDE for the ride itself.
static const auto g_processStart = std::chrono::steady_clock::now();
struct PadPress { double at; uint16_t buttons; uint8_t axes; };   // axes: bit per stick/trigger key
static const std::vector<PadPress>& PadScript()
{
    static const std::vector<PadPress> steps = [] {
        std::vector<PadPress> v;
        const char* s = getenv("TRIALS_PADSCRIPT");
        if (!s) return v;
        std::string all(s);
        size_t pos = 0;
        while (pos < all.size())
        {
            size_t end = all.find(';', pos);
            if (end == std::string::npos) end = all.size();
            std::string item = all.substr(pos, end - pos);
            size_t colon = item.find(':');
            if (colon != std::string::npos)
            {
                PadPress p{ atof(item.c_str()), 0 };
                for (char c : item.substr(colon + 1))
                    switch (c)
                    {
                    case 'A': p.buttons |= 0x1000; break;
                    case 'B': p.buttons |= 0x2000; break;
                    case 'X': p.buttons |= 0x4000; break;
                    case 'Y': p.buttons |= 0x8000; break;
                    case 'U': p.buttons |= 0x0001; break;
                    case 'D': p.buttons |= 0x0002; break;
                    case 'L': p.buttons |= 0x0004; break;
                    case 'R': p.buttons |= 0x0008; break;
                    case 'S': p.buttons |= 0x0010; break;
                    case 'K': p.buttons |= 0x0020; break;
                    case '1': p.buttons |= 0x0100; break;   // LB
                    case '2': p.buttons |= 0x0200; break;   // RB
                    case '3': p.axes |= 1; break;           // LT
                    case '4': p.axes |= 2; break;           // RT
                    case 'u': p.axes |= 4; break;           // left stick up/down/left/right
                    case 'd': p.axes |= 8; break;
                    case 'l': p.axes |= 16; break;
                    case 'r': p.axes |= 32; break;
                    }
                v.push_back(p);
            }
            pos = end + 1;
        }
        LOG("padscript: %zu presses\n", v.size());
        return v;
    }();
    return steps;
}

bool PadScriptActive() { return !PadScript().empty(); }

// Buttons as XINPUT_GAMEPAD::wButtons; stick and trigger keys as full deflection.
uint16_t PadScriptState(uint8_t& lt, uint8_t& rt, int16_t& lx, int16_t& ly)
{
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_processStart).count();
    uint16_t b = 0;
    uint8_t axes = 0;
    for (auto& p : PadScript())
        if (t >= p.at && t < p.at + 0.15) { b |= p.buttons; axes |= p.axes; }
    lt = axes & 1 ? 255 : 0;
    rt = axes & 2 ? 255 : 0;
    ly = axes & 4 ? 32767 : axes & 8 ? -32767 : 0;
    lx = axes & 32 ? 32767 : axes & 16 ? -32767 : 0;
    return b;
}

// Keys: T throttle (RT + stick up), R right trigger only, K brake (LT), F/B lean forward/back
// (left stick X), P Start, C the B button, Y, X.
bool RideScriptPad(uint8_t& rightTrigger, uint8_t& leftTrigger, int16_t& lx, int16_t& ly, uint16_t& buttons)
{
    auto& steps = RideScript();
    if (steps.empty()) return false;
    uint32_t f = g_riderFrames.load();
    rightTrigger = leftTrigger = 0;
    lx = ly = 0;
    buttons = 0;
    for (auto& st : steps)
        if (f >= st.from && f < st.to)
        {
            if (st.t) { rightTrigger = 255; ly = 32767; }
            if (st.r) rightTrigger = 255;
            if (st.k) leftTrigger = 255;
            buttons |= st.buttons;
            if (st.f) lx = 32767;
            if (st.b) lx = -32767;
        }
    if (static const bool log = getenv("TRIALS_RIDE_LOG") != nullptr; log)
    {
        static uint32_t lastLogged = ~0u;
        if (f / 60 != lastLogged) { lastLogged = f / 60; LOG("ride: frame %u\n", f); }
    }
    return true;
}

static bool CueLog() { static const bool on = getenv("TRIALS_CUE_LOG") != nullptr; return on; }
static std::mutex g_cueLock;
static std::unordered_map<uint32_t, std::string> g_names;

static std::string NameOf(uint32_t id)
{
    std::lock_guard<std::mutex> lock(g_cueLock);
    auto it = g_names.find(id);
    if (it != g_names.end()) return it->second;
    char b[16];
    snprintf(b, sizeof b, "%08X", id);
    return b;
}

extern "C" PPC_FUNC(__imp__sub_82105880);
PPC_FUNC(sub_82105880)
{
    uint32_t str = ctx.r3.u32;
    __imp__sub_82105880(ctx, base);
    if (!CueLog() || !str) return;
    const char* s = GuestPtr<const char>(str);
    std::string name(s, strnlen(s, 96));
    std::lock_guard<std::mutex> lock(g_cueLock);
    g_names.emplace(ctx.r3.u32, name);
}

extern "C" PPC_FUNC(__imp__sub_825EC310);
PPC_FUNC(sub_825EC310)
{
    uint32_t lr = uint32_t(ctx.lr), idx = ctx.r3.u32;
    __imp__sub_825EC310(ctx, base);
    if (CueLog() && lr == 0x825ED994) LOG("cue play index %u -> %08X\n", idx, ctx.r3.u32);
}

extern "C" PPC_FUNC(__imp__sub_825ED820);
PPC_FUNC(sub_825ED820)
{
    uint32_t lr = uint32_t(ctx.lr), pBank = ctx.r4.u32, pCue = ctx.r5.u32, prio = ctx.r9.u32;
    uint32_t bank = pBank ? Load32(pBank) : 0, cue = pCue ? Load32(pCue) : 0;
    uint32_t mgr = ctx.r3.u32, busy = Load32(mgr + 0x40000 - 13368), pick = Load32(mgr + 0x3CBCC);
    __imp__sub_825ED820(ctx, base);
    if (CueLog())
        LOG("cue %s / %s from %08X prio %u busy %u pick %u -> %08X\n", NameOf(bank).c_str(), NameOf(cue).c_str(), lr, prio,
            busy, pick, ctx.r3.u32);
}

// The big-air yell check: object +932 is a 0/1/2 state, +928 a float it compares
// with a threshold before playing BigAirYell. Logs each state change.
extern "C" PPC_FUNC(__imp__sub_8260D3F0);
PPC_FUNC(sub_8260D3F0)
{
    uint32_t obj = ctx.r3.u32;
    // TRIALS_YELL_TEST=<metres> lowers the yell's 20 m threshold (constant at 0x820BD354) to test it.
    if (static const char* yell = getenv("TRIALS_YELL_TEST"); yell)
    {
        float m = float(atof(yell));
        uint32_t raw;
        memcpy(&raw, &m, 4);
        Store32(0x820BD354, raw);
    }
    __imp__sub_8260D3F0(ctx, base);
    if (obj)
    {
        static uint32_t lastObj = 0;
        if (obj != lastObj) { lastObj = obj; g_riderFrames = 0; }
        g_riderFrames++;
    }
    if (!CueLog() || !obj) return;
    static uint32_t lastState = ~0u;
    static uint64_t calls = 0;
    calls++;
    uint32_t st = Load32(obj + 932);
    uint32_t raw = Load32(obj + 928);
    float v;
    memcpy(&v, &raw, 4);
    if (st != lastState || (calls % 120) == 0)
        LOG("air %08X call %llu state %u value %.3f (records pad %u mask %X)\n", obj, (unsigned long long)calls, st, v,
            Load32(0x82723F18), Load32(0x82768494));
    lastState = st;
}

// Debug: TRIALS_SAVE_LOG=1 logs progress updates and profile saves. sub_82621618(store,
// player, value) sets TrackProgress (per-player records of 5184 bytes at store + player *
// 5184); sub_8261FDE0(record) copies a record's three settings and writes them.
static bool SaveLog() { static const bool on = getenv("TRIALS_SAVE_LOG") != nullptr; return on; }
extern "C" PPC_FUNC(__imp__sub_82621618);
PPC_FUNC(sub_82621618)
{
    uint32_t store = ctx.r3.u32, player = ctx.r4.u32, value = ctx.r5.u32, lr = uint32_t(ctx.lr);
    __imp__sub_82621618(ctx, base);
    if (SaveLog()) LOG("save: set TrackProgress store %08X player %u value %08X (record %08X) from %08X\n", store, player, value,
        store + player * 5184, lr);
}
extern "C" PPC_FUNC(__imp__sub_8261FDE0);
PPC_FUNC(sub_8261FDE0)
{
    uint32_t rec = ctx.r3.u32, lr = uint32_t(ctx.lr);
    if (SaveLog()) LOG("save: write record %08X (settings at +920, pbData %08X) from %08X, rider frame %u\n", rec, Load32(rec + 920 + 0x24), lr, g_riderFrames.load());
    __imp__sub_8261FDE0(ctx, base);
}

// Personal records ("trackScore:\record.bin", content XCONTENT_PERSONAL_RECORDS): log the
// functions that use them, with TRIALS_SAVE_LOG.
#define SAVE_TRACE(fn)                                                                              \
    extern "C" PPC_FUNC(__imp__##fn);                                                               \
    PPC_FUNC(fn)                                                                                    \
    {                                                                                               \
        uint32_t lr = uint32_t(ctx.lr), a = ctx.r3.u32, b = ctx.r4.u32, c = ctx.r5.u32;             \
        __imp__##fn(ctx, base);                                                                     \
        static int calls = 0;                                                                       \
        if (SaveLog() && ++calls <= 6) LOG("save: " #fn "(%08X, %08X, %08X) from %08X -> %08X\n", a, b, c, lr, ctx.r3.u32); \
    }
SAVE_TRACE(sub_825E3A88)
SAVE_TRACE(sub_825E4308)
SAVE_TRACE(sub_82623530)
SAVE_TRACE(sub_826244B8)
SAVE_TRACE(sub_825E34F0)
SAVE_TRACE(sub_825E3848)
SAVE_TRACE(sub_825E39B8)
SAVE_TRACE(sub_825E47A0)
SAVE_TRACE(sub_825E4898)
SAVE_TRACE(sub_825E4960)
SAVE_TRACE(sub_825E49E8)
SAVE_TRACE(sub_825E4B88)
SAVE_TRACE(sub_825E4C90)
SAVE_TRACE(sub_825E4F20)
SAVE_TRACE(sub_825E4FE8)
SAVE_TRACE(sub_825E5078)
SAVE_TRACE(sub_825E5368)
SAVE_TRACE(sub_825E53D8)
SAVE_TRACE(sub_825E58E0)
SAVE_TRACE(sub_825E3EF0)
SAVE_TRACE(sub_825E3298)
SAVE_TRACE(sub_825E3018)
SAVE_TRACE(sub_825E3660)
SAVE_TRACE(sub_82125768)
SAVE_TRACE(sub_82125078)

// The records-save starter sub_825E40C8(manager, &{flag, track}, mode): logs the player
// globals it checks (active controller 0x82723F18, mask 0x82768494) and its result.
extern "C" PPC_FUNC(__imp__sub_825E40C8);
PPC_FUNC(sub_825E40C8)
{
    uint32_t lr = uint32_t(ctx.lr), mgr = ctx.r3.u32, rec = ctx.r4.u32, mode = ctx.r5.u32;
    uint32_t pad = Load32(0x82723F18), mask = Load32(0x82768494);
    __imp__sub_825E40C8(ctx, base);
    if (SaveLog())
        LOG("save: start records task mgr %08X rec %02X/%04X mode %u pad %u mask %X -> %u user %u (from %08X)\n", mgr,
            *GuestPtr<uint8_t>(rec), Load16(rec + 2), mode, pad, mask, ctx.r3.u32, Load32(mgr), lr);
}
SAVE_TRACE(sub_825CF3A0)
SAVE_TRACE(sub_825CED00)
SAVE_TRACE(sub_825CE548)
SAVE_TRACE(sub_825CE4C8)
SAVE_TRACE(sub_825CE4A8)
SAVE_TRACE(sub_825CEBF0)
SAVE_TRACE(sub_825CE5A8)
SAVE_TRACE(sub_825CEC70)
SAVE_TRACE(sub_825D5258)
SAVE_TRACE(sub_825D5250)
SAVE_TRACE(sub_825D5460)
SAVE_TRACE(sub_825D52E0)
SAVE_TRACE(sub_825D53D8)
SAVE_TRACE(sub_825D54D8)
SAVE_TRACE(sub_825D5280)
SAVE_TRACE(sub_825D5350)
SAVE_TRACE(sub_825CEE30)
SAVE_TRACE(sub_825CE870)
SAVE_TRACE(sub_825CE708)
SAVE_TRACE(sub_825CEB40)
