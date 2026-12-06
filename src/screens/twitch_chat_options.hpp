#pragma once

#include <string_view>

#include "services/twitch_chat.hpp"

namespace screens::chat_options {

struct Sizing {
    float text = 20, line = 28, emote = 28, badge = 20;
};
inline Sizing sizing(int preset) {
    return preset == 2 ? Sizing{28, 40, 40, 28} : preset == 1 ? Sizing{24, 34, 34, 24} : Sizing{};
}
inline char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
inline bool login_char(char c) {
    c = lower_ascii(c);
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}
inline bool equal_login(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
    return true;
}
// The caller supplies the real account's cached canonical identity, never its display name.
// A synthetic rendering flag lives only in the desktop fixture, outside this matcher.
inline bool attention(const twitch_chat::Message& message, std::string_view login, std::string_view user_id) {
    if (login.empty() || login.size() > 25 || message.system ||
        equal_login(message.login, login) || (!user_id.empty() && message.user_id == user_id)) return false;
    for (char c : login) if (!login_char(c)) return false;
    if (!user_id.empty() && message.reply_user_id == user_id) return true;
    for (size_t at = 0; at + login.size() < message.text.size(); ++at) {
        if (message.text[at] != '@' || (at && (login_char(message.text[at - 1]) || message.text[at - 1] == '@'))) continue;
        const size_t end = at + 1 + login.size();
        if (end < message.text.size() && login_char(message.text[end])) continue;
        if (equal_login(std::string_view(message.text).substr(at + 1, login.size()), login)) return true;
    }
    return false;
}

}  // namespace screens::chat_options
