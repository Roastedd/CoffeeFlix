// Twitch: account following, local favorites, top streams, categories, search.
#include <algorithm>
#include <set>
#if !defined(__WIIU__) && !defined(__ANDROID__)
#include <fstream>
#include <map>
#include "app/pad_views.hpp"
#include "core/json.hpp"
#include "logger/logger.hpp"
#include "screens/twitch_vod_fixture.hpp"
#endif
#include "core/i18n.hpp"
#include "core/qr.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "player/player.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "screens/twitch_points_screen.hpp"
#include "services/twitch.hpp"
#include "services/twitch_account.hpp"
#include "services/twitch_api.hpp"
#include "services/twitch_vod.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;

std::unique_ptr<app::Screen> channel_screen(const twitch::Stream& stream);
std::unique_ptr<app::Screen> videos_screen(const twitch::Stream& stream, const std::string& broadcaster_id = "");
void channel_actions(twitch::Stream stream);

template <typename T>
struct Async {
    T value;
    bool loading = false, loaded = false;
    tasks::Scope scope;
    std::function<T()> fn;
    std::function<T(std::shared_ptr<std::atomic<bool>>)> cancel_fn;
    void load(std::function<T()> f) {
        fn = std::move(f);
        cancel_fn = {};
        scope.reset();
        loading = true;
        scope.run<T>(fn, [this](T v) {
            value = std::move(v);
            loading = false;
            loaded = true;
        });
    }
    void load_cancellable(std::function<T(std::shared_ptr<std::atomic<bool>>)> f) {
        cancel_fn = std::move(f);
        fn = {};
        scope.reset();
        loading = true;
        const auto alive = scope.token();
        scope.run<T>([f = cancel_fn, alive] { return f(alive); }, [this](T v) {
            value = std::move(v);
            loading = false;
            loaded = true;
        });
    }
    void reload() {
        if (cancel_fn) load_cancellable(cancel_fn);
        else if (fn) load(fn);
    }
};

CardInfo stream_card(const twitch::Stream& s) {
    CardInfo c;
    c.image = s.live ? s.preview : s.avatar;
    c.image_w = 400;
    c.title = s.live ? s.title : s.name;
    c.subtitle = s.live ? s.name + (s.game.empty() ? "" : " \xC2\xB7 " + s.game) : tr("Offline");
    c.live = s.live;
    if (s.live) c.badge = util::fmt(tr("%s watching"), util::format_count(s.viewers).c_str());
    c.icon = ic::LIVE_TV;
    c.favorite = twitch::is_followed(s.login);
    return c;
}

void watch(const twitch::Stream& s) {
    if (!s.live) {
        app::push(channel_screen(s));
        return;
    }
    play_video(twitch::make_source(s));
}

void favorite(const twitch::Stream& s) {
    bool on = twitch::toggle_follow(s);
    toast(on ? util::fmt(tr("Added %s to favorites"), s.name.c_str()) : util::fmt(tr("Removed %s from favorites"), s.name.c_str()),
          on ? ic::FAVORITE : ic::FAVORITE_BORDER);
}

CardInfo video_card(const twitch_vod::Video& video) {
    CardInfo card;
    card.image = video.preview;
    card.image_w = 400;
    card.title = video.title;
    card.subtitle = video.published_at.size() >= 10 ? video.published_at.substr(0, 10) : video.published_at;
    if (video.views > 0) {
        if (!card.subtitle.empty()) card.subtitle += " \xC2\xB7 ";
        card.subtitle += util::fmt(tr("%s views"), util::format_count(video.views).c_str());
    }
    if (video.duration > 0) {
        card.badge = util::format_duration(video.duration);
        const double position = store::resume_position("twitch_vod", video.id);
        if (position > 0) card.progress = float(position / video.duration);
    }
    card.icon = ic::VIDEO_LIBRARY;
    if (video.restricted) { card.tag = tr("Restricted"); card.tag_color = theme().bad; }
    // A public archived video is finite, including a recording of a live broadcast.
    card.live = false;
    return card;
}

