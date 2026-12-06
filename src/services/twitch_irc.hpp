// Bounded IRC framing and Twitch message state. Independent of TLS, tokens and UI.
#pragma once

#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "services/twitch_chat.hpp"

namespace twitch_chat::irc {

constexpr size_t MAX_LINE = 16 * 1024;
constexpr size_t MAX_MESSAGES = 200;
struct Line {
    std::map<std::string, std::string> tags;
    std::string prefix, command;
    std::vector<std::string> params;
};
bool parse(std::string_view text, Line& out);
bool valid_login(std::string_view text);
bool valid_message(std::string_view text, std::string_view channel, std::string_view reply_id = {});
std::string wire_message(std::string_view channel, std::string_view text, std::string_view reply_id = {});
std::string unescape(std::string_view text);

class Framer {
public:
    // Oversize lines are discarded through their next delimiter, then framing resumes.
    void feed(std::string_view bytes, const std::function<void(std::string_view)>& line);
    void reset();
    size_t buffered() const { return pending_.size(); }
private:
    std::string pending_;
    bool discarding_ = false;
};

struct Event {
    std::string reply;  // PONG only; never contains a credential
    bool changed = false, welcome = false, ready = false, reconnect = false, authentication_failed = false;
    bool channel_unavailable = false, restricted = false;
};
class Model {
public:
    explicit Model(std::string channel = {});
    Event consume(const Line& line);
    void reset(const std::string& channel);
    void local_echo(const std::string& login, const std::string& user, const std::string& text, const std::string& reply);
    const std::deque<Message>& messages() const { return messages_; }
    const Room& room() const { return room_; }
    const std::string& notice() const { return notice_; }
    void clear_notice() { notice_.clear(); }
private:
    void append(Message message);
    std::string channel_, notice_;
    Room room_;
    std::deque<Message> messages_;
    std::set<std::string> ids_;
    uint64_t sequence_ = 0;
};

}  // namespace twitch_chat::irc
