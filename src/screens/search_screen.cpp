// Search everything at once: YouTube, Jellyfin, Twitch, radio and podcasts.
#include "audio/mixer.hpp"
#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "player/player.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "services/jellyfin.hpp"
#include "services/navidrome.hpp"
#include "services/podcasts.hpp"
#include "services/radio.hpp"
#include "services/twitch.hpp"
#include "services/youtube.hpp"
#include "services/yt_recs.hpp"
#include "screens/youtube_common.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;

class SearchScreen : public app::Screen {
public:
    app::Section section() const override { return app::SEC_SEARCH; }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id("search");
        page_.begin(id(g, "page"));
        float y = page_.y(52);
        text::draw(font::display, x0, y, tr("Search"), t.text);
        y += 84;
        Id top = id(g, "top");
        if (search_bar(id(top, "bar"), Rect(x0, y, W - x0 - 60, 64), query_,
                       tr("Movies, videos, channels, stations, podcasts\xE2\x80\xA6"), top, F_DEFAULT))
            open_keyboard();
        y += 90;
        if (focus_in_group(top)) page_.focus_range(0, y + page_.scroll());

        if (query_.empty()) {
            const auto recent = store::recent_searches("global");
            if (!recent.empty()) {
                const float colw = W - x0 - 60;
                text::draw(font::title, x0, y, tr("Recent searches"), t.text);
                if (button(id(top, "clear"), Rect(x0 + colw - 190, y - 6, 190, 44), tr("Clear all"), ic::DELETE, BTN_GHOST, top)) {
                    // Searches here also teach the YouTube ideas: forget those too, or they stay after "Clear all".
                    yt_recs::forget_searches(recent, true);
                    store::clear_recent_searches("global");
                    toast(tr("Search history cleared"), ic::DELETE);
                    reset_focus();
                    return;
                }
                y += 56;
                const Id rg = id(g, "recent");
                std::string forget, again;
                for (size_t i = 0; i < recent.size() && i < 10; i++) {
                    const Rect r(x0, y, colw, 58);
                    const Id iid = id(rg, (int64_t)i);
                    const bool visible = r.y < H + 40 && r.b() > -40;
                    if (visible) {
                        const Item it = focusable(iid, r, rg);
                        gfx::fill_rrect(r, 14, Color(255, 255, 255, (uint8_t)(14 + 30 * it.f)));
                        focus_ring(r, 14, it.f);
                        text::icon(ic::HISTORY, 24, r.x + 32, r.cy(), gfx::lerp(t.text3, t.text2, it.f));
                        text::draw_fit(font::body, r.x + 66, r.cy() - text::line_height(font::body) * 0.5f, r.w - 66 - 70, recent[i],
                                       gfx::lerp(t.text2, t.text, 0.4f + 0.6f * it.f));
                        if (it.f > 0.1f) text::icon(ic::CLOSE, 20, r.r() - 32, r.cy(), Color(255, 255, 255, (uint8_t)(150 * it.f)));
                        if (it.clicked) again = recent[i];
                        if (it.focused) {
                            page_.focus_range(r.y + page_.scroll() - 20, r.b() + page_.scroll() + 20);
                            if (input().pressed_(BTN_Y) || input().pressed_(BTN_X)) {
                                input().eat(BTN_Y);
                                input().eat(BTN_X);
                                forget = recent[i];
                            }
                        }
                    } else if (focusable(iid, r, rg).clicked) {
                        again = recent[i];
                    }
                    y += 64;
                }
                if (!forget.empty()) {
                    store::remove_recent_search("global", forget);
                    yt_recs::forget_searches({forget}, false);
                    audio::play(audio::SFX_BACK, 0.6f);
                } else if (!again.empty()) {
                    run(again);
                }
                y += 10;
            } else {
                empty_state(Rect(x0, y, W - x0 - 60, 260), ic::SEARCH, tr("Find anything"),
                            tr("One search looks through everything you have turned on."));
                y += 300;
            }
            page_.end(y + page_.scroll());
            if (store::recent_searches("global").empty()) hint_bar({{"A", tr("Search")}, {"B", tr("Back")}});
            else hint_bar({{"A", tr("Search")}, {"Y", tr("Forget")}, {"B", tr("Back")}});
            return;
        }

