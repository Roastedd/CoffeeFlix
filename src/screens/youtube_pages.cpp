// YouTube channel and playlist pages, subscriptions, the library (Watch later, history, saved
// playlists) and the per-video "More" menu. All of it is stored locally; a signed-in account
// adds its own subscriptions and recommendations.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include "core/sleep_timer.hpp"
#include "core/i18n.hpp"
#include "core/json.hpp"
#include "core/store.hpp"
#include "services/kids.hpp"
#include "core/util.hpp"
#include "gfx/images.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"
#include "player/player.hpp"
#include "screens/end_card.hpp"
#include "screens/screens.hpp"
#include "screens/youtube_common.hpp"
#include "services/yt_feed_cache.hpp"
#include "services/yt_account.hpp"
#include "services/yt_recs.hpp"
#include "ui/ui.hpp"

namespace screens {
namespace yt {

using namespace ui;

const char* const SUBS = "yt_channel";                  // subscribed to on this console
const char* const ACCOUNT_SUBS = "yt_account_channel";  // the signed-in account's, as last loaded
const char* const LATER = "yt_later";
const char* const WATCHED = "yt_watched";
const char* const PLAYLISTS = "yt_playlist";

// --- feed -------------------------------------------------------------------------------------

void Feed::load() {
    if (loading || loaded) return;
    loading = true;
    auto f = fetch;
    if (fetch_first) f = [first = fetch_first, alive = scope.token()](const std::string&) { return first(alive); };
    const std::string key = cache_key.empty() ? std::string() : store::active_profile() + "|" + cache_key;
    auto fresh = std::make_shared<std::atomic<bool>>(false);  // the new answer came: the kept one is no longer wanted
    if (!key.empty()) {
        // What was kept, from the card's worker (it isn't read on the main thread), shown until the network answers.
        scope.run<youtube::Results>([key] {
            youtube::Results kept;
            int64_t age = 0;
            if (!yt_feed_cache::load(key, kept, age)) kept = youtube::Results();
            return kept;
        }, [this, fresh](youtube::Results kept) {
            if (fresh->load() || kept.items.empty() || !res.items.empty()) return;
            res = std::move(kept);
            stale = true;
            loaded = true;  // shelves show it; `loading` stays on until the new one is in
        }, tasks::LOCAL);  // (not behind the other shelves' requests)
    }
    const double began = util::now_seconds();
    scope.run<youtube::Results>([f, key, began] {
        youtube::Results r = f("");
        if (!key.empty() && r.ok && !r.items.empty()) yt_feed_cache::save(key, r);
        const double took = util::now_seconds() - began;
        if (took > 5.0) log_message(LOG_WARNING, "YouTube", "A shelf (%s) took %.1f s: %zu videos%s", key.empty() ? "uncached" : key.c_str(), took,
                                    r.items.size(), r.error.empty() ? "" : (" (" + r.error + ")").c_str());
        return r;
    }, [this, fresh](youtube::Results r) {
        fresh->store(true);
        // A failed answer doesn't wipe a shelf that is already showing last time's.
        if (stale && r.items.empty() && !r.error.empty()) {
            // keep what is shown
        } else {
            res = std::move(r);
        }
        stale = false;
        loading = false;
        loaded = true;
    });
}

void Feed::more() {
    if (loading || res.continuation.empty()) return;
    loading = true;
    auto f = fetch;
    std::string c = res.continuation;
    scope.run<youtube::Results>([f, c] { return f(c); }, [this](youtube::Results r) {
        loading = false;
        res.continuation = r.continuation;
        for (auto& v : r.items) {
            bool dup = std::any_of(res.items.begin(), res.items.end(), [&](const youtube::Video& o) { return o.id == v.id; });
            if (!dup) res.items.push_back(std::move(v));
        }
    });
}

void Feed::reload() {
    scope.reset();
    loading = loaded = false;
    res = youtube::Results();
    load();
}

void Feed::remove(const std::string& video_id) {
    res.items.erase(std::remove_if(res.items.begin(), res.items.end(),
                                   [&](const youtube::Video& v) { return v.id == video_id; }),
                    res.items.end());
}

// --- cards and playback ----------------------------------------------------------------------

CardInfo video_card(const youtube::Video& v) {
    CardInfo c;
    c.image = youtube::thumbnail(v);
    c.image_w = 360;
    c.title = v.title;
    std::string sub = v.channel;
    if (!v.views.empty()) sub += (sub.empty() ? "" : " \xC2\xB7 ") + v.views;
    if (!v.published.empty()) sub += (sub.empty() ? "" : " \xC2\xB7 ") + v.published;
    c.subtitle = sub;
    c.badge = v.live ? "" : youtube::duration_label(v);
    c.live = v.live;
    c.icon = ic::SMART_DISPLAY;
    double pos = store::resume_position("youtube", v.id);
    if (pos > 0) c.progress = 0.35f;
    return c;
}

CardInfo playlist_card(const youtube::Playlist& p) {
    CardInfo c;
    c.image = p.thumbnail;
    c.image_w = 360;
    c.title = p.title;
    c.subtitle = p.channel;
    c.badge = p.count;
    c.icon = ic::PLAYLIST_PLAY;
    return c;
}

namespace {

// Videos are stored as favorites: extra = channel id, duration, views, published, live.
store::Fav to_fav(const youtube::Video& v) {
    std::string extra = v.channel_id + "\x1f" + v.duration + "\x1f" + v.views + "\x1f" + v.published + "\x1f" +
                        (v.live ? "1" : "");
    return store::Fav{v.id, v.title, v.channel, youtube::thumbnail(v.id), extra};
}

youtube::Video from_fav(const store::Fav& f) {
    youtube::Video v;
    v.id = f.id;
    v.title = f.title;
    v.channel = f.subtitle;
    std::vector<std::string> p = util::split(f.extra, '\x1f');
    if (p.size() > 0) v.channel_id = p[0];
    if (p.size() > 1) v.duration = p[1];
    if (p.size() > 2) v.views = p[2];
    if (p.size() > 3) v.published = p[3];
    if (p.size() > 4) v.live = p[4] == "1";
    return v;
}

std::vector<youtube::Video> videos_in(const char* list) {
    std::vector<youtube::Video> out;
    for (const store::Fav& f : store::favs(list)) out.push_back(from_fav(f));
    return out;
}

void remember_watched(const youtube::Video& v) {
    store::fav_set(WATCHED, to_fav(v), true);
    store::fav_trim(WATCHED, 200);
}

}  // namespace

namespace {
class YoutubeAutoplayScreen : public app::Screen {
public:
    explicit YoutubeAutoplayScreen(youtube::Video video) { begin(std::move(video)); }
    bool fullscreen() const override { return true; }
    bool draws_background() const override { return true; }
    app::Section section() const override { return app::SEC_YOUTUBE; }
    // The GamePad remote: the video on the TV and its controls on the GamePad, until it ends (then the
    // card with the next video is the GamePad's, with the TV black).
    bool tv_scene() const override { return player::state() != player::ENDED && video_ && video_->tv_scene(); }
    bool redraws_pad_background() const override { return tv_scene() && video_->redraws_pad_background(); }
    void on_enter() override { if (video_) video_->on_enter(); }
    bool on_back() override { return player::state() != player::ENDED && video_ && video_->on_back(); }
    void frame() override {
        const bool kids = store::kids_profile();  // a kids profile asks for nothing to play next
        const bool autoplay = !kids && store::get_bool("yt_autoplay", true);
        const bool ended = player::state() == player::ENDED;
        if (!kids && !requested_ && !current_.live && player::started() &&
            (ended || (player::duration() > 0 && player::duration() - player::position() < 45))) load_next();
        if (!ended) {
            ended_at_ = 0;
            video_->frame();
        }
        // Picked on the GamePad remote's list: now the old player isn't in the middle of a frame. Nor behind a menu or the keyboard,
        // whose choices may still belong to it.
        if (queued_ && !covered()) {
            youtube::Video v = std::move(*queued_);
            queued_.reset();
            begin(std::move(v));
            return;
        }
        if (!ended) return;
        using namespace ui;
        gfx::fill_rect(Rect(0, 0, W, H), gfx::BLACK);
        if (auto tex = player::video_texture()) { auto r = player::fit_rect((int)W,(int)H); gfx::image_rotated(tex,Rect(r.x,r.y,r.w,r.h),player::video_rotation()); }
        const bool ready = !next_.id.empty();
        // With a menu or the keyboard open over this card the next one doesn't start: what was opened may belong to this player, and
        // a video starting under someone who is typing isn't wanted. The countdown begins once it is closed.
        if (loading_ || ended_at_ == 0 || covered()) ended_at_ = util::now_seconds();
        EndCard card;
        card.kind = EndKind::VIDEO;
        card.title = current_.title; card.subtitle = current_.channel;
        card.has_next = ready; card.loading = loading_; card.autoplay = autoplay;
        card.counting = ready && autoplay && !cancelled_ && !sleep_timer::end_pending();  // (not after the sleep timer's stop)
        card.elapsed = util::now_seconds() - ended_at_;
        if (ready) {
            card.next_title = next_.title; card.next_subtitle = next_.channel;
            card.next_overview = next_.views.empty() ? next_.published : next_.published.empty() ? next_.views : next_.views + " \xC2\xB7 " + next_.published;
            card.next_image = youtube::thumbnail(next_.id);
        }
        if (card.counting && card.elapsed >= END_COUNTDOWN) { begin(next_); return; }
        switch (draw_end_card(card)) {
            case EndAction::PLAY_NEXT: begin(next_); return;
            case EndAction::CANCEL: cancelled_=true; break;
            case EndAction::REPLAY: cancelled_=true; ended_at_=0; player::seek(0); break;
            case EndAction::TOGGLE_AUTOPLAY: store::set_bool("yt_autoplay",!autoplay); cancelled_=false; ended_at_=0; break;
            case EndAction::BACK: app::pop(); break;
            default: break;
        }
    }
private:
    static bool covered() { return menu_active() || prompt_active(); }
    void begin(youtube::Video video) {
        scope_.reset(); video_.reset(); current_=std::move(video); next_={}; requested_=loading_=cancelled_=false; ended_at_=0;
        if (seen_.size()>=100) seen_.clear();
        seen_.insert(current_.id); remember_watched(current_);
        player::open(youtube::make_source(current_));
        video_ = make_video_player({}, [this](const youtube::Video& v) { queued_ = v; });
        video_->on_enter();
    }
    void load_next() {
        requested_=loading_=true; const auto id=current_.id;
        scope_.run<youtube::Results>([id]{return youtube::related(id);},[this](youtube::Results result){
            loading_=false;
            for(auto& candidate:result.items) if(!candidate.live && !candidate.id.empty() && !seen_.count(candidate.id)) {next_=std::move(candidate);break;}
        });
    }
    youtube::Video current_,next_; std::set<std::string> seen_; tasks::Scope scope_;
    std::unique_ptr<app::Screen> video_; bool requested_=false,loading_=false,cancelled_=false; double ended_at_=0;
    std::optional<youtube::Video> queued_;
};
}

void play(const youtube::Video& v) { app::push(std::make_unique<YoutubeAutoplayScreen>(v)); }

void play_all(const std::vector<youtube::Video>& list, int index) {
    if (index < 0 || index >= (int)list.size()) return;
    std::vector<player::Source> queue;
    for (const youtube::Video& v : list) {
        player::Source s = youtube::make_source(v);
        // The queue moves on by itself: note each video that actually got watched.
        s.on_stop = [v, stop = s.on_stop](double position, bool finished) {
            if (position > 10 || finished) remember_watched(v);
            if (stop) stop(position, finished);
        };
        queue.push_back(std::move(s));
    }
    remember_watched(list[index]);
    play_video_queue(std::move(queue), index);
}

// --- subscriptions ----------------------------------------------------------------------------

namespace {

// Changes on their way to the account: {channel id, subscribed}. A list that loads meanwhile
// shows them rather than the state YouTube had before.
std::mutex g_account_m;
std::map<std::string, bool> g_pending;
double g_account_loaded = -1e9;
int g_account_version = -1;

bool on_account(const std::string& channel_id) {
    return yt_account::signed_in() && store::fav_has(ACCOUNT_SUBS, channel_id);
}

youtube::Channel channel_of(const store::Fav& f) {
    youtube::Channel c;
    c.id = f.id;
    c.name = f.title;
    // Older versions stored a video thumbnail here instead of the avatar.
    if (f.image.find("ytimg.com/vi/") == std::string::npos) c.avatar = f.image;
    return c;
}

}  // namespace

bool subscribed(const std::string& channel_id) { return store::fav_has(SUBS, channel_id) || on_account(channel_id); }

void set_subscribed(const std::string& channel_id, const std::string& name, const std::string& avatar, bool on) {
    if (channel_id.empty()) {
        toast(tr("Channel unavailable for this video"), ic::INFO);
        return;
    }
    std::string who = name.empty() ? tr("channel") : name;
    store::Fav f{channel_id, name, "", avatar, ""};
    yt_recs::on_subscribe(channel_id, on);
    // Signed out, or unsubscribing from a channel only this console follows.
    if (!yt_account::signed_in() || (!on && !on_account(channel_id))) {
        store::fav_set(SUBS, f, on);
        toast(on ? util::fmt(tr("Subscribed to %s"), who.c_str()) : util::fmt(tr("Unsubscribed from %s"), who.c_str()),
              on ? ic::CHECK_CIRCLE : ic::REMOVE);
        return;
    }
    // On the account: shown straight away, put back if YouTube turns it down.
    bool was_local = store::fav_has(SUBS, channel_id);
    store::fav_set(ACCOUNT_SUBS, f, on);
    if (!on) store::fav_set(SUBS, f, false);
    {
        std::lock_guard<std::mutex> lk(g_account_m);
        g_pending[channel_id] = on;
    }
    toast(on ? util::fmt(tr("Subscribed to %s"), who.c_str()) : util::fmt(tr("Unsubscribed from %s"), who.c_str()),
          on ? ic::CHECK_CIRCLE : ic::REMOVE);
    int version = yt_account::version();
    tasks::submit(tasks::API, [f, on, was_local, who, version]() -> std::function<void()> {
        std::string err;
        bool ok = youtube::account_subscribe(f.id, on, err);
        if (!ok) log_message(LOG_WARNING, "YouTube", "%s on the account failed: %s", on ? "Subscribing" : "Unsubscribing",
                             err.c_str());
        return [f, on, was_local, who, version, ok, err] {
            {
                std::lock_guard<std::mutex> lk(g_account_m);
                auto it = g_pending.find(f.id);
                if (it != g_pending.end() && it->second == on) g_pending.erase(it);
            }
            if (ok || yt_account::version() != version) return;
            store::fav_set(ACCOUNT_SUBS, f, !on);
            if (!on && was_local) store::fav_set(SUBS, f, true);
            yt_recs::on_subscribe(f.id, !on);
            toast(on ? util::fmt(tr("Couldn't subscribe to %s: %s"), who.c_str(), err.c_str())
                     : util::fmt(tr("Couldn't unsubscribe from %s: %s"), who.c_str(), err.c_str()),
                  ic::ERROR_OUTLINE, theme().bad);
        };
    });
}

std::vector<youtube::Channel> subscriptions() {
    std::vector<youtube::Channel> out;
    std::set<std::string> seen;
    if (yt_account::signed_in())
        for (const store::Fav& f : store::favs(ACCOUNT_SUBS))
            if (seen.insert(f.id).second) out.push_back(channel_of(f));
    for (const store::Fav& f : store::favs(SUBS))
        if (seen.insert(f.id).second) out.push_back(channel_of(f));
    return out;
}

std::vector<youtube::Channel> local_subscriptions() {
    std::vector<youtube::Channel> out;
    if (!yt_account::signed_in()) return out;
    std::set<std::string> on_account;
    for (const store::Fav& f : store::favs(ACCOUNT_SUBS)) on_account.insert(f.id);
    for (const store::Fav& f : store::favs(SUBS))
        if (!on_account.count(f.id)) out.push_back(channel_of(f));
    return out;
}

namespace {
std::atomic<bool> g_copying{false};
}

bool copying_subscriptions() { return g_copying; }

void copy_subscriptions_to_account() {
    std::vector<youtube::Channel> list = local_subscriptions();
    if (list.empty() || g_copying.exchange(true)) return;
    toast(tr("Adding your subscriptions to your account\xE2\x80\xA6"), ic::SYNC);
    int version = yt_account::version();
    tasks::submit(tasks::API, [list, version]() -> std::function<void()> {
        std::vector<store::Fav> added;
        std::string first_error;
        for (const youtube::Channel& c : list) {
            if (yt_account::version() != version) break;
            std::string err;
            if (youtube::account_subscribe(c.id, true, err)) {
                added.push_back(store::Fav{c.id, c.name, "", c.avatar, ""});
                yt_recs::on_subscribe(c.id, true);
            } else {
                log_message(LOG_WARNING, "YouTube", "Adding %s to the account failed: %s", c.id.c_str(), err.c_str());
                if (first_error.empty()) first_error = err;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));  // one at a time, like tapping each
        }
        log_message(LOG_OK, "YouTube", "Copied %zu of %zu subscriptions to the account", added.size(), list.size());
        size_t total = list.size();
        return [added, total, first_error, version] {
            g_copying = false;
            if (yt_account::version() != version) return;
            // Kept on the console too, so they're still there after signing out.
            for (const store::Fav& f : added) store::fav_set(ACCOUNT_SUBS, f, true);
            if (added.size() == total) toast(tr("Your subscriptions are on your YouTube account now"), ic::CLOUD_DONE);
            else toast(util::fmt(tr("Some channels couldn't be added: %s"), first_error.c_str()), ic::ERROR_OUTLINE, theme().bad);
        };
    });
}

bool account_channels_fresh() {
    std::lock_guard<std::mutex> lk(g_account_m);
    return g_account_version == yt_account::version() && util::now_seconds() - g_account_loaded < 10 * 60;
}

youtube::ChannelResults load_account_channels() {
    int version = yt_account::version();
    youtube::ChannelResults r = youtube::account_channels();
    if (!r.ok) return r;
    std::lock_guard<std::mutex> lk(g_account_m);
    if (yt_account::version() != version) {  // signed out or in again meanwhile
        r.ok = false;
        r.error = tr("The account changed");
        return r;
    }
    std::vector<store::Fav> list;
    for (const youtube::Channel& c : r.items) {
        auto p = g_pending.find(c.id);
        if (p == g_pending.end() || p->second) list.push_back(store::Fav{c.id, c.name, "", c.avatar, ""});
    }
    for (const auto& p : g_pending) {
        if (!p.second || std::any_of(list.begin(), list.end(), [&](const store::Fav& f) { return f.id == p.first; }))
            continue;
        for (const store::Fav& f : store::favs(ACCOUNT_SUBS))
            if (f.id == p.first) list.insert(list.begin(), f);
    }
    store::fav_replace(ACCOUNT_SUBS, list);
    g_account_loaded = util::now_seconds();
    g_account_version = version;
    r.items = subscriptions();
    return r;
}

youtube::Results for_you(const std::string& continuation) {
    if (yt_account::signed_in()) {
        if (!continuation.empty()) return youtube::account_home(continuation);
        // Home and the YouTube page both want it at the start: fetched once, kept 10 minutes.
        static std::mutex m;
        static youtube::Results cached;
        static int cached_version = -1;
        static double cached_at = -1e9;
        std::lock_guard<std::mutex> lk(m);
        int v = yt_account::version();
        if (v == cached_version && util::now_seconds() - cached_at < 10 * 60 && !cached.items.empty()) return cached;
        youtube::Results r = youtube::account_home();
        if (!r.items.empty()) {
            cached = r;
            cached_version = v;
            cached_at = util::now_seconds();
            return r;
        }
        log_message(LOG_WARNING, "YouTube", "The account's recommendations didn't load (%s), showing this console's",
                    r.error.c_str());
    }
    return continuation.empty() ? yt_recs::for_you() : youtube::Results();
}

bool has_for_you() { return yt_account::signed_in() || yt_recs::has_profile(); }

void update_channels(const std::vector<youtube::Channel>& channels) {
    for (const youtube::Channel& c : channels) {
        if (c.id.empty() || c.name.empty() || !subscribed(c.id)) continue;
        store::fav_update(SUBS, store::Fav{c.id, c.name, "", c.avatar, ""});
        store::fav_update(ACCOUNT_SUBS, store::Fav{c.id, c.name, "", c.avatar, ""});
    }
}

namespace {

std::string shown_path(const std::string& path) {
    const std::string sd = "/vol/external01/";
    return util::starts_with(path, sd) ? "sd:/" + path.substr(sd.size()) : path;
}

// One CSV line into fields ("quoted, with commas" allowed).
std::vector<std::string> csv_fields(const std::string& line) {
    std::vector<std::string> out(1);
    bool quoted = false;
    for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (quoted) {
            if (c == '"' && i + 1 < line.size() && line[i + 1] == '"') out.back() += '"', i++;
            else if (c == '"') quoted = false;
            else out.back() += c;
        } else if (c == '"') {
            quoted = true;
        } else if (c == ',') {
            out.emplace_back();
        } else if (c != '\r') {
            out.back() += c;
        }
    }
    return out;
}

std::string channel_id_in(const std::string& s) {
    size_t p = s.find("UC");
    while (p != std::string::npos) {
        std::string id = s.substr(p, 24);
        bool ok = id.size() == 24 && std::all_of(id.begin(), id.end(), [](char c) {
            return isalnum((unsigned char)c) || c == '-' || c == '_';
        });
        if (ok && (p == 0 || !isalnum((unsigned char)s[p - 1]))) return id;
        p = s.find("UC", p + 1);
    }
    return "";
}

}  // namespace

