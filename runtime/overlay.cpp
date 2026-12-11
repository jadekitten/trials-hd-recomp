// Overlay drawn over the game (on the window thread): achievement pop-ups and the
// achievement list, standing in for the console's system UI.
//
// Everything is drawn on the CPU with GDI+ into a premultiplied BGRA image the size of the
// back buffer; window.cpp blends it over the frame. The image is redrawn only when its
// content changes (a pop-up fading in or out, the list scrolling).
//
// Pop-ups: "Achievement unlocked / 15G - Name" with the achievement's picture, for about
// five seconds, one after another, with a short chime (TRIALS_ACHIEVEMENT_SOUND=0 mutes it).
// List: opened by the game's Achievements menu (XamShowAchievementsUI) or F9; Up/Down,
// W/S, the d-pad or the left stick scroll; B, Backspace, Escape or F9 close it. While it
// is open the game sees a controller with nothing pressed, and it gets XN_SYS_UI as it
// would for the console's guide.
#include "achievements.h"
#include "keymap.h"
#include "kernel.h"
#include "settings.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <mutex>
#include <windows.h>
#include <mmsystem.h>
#include <objidl.h>
#include <shlwapi.h>
#include <gdiplus.h>
#include <xinput.h>

namespace Window { bool KeyDown(int vk); }

using namespace Gdiplus;
using Clock = std::chrono::steady_clock;

namespace
{
    struct Toast
    {
        std::u16string heading, text;
        std::vector<uint8_t> png;
    };

    std::mutex g_lock;
    std::deque<Toast> g_toasts;             // waiting
    std::atomic<bool> g_listRequest{ false };
    std::atomic<bool> g_capture{ false };

    // Window thread state.
    bool g_gdiplus = false;
    std::unique_ptr<Bitmap> g_canvas;
    std::vector<uint32_t> g_pixels;
    uint64_t g_version = 0;
    bool g_shown = false;                   // the last Update returned an image

    std::unique_ptr<Toast> g_toast;         // on screen
    Clock::time_point g_toastStart;
    float g_toastDrawnAlpha = -1;
    uint64_t g_toastSerial = 0;

    bool g_listOpen = false;
    int g_selected = 0, g_top = 0;
    std::vector<Achievements::Entry> g_entries;
    std::vector<std::unique_ptr<Bitmap>> g_icons;
    bool g_listDirty = false;

    // Input repeat for the list.
    uint32_t g_held = 0;
    Clock::time_point g_repeatAt;

    constexpr double kFadeIn = 0.25, kHold = 4.5, kFadeOut = 0.5;

    const wchar_t* W(const std::u16string& s) { return (const wchar_t*)s.c_str(); }

    std::unique_ptr<Bitmap> LoadPng(const std::vector<uint8_t>& png)
    {
        if (png.empty()) return nullptr;
        IStream* stream = SHCreateMemStream(png.data(), UINT(png.size()));
        if (!stream) return nullptr;
        std::unique_ptr<Bitmap> b(Bitmap::FromStream(stream));
        stream->Release();
        if (!b || b->GetLastStatus() != Ok) return nullptr;
        // Copy so the stream need not outlive it.
        auto copy = std::make_unique<Bitmap>(b->GetWidth(), b->GetHeight(), PixelFormat32bppPARGB);
        Graphics g(copy.get());
        g.DrawImage(b.get(), 0, 0, b->GetWidth(), b->GetHeight());
        return copy;
    }

    void RoundRect(GraphicsPath& p, RectF r, float radius)
    {
        float d = (std::min)(radius * 2, (std::min)(r.Width, r.Height));
        p.AddArc(r.X, r.Y, d, d, 180, 90);
        p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
        p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
        p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
        p.CloseFigure();
    }

    void DrawIcon(Graphics& g, Bitmap* icon, RectF r, bool dim, bool round)
    {
        GraphicsPath clip;
        if (round) clip.AddEllipse(r); else RoundRect(clip, r, r.Width * 0.12f);
        g.SetClip(&clip);
        if (icon)
        {
            ImageAttributes attr;
            if (dim)
            {
                ColorMatrix m = { {
                    { 0.3f, 0.3f, 0.3f, 0, 0 }, { 0.59f, 0.59f, 0.59f, 0, 0 }, { 0.11f, 0.11f, 0.11f, 0, 0 },
                    { 0, 0, 0, 0.45f, 0 }, { 0, 0, 0, 0, 1 } } };
                attr.SetColorMatrix(&m);
            }
            g.DrawImage(icon, r, 0, 0, REAL(icon->GetWidth()), REAL(icon->GetHeight()), UnitPixel, &attr);
        }
        else
        {
            SolidBrush b(Color(255, 60, 60, 60));
            g.FillRectangle(&b, r);
        }
        g.ResetClip();
    }

