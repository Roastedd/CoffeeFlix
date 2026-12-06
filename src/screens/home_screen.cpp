// Home: a hero for whatever is focused, and shelves pulled from every service.
#include <ctime>

#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "gfx/anim.hpp"
#include "gfx/images.hpp"
#include "platform/usb_drive.hpp"
#include "player/player.hpp"
#include "app/greeting.hpp"
#include "app/personal.hpp"
#include "screens/screens.hpp"
#ifdef __WIIU__
#include "screens/game_library.hpp"
#endif
#include "screens/widgets.hpp"
#include "services/jellyfin.hpp"
#include "services/navidrome.hpp"
#include "services/spotify/spotify.hpp"
#include "services/podcasts.hpp"
#include "services/radio.hpp"
#include "services/twitch.hpp"
#include "services/twitch_vod.hpp"
#include "services/youtube.hpp"
#include "services/yt_recs.hpp"
#include "screens/youtube_common.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;

struct HomeItem {
    int icon = ic::MOVIE;
    std::string service, title, subtitle, description, image, hero;
    float progress = -1;
    bool live = false;
    std::string badge;
    std::function<void()> open;
    std::function<void()> more;  // X
};

struct Row {
    std::string title;  // English, also the shelf's id: tr() it where it's shown
    CardShape shape = CARD_WIDE;
    float w = 300;
    std::vector<HomeItem> items;
    bool loading = false;
};

HomeItem from_resume(const store::Resume& r) {
    HomeItem h;
    h.title = r.title;
    h.subtitle = r.subtitle;
    h.progress = r.duration > 0 ? (float)(r.position / r.duration) : 0;
    h.badge = r.duration > 0 ? util::fmt(tr("%s left"), util::format_duration(r.duration - r.position).c_str()) : "";
    if (r.service == "youtube") {
        h.icon = ic::SMART_DISPLAY;
        h.service = "YouTube";
        h.image = youtube::thumbnail(r.id);
        h.hero = youtube::thumbnail_hq(r.id);
        youtube::Video v;
        v.id = r.id;
        v.title = r.title;
        v.channel = r.subtitle;
        h.open = [v] { yt::play(v); };
        h.more = [v] { yt::video_menu(v); };
    } else if (r.service == "twitch_vod") {
        h.icon = ic::VIDEO_LIBRARY;
        h.service = "Twitch";
        h.image = h.hero = r.image;
        h.open = [r] { play_video(twitch_vod::source_from_resume(r)); };
    } else if (r.service == "podcast") {
        h.icon = ic::PODCASTS;
        h.service = tr("Podcast");
        h.image = h.hero = r.image;
        h.open = [r] { play_audio(podcasts::source_from_resume(r.id, r.title, r.subtitle, r.image, r.extra)); };
    } else {
        h.icon = r.video ? ic::MOVIE : ic::MUSIC;
        h.service = r.service == "smb" ? tr("Network") : r.service == "dlna" ? tr("Media server") : tr("My Media");
        h.image = h.hero = r.image;
        if (h.image.empty() && r.video && r.service == "local") h.image = h.hero = "thumb://" + r.id;
        h.open = [r] {
            player::Source s;
            s.url = r.id;
            s.title = r.title;
            s.subtitle = r.subtitle;
            s.service = r.service;
            s.id = r.id;
            s.extra = r.extra;
            s.chunked_http = r.service == "dlna" && r.extra != "whole";  // as dlna_screen's source_for
            s.start = r.position;
            if (r.video) play_video(s);
            else play_audio(s);
        };
    }
    return h;
}

