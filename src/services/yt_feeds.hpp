// The slow YouTube answers (several requests each) for a page that may be left before they are in: the same as in youtube.hpp and
// yt_recs.hpp, with a flag that ends them. The flag is a tasks::Scope's token(): false once the page is gone. Their requests end
// within a second then and the worker is free for the next page. An empty flag is never false.
#pragma once

#include <atomic>
#include <memory>
#include <string>

#include "services/youtube.hpp"

namespace youtube {

using Alive = std::shared_ptr<std::atomic<bool>>;
inline bool gone(const Alive& alive) { return alive && !alive->load(); }

// How long the reason a shelf couldn't be made is given to the next one who asks, in seconds, instead of asking the network
// again: three pages want the same shelves, and each would hold a worker for as long as the first.
constexpr double FAILURE_KEPT = 30;
// Whether that is worth it for this one, which took so many seconds. Not when it came at once, which costs nothing to try again,
// nor when the app itself cut the requests (HOME, a lost connection): they go through as soon as it is back.
bool remember_failure(const std::string& error, double took);

Results search(const std::string& query, const std::string& params, const std::string& continuation, const Alive& alive);
Results related(const std::string& video_id, const Alive& alive);
Results channel_videos(const std::string& channel_id, const Alive& alive);
Results trending(const Alive& alive);

}  // namespace youtube

namespace yt_recs {

youtube::Results for_you(const youtube::Alive& alive);
youtube::Results topic_feed(const std::string& topic, const std::string& fallback_query, const youtube::Alive& alive);

}  // namespace yt_recs
