// Public chat artwork metadata. Images are requested lazily by the UI through
// images::get(); this worker helper neither decodes artwork nor starts threads.
#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace twitch_chat_assets {

struct Emote {
    std::string name, url, provider;
    bool zero_width = false;
};

struct Assets {
    std::map<std::string, Emote> emotes;
    std::map<std::string, std::string> badges;  // badge_key(set, version) -> image URL
    std::vector<std::string> unavailable_providers;
    bool cancelled = false, truncated = false, permission_required = false;
};

// Global/channel BTTV, FrankerFaceZ and 7TV static emotes, plus official Twitch badges when
// the account is available. channel_id is a numeric Twitch room ID (empty: globals).
// Provider failures are independent and non-fatal. Results are metadata-bounded;
// successful public data is cached for five minutes, failures only briefly.
Assets fetch(const std::string& channel_id, std::shared_ptr<std::atomic<bool>> alive = {});

// Official emotes available to this signed-in user (including this room's follower
// emotes). Call only when opening the picker, separately from public chat artwork.
// Needs optional user:read:emotes consent; never fetches images or private APIs.
// Account/room-scoped metadata is cached for five minutes and pagination is bounded.
Assets fetch_user_emotes(const std::string& channel_id, std::shared_ptr<std::atomic<bool>> alive = {});

// Native emote spans already carry their Twitch ID; no metadata request needed.
// Empty for malformed IDs. These URLs never include account credentials.
std::string native_emote_url(const std::string& id);
std::string badge_key(const std::string& set, const std::string& version);
void clear_cache();

}  // namespace twitch_chat_assets