        bool any = false, loading = false;
        if (!jf_.empty() || jf_loading_) {
            any = true;
            ShelfSpec s;
            s.title = tr("In your Jellyfin library");
            s.count = (int)jf_.size();
            s.loading = jf_loading_;
            s.shape = CARD_POSTER;
            s.item_w = 150;
            s.item = [this](int i) {
                CardInfo c;
                c.image = jellyfin::poster(jf_[i], 300);
                c.title = jf_[i].name;
                c.subtitle = jf_[i].type == "Episode" ? jf_[i].series_name : jf_[i].year;
                c.icon = ic::VIDEO_LIBRARY;
                return c;
            };
            s.on_click = [this](int i) {
                const jellyfin::Item& it = jf_[i];
                if (it.type == "Episode") play_jellyfin_video(it);
                else if (it.is_audio()) play_audio(jellyfin::make_source(it));
                else app::push(make_jellyfin_item(it));
            };
            y += shelf(id(g, "jf"), x0, y, s, &page_) + 10;
        }
        if (!nd_songs_.empty() || nd_loading_) {
            any = true;
            ShelfSpec s;
            s.title = tr("Navidrome music");
            s.count = (int)nd_songs_.size();
            s.loading = nd_loading_;
            s.shape = CARD_WIDE;
            s.item_w = 280;
            s.item = [this](int i) {
                const navidrome::Song& sg = nd_songs_[i];
                CardInfo c;
                c.image = navidrome::cover_art_url(sg.cover_art.empty() ? sg.album_id : sg.cover_art, 300);
                c.title = sg.title;
                c.subtitle = sg.artist.empty() ? sg.album : sg.artist;
                c.icon = ic::LIBRARY_MUSIC;
                c.badge = util::format_duration(sg.duration);
                return c;
            };
            s.on_click = [this](int i) {
                play_audio(navidrome::make_source(nd_songs_[i]));
            };
            y += shelf(id(g, "nd_songs"), x0, y, s, &page_) + 10;
        }
        if (!yt_.empty() || yt_loading_) {
            any = true;
            ShelfSpec s;
            s.title = "YouTube";
            s.count = (int)yt_.size();
            s.loading = yt_loading_;
            s.item_w = 300;
            s.item = [this](int i) {
                CardInfo c;
                c.image = youtube::thumbnail(yt_[i].id);
                c.title = yt_[i].title;
                c.subtitle = yt_[i].channel;
                c.badge = youtube::duration_label(yt_[i]);
                c.live = yt_[i].live;
                c.icon = ic::SMART_DISPLAY;
                return c;
            };
            s.on_click = [this](int i) { yt::play(yt_[i]); };
            s.on_focus = [this](int i) { set_backdrop(youtube::thumbnail_hq(yt_[i].id)); };
            s.on_x = [this](int i) { yt::video_menu(yt_[i]); };
            y += shelf(id(g, "yt"), x0, y, s, &page_) + 10;
        }
        if (!ytc_.empty()) {
            any = true;
            ShelfSpec s;
            s.title = tr("YouTube channels");
            s.count = (int)ytc_.size();
            s.shape = CARD_CIRCLE;
            s.item_w = 130;
            s.item = [this](int i) {
                CardInfo c;
                c.image = ytc_[i].avatar;
                c.title = ytc_[i].name;
                c.subtitle = ytc_[i].subscribers;
                c.icon = ic::PERSON;
                return c;
            };
            s.on_click = [this](int i) { app::push(yt::make_channel(ytc_[i].id, ytc_[i].name, ytc_[i].avatar)); };
            y += shelf(id(g, "ytc"), x0, y, s, &page_) + 10;
        }
        if (!tw_.empty() || tw_loading_) {
            any = true;
            ShelfSpec s;
            s.title = tr("Twitch channels");
            s.count = (int)tw_.size();
            s.loading = tw_loading_;
            s.shape = CARD_CIRCLE;
            s.item_w = 130;
            s.item = [this](int i) {
                CardInfo c;
                c.image = tw_[i].avatar;
                c.title = tw_[i].name;
                c.live = tw_[i].live;
                c.icon = ic::LIVE_TV;
                return c;
            };
            s.on_click = [this](int i) {
                if (tw_[i].live) play_video(twitch::make_source(tw_[i]));
                else toast(util::fmt(tr("%s is offline"), tw_[i].name.c_str()), ic::INFO);
            };
            y += shelf(id(g, "tw"), x0, y, s, &page_) + 10;
        }
        if (!radio_.empty() || radio_loading_) {
            any = true;
            ShelfSpec s;
            s.title = tr("Radio stations");
            s.count = (int)radio_.size();
            s.loading = radio_loading_;
            s.shape = CARD_SQUARE;
            s.item_w = 160;
            s.item = [this](int i) {
                CardInfo c;
                c.image = radio_[i].favicon;
                c.title = radio_[i].name;
                c.subtitle = radio_[i].country;
                c.icon = ic::RADIO;
                return c;
            };
            s.on_click = [this](int i) { play_radio_station(radio_[i]); };
            y += shelf(id(g, "radio"), x0, y, s, &page_) + 10;
        }
        if (!pods_.empty() || pods_loading_) {
            any = true;
            ShelfSpec s;
            s.title = tr("Podcasts");
            s.count = (int)pods_.size();
            s.loading = pods_loading_;
            s.shape = CARD_SQUARE;
            s.item_w = 160;
            s.item = [this](int i) {
                CardInfo c;
                c.image = pods_[i].artwork;
                c.title = pods_[i].title;
                c.subtitle = pods_[i].author;
                c.icon = ic::PODCASTS;
                return c;
            };
            s.on_click = [this](int i) {
                const podcasts::Show& p = pods_[i];
                app::push(make_podcast_show(p.feed_url, p.title, p.author, p.artwork));
            };
            y += shelf(id(g, "pods"), x0, y, s, &page_) + 10;
        }
        loading = jf_loading_ || nd_loading_ || yt_loading_ || tw_loading_ || radio_loading_ || pods_loading_;
        if (!any && !loading) {
            empty_state(Rect(x0, y, W - x0 - 60, 260), ic::SEARCH, tr("No results"),
                        errors_.empty() ? tr("Try different words.") : errors_.c_str());
            y += 300;
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Open")}, {"B", tr("Back")}});
    }

private:
    void open_keyboard() {
        prompt_text(tr("Search"), query_, tr("Search everything"), [this](std::string q) {
            if (!q.empty()) run(q);
        });
    }