    // Chime: two soft sine notes, as a WAV played from memory.
    void PlayChime()
    {
        static std::vector<uint8_t> wav = []
        {
            const int rate = 44100, n = rate * 7 / 10;
            std::vector<int16_t> s(n);
            for (int i = 0; i < n; i++)
            {
                double t = double(i) / rate, v = 0;
                auto note = [&](double f, double start) {
                    if (t < start) return 0.0;
                    double u = t - start;
                    return std::sin(2 * 3.14159265358979 * f * u) * std::exp(-u * 6.0) * (std::min)(1.0, u * 200);
                };
                v = 0.32 * note(880.0, 0.0) + 0.30 * note(1318.5, 0.11);
                s[i] = int16_t(v * 32767);
            }
            std::vector<uint8_t> w(44 + n * 2);
            auto put32 = [&](size_t o, uint32_t v) { memcpy(&w[o], &v, 4); };
            auto put16 = [&](size_t o, uint16_t v) { memcpy(&w[o], &v, 2); };
            memcpy(&w[0], "RIFF", 4); put32(4, uint32_t(w.size() - 8)); memcpy(&w[8], "WAVEfmt ", 8);
            put32(16, 16); put16(20, 1); put16(22, 1); put32(24, rate); put32(28, rate * 2); put16(32, 2);
            put16(34, 16); memcpy(&w[36], "data", 4); put32(40, uint32_t(n * 2));
            memcpy(&w[44], s.data(), n * 2);
            return w;
        }();
        static const bool mute = !Settings::GetBool("achievement_sound", true) || Settings::GetBool("mute", false);
        if (!mute) PlaySoundW((LPCWSTR)wav.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
    }

    void DrawToast(Graphics& g, uint32_t width, uint32_t height, float alpha)
    {
        float s = height / 720.0f;
        float w = 470 * s, h = 84 * s;
        RectF r((width - w) / 2, height * 0.78f, w, h);
        auto a = [&](int v) { return BYTE(std::lround(v * alpha)); };

        GraphicsPath shadow;
        RoundRect(shadow, RectF(r.X + 3 * s, r.Y + 5 * s, r.Width, r.Height), h / 2);
        SolidBrush shadowBrush(Color(a(90), 0, 0, 0));
        g.FillPath(&shadowBrush, &shadow);

        GraphicsPath panel;
        RoundRect(panel, r, h / 2);
        LinearGradientBrush fill(PointF(0, r.Y), PointF(0, r.Y + h), Color(a(240), 52, 52, 52), Color(a(240), 24, 24, 24));
        g.FillPath(&fill, &panel);
        Pen edge(Color(a(255), 92, 92, 92), 1.5f * s);
        g.DrawPath(&edge, &panel);

        float pad = 10 * s, icon = h - 2 * pad;
        static std::unique_ptr<Bitmap> bmp;
        static uint64_t bmpFor = 0;
        if (bmpFor != g_toastSerial) { bmp = LoadPng(g_toast->png); bmpFor = g_toastSerial; }
        if (alpha < 1.0f)
        {
            // Fade the picture with the panel: draw it into a layer first.
            Bitmap layer(int(icon) + 2, int(icon) + 2, PixelFormat32bppPARGB);
            Graphics lg(&layer);
            lg.SetSmoothingMode(SmoothingModeAntiAlias);
            lg.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            DrawIcon(lg, bmp.get(), RectF(1, 1, icon, icon), false, true);
            ImageAttributes attr;
            ColorMatrix m = { { { 1, 0, 0, 0, 0 }, { 0, 1, 0, 0, 0 }, { 0, 0, 1, 0, 0 }, { 0, 0, 0, alpha, 0 }, { 0, 0, 0, 0, 1 } } };
            attr.SetColorMatrix(&m);
            g.DrawImage(&layer, RectF(r.X + pad - 1, r.Y + pad - 1, icon + 2, icon + 2), 0, 0, REAL(layer.GetWidth()),
                REAL(layer.GetHeight()), UnitPixel, &attr);
        }
        else
            DrawIcon(g, bmp.get(), RectF(r.X + pad, r.Y + pad, icon, icon), false, true);

        FontFamily family(L"Segoe UI");
        Font fontSmall(&family, 15 * s, FontStyleRegular, UnitPixel);
        Font big(&family, 21 * s, FontStyleBold, UnitPixel);
        SolidBrush grey(Color(a(255), 190, 190, 190)), white(Color(a(255), 255, 255, 255));
        StringFormat fmt;
        fmt.SetTrimming(StringTrimmingEllipsisCharacter);
        fmt.SetFormatFlags(StringFormatFlagsNoWrap);
        float tx = r.X + pad + icon + 14 * s, tw = r.X + r.Width - h / 2 + 8 * s - tx;
        g.DrawString(W(g_toast->heading), -1, &fontSmall, RectF(tx, r.Y + 15 * s, tw, 22 * s), &fmt, &grey);
        g.DrawString(W(g_toast->text), -1, &big, RectF(tx, r.Y + 38 * s, tw, 32 * s), &fmt, &white);
    }

    std::wstring DateText(uint64_t ft)
    {
        FILETIME f{ DWORD(ft), DWORD(ft >> 32) }, local;
        SYSTEMTIME st;
        FileTimeToLocalFileTime(&f, &local);
        FileTimeToSystemTime(&local, &st);
        wchar_t buf[64] = L"";
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_LONGDATE, &st, nullptr, buf, 64, nullptr);
        return buf;
    }

