#pragma once

#include <string>

namespace screens {
class TwitchChatPanel;
// Desktop visual testing only. A configured local JSON fixture never connects,
// authenticates, fetches provider assets, or sends chat messages.
bool apply_twitch_chat_fixture(TwitchChatPanel& panel, const std::string& channel);
}  // namespace screens
