#include "ui/chat/chat_settings.hpp"
#include "ui/settings_i18n.hpp"
#include <imgui.h>

namespace wowee { namespace ui {

// Reset all chat settings to defaults.
void ChatSettings::restoreDefaults() {
    showTimestamps       = false;
    fontSize             = 1;
    backgroundAlpha      = 0.6f;
    messageFadeTime      = 20.0f;
    fadeMessages         = true;
    autoJoinGeneral      = true;
    autoJoinTrade        = true;
    autoJoinLocalDefense = true;
    autoJoinLFG          = true;
    autoJoinLocal        = true;
    showBubbles          = true;
    partyBubbles         = true;   // chatBubblesParty "1" (0x00510000)
}

// Render the "Chat" tab inside the Settings window.
void ChatSettings::renderSettingsTab(const std::function<void()>& saveSettingsFn) {
    ImGui::Spacing();

    // No 'Appearance' rows (T632; user 2026-12-03: an option that does
    // nothing is removed). Timestamps, font size, background opacity and
    // fading had no reader - the chat is FrameXML's, whose own Social page
    // (showTimestamps), chat-tab menu (font size, opacity) and kChatNoFadeLua
    // decide them. The fields stay, so an old settings.cfg still loads and
    // saves them, unread.
    ImGui::Text("%s", settingsWindowText("Auto-Join Channels"));
    ImGui::Separator();

    if (ImGui::Checkbox(settingsWindowText("General"), &autoJoinGeneral)) saveSettingsFn();
    if (ImGui::Checkbox(settingsWindowText("Trade"), &autoJoinTrade)) saveSettingsFn();
    if (ImGui::Checkbox(settingsWindowText("LocalDefense"), &autoJoinLocalDefense)) saveSettingsFn();
    if (ImGui::Checkbox(settingsWindowText("LookingForGroup"), &autoJoinLFG)) saveSettingsFn();
    if (ImGui::Checkbox(settingsWindowText("Local"), &autoJoinLocal)) saveSettingsFn();

    ImGui::Spacing();
    ImGui::Spacing();
    ImGui::Text("%s", settingsWindowText("Joined Channels"));
    ImGui::Separator();

    ImGui::TextDisabled("%s", settingsWindowText("Use /join and /leave commands in chat to manage channels."));

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (ImGui::Button(settingsWindowText("Restore Chat Defaults"), ImVec2(-1, 0))) {
        restoreDefaults();
        saveSettingsFn();
    }
}

} // namespace ui
} // namespace wowee
