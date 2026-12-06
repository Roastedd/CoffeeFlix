#include <atomic>
// Internet radio: favorites, local and worldwide top stations, genres, search.
#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "player/player.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "services/radio.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;

struct StationLoader {
    radio::List list;
    bool loading = false, loaded = false;
    tasks::Scope scope;
    void load(std::function<radio::List()> fn) {
        scope.reset();
        loading = true;
        scope.run<radio::List>(std::move(fn), [this](radio::List l) {
            list = std::move(l);
            loading = false;
            loaded = true;
        });
    }
};

CardInfo station_card(const radio::Station& s) {
    CardInfo c;
    c.image = s.favicon;
    c.cache_image = true;
    c.image_w = 240;
    c.title = s.name;
    std::string meta = s.country;
    if (s.bitrate > 0) meta += (meta.empty() ? "" : " \xC2\xB7 ") + util::fmt("%d kbps", s.bitrate);
    c.subtitle = meta;
    c.icon = ic::RADIO;
    c.favorite = radio::is_favorite(s);
    return c;
}

// Set when a favorite was added or removed, or a station was played: the Radio page reads its lists again.
std::atomic<bool> g_lists_changed{true};

void play_station(const radio::Station& s) {
    play_radio_station(s);
}

void fav_station(const radio::Station& s) {
    bool on = radio::toggle_favorite(s);
    g_lists_changed = true;
    toast(on ? util::fmt(tr("Added %s to favorites"), s.name.c_str()) : tr("Removed from favorites"),
          on ? ic::FAVORITE : ic::FAVORITE_BORDER);
}

class StationGridScreen : public app::Screen {
public:
    StationGridScreen(std::string title, std::function<radio::List()> fn) : title_(std::move(title)), fn_(std::move(fn)) {
        loader_.load(fn_);
    }
    app::Section section() const override { return app::SEC_RADIO; }

    void frame() override {
        float x0 = content_x();
        Id g = id(id("radio_grid"), title_);
        page_.begin(id(g, "page"));
        float y = page_.y(52);
        text::draw_fit(font::headline, x0, y, W - x0 - 60, title_, theme().text);
        y += 80;
        if (loader_.loaded && loader_.list.items.empty()) {
            if (loader_.list.error.empty()) empty_state(Rect(x0, y, W - x0 - 60, 280), ic::RADIO, tr("No stations found"), "");
            else if (empty_state_action(id(g, "retry"), Rect(x0, y, W - x0 - 60, 280), ic::WIFI_OFF, tr("Couldn't load stations"),
                                        loader_.list.error.c_str()))
                loader_.load(fn_);
            y += 320;
        } else {
            GridSpec gs;
            gs.count = (int)loader_.list.items.size();
            gs.cols = 6;
            gs.item_w = 160;
            gs.shape = CARD_SQUARE;
            gs.loading = !loader_.loaded;
            gs.item = [this](int i) { return station_card(loader_.list.items[i]); };
            gs.on_click = [this](int i) { play_station(loader_.list.items[i]); };
            gs.on_x = [this](int i) { fav_station(loader_.list.items[i]); };
            y += grid(id(g, "grid"), x0, y, gs, &page_);
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Play")}, {"X", tr("Favorite")}, {"B", tr("Back")}});
    }

private:
    std::string title_;
    std::function<radio::List()> fn_;
    StationLoader loader_;
    Page page_;
};

class RadioScreen : public app::Screen {
public:
    RadioScreen() {
        country_ = store::get_str("radio_country", "US");
        std::string cc = country_;
        local_.load([cc] { return radio::by_country(cc, 40); });
        top_.load([] { return radio::top(40); });
        if (radio::has_taste()) mine_.load([] { return radio::for_you(); });
    }
    app::Section section() const override { return app::SEC_RADIO; }
    void on_enter() override { g_lists_changed = true; }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id("radio");
        page_.begin(id(g, "page"));
        float y = page_.y(52);
        text::draw(font::display, x0, y, tr("Radio"), t.text);
        Id top = id(g, "top");
        if (search_bar(id(top, "search"), Rect(x0 + 230, y + 4, W - x0 - 290, 56), "", tr("Search 40,000+ stations"), top, F_DEFAULT))
            prompt_text(tr("Search radio stations"), "", tr("Station name"), [](std::string q) {
                if (q.empty()) return;
                app::push(std::make_unique<StationGridScreen>("\xE2\x80\x9C" + q + "\xE2\x80\x9D", [q] { return radio::search(q); }));
            });
        y += 84;

        float cx = x0;
        auto& gs = radio::genres();
        for (size_t i = 0; i < gs.size(); i++) {
            const char* name = tr(gs[i].name);
            float w = text::measure(font::small_bold, name) + 58;
            if (chip(id(top, (int64_t)i), Rect(cx, y, w, 42), name, false, top, gs[i].icon)) {
                std::string tag = gs[i].tag;
                app::push(std::make_unique<StationGridScreen>(name, [tag] { return radio::by_tag(tag, 60); }));
            }
            cx += w + 12;
        }
        y += 66;
        if (chip(id(top, "add"), Rect(x0, y, text::measure(font::small_bold, tr("Add your own station")) + 58, 42), tr("Add your own station"), false, top,
                 ic::ADD))
            add_own_station();
        y += 66;
        if (focus_in_group(top)) page_.focus_range(0, y + page_.scroll());