HomeItem from_jellyfin(const jellyfin::Item& it) {
    HomeItem h;
    h.icon = ic::VIDEO_LIBRARY;
    h.service = "Jellyfin";
    h.title = it.type == "Episode" ? it.series_name : it.name;
    h.subtitle = it.type == "Episode" ? util::fmt(tr("S%d E%d \xC2\xB7 %s"), it.parent_index, it.index, it.name.c_str()) : it.year;
    h.description = it.overview;
    h.image = jellyfin::thumb(it, 480);
    h.hero = jellyfin::backdrop(it, 1280);
    if (it.position > 0 && it.runtime > 0) {
        h.progress = (float)(it.position / it.runtime);
        h.badge = util::fmt(tr("%s left"), util::format_duration(it.runtime - it.position).c_str());
    }
    jellyfin::Item copy = it;
    h.open = [copy] { play_jellyfin_video(copy); };
    return h;
}

HomeItem from_twitch(const twitch::Stream& s) {
    HomeItem h;
    h.icon = ic::LIVE_TV;
    h.service = "Twitch";
    h.title = s.name;
    h.subtitle = s.game;
    h.description = s.title;
    h.image = h.hero = s.preview;
    h.live = true;
    h.badge = util::fmt(tr("%s watching"), util::format_count(s.viewers).c_str());
    h.open = [s] { play_video(twitch::make_source(s)); };
    return h;
}

HomeItem from_youtube(const youtube::Video& v) {
    HomeItem h;
    h.icon = ic::SMART_DISPLAY;
    h.service = "YouTube";
    h.title = v.title;
    h.subtitle = v.channel + (v.views.empty() ? "" : " \xC2\xB7 " + v.views);
    h.image = youtube::thumbnail(v.id);
    h.hero = youtube::thumbnail_hq(v.id);
    h.badge = v.live ? "" : youtube::duration_label(v);
    h.live = v.live;
    h.open = [v] { yt::play(v); };
    h.more = [v] { yt::video_menu(v); };
    return h;
}

HomeItem from_station(const radio::Station& s) {
    HomeItem h;
    h.icon = ic::RADIO;
    h.service = tr("Radio");
    h.title = s.name;
    h.subtitle = s.country;
    h.description = s.tags;
    h.image = h.hero = s.favicon;
    h.live = false;
    h.open = [s] { play_radio_station(s); };
    return h;
}

HomeItem from_navidrome_album(const navidrome::Album& al) {
    HomeItem h;
    h.icon = ic::ALBUM;
    h.service = "Navidrome";
    h.title = al.name;
    h.subtitle = al.artist;
    h.description = al.genre;
    h.image = h.hero = navidrome::cover_art_url(al.cover_art.empty() ? al.id : al.cover_art, 500);
    if (al.song_count > 0) h.badge = util::fmt(tr("%d tracks"), al.song_count);
    h.live = false;
    h.open = [al] {
        tasks::submit(tasks::API, [id = al.id]() -> std::function<void()> {
            navidrome::List l = navidrome::get_album(id);
            if (l.songs.empty()) return nullptr;
            std::vector<player::Source> q;
            for (auto& s : l.songs) q.push_back(navidrome::make_source(s));
            return [q = std::move(q)]() mutable {
                screens::play_audio_queue(std::move(q), 0);
            };
        });
    };
    return h;
}

class HomeScreen : public app::Screen {
public:
    HomeScreen() { refresh(); }
    app::Section section() const override { return app::SEC_HOME; }
    void on_enter() override {
        dirty_ = true;
        if (ui::time() - refreshed_ > 3) refresh();
    }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id("home");
        poll_disc();
        build_rows();

        // --- hero -------------------------------------------------------------------
        const bool compact = H < 640;  // a phone: less hero, so a row of cards shows under it
        const float hero_h = compact ? 244 : 350;
        const HomeItem* f = focused_item();
        std::string hero = f ? f->hero : "";
#ifdef __WIIU__
        // A game's wide picture may be missing: its icon stands in.
        if (f && f->service == "Games" && !hero.empty()) {
            const images::Image* art = images::get(hero, 1280, 720);
            if (art && art->failed) hero = f->image;
        }
#endif
        if (f && hero != hero_url_) {
            prev_hero_ = hero_url_;
            hero_url_ = hero;
            hero_t_ = ui::time();
            set_backdrop(hero);
        }
        float ht = anim::smoothstep((float)(ui::time() - hero_t_) / 0.5f);
        draw_hero_image(prev_hero_, 1 - ht, hero_h + 50);
        draw_hero_image(hero_url_, ht, hero_h + 50);