    constexpr int kRows = 6;

    void DrawList(Graphics& g, uint32_t width, uint32_t height)
    {
        float s = height / 720.0f;
        SolidBrush dim(Color(170, 0, 0, 0));
        g.FillRectangle(&dim, 0, 0, INT(width), INT(height));

        float pw = 900 * s, ph = 620 * s;
        RectF panel((width - pw) / 2, (height - ph) / 2, pw, ph);
        GraphicsPath pp;
        RoundRect(pp, panel, 18 * s);
        LinearGradientBrush fill(PointF(0, panel.Y), PointF(0, panel.Y + ph), Color(248, 40, 40, 40), Color(248, 22, 22, 22));
        g.FillPath(&fill, &pp);
        Pen edge(Color(255, 80, 80, 80), 1.5f * s);
        g.DrawPath(&edge, &pp);

        FontFamily family(L"Segoe UI");
        Font title(&family, 28 * s, FontStyleBold, UnitPixel);
        Font sub(&family, 16 * s, FontStyleRegular, UnitPixel);
        Font name(&family, 19 * s, FontStyleBold, UnitPixel);
        Font body(&family, 15 * s, FontStyleRegular, UnitPixel);
        SolidBrush white(Color(255, 255, 255, 255)), grey(Color(255, 170, 170, 170)), darkGrey(Color(255, 120, 120, 120));
        SolidBrush gold(Color(255, 236, 188, 64));
        StringFormat left, right;
        left.SetTrimming(StringTrimmingEllipsisCharacter);
        left.SetFormatFlags(StringFormatFlagsNoWrap);
        right.SetAlignment(StringAlignmentFar);
        right.SetFormatFlags(StringFormatFlagsNoWrap);

        uint32_t got = 0, score = 0, total = 0;
        for (auto& e : g_entries) { total += e.gamerscore; if (e.unlocked) { got++; score += e.gamerscore; } }
        float x = panel.X + 32 * s, inner = pw - 64 * s;
        std::wstring heading = std::wstring(W(Achievements::TitleName())) + L" – Achievements";
        g.DrawString(heading.c_str(), -1, &title, RectF(x, panel.Y + 22 * s, inner, 40 * s), &left, &white);
        wchar_t stats[96];
        swprintf(stats, 96, L"%u of %zu unlocked     %u / %u G", got, g_entries.size(), score, total);
        g.DrawString(stats, -1, &sub, RectF(x, panel.Y + 64 * s, inner, 24 * s), &left, &grey);

        // Rows.
        float rowY = panel.Y + 100 * s, rowH = 78 * s, icon = 62 * s;
        for (int i = 0; i < kRows && g_top + i < int(g_entries.size()); i++)
        {
            int index = g_top + i;
            auto& e = g_entries[index];
            RectF row(x - 12 * s, rowY + i * rowH, inner + 24 * s, rowH - 6 * s);
            if (index == g_selected)
            {
                GraphicsPath sp;
                RoundRect(sp, row, 10 * s);
                SolidBrush sel(Color(255, 64, 64, 64));
                g.FillPath(&sel, &sp);
                Pen sedge(Color(255, 236, 188, 64), 2 * s);
                g.DrawPath(&sedge, &sp);
            }
            if (!g_icons[index]) g_icons[index] = LoadPng(Achievements::Image(e.imageId));
            DrawIcon(g, g_icons[index].get(), RectF(x, row.Y + (row.Height - icon) / 2, icon, icon), !e.unlocked, false);

            bool secret = !e.unlocked && !(e.flags & 8);
            std::wstring label = secret ? L"Secret achievement" : std::wstring(W(e.label));
            std::wstring text = secret ? L"Keep playing to unlock this secret achievement."
                : std::wstring(W(e.unlocked ? e.description : e.unachieved));
            float tx = x + icon + 16 * s, tw = inner - icon - 16 * s;
            wchar_t gs[16];
            swprintf(gs, 16, L"%uG", e.gamerscore);
            g.DrawString(gs, -1, &name, RectF(tx, row.Y + 6 * s, tw, 26 * s), &right, e.unlocked ? &gold : &darkGrey);
            g.DrawString(label.c_str(), -1, &name, RectF(tx, row.Y + 6 * s, tw - 70 * s, 26 * s), &left,
                e.unlocked ? &white : &grey);
            g.DrawString(text.c_str(), -1, &body, RectF(tx, row.Y + 30 * s, tw, 20 * s), &left, &grey);
            std::wstring when = e.unlocked ? L"Unlocked " + DateText(e.filetime) : L"Locked";
            g.DrawString(when.c_str(), -1, &body, RectF(tx, row.Y + 50 * s, tw, 20 * s), &left, &darkGrey);
        }

        // Scroll bar.
        if (int(g_entries.size()) > kRows)
        {
            float trackY = rowY, trackH = kRows * rowH - 6 * s;
            float thumbH = trackH * kRows / g_entries.size();
            float thumbY = trackY + (trackH - thumbH) * g_top / (g_entries.size() - kRows);
            SolidBrush track(Color(255, 50, 50, 50)), thumb(Color(255, 130, 130, 130));
            g.FillRectangle(&track, RectF(panel.X + pw - 14 * s, trackY, 4 * s, trackH));
            g.FillRectangle(&thumb, RectF(panel.X + pw - 14 * s, thumbY, 4 * s, thumbH));
        }

        std::wstring help = Keymap::Names(Keymap::ListUp) + L"  " + Keymap::Names(Keymap::ListDown) +
            L"  Scroll        B / " + Keymap::Names(Keymap::ListClose) + L"  Close";
        g.DrawString(help.c_str(), -1, &sub,
            RectF(x, panel.Y + ph - 40 * s, inner, 24 * s), &right, &grey);
    }

