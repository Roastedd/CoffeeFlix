// Official VOD catalog + anonymous playback for public, finalized recordings.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace player { struct Source; }
namespace store { struct Resume; }

namespace twitch_vod {

struct Video {
    std::string id, channel_id, login, name, title, preview, published_at, type;
    double duration = 0;
    int views = 0;
    // Only explicit metadata restriction, never a claim of subscriber access.
    bool restricted = false;
};
struct Page {
    std::vector<Video> items;
    std::string cursor, error;
    bool ok = false, cancelled = false;
};

// One bounded official Helix page (30 items), guarded by account ownership and
// cancellation. The caller caps/deduplicates further explicit pages.
Page channel_videos(const std::string& broadcaster_id, const std::string& cursor = {},
                    std::shared_ptr<std::atomic<bool>> alive = {});

// Dedicated stable service/id: finite seeking/resume, no live IRC. A fresh
// anonymous token/manifest is acquired on every reopen; account OAuth is never
// attached to GQL, Usher or CDN resources. Restricted access is not bypassed.
player::Source make_source(const Video& video);
// Rehydrate bounded metadata + finite start only. Saved media URLs/tokens are
// never used; malformed saved identity fails locally before any request.
player::Source source_from_resume(const store::Resume& saved);

}  // namespace twitch_vod