        float ty = 64;
        {
            const std::string& hello = greeting::current();  // chosen once, so it doesn't change while Home is open
            if (!hello.empty()) text::draw_fit(font::label, x0, ty, 760, hello, t.accent);
        }
        ty += 38;
        if (f) {
            gfx::push_alpha(0.4f + 0.6f * ht);
            float slide = (1 - anim::ease_out_cubic(ht)) * 16;
            auto lines = text::wrap(font::display, f->title, compact ? 800 : 640, compact ? 1 : 2);
            for (auto& l : lines) {
                text::draw_shadowed(font::display, x0 - slide, ty, l, t.text);
                ty += text::line_height(font::display);
            }
            float mx = x0;
            // Service badge
            float bw = text::measure(font::caption, f->service) + 40;
            Rect badge(mx, ty + 8, bw, 28);
            gfx::fill_rrect(badge, 14, Color(255, 255, 255, 36));
            text::icon(f->icon, 16, badge.x + 16, badge.cy(), t.accent);
            text::draw(font::caption, badge.x + 28, badge.y + 6, f->service, t.text);
            mx += bw + 12;
            if (f->live) {
                Rect lb(mx, ty + 8, std::max(52.0f, text::measure(font::caption, tr("LIVE")) + 20), 28);
                gfx::fill_rrect(lb, 7, t.bad);
                text::draw(font::caption, lb.cx(), lb.y + 6, tr("LIVE"), gfx::WHITE, text::CENTER);
                mx += lb.w + 12;
            }
            text::draw_fit(font::body_bold, mx, ty + 10, 640 - (mx - x0), f->subtitle, t.text2);
            ty += 48;
            if (!compact && !f->description.empty()) text::draw_wrapped(font::body, Rect(x0, ty, 620, 80), f->description, t.text2, 2);
            gfx::pop_alpha();
        } else {
            text::draw(font::display, x0, ty, "CoffeeFlix", t.text);
            text::draw(font::body, x0, ty + 64, tr("Your media, your way."), t.text2);
        }

        // --- shelves --------------------------------------------------------------------
        page_.begin(id(g, "page"), hero_h, H - hero_h);
        gfx::push_clip(Rect(0, hero_h - 30, W, H - hero_h + 30));
        float y = page_.y(hero_h);
        for (size_t r = 0; r < rows_.size(); r++) {
            Row& row = rows_[r];
            if (row.items.empty() && !row.loading) continue;
            ShelfSpec s;
            s.title_str = tr(row.title.c_str());
            s.count = (int)row.items.size();
            s.loading = row.loading;
            s.shape = row.shape;
            s.item_w = row.w;
            s.item = [&row](int i) {
                const HomeItem& h = row.items[i];
                CardInfo c;
                c.image = h.image;
                c.title = h.title;
                c.subtitle = h.subtitle;
                c.progress = h.progress;
                c.badge = h.badge;
                c.live = h.live;
                c.icon = h.icon;
                return c;
            };
            s.on_click = [&row](int i) {
                if (row.items[i].open) row.items[i].open();
            };
            s.on_x = [&row](int i) {
                if (row.items[i].more) row.items[i].more();
            };
            s.on_focus = [this, r](int i) {
                focus_row_ = (int)r;
                focus_col_ = i;
            };
            y += shelf(id(g, row.title), x0, y, s, &page_) + 8;
        }
        y += start_tiles(g, x0, y);
        gfx::pop_clip();
        page_.end(y + page_.scroll());
        bool more = focus_row_ >= 0 && focus_row_ < (int)rows_.size() && focus_col_ >= 0 &&
                    focus_col_ < (int)rows_[focus_row_].items.size() && rows_[focus_row_].items[focus_col_].more;
        if (more) hint_bar({{"A", tr("Open")}, {"X", tr("More")}});
        else hint_bar({{"A", tr("Open")}});
    }