    // Buttons the list reacts to, as bits: 1 up, 2 down, 4 close, 8 page up, 16 page down.
    uint32_t ListButtons()
    {
        uint32_t b = 0;
        if (Keymap::Down(Keymap::ListUp, Window::KeyDown)) b |= 1;
        if (Keymap::Down(Keymap::ListDown, Window::KeyDown)) b |= 2;
        if (Keymap::Down(Keymap::ListClose, Window::KeyDown)) b |= 4;
        if (Keymap::Down(Keymap::ListPageUp, Window::KeyDown)) b |= 8;
        if (Keymap::Down(Keymap::ListPageDown, Window::KeyDown)) b |= 16;
        XINPUT_STATE s;
        if (XInputGetState(0, &s) == ERROR_SUCCESS)
        {
            auto& p = s.Gamepad;
            if ((p.wButtons & XINPUT_GAMEPAD_DPAD_UP) || p.sThumbLY > 16384) b |= 1;
            if ((p.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) || p.sThumbLY < -16384) b |= 2;
            if (p.wButtons & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_BACK)) b |= 4;
            if (p.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) b |= 8;
            if (p.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) b |= 16;
        }
        return b;
    }

    // Anything at all held on the keyboard or pad (the game's view is released only once
    // the button that closed the list is let go).
    bool AnythingHeld()
    {
        for (int vk : Keymap::AllKeys())
            if (Window::KeyDown(vk)) return true;
        XINPUT_STATE s;
        if (XInputGetState(0, &s) == ERROR_SUCCESS)
        {
            auto& p = s.Gamepad;
            if (p.wButtons || p.bLeftTrigger > 30 || p.bRightTrigger > 30 || std::abs(p.sThumbLX) > 16384 ||
                std::abs(p.sThumbLY) > 16384)
                return true;
        }
        return false;
    }

    void OpenList()
    {
        g_entries = Achievements::List();
        g_icons.clear();
        g_icons.resize(g_entries.size());
        g_selected = g_top = 0;
        g_listOpen = true;
        g_listDirty = true;
        g_held = ListButtons();     // the key that opened it does not count as a press
        g_capture = true;
        XamBroadcastNotification(0x00000009, 1);   // XN_SYS_UI shown
        LOG("overlay: achievement list opened\n");
    }

    void CloseList()
    {
        g_listOpen = false;
        g_icons.clear();
        g_listDirty = true;
        XamBroadcastNotification(0x00000009, 0);   // XN_SYS_UI hidden
        LOG("overlay: achievement list closed\n");
    }

    void ListInput()
    {
        uint32_t now = ListButtons(), pressed = now & ~g_held;
        auto t = Clock::now();
        if (pressed) g_repeatAt = t + std::chrono::milliseconds(380);
        else if ((now & 3) && t >= g_repeatAt) { pressed = now & 3; g_repeatAt = t + std::chrono::milliseconds(90); }
        g_held = now;
        if (pressed & 4) { CloseList(); return; }
        int n = int(g_entries.size()), old = g_selected;
        if (pressed & 1) g_selected--;
        if (pressed & 2) g_selected++;
        if (pressed & 8) g_selected -= kRows;
        if (pressed & 16) g_selected += kRows;
        g_selected = (std::max)(0, (std::min)(n - 1, g_selected));
        if (g_selected < g_top) g_top = g_selected;
        if (g_selected >= g_top + kRows) g_top = g_selected - kRows + 1;
        if (g_selected != old) g_listDirty = true;
    }
}

