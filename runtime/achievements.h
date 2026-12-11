// Achievements (achievements.cpp) and the overlay that shows them (overlay.cpp).
//
// The title's achievement table comes from its XDBF resource (section "5841095A"); each
// installed DLC package carries a newer spa.bin with the extra achievements, and, as on the
// console, the largest table installed is the one used. Unlocks are kept per title in
// userdata/achievements/<title>.txt.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace Achievements
{
    struct Entry
    {
        uint32_t id = 0, gamerscore = 0, imageId = 0, flags = 0;
        std::u16string label, description, unachieved;
        bool unlocked = false;
        uint64_t filetime = 0;      // when it was unlocked (host FILETIME)
    };

    uint32_t TitleId();
    std::u16string TitleName();
    std::vector<Entry> List();
    std::vector<uint8_t> Image(uint32_t imageId);   // PNG bytes, or empty
    // Records an unlock; shows the pop-up the first time. Returns true when it was new.
    bool Unlock(uint32_t id);
}

namespace Overlay
{
    // Queued pop-up: drawn for a few seconds over the game.
    void Toast(const std::u16string& heading, const std::u16string& text, std::vector<uint8_t> png);
    // Opens (or closes) the achievement list; the game sees no input while it is open.
    void ToggleAchievements();
    void ShowAchievements();
    bool CapturesInput();

    // Window thread, once per presented frame: advances the overlay and, when something is
    // visible, returns the premultiplied RGBA image (width x height of the back buffer) and
    // the opacity to draw it with. `version` changes whenever the pixels change.
    struct Image
    {
        const uint32_t* pixels = nullptr;
        uint32_t width = 0, height = 0;
        uint64_t version = 0;
        float opacity = 1.0f;
    };
    bool Update(uint32_t width, uint32_t height, Image& out);
}

// xam.cpp: posts a system notification (XN_SYS_UI and the like) to the title's listeners.
void XamBroadcastNotification(uint32_t id, uint32_t param);