std::string import_subscriptions() {
    std::string dir = platform::data_dir();
    static const char* const FILES[] = {"subscriptions.csv", "subscriptions.json", "newpipe_subscriptions.json",
                                        "youtube_subscriptions.json"};
    std::vector<std::pair<std::string, std::string>> found;  // {id, name}
    std::string used;
    for (const char* name : FILES) {
        std::string data;
        if (!util::read_file(util::join_path(dir, name), data)) continue;
        used = name;
        if (util::ends_with(name, ".csv")) {
            // Google Takeout: "Channel Id,Channel Url,Channel Title" (the header is localized).
            for (const std::string& line : util::split(data, '\n')) {
                std::vector<std::string> f = csv_fields(line);
                std::string id = channel_id_in(f[0]);
                if (id.empty() && f.size() > 1) id = channel_id_in(f[1]);
                if (!id.empty()) found.emplace_back(id, f.size() > 2 ? util::trim(f[2]) : "");
            }
        } else {
            // NewPipe / LibreTube: {"subscriptions": [{"service_id": 0, "url": ".../channel/UC...", "name": "..."}]}
            json::Doc doc = json::Doc::parse(data);
            json_t* subs = json::at(doc.get(), {"subscriptions"});
            for (size_t i = 0; i < json::size(subs); i++) {
                json_t* s = json_array_get(subs, i);
                if (json::num(s, {"service_id"}, 0) != 0) continue;  // other NewPipe services
                std::string id = channel_id_in(json::str(s, {"url"}));
                if (!id.empty()) found.emplace_back(id, json::str(s, {"name"}));
            }
        }
        break;
    }
    if (used.empty())
        return util::fmt(tr("Put subscriptions.csv (Google Takeout) or a NewPipe export in %s"), shown_path(dir).c_str());
    int added = 0;
    // Oldest first, so the list ends up in the file's order.
    for (auto it = found.rbegin(); it != found.rend(); ++it) {
        if (subscribed(it->first)) continue;
        store::fav_set(SUBS, store::Fav{it->first, it->second, "", "", ""}, true);
        yt_recs::on_subscribe(it->first, true);
        added++;
    }
    if (found.empty()) return util::fmt(tr("No channels found in %s"), used.c_str());
    if (added == 0) return util::fmt(tr("Already subscribed to everything in %s"), used.c_str());
    return util::fmt(added == 1 ? tr("Imported %d channel from %s") : tr("Imported %d channels from %s"), added, used.c_str());
}