class TwitchVideosScreen : public app::Screen {
public:
    using Fetch = std::function<twitch_vod::Page(const std::string&, std::shared_ptr<std::atomic<bool>>)>;
    using Source = std::function<player::Source(const twitch_vod::Video&)>;
    explicit TwitchVideosScreen(twitch::Stream seed, std::string broadcaster_id = "", Fetch fixture = {}, Source source = {})
        : seed_(std::move(seed)), broadcaster_id_(std::move(broadcaster_id)), fixture_(std::move(fixture)), source_(std::move(source)) {
        account_version_ = twitch_account::version();
        load();
    }
    app::Section section() const override { return app::SEC_TWITCH; }
    void on_enter() override { rebuild_cards(); }
    void frame() override {
        if (language_ != i18n::generation()) rebuild_cards();
        if (!fixture_ && account_version_ != twitch_account::version()) {
            account_version_ = twitch_account::version();
            broadcaster_id_.clear(); cursors_ = {""}; page_index_ = 0; load();
        }
        const auto& t = theme();
        const float x = content_x(), width = W - x - 60;
        const Id g = id("twitch_videos");
        page_.begin(id(g, "page"));
        const float top = page_.y(52);
        text::draw(font::headline, x, top, tr("Videos"), t.text);
        text::draw_fit(font::body, x, top + 46, width - 100, seed_.name.empty() ? "@" + seed_.login : seed_.name, t.text2);
        if (icon_button(id(g, "refresh"), W - 80, top + 24, 24, ic::REFRESH, g) && !loading_) load();
        if (focused() == id(g, "refresh")) page_.focus_range(0, 150);
        float y = top + 106;
        if (!fixture_ && !twitch_account::signed_in()) {
            if (empty_state_action(id(g, "signin"), Rect(x, y, width, 300), ic::ACCOUNT_CIRCLE,
                    tr("Sign in to browse Twitch videos"), tr("Sign in to see this channel's saved broadcasts."),
                    tr("Sign in"), ic::ACCOUNT_CIRCLE)) app::push(make_twitch_signin());
            y += 320;
        } else if (loaded_ && data_.items.empty()) {
            if (!data_.error.empty()) {
                if (empty_state_action(id(g, "retry"), Rect(x, y, width, 300), ic::WIFI_OFF,
                        tr("Couldn't load Twitch videos"), data_.error.c_str())) load();
            } else empty_state(Rect(x, y, width, 300), ic::VIDEO_LIBRARY,
                              page_index_ ? tr("No more public videos") : tr("No public videos available"),
                              page_index_ ? tr("Go back to the previous page to see earlier results.") :
                              tr("This channel has no public videos, or its older archives have expired."));
            y += 320;
        } else {
            GridSpec grid_spec;
            grid_spec.count = (int)data_.items.size();
            grid_spec.cols = 3; grid_spec.item_w = 336; grid_spec.gap_x = 26;
            grid_spec.loading = !loaded_;
            grid_spec.item = [this](int i) { return cards_[i]; };
            grid_spec.on_click = [this](int i) { play(data_.items[i]); };
            grid_spec.on_x = [this](int i) { actions(data_.items[i]); };
            grid_spec.on_focus = [this](int i) { set_backdrop(data_.items[i].preview); };
            y += grid(id(g, "grid"), x, y, grid_spec, &page_) + 24;
        }
        if (loaded_ && (page_index_ > 0 || !data_.cursor.empty())) {
            const float py = y;
            if (page_index_ > 0 && button(id(g, "previous"), Rect(x, py, 190, 46), tr("Previous page"),
                    ic::CHEVRON_LEFT, BTN_NORMAL, g) && !loading_) { --page_index_; load(); }
            text::draw(font::small, x + width / 2, py + 14, util::fmt(tr("Page %d"), (int)page_index_ + 1), t.text2, text::CENTER);
            if (!data_.cursor.empty() && page_index_ + 1 < MAX_PAGES) {
                if (button(id(g, "next"), Rect(x + width - 190, py, 190, 46), tr("Next page"),
                        ic::CHEVRON_RIGHT, BTN_NORMAL, g) && !loading_) {
                    if (cursors_.size() == page_index_ + 1) cursors_.push_back(data_.cursor);
                    else cursors_[page_index_ + 1] = data_.cursor;
                    ++page_index_; load();
                }
            } else if (!data_.cursor.empty())
                text::draw_fit(font::small, x, py + 60, width, tr("More videos are available on Twitch."), t.text3);
            if (focused() == id(g, "previous") || focused() == id(g, "next"))
                page_.focus_range(py + page_.scroll() - 12, py + page_.scroll() + 58);
            y += 100;
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Watch")}, {"X", tr("More")}, {"B", tr("Back")}});
    }
private:
    static constexpr size_t MAX_PAGES = 10;
    struct Result { twitch_vod::Page page; std::string broadcaster_id; };
    void rebuild_cards() {
        language_ = i18n::generation();
        cards_.clear(); cards_.reserve(data_.items.size());
        for (const auto& video : data_.items) cards_.push_back(video_card(video));
    }
    void load() {
        scope_.reset(); loading_ = false; loaded_ = false; data_ = {}; cards_.clear();
        if (!fixture_ && !twitch_account::signed_in()) return;
        loading_ = true;
        const auto alive = scope_.token();
        const auto cursor = cursors_[page_index_], login = seed_.login, broadcaster = broadcaster_id_;
        const auto fixture = fixture_;
        scope_.run<Result>([alive, cursor, login, broadcaster, fixture] {
            Result result; result.broadcaster_id = broadcaster;
            if (fixture) { result.page = fixture(cursor, alive); return result; }
            if (result.broadcaster_id.empty()) {
                const auto channel = twitch_api::channel(login, alive);
                if (!channel.ok) { result.page.error = channel.error; result.page.cancelled = channel.cancelled; return result; }
                result.broadcaster_id = channel.id;
            }
            result.page = twitch_vod::channel_videos(result.broadcaster_id, cursor, alive);
            return result;
        }, [this](Result result) {
            if (result.page.cancelled) {
                loading_ = false; loaded_ = true;
                data_.error = tr("Video loading was interrupted. Try again.");
                return;
            }
            broadcaster_id_ = std::move(result.broadcaster_id);
            data_ = std::move(result.page); loading_ = false; loaded_ = true;
            if (!data_.ok && data_.error.empty()) data_.error = tr("Couldn't load Twitch videos");
            std::set<std::string> ids;
            std::erase_if(data_.items, [&ids](const auto& video) { return !ids.insert(video.id).second; });
            if (!data_.cursor.empty() && std::find(cursors_.begin(), cursors_.begin() + page_index_ + 1, data_.cursor) !=
                    cursors_.begin() + page_index_ + 1) data_.cursor.clear();
            rebuild_cards();
            page_ = Page{}; reset_focus();
        });
    }
    void play(const twitch_vod::Video& video, bool beginning = false) {
        if (video.restricted) {
            show_menu(video.title, tr("This video is restricted and cannot be played here."),
                      {{tr("Close"), ic::CLOSE, [] {}, ""}});
            return;
        }
        auto source = source_ ? source_(video) : twitch_vod::make_source(video);
        if (beginning) source.start = 0;
        play_video(source);
    }
    void actions(twitch_vod::Video video) {
        const auto weak = std::weak_ptr<std::atomic<bool>>(scope_.token());
        std::vector<MenuItem> items;
        items.push_back({tr("Watch"), ic::PLAY, [this, weak, video] {
            const auto alive = weak.lock(); if (alive && alive->load()) play(video);
        }, ""});
        if (store::resume_position("twitch_vod", video.id) > 15)
            items.push_back({tr("Play from the start"), ic::REPLAY_10, [this, weak, video] {
                const auto alive = weak.lock(); if (alive && alive->load()) play(video, true);
            }, ""});
        if (!video.login.empty()) items.push_back({tr("Channel details"), ic::PERSON, [login = video.login] {
            app::push(make_twitch_channel(login));
        }, ""});
        show_menu(video.title, seed_.name, std::move(items));
    }
    twitch::Stream seed_;
    std::string broadcaster_id_;
    Fetch fixture_;
    Source source_;
    twitch_vod::Page data_;
    std::vector<CardInfo> cards_;
    tasks::Scope scope_;
    std::vector<std::string> cursors_{""};
    size_t page_index_ = 0;
    bool loading_ = false, loaded_ = false;
    int account_version_ = 0, language_ = -1;
    Page page_;
};

std::unique_ptr<app::Screen> videos_screen(const twitch::Stream& stream, const std::string& broadcaster_id) {
    return std::make_unique<TwitchVideosScreen>(stream, broadcaster_id);
}

// Account follows are deliberately separate from the console's saved channels.
// The QR opens the channel on Twitch; only the user changes their follow there.
class TwitchChannelScreen : public app::Screen {
public:
    explicit TwitchChannelScreen(twitch::Stream seed) : seed_(std::move(seed)), account_version_(twitch_account::version()) {
        url_ = twitch_api::channel_url(seed_.login);
        if (!url_.empty()) {
            seed_.login = url_.substr(std::string("https://www.twitch.tv/").size());
            if (seed_.name.empty()) seed_.name = seed_.login;
            qr_ = qr::encode(url_);
            refresh();
        }
    }
    app::Section section() const override { return app::SEC_TWITCH; }
    void frame() override {
        if (account_version_ != twitch_account::version()) refresh();
        const auto& t = theme();
        const float x = content_x(), w = W - x - 60, left = w - 330;
        const Id g = id("twitch_channel");
        const auto& details = data_.value;
        const auto& stream = details.ok ? details.stream : seed_;
        const float rw = measure_button(tr("Refresh"), ic::REFRESH);
        const float vw = measure_button(tr("Videos"), ic::VIDEO_LIBRARY);
        const float vx = x + w - rw - vw - 12;
        text::draw_fit(font::display, x, 55, std::max(120.0f, vx - x - 20), stream.name, t.text);
        text::draw(font::body, x + 2, 119, "@" + seed_.login, t.text2);
        if (button(id(g, "videos"), Rect(vx, 63, vw, 46), tr("Videos"), ic::VIDEO_LIBRARY, BTN_NORMAL, g)) {
            app::push(videos_screen(stream, details.id));
            return;
        }
        if (button(id(g, "refresh"), Rect(x + w - rw, 63, rw, 46), tr("Refresh"), ic::REFRESH, BTN_NORMAL, g) && !data_.loading) {
            refresh();
            return;
        }
        if (url_.empty()) {
            empty_state(Rect(x, 180, w, 350), ic::ERROR, tr("Invalid Twitch channel name."), "");
            hint_bar({{"B", tr("Back")}});
            return;
        }

        float bx = x;
        if (stream.live) {
            const float bw = measure_button(tr("Watch"), ic::PLAY);
            if (button(id(g, "watch"), Rect(bx, 180, bw, 48), tr("Watch"), ic::PLAY, BTN_PRIMARY, g, F_DEFAULT)) {
                play_video(twitch::make_source(stream));
                return;
            }
            bx += bw + 16;
        }
        const bool saved = twitch::is_followed(seed_.login);
        const char* label = saved ? tr("Remove console favorite") : tr("Save on this console");
        const float fw = std::min(left - (bx - x), measure_button(label, saved ? ic::FAVORITE : ic::FAVORITE_BORDER));
        if (button(id(g, "favorite"), Rect(bx, 180, fw, 48), label, saved ? ic::FAVORITE : ic::FAVORITE_BORDER,
                   BTN_NORMAL, g, stream.live ? 0 : F_DEFAULT)) favorite(stream);

        if (details.ok || !stream.title.empty()) {
            const std::string status = stream.live
                ? std::string(tr("Live now")) + " \xC2\xB7 " + util::fmt(tr("%s watching"), util::format_count(stream.viewers).c_str())
                : tr("Offline");
            text::draw_fit(font::small_bold, x, 248, left, status, stream.live ? t.good : t.text2);
            text::draw_wrapped(font::title, Rect(x, 286, left, 108), stream.title, t.text, 3);
            std::string game = stream.game;
            if (!details.language.empty()) game += (game.empty() ? "" : " \xC2\xB7 ") + details.language;
            text::draw_fit(font::body, x, 400, left, game, t.text2);
            text::draw_wrapped(font::body, Rect(x, 443, left, 105), details.description, t.text2, 4);
        }
        if (data_.loading) loading_indicator(x + left / 2, 580, tr("Loading channel details…"));
        else if (!twitch_account::signed_in()) {
            text::draw_wrapped(font::body, Rect(x, 510, left, 60), tr("Sign in to load channel details."), t.text2, 2);
            const float sw = measure_button(tr("Sign in"), ic::ACCOUNT_CIRCLE);
            if (button(id(g, "signin"), Rect(x, 584, sw, 48), tr("Sign in"), ic::ACCOUNT_CIRCLE, BTN_NORMAL, g))
                app::push(make_twitch_signin());
        } else if (!details.error.empty()) {
            text::draw_wrapped(font::body, Rect(x, 555, left, 70), details.error, t.bad, 3);
        } else if (details.following_known) {
            text::draw_wrapped(font::body, Rect(x, 555, left, 70), details.following
                ? tr("You follow this channel on Twitch.") : tr("You don't follow this channel on Twitch."), t.text2, 3);
        } else if (!details.follow_error.empty()) {
            text::draw_wrapped(font::body, Rect(x, 555, left, 70), details.follow_error, t.text2, 3);
        }

        const Rect panel(x + w - 290, 174, 290, 480);
        gfx::fill_rrect(panel, 20, Color(255, 255, 255, 10));
        text::draw_fit(font::title, panel.cx(), panel.y + 18, panel.w - 28, tr("Open on Twitch"), t.text, text::CENTER);
        qr_code(qr_, panel.cx() - 106, panel.y + 68, 212);
        text::draw_fit(font::small_bold, panel.cx(), panel.y + 294, panel.w - 24, tr("Scan with your phone"), t.text2, text::CENTER);
        text::draw_fit(font::small, panel.cx(), panel.y + 331, panel.w - 24, "twitch.tv/" + seed_.login, t.text, text::CENTER);
        text::draw_wrapped(font::small, Rect(panel.x + 18, panel.y + 369, panel.w - 36, 96),
                           tr("Use the same Twitch account to follow or unfollow, then choose Refresh."), t.text2, 4, text::CENTER);
        hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
    }
private:
    void refresh() {
        account_version_ = twitch_account::version();
        if (data_.value.ok) seed_ = data_.value.stream;
        data_.scope.reset();
        data_.value = {};
        data_.loaded = data_.loading = false;
        if (twitch_account::signed_in() && !url_.empty()) {
            const auto login = seed_.login;
            data_.load_cancellable([login](auto alive) { return twitch_api::channel(login, alive); });
        }
    }
    twitch::Stream seed_;
    std::string url_;
    qr::Code qr_;
    Async<twitch_api::Channel> data_;
    int account_version_ = 0;
};

std::unique_ptr<app::Screen> channel_screen(const twitch::Stream& stream) {
    return std::make_unique<TwitchChannelScreen>(stream);
}

void channel_actions(twitch::Stream stream) {
    const auto url = twitch_api::channel_url(stream.login);
    if (url.empty()) return;
    stream.login = url.substr(std::string("https://www.twitch.tv/").size());
    std::vector<MenuItem> items;
    if (stream.live) items.push_back({tr("Watch"), ic::PLAY, [stream] { watch(stream); }, ""});
    const auto source = player::source();
    if (source.service == "twitch" && source.live && source.id == stream.login)
        items.push_back({tr("Reload live stream"), ic::REFRESH, [login = stream.login] {
            const auto current = player::source();
            if (current.service == "twitch" && current.live && current.id == login) player::retry();
        }, ""});
    items.push_back({tr("Channel details"), ic::ACCOUNT_CIRCLE, [stream] { app::push(channel_screen(stream)); },
                     tr("Open on Twitch")});
    items.push_back({tr("Videos"), ic::VIDEO_LIBRARY, [stream] { app::push(videos_screen(stream)); }, ""});
    items.push_back({tr("Channel points"), ic::BOLT, [login = stream.login] { app::push(make_twitch_points(login)); }, ""});
    const bool saved = twitch::is_followed(stream.login);
    items.push_back({saved ? tr("Remove console favorite") : tr("Save on this console"), saved ? ic::FAVORITE : ic::FAVORITE_BORDER,
                     [stream] { favorite(stream); }, tr("Favorites on this console")});
    show_menu(stream.name.empty() ? stream.login : stream.name, "@" + stream.login, std::move(items));
}

class StreamGridScreen : public app::Screen {
public:
    StreamGridScreen(std::string title, std::function<twitch::Streams()> fn)
        : title_(std::move(title)) { data_.load(std::move(fn)); }
    StreamGridScreen(std::string title, bool live_only)
        : title_(std::move(title)), account_(true), account_version_(twitch_account::version()) {
        data_.load_cancellable([live_only](auto alive) { return twitch_api::followed(live_only, alive); });
    }
    app::Section section() const override { return app::SEC_TWITCH; }
    void on_enter() override { if (account_ && data_.loaded) data_.reload(); }
    void frame() override {
        if (account_ && account_version_ != twitch_account::version()) {
            account_version_ = twitch_account::version();
            data_.scope.reset();
            data_.value = {};
            data_.loading = data_.loaded = false;
            if (twitch_account::signed_in()) data_.reload();
        }
        float x0 = content_x();
        Id g = id(id("tw_grid"), title_);
        page_.begin(id(g, "page"));
        float y = page_.y(52);
        text::draw_fit(font::headline, x0, y, W - x0 - (account_ ? 125 : 60), title_, theme().text);
        if (account_ && icon_button(id(g, "refresh"), W - 80, y + 26, 24, ic::REFRESH, g) && !data_.loading) data_.reload();
        y += 80;
        if (account_ && !twitch_account::signed_in()) {
            if (empty_state_action(id(g, "signin"), Rect(x0, y, W - x0 - 60, 280), ic::ACCOUNT_CIRCLE,
                                   tr("Sign in to see your followed channels"), tr("Your favorites stay on this console.")))
                app::push(make_twitch_signin());
            page_.end(y + 320 + page_.scroll());
            hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
            return;
        }
        const auto& items = data_.value.items;
        if (data_.loaded && items.empty()) {
            if (data_.value.error.empty()) empty_state(Rect(x0, y, W - x0 - 60, 280), ic::LIVE_TV,
                                                      account_ ? tr("No followed channels to show") : tr("Nobody's live here"), "");
            else if (empty_state_action(id(g, "retry"), Rect(x0, y, W - x0 - 60, 280), ic::WIFI_OFF, tr("Couldn't reach Twitch"),
                                        data_.value.error.c_str()))
                data_.reload();
            y += 320;
        } else {
            GridSpec gs;
            gs.count = (int)items.size();
            gs.cols = 3;
            gs.item_w = 336;
            gs.gap_x = 26;
            gs.loading = !data_.loaded;
            gs.item = [&items](int i) { return stream_card(items[i]); };
            gs.on_click = [&items](int i) { watch(items[i]); };
            gs.on_x = [&items](int i) { channel_actions(items[i]); };
            gs.on_y = [&items](int i) { app::push(channel_screen(items[i])); };
            gs.on_focus = [&items](int i) { set_backdrop(items[i].preview); };
            y += grid(id(g, "grid"), x0, y, gs, &page_);
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Watch")}, {"X", tr("More")}, {"Y", tr("Channel")}, {"B", tr("Back")}});
    }

private:
    std::string title_;
    Async<twitch::Streams> data_;
    Page page_;
    bool account_ = false;
    int account_version_ = 0;
};

class TwitchScreen : public app::Screen {
public:
    TwitchScreen() {
        top_.load([] { return twitch::top_streams(30); });
        cats_.load([] { return twitch::top_categories(30); });
        followed_.load([] { return twitch::followed(); });
    }
    app::Section section() const override { return app::SEC_TWITCH; }
    void on_enter() override { followed_.reload(); load_account(); }