        // Yours first: what was kept as a favorite (X on a station, or the heart while it plays), then what played lately.
        // Read from the store every half second (and at once after a change), not every frame: they are parsed from JSON.
        if (g_lists_changed.exchange(false) || ++tick_ % 30 == 0) {
            favs_ = radio::favorites();
            recent_ = radio::recent();
        }
        const auto& favs = favs_;
        if (!favs.empty()) {
            y += station_shelf(id(g, "favs"), x0, y, tr("Your favorites"), favs, false) + 10;
        } else {
            text::draw(font::title, x0, y, tr("Your favorites"), t.text);
            y += 44;
            text::draw_wrapped(font::body, Rect(x0, y, W - x0 - 80, 60),
                               tr("Press X on a station, or the heart while it plays, to keep it here for next time."), t.text2, 2);
            y += 76;
        }
        if (!recent_.empty()) y += station_shelf(id(g, "recent"), x0, y, tr("Recently played"), recent_, false) + 10;
        if (country_ == "GB") y += station_shelf(id(g, "bbclocal"), x0, y, tr("BBC local radio"), radio::bbc_local(), false) + 10;
        if (top_.loaded && top_.list.items.empty() && local_.loaded && local_.list.items.empty() && !top_.list.error.empty()) {
            if (empty_state_action(id(g, "retry"), Rect(x0, y, W - x0 - 60, 280), ic::WIFI_OFF, tr("Couldn't reach the radio directory"),
                                   top_.list.error.c_str())) {
                std::string cc = country_;
                local_.load([cc] { return radio::by_country(cc, 40); });
                top_.load([] { return radio::top(40); });
            }
            y += 330;
        } else {
            if (mine_.loading || !mine_.list.items.empty())
                y += station_shelf(id(g, "mine"), x0, y, tr("Picked for you"), mine_.list.items, !mine_.loaded) + 10;
            y += station_shelf(id(g, "local"), x0, y, util::fmt(tr("Popular in %s"), country_.c_str()).c_str(), local_.list.items, !local_.loaded) + 10;
            y += station_shelf(id(g, "top"), x0, y, tr("Top stations worldwide"), top_.list.items, !top_.loaded) + 10;
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Play")}, {"X", tr("Favorite")}});
    }

private:
    // A name, then the address of its stream: kept as a favorite and played.
    static void add_own_station() {
        prompt_text(tr("Name of the station"), "", tr("For example: My local radio"), [](std::string name) {
            prompt_text(tr("Address of the stream"), "http://", tr("It starts with http:// or https://"),
                        [name](std::string url) {
                            radio::Station st;
                            std::string error;
                            if (!radio::make_custom(name, url, st, error)) {
                                toast(error, ic::ERROR_OUTLINE);
                                return;
                            }
                            if (!radio::is_favorite(st)) radio::toggle_favorite(st);
                            toast(util::fmt(tr("Added %s to favorites"), st.name.c_str()), ic::FAVORITE);
                            play_station(st);
                        },
                        false, true);
        });
    }

    float station_shelf(Id sid, float x, float y, const char* title, const std::vector<radio::Station>& items, bool loading) {
        ShelfSpec s;
        s.title_str = title;
        s.count = (int)items.size();
        s.loading = loading;
        s.shape = CARD_SQUARE;
        s.item_w = 170;
        s.item = [&items](int i) { return station_card(items[i]); };
        s.on_click = [&items](int i) { play_station(items[i]); };
        s.on_x = [&items](int i) { fav_station(items[i]); };
        return shelf(sid, x, y, s, &page_);
    }

    std::string country_;
    std::vector<radio::Station> favs_, recent_;
    int tick_ = 0;
    StationLoader local_, top_, mine_;
    Page page_;
};

}  // namespace

std::unique_ptr<app::Screen> make_radio() { return std::make_unique<RadioScreen>(); }

void play_radio_station(const radio::Station& station) {
    if (!radio::has_source_choice(station)) {
        g_lists_changed = true;
        play_audio(radio::make_source(station));
        return;
    }
    show_menu(station.name, tr("Choose the station source"), {
        {tr("Play station recording"), ic::AUDIOTRACK, [station] {
            g_lists_changed = true;
            play_audio(radio::make_source(station, radio::StationSource::RECORDING));
        }, tr("A recording from the station's website. Playback ends when it finishes.")},
        {tr("Try live feed"), ic::RADIO, [station] {
            g_lists_changed = true;
            play_audio(radio::make_source(station, radio::StationSource::LIVE_FEED));
        }, ""}
    });
}

std::unique_ptr<app::Screen> make_radio_search(const std::string& q) {
    return std::make_unique<StationGridScreen>("\xE2\x80\x9C" + q + "\xE2\x80\x9D", [q] { return radio::search(q); });
}

}  // namespace screens