std::string export_subscriptions() {
    json_t* list = json_array();
    for (const youtube::Channel& c : subscriptions()) {
        json_t* o = json_object();
        json_object_set_new(o, "service_id", json_integer(0));
        json_object_set_new(o, "url", json_string(("https://www.youtube.com/channel/" + c.id).c_str()));
        json_object_set_new(o, "name", json_string(c.name.c_str()));
        json_array_append_new(list, o);
    }
    size_t n = json_array_size(list);
    json_t* root = json_object();
    json_object_set_new(root, "app_version", json_string("0.24.0"));  // NewPipe's format, for other apps
    json_object_set_new(root, "app_version_int", json_integer(990));
    json_object_set_new(root, "subscriptions", list);
    char* text = json_dumps(root, JSON_INDENT(2));
    json_decref(root);
    std::string path = util::join_path(platform::data_dir(), "youtube_subscriptions.json");
    bool ok = text && util::write_file_atomic(path, text);
    free(text);
    if (!ok) return util::fmt(tr("Couldn't write %s"), shown_path(path).c_str());
    return util::fmt(n == 1 ? tr("Saved %d channel to %s") : tr("Saved %d channels to %s"), (int)n, shown_path(path).c_str());
}

// --- library ------------------------------------------------------------------------------------

bool in_watch_later(const std::string& video_id) { return store::fav_has(LATER, video_id); }