    void frame() override {
        if (account_version_ != twitch_account::version()) load_account();
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id("twitch");
        page_.begin(id(g, "page"));
        float y = page_.y(52);
        text::draw(font::display, x0, y, "Twitch", t.text);
        Id top = id(g, "top");
        if (search_bar(id(top, "search"), Rect(x0 + 220, y + 4, W - x0 - 360, 56), "", tr("Search channels"), top, F_DEFAULT))
            prompt_text(tr("Search Twitch"), "", tr("Channel name"), [](std::string q) {
                if (!q.empty()) app::push(make_twitch_search(q));
            });
        if (icon_button(id(top, "account"), W - 90, y + 32, 28, ic::ACCOUNT_CIRCLE, top, 0, twitch_account::signed_in()))
            twitch_account_menu();
        y += 96;
        if (focus_in_group(top)) page_.focus_range(0, y + page_.scroll());

        const bool signed_in = twitch_account::signed_in();
        if (signed_in) {
            const float bw = measure_button(tr("All followed channels"), ic::SUBSCRIPTIONS);
            text::draw_fit(font::small_bold, x0, y + 13, W - x0 - bw - 80,
                           util::fmt(tr("Signed in as %s"), twitch_account::name().c_str()), t.text2);
            if (button(id(g, "following_all"), Rect(W - 60 - bw, y, bw, 46), tr("All followed channels"),
                       ic::SUBSCRIPTIONS, BTN_NORMAL, top))
                app::push(std::make_unique<StreamGridScreen>(tr("Following on Twitch"), false));
            y += 68;
            const auto& items = account_live_.value.items;
            if (!items.empty() || !account_live_.loaded) {
                ShelfSpec a;
                a.title = tr("Following live on Twitch");
                a.count = (int)items.size();
                a.loading = !account_live_.loaded;
                a.item_w = 300;
                a.item = [&items](int i) { return stream_card(items[i]); };
                a.on_click = [&items](int i) { watch(items[i]); };
                a.on_x = [&items](int i) { channel_actions(items[i]); };
                a.on_y = [&items](int i) { app::push(channel_screen(items[i])); };
                a.on_focus = [&items](int i) { set_backdrop(items[i].preview); };
                y += shelf(id(g, "account_live"), x0, y, a, &page_) + 10;
            } else if (!account_live_.value.error.empty()) {
                if (empty_state_action(id(g, "retry_account"), Rect(x0, y, W - x0 - 60, 280), ic::WIFI_OFF,
                                       tr("Couldn't load your followed channels"), account_live_.value.error.c_str())) load_account();
                y += 320;
            } else {
                text::draw(font::body, x0, y + 8, tr("None of your followed channels are live right now."), t.text2);
                y += 64;
            }
        } else {
            const float bw = measure_button(tr("Sign in"), ic::ACCOUNT_CIRCLE);
            text::draw_wrapped(font::small, Rect(x0, y + 6, W - x0 - bw - 100, 48),
                               tr("Sign in to see the channels you follow on Twitch."), t.text2, 2);
            if (button(id(g, "signin"), Rect(W - 60 - bw, y, bw, 46), tr("Sign in"), ic::ACCOUNT_CIRCLE, BTN_NORMAL, top))
                app::push(make_twitch_signin());
            y += 68;
        }

        const auto& fol = followed_.value.items;
        if (!fol.empty()) {
            ShelfSpec s;
            s.title = tr("Favorites on this console");
            s.count = (int)fol.size();
            s.item_w = 300;
            s.item = [&fol](int i) { return stream_card(fol[i]); };
            s.on_click = [&fol](int i) { watch(fol[i]); };
            s.on_x = [&fol](int i) { channel_actions(fol[i]); };
            s.on_y = [&fol](int i) { app::push(channel_screen(fol[i])); };
            s.on_focus = [&fol](int i) { set_backdrop(fol[i].live ? fol[i].preview : fol[i].avatar); };
            y += shelf(id(g, "followed"), x0, y, s, &page_) + 10;
        }

        const auto& live = top_.value.items;
        if (top_.loaded && live.empty() && !top_.value.error.empty()) {
            if (empty_state_action(id(g, "retry"), Rect(x0, y, W - x0 - 60, 280), ic::WIFI_OFF,
                                   tr("Couldn't reach Twitch"), top_.value.error.c_str())) {
                top_.reload();
                cats_.reload();
                followed_.reload();
            }
            y += 320;
        }
        if (!top_.loaded || !live.empty()) {
            ShelfSpec s;
            s.title = tr("Live now");
            s.count = (int)live.size();
            s.loading = !top_.loaded;
            s.item_w = 300;
            s.item = [&live](int i) { return stream_card(live[i]); };
            s.on_click = [&live](int i) { watch(live[i]); };
            s.on_x = [&live](int i) { channel_actions(live[i]); };
            s.on_y = [&live](int i) { app::push(channel_screen(live[i])); };
            s.on_focus = [&live](int i) { set_backdrop(live[i].preview); };
            y += shelf(id(g, "live"), x0, y, s, &page_) + 10;
        }

        const auto& cats = cats_.value.items;
        ShelfSpec c;
        c.title = tr("Top categories");
        c.count = (int)cats.size();
        c.loading = !cats_.loaded;
        c.shape = CARD_POSTER;
        c.item_w = 150;
        c.item = [&cats](int i) {
            CardInfo ci;
            ci.image = cats[i].box_art;
            ci.image_w = 285;
            ci.title = cats[i].name;
            ci.subtitle = util::fmt(tr("%s watching"), util::format_count(cats[i].viewers).c_str());
            ci.icon = ic::SPORTS_ESPORTS;
            return ci;
        };
        c.on_click = [&cats](int i) {
            std::string name = cats[i].name;
            app::push(std::make_unique<StreamGridScreen>(name, [name] { return twitch::game_streams(name); }));
        };
        y += shelf(id(g, "cats"), x0, y, c, &page_) + 10;
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Watch")}, {"X", tr("More")}, {"Y", tr("Channel")}});
    }

private:
    void load_account() {
        account_version_ = twitch_account::version();
        account_live_.scope.reset();
        account_live_.value = {};
        account_live_.loaded = account_live_.loading = false;
        if (twitch_account::signed_in()) account_live_.load_cancellable([](auto alive) { return twitch_api::followed(true, alive); });
    }
    Async<twitch::Streams> top_, followed_, account_live_;
    Async<twitch::Categories> cats_;
    Page page_;
    int account_version_ = 0;
};

}  // namespace

#if !defined(__WIIU__) && !defined(__ANDROID__)
namespace {
// Exercises the real covered-player stack without signing in or opening IRC.
class TwitchVODLayerFixture : public app::Screen {
public:
    TwitchVODLayerFixture(std::unique_ptr<app::Screen> catalog, const std::string& media, bool chooser)
        : catalog_(std::move(catalog)) {
        player::Source source;
        source.url = media; source.title = "Local live underlay"; source.service = "local";
        source.live = true; source.remember_position = false;
        player::open(source);
        video_ = chooser ? make_video_player([] {}) : make_video_player();
    }
    bool fullscreen() const override { return true; }
    bool draws_background() const override { return true; }
    bool tv_scene() const override { return true; }
    bool redraws_pad_background() const override { return video_->redraws_pad_background(); }
    void on_enter() override { video_->on_enter(); }
    bool on_back() override { return video_->on_back(); }
    void frame() override {
        video_->frame();
        if (catalog_ && ++frames_ >= 90 && player::started()) app::push(std::move(catalog_));
    }
private:
    std::unique_ptr<app::Screen> video_, catalog_;
    int frames_ = 0;
};
}

std::unique_ptr<app::Screen> make_twitch_vod_fixture(const std::string& path) {
    log_message(LOG_OK, "TwitchVODFixture", "Local fixture active; no account or catalog requests");
    std::ifstream file(path, std::ios::binary);
    std::string text(256 * 1024 + 1, '\0');
    file.read(text.data(), (std::streamsize)text.size()); text.resize((size_t)file.gcount());
    const auto doc = text.size() <= 256 * 1024 ? json::Doc::parse(text) : json::Doc();
    auto pages = std::make_shared<std::vector<twitch_vod::Page>>();
    auto media = std::make_shared<std::map<std::string, std::string>>();
    twitch::Stream seed; seed.login = "fixture_channel"; seed.name = "Local video channel";
    if (doc && json_is_object(doc.get())) {
        const auto view = json::str(doc.get(), {"view"});
        if (view == "mirror") pad_views::set_view(pad_views::VIEW_MIRROR);
        else if (view == "default") pad_views::set_view(pad_views::VIEW_HYBRID);
        json_t* source_pages = json::at(doc.get(), {"pages"});
        for (size_t page = 0; page < std::min<size_t>(json::size(source_pages), 10); ++page) {
            json_t* source_page = json_array_get(source_pages, page);
            twitch_vod::Page result;
            result.error = json::str(source_page, {"error"});
            result.ok = result.error.empty();
            if (page + 1 < json::size(source_pages)) result.cursor = std::to_string(page + 1);
            json_t* items = json::at(source_page, {"items"});
            for (size_t i = 0; i < std::min<size_t>(json::size(items), 30); ++i) {
                json_t* item = json_array_get(items, i);
                twitch_vod::Video video;
                video.id = json::str(item, {"id"}); video.channel_id = "424242";
                video.login = seed.login; video.name = seed.name;
                video.title = json::str(item, {"title"});
                const auto preview = json::str(item, {"preview"});
                if (util::starts_with(preview, "/")) video.preview = preview;
                video.duration = json::real(item, {"duration"}, 120); video.views = (int)json::num(item, {"views"});
                video.published_at = "2026-11-06T00:00:00Z"; video.type = "archive";
                video.restricted = json::boolean(item, {"restricted"});
                (*media)[video.id] = json::str(item, {"media"});
                result.items.push_back(std::move(video));
            }
            pages->push_back(std::move(result));
        }
    }
    if (pages->empty()) {
        twitch_vod::Page failed; failed.error = "The local video fixture could not be loaded."; pages->push_back(failed);
    }
    auto fetch = [pages](const std::string& cursor, auto alive) {
        twitch_vod::Page result;
        if (!alive || !alive->load()) { result.cancelled = true; return result; }
        const auto wanted = cursor.empty() ? "0" : cursor;
        for (size_t i = 0; i < pages->size(); ++i) if (wanted == std::to_string(i)) {
            log_message(LOG_OK, "TwitchVODFixture", "Local page %zu; no catalog/account requests", i + 1);
            return (*pages)[i];
        }
        result.error = "The local video fixture page is unavailable.";
        return result;
    };
    auto source = [media](const twitch_vod::Video& video) {
        auto result = twitch_vod::make_source(video);
        result.artwork = video.preview;  // the fixture allows local artwork, never remote hosts
        const auto found = media->find(video.id);
        const auto path = found == media->end() ? std::string() : found->second;
        result.resolve = [path](player::Source& out, std::string& error) {
            if (!util::starts_with(path, "/")) { error = "This local preview video is unavailable."; return false; }
            out.url = path; out.http_only = false;
            return true;
        };
        return result;
    };
    auto catalog = std::make_unique<TwitchVideosScreen>(seed, "424242", std::move(fetch), std::move(source));
    if (doc && json::boolean(doc.get(), {"initial_idle"})) {
        player::close(); return make_video_player();
    }
    if (doc && json::boolean(doc.get(), {"layered"}) && !media->empty() && util::starts_with(media->begin()->second, "/"))
        return std::make_unique<TwitchVODLayerFixture>(std::move(catalog), media->begin()->second,
                                                      json::boolean(doc.get(), {"chooser_underlay"}));
    return catalog;
}
#endif

std::unique_ptr<app::Screen> make_twitch() { return std::make_unique<TwitchScreen>(); }

std::unique_ptr<app::Screen> make_twitch_channel(const std::string& login) {
    twitch::Stream stream;
    stream.login = stream.name = login;
    return channel_screen(stream);
}

void twitch_channel_menu(const std::string& login) {
    twitch::Stream stream;
    stream.login = stream.name = login;
    channel_actions(stream);
}

void twitch_account_menu() {
    if (!twitch_account::signed_in()) { app::push(make_twitch_signin()); return; }
    std::vector<MenuItem> items;
    if (twitch_account::chat_authorization_needed())
        items.push_back({tr("Allow chat"), ic::FORUM, [] { app::push(make_twitch_signin(true)); },
                         tr("Read and send messages while you watch")});
    items.push_back({tr("Live followed channels"), ic::LIVE_TV, [] {
                    app::push(std::make_unique<StreamGridScreen>(tr("Following live on Twitch"), true));
                }, ""});
    items.push_back({tr("All followed channels"), ic::SUBSCRIPTIONS, [] {
                    app::push(std::make_unique<StreamGridScreen>(tr("Following on Twitch"), false));
                }, ""});
    items.push_back({tr("Sign out"), ic::LOGOUT, [] {
                    twitch_account::sign_out();
                    toast(tr("Signed out of Twitch"), ic::LOGOUT);
                }, ""});
    show_menu(twitch_account::name(), tr("Signed in to Twitch"), std::move(items));
}

std::unique_ptr<app::Screen> make_twitch_search(const std::string& q) {
    return std::make_unique<StreamGridScreen>("\xE2\x80\x9C" + q + "\xE2\x80\x9D", [q] { return twitch::search(q); });
}

}  // namespace screens
