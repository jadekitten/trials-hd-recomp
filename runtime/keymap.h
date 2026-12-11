// User-definable keyboard bindings (userdata/keys.ini).
#pragma once
#include <string>
#include <vector>

namespace Keymap
{
    enum Action
    {
        // Controller 0 as the game sees it.
        Throttle, Brake, LeanBack, LeanForward,          // right trigger + stick up, left trigger + stick down, stick left/right
        ButtonA, ButtonB, ButtonX, ButtonY, Start, Back,
        LeftBumper, RightBumper, DpadUp, DpadDown, DpadLeft, DpadRight,
        // Window hotkeys.
        Fullscreen, Achievements, Capture,
        // The achievement list.
        ListUp, ListDown, ListPageUp, ListPageDown, ListClose,
        Count
    };

    // Virtual-key codes bound to an action (reloads keys.ini when it has changed).
    std::vector<int> Keys(Action a);
    // True if any key bound to the action is held, by the given key test.
    bool Down(Action a, bool (*keyDown)(int vk));
    // True if vk is bound to the action.
    bool Is(Action a, int vk);
    // Every key bound to anything.
    std::vector<int> AllKeys();
    // Display names of an action's keys, e.g. "Esc / Backspace".
    std::wstring Names(Action a);
}