void set_watch_later(const youtube::Video& v, bool on) {
    store::fav_set(LATER, to_fav(v), on);
    toast(on ? tr("Saved to Watch later") : tr("Removed from Watch later"), on ? ic::WATCH_LATER : ic::REMOVE);
    // Signed in, the account's Watch later changes too (the list here stays this console's).
    if (!yt_account::signed_in()) return;
    std::string id = v.id;
    tasks::submit(tasks::API, [id, on]() -> std::function<void()> {
        std::string err;
        if (youtube::account_watch_later(id, on, err)) return nullptr;
        log_message(LOG_WARNING, "YouTube", "Watch later on the account: %s", err.c_str());
        return [err] { toast(util::fmt(tr("Couldn't update Watch later on your account: %s"), err.c_str()), ic::ERROR_OUTLINE, theme().bad); };
    });
}

std::vector<youtube::Video> watch_later() { return videos_in(LATER); }
std::vector<youtube::Video> history() { return videos_in(WATCHED); }

void remove_from_history(const std::string& video_id) {
    store::fav_set(WATCHED, store::Fav{video_id, "", "", "", ""}, false);
}

void clear_history() { store::fav_clear(WATCHED); }

bool playlist_saved(const std::string& playlist_id) { return store::fav_has(PLAYLISTS, playlist_id); }

void set_playlist_saved(const youtube::Playlist& p, bool on) {
    store::fav_set(PLAYLISTS, store::Fav{p.id, p.title, p.channel, p.thumbnail, p.count}, on);
    toast(on ? tr("Saved to your library") : tr("Removed from your library"), on ? ic::PLAYLIST_ADD_CHECK : ic::REMOVE);
}

std::vector<youtube::Playlist> saved_playlists() {
    std::vector<youtube::Playlist> out;
    for (const store::Fav& f : store::favs(PLAYLISTS)) {
        youtube::Playlist p;
        p.id = f.id;
        p.title = f.title;
        p.channel = f.subtitle;
        p.thumbnail = f.image;
        p.count = f.extra;
        out.push_back(p);
    }
    return out;
}

// --- the "More" menu ------------------------------------------------------------------------------

