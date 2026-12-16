// Help commands: /help, /chathelp, /macrohelp
// Moved from ChatPanel::sendChatMessage() if/else chain (Phase 3).
#include "ui/chat/i_chat_command.hpp"
#include "ui/chat/own_chat_text.hpp"
#include "ui/chat_panel.hpp"
#include "game/game_handler.hpp"

namespace wowee { namespace ui {

namespace {
// The lines of /help, /chathelp or /macrohelp, in the client's language.
void printHelp(ChatCommandContext& ctx, ChatHelp which) {
    std::size_t count = 0;
    const char* const* lines = chatHelpLines(which, clientChatGerman(), count);
    for (std::size_t i = 0; i < count; ++i) {
        game::MessageChatData helpMsg;
        helpMsg.type = game::ChatType::SYSTEM;
        helpMsg.language = game::ChatLanguage::UNIVERSAL;
        helpMsg.message = lines[i];
        ctx.gameHandler.addLocalChatMessage(helpMsg);
    }
}
}  // namespace

// --- /help, /? ---
class HelpCommand : public IChatCommand {
public:
    ChatCommandResult execute(ChatCommandContext& ctx) override {
        printHelp(ctx, ChatHelp::Commands);
        return {};
    }
    [[nodiscard]] std::vector<std::string> aliases() const override { return {"help", "?"}; }
    [[nodiscard]] std::string helpText() const override { return "List all slash commands"; }
};

// --- /chathelp ---
class ChatHelpCommand : public IChatCommand {
public:
    ChatCommandResult execute(ChatCommandContext& ctx) override {
        printHelp(ctx, ChatHelp::Channels);
        return {};
    }
    [[nodiscard]] std::vector<std::string> aliases() const override { return {"chathelp"}; }
    [[nodiscard]] std::string helpText() const override { return "List chat channel commands"; }
};

// --- /macrohelp ---
class MacroHelpCommand : public IChatCommand {
public:
    ChatCommandResult execute(ChatCommandContext& ctx) override {
        printHelp(ctx, ChatHelp::Macros);
        return {};
    }
    [[nodiscard]] std::vector<std::string> aliases() const override { return {"macrohelp"}; }
    [[nodiscard]] std::string helpText() const override { return "List macro conditionals"; }
};

// --- Registration ---
void registerHelpCommands(ChatCommandRegistry& reg) {
    reg.registerCommand(std::make_unique<HelpCommand>());
    reg.registerCommand(std::make_unique<ChatHelpCommand>());
    reg.registerCommand(std::make_unique<MacroHelpCommand>());
}

} // namespace ui
} // namespace wowee
