// The running client's language for its own chat lines (own_chat_text.hpp).
#include "ui/chat/own_chat_text.hpp"

#include "core/application.hpp"
#include "game/expansion_profile.hpp"

namespace wowee {
namespace ui {

bool clientChatGerman() {
    auto* registry = core::Application::getInstance().getExpansionRegistry();
    return registry && registry->getActive() && chatLocaleGerman(registry->getActive()->locale);
}

}  // namespace ui
}  // namespace wowee