void video_menu(const youtube::Video& v, MenuOptions o) {
    std::vector<MenuItem> items;
    if (o.show_channel && !v.channel_id.empty())
        items.push_back({tr("Go to channel"), ic::ACCOUNT_CIRCLE,
                         [v] { app::push(make_channel(v.channel_id, v.channel)); }});
    if (!v.channel_id.empty()) {
        bool sub = subscribed(v.channel_id);
        items.push_back({sub ? tr("Unsubscribe") : tr("Subscribe"), sub ? ic::REMOVE : ic::PERSON_ADD,
                         [v, sub] { set_subscribed(v.channel_id, v.channel, "", !sub); }});
    }
    bool later = in_watch_later(v.id);
    items.push_back({later ? tr("Remove from Watch later") : tr("Save to Watch later"), ic::WATCH_LATER,
                     [v, later] { set_watch_later(v, !later); }});
    if (!v.live)
        items.push_back({tr("Play from the start"), ic::REPLAY_10, [v] {
                             store::resume_remove("youtube", v.id);
                             play(v);
                         }});
    items.push_back({tr("Not interested"), ic::THUMB_DOWN, [v, removed = o.removed] {
                         yt_recs::not_interested(v);
                         if (removed) removed();
                         toast(tr("Got it, you'll see less like this"), ic::CHECK_CIRCLE);
                     }});
    for (MenuItem& e : o.extra) items.push_back(std::move(e));
    std::string sub = v.channel;
    if (!v.duration.empty() && !v.live) sub += (sub.empty() ? "" : " \xC2\xB7 ") + youtube::duration_label(v);
    show_menu(v.title, sub, std::move(items));
}

namespace {

// --- shared drawing ---------------------------------------------------------------------------

// Round avatar with a placeholder while it loads (or when there is none).
void draw_avatar(const std::string& url, const Rect& r) {
    const Theme& t = theme();
    const images::Image* img = url.empty() ? nullptr : images::get(url, (int)r.w * 2, (int)r.h * 2);
    if (img && img->ready) {
        gfx::image_cover(img->tex, img->w, img->h, r, r.w * 0.5f);
    } else {
        gfx::fill_rrect_vgrad(r, r.w * 0.5f, t.accent, t.accent2);
        text::icon(ic::PERSON, r.w * 0.45f, r.cx(), r.cy(), gfx::WHITE);
    }
}

// Channel banners come 2560 wide; ask for a size the screen can use.
std::string banner_url(std::string url) {
    size_t p = url.find("=w");
    if (p == std::string::npos) return url;
    size_t e = p + 2;
    while (e < url.size() && isdigit((unsigned char)url[e])) e++;
    return url.substr(0, p) + "=w1280" + url.substr(e);
}

std::string joined(std::initializer_list<std::string> parts) {
    std::string out;
    for (const std::string& p : parts)
        if (!p.empty()) out += (out.empty() ? "" : "  \xC2\xB7  ") + p;
    return out;
}

GridSpec video_grid(Feed& f, bool on_channel) {
    GridSpec gs;
    gs.count = (int)f.res.items.size();
    gs.cols = 3;
    gs.item_w = 336;
    gs.gap_x = 26;
    gs.loading = f.loading;
    gs.item = [&f](int i) { return video_card(f.res.items[i]); };
    gs.on_click = [&f](int i) { play(f.res.items[i]); };
    gs.on_focus = [&f](int i) { set_backdrop(youtube::thumbnail_hq(f.res.items[i].id)); };
    if (!store::kids_profile()) gs.on_x = [&f, on_channel](int i) {  // no "More" menu for a kids profile
        MenuOptions o;
        o.show_channel = !on_channel;
        std::string id = f.res.items[i].id;
        o.removed = [&f, id] { f.remove(id); };
        video_menu(f.res.items[i], o);
    };
    gs.on_reach_end = [&f] { f.more(); };
    return gs;
}

// Empty/error state for a feed; returns the height used (0 when there are items).
float feed_state(Id id, Feed& f, float x, float y, const char* empty_title, const char* empty_desc) {
    if (!f.loaded || !f.res.items.empty()) return 0;
    Rect r(x, y, W - x - 60, 260);
    if (f.res.error.empty()) {
        empty_state(r, ic::SMART_DISPLAY, empty_title, empty_desc);
    } else if (empty_state_action(id, r, ic::WIFI_OFF, tr("Couldn't reach YouTube"), f.res.error.c_str())) {
        f.reload();
    }
    return 310;
}

// --- channel page -------------------------------------------------------------------------------

class ChannelScreen : public app::Screen {
public:
    ChannelScreen(const std::string& id, const std::string& name, const std::string& avatar)
        : fetched_(std::make_shared<youtube::Channel>()) {
        ch_.id = id;
        ch_.name = name;
        ch_.avatar = avatar;
        // Stored avatar for subscribed channels shows up before the page loads.
        if (ch_.avatar.empty())
            for (const youtube::Channel& c : subscriptions())
                if (c.id == id) ch_.avatar = c.avatar;
        for (int t = 0; t < 3; t++) {
            youtube::Tab tab = (youtube::Tab)t;
            auto hdr = t == 0 ? fetched_ : nullptr;
            feeds_[t].fetch = [id, tab, hdr](const std::string& c) {
                return youtube::channel_tab(id, tab, c, c.empty() ? hdr.get() : nullptr);
            };
        }
        feeds_[0].load();
    }
    app::Section section() const override { return app::SEC_YOUTUBE; }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x(), cw = W - x0 - 60;
        Id g = id(id("ytchannel"), ch_.id);
        take_header();
        page_.begin(id(g, "page"));
        float y = page_.y(36);

        if (!ch_.banner.empty()) {
            Rect br(x0, y, cw, 150);
            const images::Image* img = images::get(banner_url(ch_.banner), 1280, 212);
            if (img && img->ready) {
                gfx::push_alpha(images::fade(img));
                gfx::image_cover(img->tex, img->w, img->h, br, 18);
                gfx::pop_alpha();
            } else {
                gfx::fill_rrect(br, 18, t.surface);
            }
            y += 172;
        }

