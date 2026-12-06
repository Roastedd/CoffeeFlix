// The first page of each of the YouTube page's feeds, kept on the card (yt-feeds.json) so the page opens with last time's shelves
// at once and the network brings the new ones: on a bad link the page used to be empty for as long as the slowest of thirty
// requests took (44 s was seen), or showed "Couldn't reach YouTube" when they failed. Per Wii U profile; never for a kids profile.
#pragma once

#include <cstdint>
#include <string>

#include "services/youtube.hpp"

namespace yt_feed_cache {

// Blocking (it reads the card the first time): call from a worker. False when nothing is kept for `key`.
bool load(const std::string& key, youtube::Results& out, int64_t& age_seconds);
// Keeps the first page of a feed. Any thread; the file is written at most every ten seconds, from the thread that asks.
void save(const std::string& key, const youtube::Results& res);
void clear();

// For the tests: where it lives.
void configure(const std::string& path);

}  // namespace yt_feed_cache