namespace Overlay
{
    void Toast(const std::u16string& heading, const std::u16string& text, std::vector<uint8_t> png)
    {
        std::lock_guard lock(g_lock);
        g_toasts.push_back({ heading, text, std::move(png) });
    }

    void ShowAchievements() { g_listRequest = true; }

    void ToggleAchievements() { g_listRequest = true; }

    bool CapturesInput() { return g_capture; }

    bool Update(uint32_t width, uint32_t height, Image& out)
    {
        if (!g_gdiplus)
        {
            GdiplusStartupInput in;
            ULONG_PTR token;
            g_gdiplus = GdiplusStartup(&token, &in, nullptr) == Ok;
            if (!g_gdiplus) return false;
        }

        if (g_listRequest.exchange(false))
        {
            if (g_listOpen) CloseList(); else OpenList();
        }
        if (g_listOpen) ListInput();
        else if (g_capture && !AnythingHeld()) g_capture = false;

        // Pop-up timeline.
        float alpha = 0;
        auto now = Clock::now();
        if (!g_toast)
        {
            std::lock_guard lock(g_lock);
            if (!g_toasts.empty())
            {
                g_toast = std::make_unique<::Toast>(std::move(g_toasts.front()));
                g_toasts.pop_front();
                g_toastStart = now;
                g_toastDrawnAlpha = -1;
                g_toastSerial++;
                PlayChime();
            }
        }
        if (g_toast)
        {
            double t = std::chrono::duration<double>(now - g_toastStart).count();
            if (t < kFadeIn) alpha = float(t / kFadeIn);
            else if (t < kFadeIn + kHold) alpha = 1;
            else if (t < kFadeIn + kHold + kFadeOut) alpha = float(1 - (t - kFadeIn - kHold) / kFadeOut);
            else { g_toast.reset(); alpha = 0; }
            alpha = std::round(alpha * 32) / 32;    // fewer redraws while fading
        }

        bool visible = g_listOpen || g_toast;
        if (!visible)
        {
            g_shown = false;
            return false;
        }

        bool resized = !g_canvas || g_canvas->GetWidth() != width || g_canvas->GetHeight() != height;
        if (resized || g_listDirty || (g_toast && alpha != g_toastDrawnAlpha) || !g_shown)
        {
            if (resized) g_canvas = std::make_unique<Bitmap>(INT(width), INT(height), PixelFormat32bppPARGB);
            Graphics g(g_canvas.get());
            g.SetCompositingMode(CompositingModeSourceCopy);
            SolidBrush clear(Color(0, 0, 0, 0));
            g.FillRectangle(&clear, 0, 0, INT(width), INT(height));
            g.SetCompositingMode(CompositingModeSourceOver);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
            if (g_listOpen) DrawList(g, width, height);
            if (g_toast) DrawToast(g, width, height, alpha);
            g_toastDrawnAlpha = alpha;
            g_listDirty = false;

            BitmapData data;
            Rect all(0, 0, INT(width), INT(height));
            g_pixels.resize(size_t(width) * height);
            data.Width = width;
            data.Height = height;
            data.Stride = INT(width * 4);
            data.PixelFormat = PixelFormat32bppPARGB;
            data.Scan0 = g_pixels.data();
            g_canvas->LockBits(&all, ImageLockModeRead | ImageLockModeUserInputBuf, PixelFormat32bppPARGB, &data);
            g_canvas->UnlockBits(&data);
            g_version++;
        }
        g_shown = true;
        out.pixels = g_pixels.data();
        out.width = width;
        out.height = height;
        out.version = g_version;
        out.opacity = 1.0f;
        return true;
    }
}
