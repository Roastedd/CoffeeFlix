// CoffeeFlix's own public Twitch OAuth client. No web-player credentials or channel-points APIs.
#pragma once

#include <cstdint>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace twitch_account {

struct Code {
    bool ok = false;
    std::string error, device_code, user_code, url;
    int interval = 5, expires_in = 0;
    uint64_t generation = 0;
    bool enable_chat = false;
};
enum Poll { WAITING, SIGNED_IN, FAILED };

bool configured();
std::string client_id();
// Worker calls. Poll owns no UI pointers; late approvals are rejected after cancellation/switching.
Code request_code(bool enable_chat = false);
Poll poll(const Code& code, int& interval, std::string& error);
void cancel_sign_in();

bool signed_in();
std::string name();
// Cached validated identity for UI use. These never authorize or use the network.
std::string login();
std::string user_id();
std::string photo();
int version();
void reload();                // after changing the console user/profile
void tick();                  // main thread: schedules startup/hourly validation
void sign_out();              // local sign-out immediately; revoke access token in background

// Validated credentials for official APIs and IRC. They must never be passed to
// the anonymous playback resolver or media hosts. Any explicit experimental
// private-client diagnostic remains isolated from normal account/chat playback.
struct Auth {
    std::string access, client, user;
    uint64_t generation = 0;
    std::string login = {};
    std::vector<std::string> scopes = {};
};
Auth authorize(bool renew, std::string& error);
Auth authorize(bool renew, std::string& error, const std::shared_ptr<std::atomic<bool>>& alive);
Auth authorize_chat(bool renew, std::string& error, std::shared_ptr<std::atomic<bool>> alive = {});
bool can_chat();
bool chat_authorization_needed();
bool current(const Auth& auth);
void reject(const Auth& auth);  // Helix rejected this exact current token after a refresh
std::string access_token(bool renew, std::string& error);
std::vector<std::string> secrets();  // recent tokens/codes, including ones rotated or cancelled this run

}  // namespace twitch_account