        Rect av(x0, y, 104, 104);
        draw_avatar(ch_.avatar, av);
        float tx = av.r() + 28;
        Id ag = id(g, "actions");
        const bool kids = store::kids_profile();  // a kids profile only watches: nothing to subscribe to or look further into
        bool kids_exist = false;
        for (const auto& p : store::profiles()) kids_exist |= p.kids;
        const bool allow_offer = !kids && kids_exist;  // a grown-up can allow the channel for the kids profiles
        const bool allowed = kids::allowed(ch_.id);
        const char* allow_label = allowed ? tr("Allowed for kids") : tr("Allow for kids");
        const float allow_w = allow_offer ? measure_button(allow_label, allowed ? ic::CHECK : ic::ADD) : 0;
        bool sub = subscribed(ch_.id);
        const char* label = sub ? tr("Subscribed") : tr("Subscribe");
        float bw = kids ? 0.0f : measure_button(label, sub ? ic::CHECK : ic::PERSON_ADD);
        float tw = cw - (tx - x0) - bw - 30 - (allow_offer ? allow_w + 16 : 0);
        text::draw_fit(font::headline, tx, y + 4, tw, ch_.name.empty() ? tr("Channel") : ch_.name, t.text);
        text::draw_fit(font::body, tx, y + 50, tw, joined({ch_.handle, ch_.subscribers, ch_.videos}), t.text2);
        std::string desc = ch_.description.substr(0, ch_.description.find('\n'));
        if (!desc.empty()) text::draw_fit(font::small, tx, y + 80, tw, desc, t.text3);
        if (!kids && button(id(ag, "sub"), Rect(x0 + cw - bw, y + 26, bw, 52), label, sub ? ic::CHECK : ic::PERSON_ADD,
                            sub ? BTN_NORMAL : BTN_PRIMARY, ag, F_DEFAULT))
            set_subscribed(ch_.id, ch_.name, ch_.avatar, !sub);
        if (allow_offer && button(id(ag, "allow"), Rect(std::round(x0 + cw - bw - 16 - allow_w), std::round(y + 26) + 0.5f, std::ceil(allow_w), 52)  /* half a pixel down: on a whole pixel this see-through pill shows a hairline along its middle */, allow_label,
                                  allowed ? ic::CHECK : ic::ADD, BTN_NORMAL, ag)) {
            if (allowed) kids::remove(ch_.id);
            else if (!kids::add({ch_.id, ch_.name, ch_.avatar})) toast(tr("The kids' list is full"), ic::ERROR_OUTLINE);
            else toast(tr("Allowed for kids"), ic::CHECK_CIRCLE);
        }
        y += 132;

        static const char* const TABS[] = {N_("Videos"), N_("Shorts"), N_("Live"), N_("Playlists")};
        static const int ICONS[] = {ic::SMART_DISPLAY, ic::BOLT, ic::SENSORS, ic::PLAYLIST_PLAY};
        Id tg = id(g, "tabs");
        float cx = x0;
        for (int i = 0; i < (kids ? 0 : 4); i++) {  // a kids profile has the videos, no tabs
            const char* tab = tr(TABS[i]);
            float w = text::measure(font::small_bold, tab) + 64;
            if (chip(id(tg, (int64_t)i), Rect(cx, y, w, 44), tab, tab_ == i, tg, ICONS[i]) && tab_ != i) {
                tab_ = i;
                if (i < 3) feeds_[i].load();
                else load_playlists(false);
            }
            cx += w + 12;
        }
        y += kids ? 8 : 72;
        // The header and tabs aren't a shelf or grid: scroll back up to them when they're focused.
        if (focus_in_group(ag) || focus_in_group(tg)) page_.focus_range(0, y + page_.scroll());

        if (tab_ < 3) {
            Feed& f = feeds_[tab_];
            static const char* const EMPTY[] = {N_("No videos yet"), N_("No Shorts"), N_("No live streams")};
            float h = feed_state(id(g, "retry"), f, x0, y, tr(EMPTY[tab_]), tr("Nothing on this tab."));
            if (h > 0) {
                y += h;
            } else {
                name_videos(f);
                y += grid(id(id(g, "grid"), (int64_t)tab_), x0, y, video_grid(f, true), &page_);
            }
        } else {
            y += playlists_grid(g, x0, y);
        }
        page_.end(y + page_.scroll());
        if (kids) hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});  // no More menu there
        else hint_bar({{"A", tr("Select")}, {"X", tr("More")}, {"B", tr("Back")}});
    }

private:
    // The first Videos page brings the channel's header.
    void take_header() {
        if (have_header_ || !feeds_[0].loaded) return;
        const youtube::Channel& h = *fetched_;
        if (h.name.empty()) return;  // the load failed: Retry loads it again
        have_header_ = true;
        std::string avatar = h.avatar.empty() ? ch_.avatar : h.avatar;
        ch_ = h;
        ch_.avatar = avatar;
        if (subscribed(ch_.id)) update_channels({ch_});
    }

    // Channel pages leave the channel's name off each video.
    void name_videos(Feed& f) {
        if (ch_.name.empty()) return;
        for (youtube::Video& v : f.res.items)
            if (v.channel.empty()) v.channel = ch_.name;
    }

    float playlists_grid(Id g, float x0, float y) {
        if (!pl_loading_ && pl_.items.empty()) {
            Rect r(x0, y, W - x0 - 60, 260);
            if (pl_.error.empty())
                empty_state(r, ic::PLAYLIST_PLAY, tr("No playlists"), tr("This channel hasn't made any public playlists."));
            else if (empty_state_action(id(g, "plretry"), r, ic::WIFI_OFF, tr("Couldn't reach YouTube"), pl_.error.c_str()))
                load_playlists(false);
            return 310;
        }
        GridSpec gs;
        gs.count = (int)pl_.items.size();
        gs.cols = 3;
        gs.item_w = 336;
        gs.gap_x = 26;
        gs.loading = pl_loading_;
        gs.item = [this](int i) { return playlist_card(pl_.items[i]); };
        gs.on_click = [this](int i) { app::push(make_playlist(pl_.items[i].id, pl_.items[i].title)); };
        gs.on_focus = [this](int i) { set_backdrop(pl_.items[i].thumbnail); };
        gs.on_x = [this](int i) {
            youtube::Playlist p = pl_.items[i];
            if (p.channel.empty()) p.channel = ch_.name;
            bool saved = playlist_saved(p.id);
            show_menu(p.title, p.count, {{saved ? tr("Remove from library") : tr("Save to library"), ic::PLAYLIST_ADD,
                                          [p, saved] { set_playlist_saved(p, !saved); }}});
        };
        gs.on_reach_end = [this] { load_playlists(true); };
        return grid(id(g, "plgrid"), x0, y, gs, &page_);
    }

    void load_playlists(bool more) {
        if (pl_loading_ || (more ? pl_.continuation.empty() : pl_loaded_)) return;
        pl_loading_ = true;
        std::string id = ch_.id, c = more ? pl_.continuation : "";
        pl_scope_.run<youtube::PlaylistResults>([id, c] { return youtube::channel_playlists(id, c); },
                                                [this, more](youtube::PlaylistResults r) {
            pl_loading_ = false;
            if (!more) {
                pl_loaded_ = r.error.empty();  // Retry asks again after an error
                pl_ = std::move(r);
                return;
            }
            pl_.continuation = r.continuation;
            for (auto& p : r.items) pl_.items.push_back(std::move(p));
        });
    }

    youtube::Channel ch_;
    std::shared_ptr<youtube::Channel> fetched_;  // written by the first Videos load
    bool have_header_ = false;
    Feed feeds_[3];
    int tab_ = 0;
    youtube::PlaylistResults pl_;
    bool pl_loading_ = false, pl_loaded_ = false;
    tasks::Scope pl_scope_;
    Page page_;
};

// --- playlist page -------------------------------------------------------------------------------

