// On-device YouTube recommendations, in the spirit of Flow's FlowNeuro: learns from what you
// watch (and how much of it), skip, search for and subscribe to, and builds a "For you" feed
// from videos related to ones you enjoyed, your subscriptions' uploads and searches for your
// interests. Everything stays in the local store; there is no account and nothing is sent anywhere.
#pragma once

#include <string>
#include <vector>

#include "services/youtube.hpp"

namespace yt_recs {

// Signals. Safe to call from any thread.
void on_watch(const youtube::Video& v, double watched_seconds, bool finished);
void on_search(const std::string& query);
void on_subscribe(const std::string& channel_id, bool subscribed);
void not_interested(const youtube::Video& v);

// True once there's something to personalise with (watches, searches or subscriptions).
bool has_profile();
// Bumped by every signal, so screens know when to rebuild their feed.
int version();
void reset();
// Takes searches back out of what was learned: the searches themselves and the words they taught (the "Try searching for"
// ideas and the For you feed are built from those words). `queries` are the ones forgotten (also dropped from the list kept
// here); `everything` forgets every search kept here as well. Words from watched videos that match a forgotten word go with it.
void forget_searches(const std::vector<std::string>& queries, bool everything);

// Builds the feed. Blocks on the network: run it on a task thread.
youtube::Results for_you();

// A topic's page (Music, Gaming...: the English name of youtube::topics() and its popular search), built from what
// was watched in that category, with the popular list filling up. Without a history in it, the popular list less
// whatever is made for another country (services/locale_bias). Blocks on the network.
youtube::Results topic_feed(const std::string& topic, const std::string& fallback_query);

// What Discover is built from.
struct Profile {
    std::vector<youtube::Video> watched;     // enjoyed lately, newest first, one per channel
    std::vector<youtube::Channel> channels;  // the ones watched most (id and name)
    std::vector<std::string> searches;       // newest first
    std::vector<std::string> interests;      // the strongest words from titles and searches
};
Profile profile();
// Watched already, or turned down with "Not interested".
bool hidden(const youtube::Video& v);

}  // namespace yt_recs
