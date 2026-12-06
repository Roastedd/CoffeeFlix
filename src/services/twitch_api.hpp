#pragma once

#include <atomic>
#include <memory>

#include "services/twitch.hpp"

namespace twitch_api {
struct Channel {
    twitch::Stream stream;
    std::string id, description, language, started_at, followed_at;
    bool ok = false, following_known = false, following = false, cancelled = false;
    std::string error, follow_error;
};

// Validated official channel URL, suitable for a QR handoff. No credentials or
// automatic follow/unfollow: Twitch removed those write APIs in July 2021.
std::string channel_url(const std::string& login);
// Read-only official profile/channel/live metadata and this account's follow
// status. All responses are bounded and guarded against cancellation/owner changes.
// A metadata/status 401 never revokes the main account or impersonates "not following".
Channel channel(const std::string& login, std::shared_ptr<std::atomic<bool>> alive = {});
// Official account follows, independent of CoffeeFlix's local favorites.
// All pages are collected (bounded); an incomplete/error response never looks like an empty list.
twitch::Streams followed(bool live_only, std::shared_ptr<std::atomic<bool>> alive = {});
}