class PlaylistScreen : public app::Screen {
public:
    PlaylistScreen(const std::string& id, const std::string& title) : fetched_(std::make_shared<youtube::Playlist>()) {
        info_.id = id;
        info_.title = title;
        for (const youtube::Playlist& p : saved_playlists())
            if (p.id == id) info_ = p;
        auto out = fetched_;
        feed_.fetch = [id, out](const std::string& c) {
            return youtube::playlist_videos(id, c, c.empty() ? out.get() : nullptr);
        };
        feed_.load();
    }
    app::Section section() const override { return app::SEC_YOUTUBE; }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x(), cw = W - x0 - 60;
        Id g = id(id("ytplaylist"), info_.id);
        if (!have_info_ && feed_.loaded) {
            have_info_ = true;
            if (!fetched_->title.empty()) {
                info_ = *fetched_;
                if (playlist_saved(info_.id))
                    store::fav_update(PLAYLISTS, store::Fav{info_.id, info_.title, info_.channel, info_.thumbnail, info_.count});
            }
        }
        page_.begin(id(g, "page"));
        float y = page_.y(52);

        Rect art(x0, y, 320, 180);
        gfx::shadow(art, 26, Color(0, 0, 0, 170));
        std::string thumb = !feed_.res.items.empty() ? youtube::thumbnail_hq(feed_.res.items[0].id) : info_.thumbnail;
        const images::Image* img = thumb.empty() ? nullptr : images::get(thumb, 480, 360);
        if (img && img->ready) gfx::image_cover(img->tex, img->w, img->h, art, 16);
        else {
            gfx::fill_rrect_vgrad(art, 16, t.accent, t.accent2);
            text::icon(ic::PLAYLIST_PLAY, 64, art.cx(), art.cy(), gfx::WHITE);
        }
        if (!thumb.empty()) set_backdrop(thumb);
        float tx = art.r() + 32, tw = x0 + cw - tx;
        std::string title = info_.title.empty() ? tr("Playlist") : info_.title;
        text::draw_wrapped(font::headline, Rect(tx, y, tw, 90), title, t.text, 2);
        float ty = y + text::measure_wrapped(font::headline, tw, title, 2) + 8;
        text::draw_fit(font::body, tx, ty, tw, joined({info_.channel, info_.count}), t.text2);
        Id ag = id(g, "actions");
        float by = y + 128, bx = tx;
        float pw = measure_button(tr("Play all"), ic::PLAY);
        if (button(id(ag, "play"), Rect(bx, by, pw, 52), tr("Play all"), ic::PLAY, BTN_PRIMARY, ag, F_DEFAULT))
            play_all(feed_.res.items, 0);
        bx += pw + 14;
        float sw = measure_button(tr("Shuffle"), ic::SHUFFLE);
        if (button(id(ag, "shuffle"), Rect(bx, by, sw, 52), tr("Shuffle"), ic::SHUFFLE, BTN_NORMAL, ag)) shuffle();
        bx += sw + 14;
        bool saved = playlist_saved(info_.id);
        const char* sl = saved ? tr("Saved") : tr("Save");
        if (button(id(ag, "save"), Rect(bx, by, measure_button(sl, ic::PLAYLIST_ADD), 52), sl,
                   saved ? ic::PLAYLIST_ADD_CHECK : ic::PLAYLIST_ADD, BTN_NORMAL, ag))
            set_playlist_saved(info_, !saved);
        y += 216;
        if (focus_in_group(ag)) page_.focus_range(0, y + page_.scroll());

        float h = feed_state(id(g, "retry"), feed_, x0, y, tr("This playlist is empty"),
                             tr("Its videos may be private or removed."));
        if (h > 0) {
            y += h;
        } else {
            GridSpec gs = video_grid(feed_, false);
            gs.on_click = [this](int i) { play_all(feed_.res.items, i); };
            y += grid(id(g, "grid"), x0, y, gs, &page_);
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Play")}, {"X", tr("More")}, {"B", tr("Back")}});
    }

private:
    void shuffle() {
        if (feed_.res.items.empty()) return;
        std::vector<youtube::Video> list = feed_.res.items;
        for (size_t i = list.size() - 1; i > 0; i--) std::swap(list[i], list[util::hash64(list[i].id, (uint64_t)ui::frame()) % (i + 1)]);
        play_all(list, 0);
    }

    youtube::Playlist info_;
    std::shared_ptr<youtube::Playlist> fetched_;
    bool have_info_ = false;
    Feed feed_;
    Page page_;
};

// --- subscriptions --------------------------------------------------------------------------------

class SubscriptionsScreen : public app::Screen {
public:
    SubscriptionsScreen() { load(); }
    app::Section section() const override { return app::SEC_YOUTUBE; }

    void on_enter() override {
        if (subscriptions().size() != count_ || yt_account::version() != account_version_) load();
    }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id("ytsubs");
        page_.begin(id(g, "page"));
        float y = page_.y(56);
        text::draw(font::headline, x0, y, tr("Subscriptions"), t.text);
        int n = (int)chans_.size();
        std::string sub;
        if (chans_.empty()) sub = account_ ? tr("From your YouTube account and this console") : tr("Stored on this console");
        else if (account_) sub = util::fmt(tr("%d channels \xC2\xB7 from your YouTube account and this console"), n);
        else sub = util::fmt(tr("%d channels \xC2\xB7 stored on this console"), n);
        text::draw(font::body, x0, y + 46, sub, t.text2);
        y += 100;

        if (chans_.empty() && chans_loading_) {
            loading_indicator(x0 + (W - x0 - 60) * 0.5f, y + 120);
            page_.end(y + 330 + page_.scroll());
            hint_bar({{"B", tr("Back")}});
            return;
        }
        if (chans_.empty()) {
            empty_state(Rect(x0, y, W - x0 - 60, 280), ic::SUBSCRIPTIONS, tr("No subscriptions yet"),
                        tr("Press X on a video and pick Subscribe, or import them from Google Takeout or NewPipe in Settings."));
            page_.end(y + 330 + page_.scroll());
            hint_bar({{"B", tr("Back")}});
            return;
        }

        ShelfSpec s;
        s.title = tr("Channels");
        s.count = (int)chans_.size();
        s.shape = CARD_CIRCLE;
        s.item_w = 130;
        s.item = [this](int i) {
            CardInfo c;
            c.title = chans_[i].name;
            c.image = chans_[i].avatar;
            c.icon = ic::PERSON;
            return c;
        };
        s.on_click = [this](int i) { app::push(make_channel(chans_[i].id, chans_[i].name, chans_[i].avatar)); };
        s.on_x = [this](int i) {
            youtube::Channel c = chans_[i];
            std::vector<MenuItem> items = {
                {tr("Open channel"), ic::ACCOUNT_CIRCLE, [c] { app::push(make_channel(c.id, c.name, c.avatar)); }},
            };
            if (subscribed(c.id))
                items.push_back({tr("Unsubscribe"), ic::REMOVE, [this, c] {
                     set_subscribed(c.id, c.name, c.avatar, false);
                     chans_.erase(std::remove_if(chans_.begin(), chans_.end(), [&](const youtube::Channel& o) { return o.id == c.id; }),
                                  chans_.end());
                     count_ = chans_.size();
                     std::string cid = c.id;
                     feed_.res.items.erase(std::remove_if(feed_.res.items.begin(), feed_.res.items.end(),
                                                          [&](const youtube::Video& v) { return v.channel_id == cid; }),
                                           feed_.res.items.end());
                 }});
            show_menu(c.name, tr("Channel"), std::move(items));
        };
        y += shelf(id(g, "chans"), x0, y, s, &page_) + 12;