private:
    void draw_hero_image(const std::string& url, float a, float bottom) {  // `bottom`: where the picture has faded out
        if (url.empty() || a <= 0.01f) return;
        const images::Image* img = images::get(url, 1280, 720);
        if (!img || !img->ready) return;
        const float fa = a * images::fade(img, 0.4f);
        const Rect r(W * 0.38f, 0, W * 0.62f, bottom);
        const float zoom = 1.0f + 0.04f * anim::smoothstep((float)(ui::time() - hero_t_) / 8.0f);
        // Crop for the slow zoom inside fixed bounds. Expanding the rectangle leaves a strip of
        // picture below its fade, especially after a preview has been focused for a while.
        const float aspect = (float)img->w / img->h;
        Rect uv(0, 0, 1, 1);
        if (aspect > r.w / r.h) uv.w = (r.w / r.h) / aspect;
        else uv.h = aspect / (r.w / r.h);
        uv.w /= zoom;
        uv.h /= zoom;
        uv.x = (1 - uv.w) * 0.5f;
        uv.y = (1 - uv.h) * 0.3f;

        // Feather the picture itself into the live backdrop. The previous solid-color masks
        // made a hard dark rectangle and were painted twice while two previews crossfaded.
        const float xs[] = {r.x, r.x + std::min(360.0f, r.w), r.r()};
        const float ys[] = {r.y, r.b() - std::min(150.0f, r.h), r.b()};
        const float ax[] = {0, 1, 1}, ay[] = {1, 1, 0};
        auto tint = [fa](float alpha) { return Color(255, 255, 255, (uint8_t)(235 * fa * alpha)); };
        for (int y = 0; y < 2; ++y) {
            for (int x = 0; x < 2; ++x) {
                const Rect cell(xs[x], ys[y], xs[x + 1] - xs[x], ys[y + 1] - ys[y]);
                const Rect sample(uv.x + (cell.x - r.x) / r.w * uv.w, uv.y + (cell.y - r.y) / r.h * uv.h,
                                  cell.w / r.w * uv.w, cell.h / r.h * uv.h);
                gfx::image_grad(img->tex, cell, tint(ax[x] * ay[y]), tint(ax[x + 1] * ay[y]),
                                tint(ax[x] * ay[y + 1]), tint(ax[x + 1] * ay[y + 1]), sample);
            }
        }
    }

    const HomeItem* focused_item() {
        if (focus_row_ >= 0 && focus_row_ < (int)rows_.size() && focus_col_ >= 0 &&
            focus_col_ < (int)rows_[focus_row_].items.size())
            return &rows_[focus_row_].items[focus_col_];
        for (auto& r : rows_)
            if (!r.items.empty()) return &r.items[0];
        return nullptr;
    }

    float start_tiles(Id g, float x0, float y) {
        struct Tile { const char* title; const char* sub; int icon; app::Section s; uint32_t color; };
        const Tile tiles[] = {
            {"YouTube", tr("Search and watch"), ic::SMART_DISPLAY, app::SEC_YOUTUBE, 0xE53935},
            {"Jellyfin", jellyfin::signed_in() ? tr("Your library") : tr("Connect your server"), ic::VIDEO_LIBRARY,
             app::SEC_JELLYFIN, 0x7E57C2},
            {"Navidrome", navidrome::signed_in() ? tr("Your music library") : tr("Connect your server"), ic::LIBRARY_MUSIC,
             app::SEC_NAVIDROME, 0x00ACC1},
            {"Spotify", spotify::signed_in() ? tr("Your music and podcasts") : tr("Sign in with your phone"), ic::HEADPHONES,
             app::SEC_SPOTIFY, 0x1DB954},
            {"Twitch", tr("Live streams"), ic::LIVE_TV, app::SEC_TWITCH, 0x9146FF},
            {tr("Radio"), tr("40,000 stations"), ic::RADIO, app::SEC_RADIO, 0xFB8C00},
            {tr("Podcasts"), tr("Shows and episodes"), ic::PODCASTS, app::SEC_PODCASTS, 0xD81B60},
            {tr("My Media"), tr("SD card and network"), ic::FOLDER, app::SEC_MEDIA, 0x00897B},
        };
        std::vector<Tile> shown;  // the services turned on in Settings > Make it yours
        for (const Tile& tile : tiles)
            if (app::section_visible(tile.s)) shown.push_back(tile);
        if (shown.empty()) return 0;
        ShelfSpec s;
        s.title = tr("Explore");
        s.count = (int)shown.size();
        s.item_w = 220;
        s.item = [&tiles = shown](int i) {
            CardInfo c;
            c.title = tiles[i].title;
            c.subtitle = tiles[i].sub;
            c.icon = tiles[i].icon;
            c.tint = gfx::rgb(tiles[i].color).alpha(0.85f);
            return c;
        };
        s.on_click = [&tiles = shown](int i) { app::open_section(tiles[i].s); };
        return shelf(id(g, "explore"), x0, y, s, &page_) + 20;
    }

    void refresh() {
        refreshed_ = ui::time();
        dirty_ = true;
        scope_.reset();
        // A service turned off in Settings > Make it yours is not asked for anything.
        jf_loading_ = app::section_visible(app::SEC_JELLYFIN) && jellyfin::signed_in();
        nd_loading_ = app::section_visible(app::SEC_NAVIDROME) && navidrome::signed_in();
        tw_loading_ = app::section_visible(app::SEC_TWITCH) && !store::favs("twitch").empty();
        yt_loading_ = app::section_visible(app::SEC_YOUTUBE);
        if (jf_loading_) {
            scope_.run<std::pair<jellyfin::List, jellyfin::List>>(
                [] { return std::make_pair(jellyfin::resume(), jellyfin::next_up()); },
                [this](std::pair<jellyfin::List, jellyfin::List> r) {
                    jf_resume_ = std::move(r.first.items);
                    jf_next_ = std::move(r.second.items);
                    jf_loading_ = false;
                    dirty_ = true;
                });
        }
        if (nd_loading_) {
            scope_.run<navidrome::List>([] { return navidrome::get_album_list("recent", 12); },
                                        [this](navidrome::List l) {
                nd_albums_ = std::move(l.albums);
                nd_loading_ = false;
                dirty_ = true;
            });
        }
        if (tw_loading_) {
            scope_.run<twitch::Streams>([] { return twitch::followed(); }, [this](twitch::Streams s) {
                tw_live_.clear();
                for (auto& st : s.items)
                    if (st.live) tw_live_.push_back(st);
                tw_loading_ = false;
                dirty_ = true;
            });
        }
        yt_personal_ = yt::has_for_you();
        bool personal = yt_personal_;
        if (yt_loading_)
            scope_.run<youtube::Results>([personal] { return personal ? yt::for_you() : youtube::trending(); },
                                         [this](youtube::Results r) {
                yt_ = std::move(r.items);
                yt_loading_ = false;
                dirty_ = true;
            });
    }

    // A disc put in a USB DVD drive shows up here as a card of its own: a quick look every few seconds (every half minute while
    // one is in, to notice it going), on a worker, not while something plays and never where the console can't look.
    void poll_disc() {
        if (disc_off_ || disc_asking_ || !usbdrive::supported() || store::kids_profile() || player::active()) return;
        if (ui::time() - disc_polled_ < (disc_in_ ? 30.0 : 8.0)) return;
        disc_polled_ = ui::time();
        disc_asking_ = true;
        disc_scope_.run<usbdrive::Peek>([] { return usbdrive::peek(); }, [this](usbdrive::Peek p) {
            disc_asking_ = false;
            if (!p.available) disc_off_ = true;
            if (p.disc != disc_in_ || p.name != disc_name_) {
                const bool arrived = p.disc && !disc_in_;
                disc_in_ = p.disc;
                disc_name_ = p.name;
                dirty_ = true;
                if (arrived) {  // it pops up: a word on the screen, the card is first, and the selector is on it
                    ui::toast(util::fmt(tr("A disc is in the USB drive: %s"), disc_display_name(p.name).c_str()), ic::ALBUM);
                    focus_row_ = focus_col_ = -1;
                    ui::set_focus(ui::id(ui::id(ui::id(ui::id("home"), "Disc in your drive"), "items"), (int64_t)0));
                }
            }
        });
    }

    void build_rows() {
        // Only when something changed: favorites/resume lists come from the store.
        if (!dirty_) return;
        dirty_ = false;
        rows_.clear();
        if (disc_in_) {
            Row disc{N_("Disc in your drive"), CARD_WIDE, 300, {}, false};
            HomeItem h;
            h.icon = ic::ALBUM;
            h.service = tr("DVD");
            h.title = disc_display_name(disc_name_).empty() ? std::string(tr("DVD")) : disc_display_name(disc_name_);
            h.subtitle = tr("A disc is in the USB drive");
            h.description = tr("Press A to look at it and play it.");
            h.open = [] { app::push(make_usb_drive(true)); };
            disc.items.push_back(std::move(h));
            rows_.push_back(std::move(disc));
        }
#ifdef __WIIU__
        if (app::section_visible(app::SEC_GAMES)) {
            Row games{N_("Recently played"), CARD_SQUARE, 186, {}, false};
            for (const auto& played : game_library::recent()) {
                HomeItem item;
                item.icon = ic::GAMEPAD;
                item.service = "Games";
                item.title = played.game.name;
                item.subtitle = played.game.wii ? "Wii VC" : "Wii U";
                item.image = played.game.icon;
                item.hero = game_library::boot_tv_image(played.game);
                item.open = [played] { game_library::launch(played.game, played.option); };
                games.items.push_back(std::move(item));
            }
            if (!games.items.empty()) rows_.push_back(std::move(games));
        }
#endif
        Row cont{N_("Continue watching"), CARD_WIDE, 300, {}, false};
        const bool jf_on = app::section_visible(app::SEC_JELLYFIN), nd_on = app::section_visible(app::SEC_NAVIDROME),
                   tw_on = app::section_visible(app::SEC_TWITCH), radio_on = app::section_visible(app::SEC_RADIO),
                   yt_on = app::section_visible(app::SEC_YOUTUBE);
        // What was started in a service that is turned off stays out of Continue watching too.
        auto shown = [](const std::string& service) {
            const app::Section s = personal::section_of_service(service);
            return s == app::SEC_NONE || app::section_visible(s);
        };
        if (jf_on)
            for (auto& jr : jf_resume_) {
                HomeItem h = from_jellyfin(jr);
                h.more = [this, jr] {
                    show_menu(h_title(jr), "", {{tr("Remove from Continue watching"), ic::REMOVE, [this, jr] {
                                                     jellyfin::hide_from_resume(jr);
                                                     jf_resume_.erase(std::remove_if(jf_resume_.begin(), jf_resume_.end(),
                                                                                     [&](const jellyfin::Item& x) { return x.id == jr.id; }),
                                                                      jf_resume_.end());
                                                     removed();
                                                 }}});
                };
                cont.items.push_back(std::move(h));
            }
        std::vector<store::Resume> recent;
        for (auto& r : store::resume_list(60)) if (r.service != "movie" && shown(r.service)) recent.push_back(r);
        std::stable_sort(recent.begin(), recent.end(), [](const auto& a, const auto& b) { return a.updated > b.updated; });
        for (size_t i = 0; i < std::min<size_t>(12, recent.size()); ++i) {
            HomeItem h = from_resume(recent[i]);
            add_remove(h, recent[i]);
            cont.items.push_back(std::move(h));
        }
        cont.loading = cont.items.empty() && jf_loading_;
        rows_.push_back(std::move(cont));

        Row next{N_("Next up"), CARD_WIDE, 300, {}, false};
        if (jf_on) for (auto& it : jf_next_) next.items.push_back(from_jellyfin(it));
        rows_.push_back(std::move(next));

        if (nd_on && (!nd_albums_.empty() || nd_loading_)) {
            Row nd_row{N_("Recently added to Navidrome"), CARD_SQUARE, 180, {}, nd_loading_};
            for (auto& al : nd_albums_) nd_row.items.push_back(from_navidrome_album(al));
            rows_.push_back(std::move(nd_row));
        }

        Row live{N_("Live on Twitch"), CARD_WIDE, 300, {}, tw_loading_};
        if (tw_on) for (auto& s : tw_live_) live.items.push_back(from_twitch(s));
        rows_.push_back(std::move(live));

        Row stations{N_("Your radio stations"), CARD_SQUARE, 160, {}, false};
        if (radio_on) for (auto& s : radio::favorites()) stations.items.push_back(from_station(s));
        rows_.push_back(std::move(stations));

        Row yt{yt_personal_ ? N_("Recommended for you") : N_("Popular on YouTube"), CARD_WIDE, 300, {}, yt_loading_};
        if (yt_on) for (auto& v : yt_) yt.items.push_back(from_youtube(v));
        rows_.push_back(std::move(yt));
    }

    // --- taking things off Continue watching (X on a card)
    void removed() {
        dirty_ = true;
        toast(tr("Removed from Continue watching"), ic::CHECK_CIRCLE);
    }

    static std::string h_title(const jellyfin::Item& it) { return it.type == "Episode" ? it.series_name : it.name; }

    void add_remove(HomeItem& h, const store::Resume& r) {
        MenuItem remove{tr("Remove from Continue watching"), ic::REMOVE, [this, r] {
                            store::resume_remove(r.service, r.id);
                            removed();
                        }};
        if (r.service == "youtube") {
            youtube::Video v;
            v.id = r.id;
            v.title = r.title;
            v.channel = r.subtitle;
            h.more = [v, remove] {
                yt::MenuOptions o;
                o.extra.push_back(remove);
                yt::video_menu(v, o);
            };
            return;
        }
        std::vector<MenuItem> items;
        items.push_back(remove);
        if (r.position > 0 && r.service != "movie") {
            HomeItem from_start = from_resume([&] { store::Resume c = r; c.position = 0; return c; }());
            items.push_back({tr("Play from the start"), ic::REPLAY_10, from_start.open});
        }
        h.more = [title = r.title, items] { show_menu(title, "", items); };
    }

    std::vector<Row> rows_;
    std::vector<jellyfin::Item> jf_resume_, jf_next_;
    std::vector<navidrome::Album> nd_albums_;
    std::vector<twitch::Stream> tw_live_;
    std::vector<youtube::Video> yt_;
    bool yt_personal_ = false;
    bool jf_loading_ = false, nd_loading_ = false, tw_loading_ = false, yt_loading_ = false;
    bool dirty_ = true;
    int focus_row_ = -1, focus_col_ = -1;
    std::string hero_url_, prev_hero_;
    double hero_t_ = -10, refreshed_ = 0;
    tasks::Scope scope_, disc_scope_;
    double disc_polled_ = -100;
    bool disc_asking_ = false, disc_in_ = false, disc_off_ = false;
    std::string disc_name_;
    Page page_;
};

}  // namespace

std::unique_ptr<app::Screen> make_home() { return std::make_unique<HomeScreen>(); }

}  // namespace screens
