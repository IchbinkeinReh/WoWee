#pragma once

#include <array>

namespace wowee::ui {

/// Which mouse presses belong to this client's own (ImGui) windows, so the
/// interface behind them never hears them (T630).
///
/// A press that goes down over one of this client's windows is that window's
/// until the button comes up again: the interface sees the button as up for
/// the whole of it, wherever the cursor goes meanwhile and whether or not the
/// window is still there at the release. A window's button acts on the release
/// and the window may close in the same frame, so asking only "is a window
/// under the cursor now" let the release - and with it the click - through to
/// the frame that was behind the window. In the client a click on a frame never
/// reaches what lies beneath it either.
///
/// A press the interface already holds stays the interface's when the cursor
/// passes over a window; that is decided by the caller (holdsMousePress).
class ClientUiPresses {
public:
    static constexpr int kButtons = 5;

    /// Called once a frame for each button with whether it is down and whether
    /// the cursor is over one of this client's windows. Answers whether the
    /// interface may see the button as down.
    [[nodiscard]] bool interfaceSeesDown(int button, bool down, bool overClientUi) {
        if (button < 0 || button >= kButtons) return down;
        const auto i = static_cast<std::size_t>(button);
        if (down && !down_[i]) owned_[i] = overClientUi;
        if (!down) owned_[i] = false;
        down_[i] = down;
        return down && !owned_[i];
    }

    /// Whether a press of this client's windows is still held.
    [[nodiscard]] bool anyOwned() const {
        for (bool o : owned_)
            if (o) return true;
        return false;
    }

private:
    std::array<bool, kButtons> down_{};
    std::array<bool, kButtons> owned_{};
};

}  // namespace wowee::ui