    void run(const std::string& q) {
        query_ = q;
        store::add_recent_search("global", q);
        yt_recs::on_search(q);
        scope_.reset();
        errors_.clear();
        jf_.clear();
        nd_songs_.clear();
        yt_.clear();
        ytc_.clear();
        tw_.clear();
        radio_.clear();
        pods_.clear();
        // Only what is turned on in Settings > Make it yours is searched.
        const bool yt_on = app::section_visible(app::SEC_YOUTUBE), tw_on = app::section_visible(app::SEC_TWITCH),
                   radio_on = app::section_visible(app::SEC_RADIO), pods_on = app::section_visible(app::SEC_PODCASTS);
        jf_loading_ = app::section_visible(app::SEC_JELLYFIN) && jellyfin::signed_in();
        nd_loading_ = app::section_visible(app::SEC_NAVIDROME) && navidrome::signed_in();
        yt_loading_ = yt_on;
        tw_loading_ = tw_on;
        radio_loading_ = radio_on;
        pods_loading_ = pods_on;
        if (jf_loading_)
            scope_.run<jellyfin::List>([q] { return jellyfin::search(q); }, [this](jellyfin::List l) {
                jf_ = std::move(l.items);
                jf_loading_ = false;
            });
        if (nd_loading_)
            scope_.run<navidrome::List>([q] { return navidrome::search(q, 20); }, [this](navidrome::List l) {
                nd_songs_ = std::move(l.songs);
                nd_loading_ = false;
            });
        if (yt_on) {
            scope_.run<youtube::Results>([q] { return youtube::search(q); }, [this](youtube::Results r) {
                yt_ = std::move(r.items);
                if (!r.error.empty()) errors_ = r.error;
                yt_loading_ = false;
            });
            scope_.run<youtube::ChannelResults>([q] { return youtube::search_channels(q); }, [this](youtube::ChannelResults r) {
                ytc_ = std::move(r.items);
                if (ytc_.size() > 8) ytc_.resize(8);
            });
        }
        if (tw_on)
            scope_.run<twitch::Streams>([q] { return twitch::search(q); }, [this](twitch::Streams s) {
                tw_ = std::move(s.items);
                tw_loading_ = false;
            });
        if (radio_on)
            scope_.run<radio::List>([q] { return radio::search(q, 30); }, [this](radio::List l) {
                radio_ = std::move(l.items);
                radio_loading_ = false;
            });
        if (pods_on)
            scope_.run<podcasts::Shows>([q] { return podcasts::search(q); }, [this](podcasts::Shows s) {
                pods_ = std::move(s.items);
                pods_loading_ = false;
            });
    }

    std::string query_, errors_;
    std::vector<jellyfin::Item> jf_;
    std::vector<navidrome::Song> nd_songs_;
    std::vector<youtube::Video> yt_;
    std::vector<youtube::Channel> ytc_;
    std::vector<twitch::Stream> tw_;
    std::vector<radio::Station> radio_;
    std::vector<podcasts::Show> pods_;
    bool jf_loading_ = false, nd_loading_ = false, yt_loading_ = false, tw_loading_ = false, radio_loading_ = false, pods_loading_ = false;
    tasks::Scope scope_;
    Page page_;
};

}  // namespace

std::unique_ptr<app::Screen> make_search() { return std::make_unique<SearchScreen>(); }

}  // namespace screens
