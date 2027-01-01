// Pieces shared by the YouTube screens: feeds, cards, the "More" menu, and the local library
// (subscriptions, Watch later, history, saved playlists). Signing in is optional: it adds the
// account's recommendations, subscriptions feed and channels.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "app/app.hpp"
#include "core/tasks.hpp"
#include "screens/widgets.hpp"
#include "services/youtube.hpp"
#include "services/yt_feeds.hpp"

namespace screens {
namespace yt {

// A lazily loaded list of videos with pagination.
struct Feed {
    youtube::Results res;
    bool loading = false, loaded = false;
    // With a `cache_key` the feed's first page is kept on the card (services/yt_feed_cache): load() shows last time's at once
    // (`stale`) and replaces it when the new one arrives, and keeps it when the new one fails.
    std::string cache_key;
    bool stale = false;
    tasks::Scope scope;
    std::function<youtube::Results(const std::string& continuation)> fetch;
    // The first page of a feed that takes several requests, instead of `fetch`: they end when the page is left (`scope`'s token).
    std::function<youtube::Results(const youtube::Alive& alive)> fetch_first;

    void load();
    void more();
    void reload();
    void remove(const std::string& video_id);
};

CardInfo video_card(const youtube::Video& v);
CardInfo playlist_card(const youtube::Playlist& p);

// Plays a video (and remembers it in the history).
void play(const youtube::Video& v);
// Plays a list in order from `index`, e.g. a playlist.
void play_all(const std::vector<youtube::Video>& list, int index);

// --- subscriptions ---------------------------------------------------------------------
// Signed in, these are the account's channels (as last loaded) plus any subscribed to only on
// this console; subscribing changes the account.
bool subscribed(const std::string& channel_id);
// Subscribes or unsubscribes, with a toast. `avatar` may be empty.
void set_subscribed(const std::string& channel_id, const std::string& name, const std::string& avatar, bool on);
std::vector<youtube::Channel> subscriptions();
// Loads the account's channels again (any thread); returns subscriptions() when it worked.
youtube::ChannelResults load_account_channels();
bool account_channels_fresh();  // loaded in the last few minutes
// Refreshes stored names and avatars from channel headers.
void update_channels(const std::vector<youtube::Channel>& channels);
// Signed in: channels followed only on this console (from before signing in, or imported).
std::vector<youtube::Channel> local_subscriptions();
// Subscribes the account to them in the background, with a toast when it's done.
void copy_subscriptions_to_account();
bool copying_subscriptions();

// Imports subscriptions from a Google Takeout CSV or NewPipe/LibreTube JSON export in the app's
// folder; returns a message for a toast.
std::string import_subscriptions();
std::string export_subscriptions();

// --- account (optional) ---------------------------------------------------------------------
std::unique_ptr<app::Screen> make_sign_in();
// Opens sign-in, or offers the other accounts, another sign-in and signing out.
void account_menu();
// "For you": YouTube's own recommendations when signed in, otherwise the ones learned on this
// console (yt_recs). Blocks on the network.
youtube::Results for_you(const std::string& continuation = "");
bool has_for_you();

// --- library ------------------------------------------------------------------------------
bool in_watch_later(const std::string& video_id);
void set_watch_later(const youtube::Video& v, bool on);
std::vector<youtube::Video> watch_later();
std::vector<youtube::Video> history();
void remove_from_history(const std::string& video_id);
void clear_history();
bool playlist_saved(const std::string& playlist_id);
void set_playlist_saved(const youtube::Playlist& p, bool on);
std::vector<youtube::Playlist> saved_playlists();

// The X menu for a video. `removed` runs after "Not interested" so the caller can drop the video
// from what it shows; `extra` items go at the end (e.g. "Remove from history").
struct MenuOptions {
    bool show_channel = true;
    std::function<void()> removed;
    std::vector<MenuItem> extra;
};
void video_menu(const youtube::Video& v, MenuOptions opts = MenuOptions());

// --- comments -------------------------------------------------------------------------------
// The comments beside a playing video (the player shrinks the video to make room).
class CommentsPanel {
public:
    CommentsPanel();
    ~CommentsPanel();
    // Loads the video's comments (kept when it's the same video) and focuses the panel.
    void show(const std::string& video_id);
    // Draws the panel in `r` and handles its input. `switch_label`/`switch_to`: a chip at the top that goes to Up next.
    void frame(const Rect& r, float alpha, const char* switch_label = nullptr, const std::function<void()>& switch_to = {});
    // B: from a comment's replies back to the list. False when there's nothing to go back to.
    bool back();

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

// --- up next -------------------------------------------------------------------------------
// The suggestions beside a playing video, in the comments' place: pick one and it plays.
class RelatedPanel {
public:
    RelatedPanel();
    ~RelatedPanel();
    // Loads what comes next to this video (kept for the same one) and focuses the list.
    void show(const std::string& video_id);
    // Draws the panel in `r`. `switch_label`/`switch_to`: a chip at the top that goes to the comments.
    void frame(const Rect& r, float alpha, const std::function<void(const youtube::Video&)>& play, const char* switch_label,
               const std::function<void()>& switch_to);
    // Asks for a video's suggestions in the background, so the list is there when it is opened.
    static void warm(const std::string& video_id);

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

// --- screens -------------------------------------------------------------------------------
std::unique_ptr<app::Screen> make_channel(const std::string& id, const std::string& name, const std::string& avatar = "");
std::unique_ptr<app::Screen> make_playlist(const std::string& id, const std::string& title);
std::unique_ptr<app::Screen> make_subscriptions();
// Where YouTube's search bar goes: recent searches and ideas first, the keyboard from there.
std::unique_ptr<app::Screen> make_search_page();
// The results of a search, with filters and YouTube's suggested searches.
std::unique_ptr<app::Screen> make_search_results(const std::string& query);
std::unique_ptr<app::Screen> make_library();

}  // namespace yt
}  // namespace screens
