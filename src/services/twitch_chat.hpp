// One native, authenticated Twitch IRC connection for the stream being watched.
// No viewing-credit or channel-point farming requests are made by this service.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace twitch_chat {

struct Badge { std::string name, version; };
struct Emote {
    std::string id;
    // UTF-8 byte offsets [begin,end), accepted only after safe Unicode conversion.
    size_t begin = 0, end = 0;
};
struct Message {
    std::string id, user_id, login, display_name, text;
    uint32_t color = 0;  // RGB; 0 means no valid server-provided colour
    std::vector<Badge> badges;
    std::vector<Emote> emotes;
    bool action = false, highlighted = false, system = false, local_echo = false;
    std::string reward_id, reply_to, reply_name, reply_text, reply_user_id;
};
struct Room {
    std::string id;
    int slow_seconds = 0, followers_minutes = -1;
    bool subscribers_only = false, emote_only = false, unique_only = false;
};
enum State { STOPPED, SIGN_IN_REQUIRED, CHAT_PERMISSION_REQUIRED, CONNECTING, CONNECTED, RECONNECTING, FAILED };
struct Snapshot {
    uint64_t revision = 0;
    State state = STOPPED;
    std::string channel, error;
    std::vector<Message> messages;  // bounded to the newest 200 messages
    Room room;
    bool writable = false;
};

// Main-thread calls. start/stop only signal the dedicated worker; they do not do
// network work or wait for a connection. Repeating start for the same active
// channel/account is harmless. retry starts a fresh connection explicitly.
void start(const std::string& channel_login);
void retry();
void stop();
// Cancels chat and waits up to wait_ms for the worker, joining it on success.
// A false result retains the joinable worker: keep HTTP/SDL/account/manager state
// alive and call again before shared-runtime teardown. It never detaches work.
bool shutdown(int wait_ms = 3000);
uint64_t revision();
bool snapshot(Snapshot& out);  // leaves out unchanged when its revision is current
// Only invoke after an explicit user Send action. Rejects line/control injection,
// disconnected sessions, stale accounts, excessive length and rate-limit bursts.
bool send(const std::string& text, std::string& error, const std::string& reply_to = "");

}  // namespace twitch_chat