        text::draw(font::title, x0, y, tr("Latest videos"), t.text);
        y += 52;
        float h = feed_state(id(g, "retry"), feed_, x0, y, tr("No videos yet"),
                             tr("Your channels haven't uploaded anything."));
        if (h > 0) y += h;
        else y += grid(id(g, "grid"), x0, y, video_grid(feed_, false), &page_);
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Select")}, {"X", tr("More")}, {"B", tr("Back")}});
    }

private:
    void load() {
        chans_ = subscriptions();
        count_ = chans_.size();
        account_ = yt_account::signed_in();
        account_version_ = yt_account::version();
        chans_scope_.reset();
        chans_loading_ = false;
        if (account_) {
            chans_loading_ = true;
            chans_scope_.run<youtube::ChannelResults>([] { return load_account_channels(); },
                                                      [this](youtube::ChannelResults r) {
                chans_loading_ = false;
                if (!r.ok) {
                    toast(util::fmt(tr("Couldn't load your channels: %s"), r.error.c_str()), ic::ERROR_OUTLINE, theme().bad);
                    return;
                }
                chans_ = std::move(r.items);
                count_ = chans_.size();
            });
            feed_.fetch = [](const std::string& c) { return youtube::account_subscriptions(c); };
            feed_.reload();
            return;
        }
        std::vector<std::string> ids;
        for (size_t i = 0; i < chans_.size() && i < 60; i++) ids.push_back(chans_[i].id);
        feed_.fetch = [ids](const std::string& c) {
            if (!c.empty() || ids.empty()) return youtube::Results();
            std::vector<youtube::Channel> headers;
            youtube::Results r = youtube::subscription_feed(ids, 6, &headers);
            update_channels(headers);  // the store is thread-safe
            return r;
        };
        feed_.reload();
    }

    std::vector<youtube::Channel> chans_;
    size_t count_ = 0;
    bool account_ = false, chans_loading_ = false;
    int account_version_ = -1;
    tasks::Scope chans_scope_;
    Feed feed_;
    Page page_;
};

// --- library ----------------------------------------------------------------------------------------

class LibraryScreen : public app::Screen {
public:
    LibraryScreen() { refresh(); }
    app::Section section() const override { return app::SEC_YOUTUBE; }
    void on_enter() override { refresh(); }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id("ytlibrary");
        // Menu actions (Watch later, history, not interested) change the lists.
        bool menu = menu_active();
        if (dirty_ || (menu_open_ && !menu)) refresh();
        menu_open_ = menu;
        page_.begin(id(g, "page"));
        float y = page_.y(56);
        text::draw(font::headline, x0, y, tr("Library"), t.text);
        text::draw(font::body, x0, y + 46, tr("Stored on this console"), t.text2);
        y += 100;

        if (later_.empty() && history_.empty() && playlists_.empty()) {
            empty_state(Rect(x0, y, W - x0 - 60, 280), ic::VIDEO_LIBRARY, tr("Nothing here yet"),
                        tr("Videos you watch show up here. Press X on a video to save it to Watch later."));
            page_.end(y + 330 + page_.scroll());
            hint_bar({{"B", tr("Back")}});
            return;
        }
        if (!later_.empty()) y += videos(id(g, "later"), x0, y, tr("Watch later"), later_, true) + 12;
        if (!playlists_.empty()) {
            ShelfSpec s;
            s.title = tr("Saved playlists");
            s.count = (int)playlists_.size();
            s.item_w = 300;
            s.item = [this](int i) { return playlist_card(playlists_[i]); };
            s.on_click = [this](int i) { app::push(make_playlist(playlists_[i].id, playlists_[i].title)); };
            s.on_focus = [this](int i) { set_backdrop(playlists_[i].thumbnail); };
            s.on_x = [this](int i) {
                youtube::Playlist p = playlists_[i];
                show_menu(p.title, p.channel,
                          {{tr("Remove from library"), ic::REMOVE, [p] { set_playlist_saved(p, false); }}});
            };
            y += shelf(id(g, "playlists"), x0, y, s, &page_) + 12;
        }
        if (!history_.empty()) {
            y += videos(id(g, "history"), x0, y, tr("History"), history_, false) + 12;
            Id ag = id(g, "actions");
            float bw = measure_button(tr("Clear history"), ic::DELETE);
            if (button(id(ag, "clear"), Rect(x0, y, bw, 48), tr("Clear history"), ic::DELETE, BTN_GHOST, ag)) {
                clear_history();
                toast(tr("History cleared"), ic::DELETE);
                dirty_ = true;
            }
            if (focus_in_group(ag)) page_.focus_range(y + page_.scroll() - 60, y + page_.scroll() + 70);
            y += 70;
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Play")}, {"X", tr("More")}, {"B", tr("Back")}});
    }

private:
    float videos(Id sid, float x, float y, const char* title, const std::vector<youtube::Video>& list, bool later) {
        ShelfSpec s;
        s.title = title;
        s.count = (int)list.size();
        s.item_w = 300;
        s.item = [&list](int i) { return video_card(list[i]); };
        s.on_click = [this, &list](int i) {
            youtube::Video v = list[i];
            play(v);
            dirty_ = true;
        };
        s.on_focus = [&list](int i) { set_backdrop(youtube::thumbnail_hq(list[i].id)); };
        s.on_x = [&list, later](int i) {
            youtube::Video v = list[i];
            MenuOptions o;
            if (!later) o.extra.push_back({tr("Remove from history"), ic::HISTORY, [v] { remove_from_history(v.id); }});
            video_menu(v, o);
        };
        return shelf(sid, x, y, s, &page_);
    }

    void refresh() {
        later_ = watch_later();
        history_ = history();
        playlists_ = saved_playlists();
        dirty_ = false;
    }

    std::vector<youtube::Video> later_, history_;
    std::vector<youtube::Playlist> playlists_;
    bool dirty_ = false, menu_open_ = false;
    Page page_;
};

}  // namespace

std::unique_ptr<app::Screen> make_channel(const std::string& id, const std::string& name, const std::string& avatar) {
    return std::make_unique<ChannelScreen>(id, name, avatar);
}

std::unique_ptr<app::Screen> make_playlist(const std::string& id, const std::string& title) {
    return std::make_unique<PlaylistScreen>(id, title);
}

std::unique_ptr<app::Screen> make_subscriptions() { return std::make_unique<SubscriptionsScreen>(); }
std::unique_ptr<app::Screen> make_library() { return std::make_unique<LibraryScreen>(); }

}  // namespace yt
}  // namespace screens
