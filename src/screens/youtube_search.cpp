// YouTube search: the page you land on (recent searches you can run again or forget, and what you might like to look for), and
// the results with YouTube's own filters (sort, upload date, length, live) and the searches YouTube suggests next to this one.
#include <algorithm>
#include <set>

#include "audio/mixer.hpp"
#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "screens/youtube_common.hpp"
#include "services/yt_recs.hpp"
#include "ui/ui.hpp"

namespace screens {
namespace yt {

namespace {

using namespace ui;

void run_search(const std::string& q) {
    const std::string t = util::trim(q);
    if (t.empty()) return;
    store::add_recent_search("youtube", t);
    yt_recs::on_search(t);
    app::push(make_search_results(t));
}

// --- the page you land on -------------------------------------------------------------------

class SearchPage : public app::Screen {
public:
    app::Section section() const override { return app::SEC_YOUTUBE; }

    void frame() override {
        const Theme& t = theme();
        const float x0 = content_x();
        const Id g = id("ytsearch");
        page_.begin(id(g, "page"));
        float y = page_.y(52);
        text::draw(font::headline, x0, y, tr("Search YouTube"), t.text);
        y += 74;
        Id top = id(g, "top");
        if (search_bar(id(top, "bar"), Rect(x0, y, W - x0 - 60, 58), "", tr("What do you want to watch?"), top, F_DEFAULT)) ask();
        if (focus_in_group(top)) page_.focus_range(0, y + 70 + page_.scroll());
        y += 86;

        const auto recent = store::recent_searches("youtube");
        const float colw = (W - x0 - 60 - 40) * 0.6f;
        float ly = y;
        if (!recent.empty()) {
            text::draw(font::title, x0, ly, tr("Recent searches"), t.text);
            if (button(id(top, "clear"), Rect(x0 + colw - 190, ly - 6, 190, 44), tr("Clear all"), ic::DELETE, BTN_GHOST, top)) {
                // The ideas on the right are learned from searches: forget those too, or they stay after "Clear all".
                yt_recs::forget_searches(recent, true);
                store::clear_recent_searches("youtube");
                toast(tr("Search history cleared"), ic::DELETE);
                reset_focus();
                return;
            }
            ly += 56;
            const Id rg = id(g, "recent");
            std::string forget;
            for (size_t i = 0; i < recent.size(); i++) {
                const Rect r(x0, ly, colw, 58);
                const Id iid = id(rg, (int64_t)i);
                const bool visible = r.y < H + 40 && r.b() > -40;
                bool clicked = false;
                if (visible) {
                    const Item it = focusable(iid, r, rg, i == 0 ? 0 : 0);
                    gfx::fill_rrect(r, 14, Color(255, 255, 255, (uint8_t)(14 + 30 * it.f)));
                    focus_ring(r, 14, it.f);
                    text::icon(ic::HISTORY, 24, r.x + 32, r.cy(), gfx::lerp(t.text3, t.text2, it.f));
                    text::draw_fit(font::body, r.x + 66, r.cy() - text::line_height(font::body) * 0.5f, r.w - 66 - 70, recent[i],
                                   gfx::lerp(t.text2, t.text, 0.4f + 0.6f * it.f));
                    if (it.f > 0.1f) text::icon(ic::CLOSE, 20, r.r() - 32, r.cy(), Color(255, 255, 255, (uint8_t)(150 * it.f)));
                    clicked = it.clicked;
                    if (it.focused) {
                        page_.focus_range(r.y + page_.scroll() - 20, r.b() + page_.scroll() + 20);
                        if (input().pressed_(BTN_Y) || input().pressed_(BTN_X)) {
                            input().eat(BTN_Y);
                            input().eat(BTN_X);
                            forget = recent[i];
                        }
                    }
                } else {
                    clicked = focusable(iid, r, rg).clicked;
                }
                if (clicked) {
                    run_search(recent[i]);
                    break;
                }
                ly += 64;
            }
            if (!forget.empty()) {
                store::remove_recent_search("youtube", forget);
                yt_recs::forget_searches({forget}, false);
                audio::play(audio::SFX_BACK, 0.6f);
            }
        } else {
            text::icon(ic::HISTORY, 54, x0 + colw * 0.5f, ly + 70, t.text3);
            text::draw_wrapped(font::body, Rect(x0, ly + 110, colw, 90), tr("Your searches show up here, so you can run them again."),
                               t.text2, 3, text::CENTER);
            ly += 220;
        }

        // On the right: what you might like to look for.
        const float rx = x0 + colw + 40, rw = W - 60 - rx;
        float ry = y;
        text::draw(font::title, rx, ry, tr("Try searching for"), t.text);
        ry += 56;
        std::vector<std::string> ideas = suggestions();
        const Id sg = id(g, "ideas");
        float cx = rx;
        for (size_t i = 0; i < ideas.size(); i++) {
            const float w = std::min(text::measure(font::small_bold, ideas[i]) + 62, rw);
            if (cx + w > rx + rw + 1) {
                cx = rx;
                ry += 54;
            }
            if (chip(id(sg, (int64_t)i), Rect(cx, ry, w, 42), ideas[i].c_str(), false, sg, ic::SEARCH)) {
                run_search(ideas[i]);
                return;
            }
            cx += w + 12;
        }
        ry += 60;
        if (focus_in_group(sg)) page_.focus_range(0, ry + page_.scroll());

        page_.end(std::max(ly, ry) + page_.scroll());
        hint_bar({{"A", tr("Search")}, {"Y", tr("Forget")}, {"B", tr("Back")}});
    }

private:
    // The words that matter to this viewer (from what was watched and searched), else the topics of the page.
    std::vector<std::string> suggestions() {
        std::vector<std::string> out;
        const yt_recs::Profile p = yt_recs::profile();
        std::set<std::string> seen;
        for (const std::string& q : store::recent_searches("youtube")) seen.insert(util::lower(q));
        for (std::string w : p.interests) {
            if (out.size() >= 8) break;
            if (!w.empty() && w[0] >= 'a' && w[0] <= 'z') w[0] = (char)(w[0] - 'a' + 'A');
            if (seen.insert(util::lower(w)).second) out.push_back(w);
        }
        if (out.size() < 6)
            for (const youtube::Topic& tp : youtube::topics()) {
                if (out.size() >= 8) break;
                if (seen.insert(util::lower(tp.query)).second) out.push_back(tp.query);
            }
        return out;
    }

    void ask() {
        prompt_text(tr("Search YouTube"), "", tr("Search YouTube"), [](std::string q) { run_search(q); });
    }

    Page page_;
};

// --- the results ----------------------------------------------------------------------------

const char* sort_name(youtube::SortBy s) {
    switch (s) {
        case youtube::SortBy::DATE: return tr("Upload date");
        case youtube::SortBy::VIEWS: return tr("View count");
        case youtube::SortBy::RATING: return tr("Rating");
        default: return tr("Relevance");
    }
}
const char* date_name(youtube::UploadDate d) {
    switch (d) {
        case youtube::UploadDate::HOUR: return tr("Last hour");
        case youtube::UploadDate::TODAY: return tr("Today");
        case youtube::UploadDate::WEEK: return tr("This week");
        case youtube::UploadDate::MONTH: return tr("This month");
        case youtube::UploadDate::YEAR: return tr("This year");
        default: return tr("Any time");
    }
}
const char* length_name(youtube::Length l) {
    switch (l) {
        case youtube::Length::SHORT: return tr("Under 4 minutes");
        case youtube::Length::MEDIUM: return tr("4 to 20 minutes");
        case youtube::Length::LONG: return tr("Over 20 minutes");
        default: return tr("Any length");
    }
}

class SearchResults : public app::Screen {
public:
    explicit SearchResults(std::string query) : query_(std::move(query)) { start(); }
    app::Section section() const override { return app::SEC_YOUTUBE; }

    void frame() override {
        const Theme& t = theme();
        const float x0 = content_x();
        const Id g = id(id("ytresults"), query_);
        page_.begin(id(g, "page"));
        float y = page_.y(52);
        const Id top = id(g, "top");
        const float fw = measure_button(filters_.any() ? tr("Filters on") : tr("Filters"), ic::TUNE);
        text::draw_fit(font::headline, x0, y, W - x0 - 60 - fw - 20, query_, t.text);
        if (button(id(top, "filters"), Rect(W - 60 - fw, y + 2, fw, 48), filters_.any() ? tr("Filters on") : tr("Filters"), ic::TUNE,
                   filters_.any() ? BTN_PRIMARY : BTN_NORMAL, top))
            filters_menu();
        y += 70;

        // What is switched on, one tap to take it off.
        if (filters_.any()) {
            float cx = x0;
            auto tag = [&](const char* key, const std::string& label, std::function<void()> off) {
                const float w = text::measure(font::small_bold, label) + 62;
                if (chip(id(top, key), Rect(cx, y, w, 40), label.c_str(), true, top, ic::CLOSE)) off();
                cx += w + 10;
            };
            if (filters_.sort != youtube::SortBy::RELEVANCE) tag("f_sort", sort_name(filters_.sort), [this] { filters_.sort = youtube::SortBy::RELEVANCE; apply(); });
            if (filters_.date != youtube::UploadDate::ANY) tag("f_date", date_name(filters_.date), [this] { filters_.date = youtube::UploadDate::ANY; apply(); });
            if (filters_.length != youtube::Length::ANY) tag("f_len", length_name(filters_.length), [this] { filters_.length = youtube::Length::ANY; apply(); });
            if (filters_.live) tag("f_live", tr("Live now"), [this] { filters_.live = false; apply(); });
            y += 54;
        }

        // The searches YouTube suggests next to this one.
        if (!related_.empty()) {
            float cx = x0;
            const Id rg = id(g, "related");
            bool shown = false;
            for (size_t i = 0; i < related_.size(); i++) {
                const float w = std::min(text::measure(font::small_bold, related_[i]) + 58, W - x0 - 60);
                if (cx + w > W - 50) break;  // one row: the best few
                if (chip(id(rg, (int64_t)i), Rect(cx, y, w, 40), related_[i].c_str(), false, rg, ic::SEARCH)) {
                    again(related_[i]);
                    return;
                }
                cx += w + 10;
                shown = true;
            }
            if (shown) y += 54;
        }
        if (focus_in_group(top)) page_.focus_range(0, y + page_.scroll());

        if (!channels_.empty() && !filters_.any()) {
            ShelfSpec s;
            s.title = tr("Channels");
            s.count = (int)channels_.size();
            s.shape = CARD_CIRCLE;
            s.item_w = 130;
            s.item = [this](int i) {
                CardInfo c;
                c.title = channels_[i].name;
                c.subtitle = channels_[i].subscribers;
                c.image = channels_[i].avatar;
                c.icon = ic::PERSON;
                return c;
            };
            s.on_click = [this](int i) { app::push(make_channel(channels_[i].id, channels_[i].name, channels_[i].avatar)); };
            y += shelf(id(g, "channels"), x0, y, s, &page_) + 12;
            text::draw(font::title, x0, y, tr("Videos"), t.text);
            y += 52;
        }

        if (feed_.loaded && feed_.res.items.empty()) {
            if (feed_.res.error.empty()) {
                empty_state(Rect(x0, y, W - x0 - 60, 280), ic::SEARCH, tr("No videos found"),
                            filters_.any() ? tr("Try turning a filter off.") : tr("Try a different search."));
            } else if (empty_state_action(id(g, "retry"), Rect(x0, y, W - x0 - 60, 280), ic::WIFI_OFF, tr("Couldn't reach YouTube"),
                                          feed_.res.error.c_str())) {
                feed_.reload();
            }
            y += 330;
        } else {
            GridSpec gs;
            gs.count = (int)feed_.res.items.size();
            gs.cols = 3;
            gs.item_w = 336;
            gs.gap_x = 26;
            gs.loading = feed_.loading;
            gs.item = [this](int i) { return video_card(feed_.res.items[i]); };
            gs.on_click = [this](int i) { play(feed_.res.items[i]); };
            gs.on_focus = [this](int i) { set_backdrop(youtube::thumbnail_hq(feed_.res.items[i].id)); };
            gs.on_x = [this](int i) {
                MenuOptions o;
                const std::string vid = feed_.res.items[i].id;
                o.removed = [this, vid] { feed_.remove(vid); };
                video_menu(feed_.res.items[i], o);
            };
            gs.on_reach_end = [this] { feed_.more(); };
            y += grid(id(g, "grid"), x0, y, gs, &page_);
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Play")}, {"X", tr("More")}, {"B", tr("Back")}});
    }

private:
    void start() {
        feed_.scope.reset();
        feed_.res = youtube::Results();
        feed_.loading = feed_.loaded = feed_.stale = false;
        feed_.fetch = [q = query_, params = youtube::search_params(filters_)](const std::string& c) {
            return youtube::search(q, params, c);
        };
        feed_.load();
        related_.clear();
        scope_.reset();
        scope_.run<std::vector<std::string>>([q = query_] { return youtube::autocomplete(q); }, [this](std::vector<std::string> r) {
            related_ = std::move(r);
        });
        channels_.clear();
        if (!filters_.any()) {
            scope_.run<youtube::ChannelResults>([q = query_] { return youtube::search_channels(q); }, [this](youtube::ChannelResults r) {
                channels_ = std::move(r.items);
                if (channels_.size() > 12) channels_.resize(12);
            });
        }
    }

    void apply() {  // the filters changed: the same words, asked again
        start();
        reset_focus();
    }

    void again(const std::string& q) {  // another search from the suggestions, here, so Back still goes to the page before
        query_ = q;
        store::add_recent_search("youtube", q);
        yt_recs::on_search(q);
        filters_ = youtube::SearchFilters();
        start();
        reset_focus();
    }

    // One list to pick from; the current choice is marked. Picking applies it and goes back to the filters.
    template <typename E>
    void choose(const char* title, std::vector<std::pair<E, const char*>> options, E current, std::function<void(E)> set) {
        std::vector<MenuItem> items;
        for (auto& [value, name] : options)
            items.push_back({name, value == current ? ic::RADIO_CHECKED : ic::RADIO_UNCHECKED, [this, value, set] {
                                 set(value);
                                 apply();
                             }});
        show_menu(title, query_, std::move(items));
    }

    void filters_menu() {
        std::vector<MenuItem> items;
        items.push_back({tr("Sort by"), ic::LIST, [this] {
            choose<youtube::SortBy>(tr("Sort by"),
                {{youtube::SortBy::RELEVANCE, tr("Relevance")}, {youtube::SortBy::DATE, tr("Upload date")},
                 {youtube::SortBy::VIEWS, tr("View count")}, {youtube::SortBy::RATING, tr("Rating")}},
                filters_.sort, [this](youtube::SortBy v) { filters_.sort = v; });
        }, sort_name(filters_.sort)});
        items.push_back({tr("Upload date"), ic::SCHEDULE, [this] {
            choose<youtube::UploadDate>(tr("Upload date"),
                {{youtube::UploadDate::ANY, tr("Any time")}, {youtube::UploadDate::HOUR, tr("Last hour")},
                 {youtube::UploadDate::TODAY, tr("Today")}, {youtube::UploadDate::WEEK, tr("This week")},
                 {youtube::UploadDate::MONTH, tr("This month")}, {youtube::UploadDate::YEAR, tr("This year")}},
                filters_.date, [this](youtube::UploadDate v) { filters_.date = v; });
        }, date_name(filters_.date)});
        items.push_back({tr("Length"), ic::SPEED, [this] {
            choose<youtube::Length>(tr("Length"),
                {{youtube::Length::ANY, tr("Any length")}, {youtube::Length::SHORT, tr("Under 4 minutes")},
                 {youtube::Length::MEDIUM, tr("4 to 20 minutes")}, {youtube::Length::LONG, tr("Over 20 minutes")}},
                filters_.length, [this](youtube::Length v) { filters_.length = v; });
        }, length_name(filters_.length)});
        items.push_back({tr("Live now"), filters_.live ? ic::RADIO_CHECKED : ic::RADIO_UNCHECKED, [this] {
            filters_.live = !filters_.live;
            apply();
        }});
        if (filters_.any())
            items.push_back({tr("Clear filters"), ic::CLOSE, [this] {
                filters_ = youtube::SearchFilters();
                apply();
            }});
        show_menu(tr("Filters"), query_, std::move(items));
    }

    std::string query_;
    youtube::SearchFilters filters_;
    Feed feed_;
    std::vector<std::string> related_;
    std::vector<youtube::Channel> channels_;
    tasks::Scope scope_;
    Page page_;
};

}  // namespace

std::unique_ptr<app::Screen> make_search_page() { return std::make_unique<SearchPage>(); }
std::unique_ptr<app::Screen> make_search_results(const std::string& query) { return std::make_unique<SearchResults>(query); }

}  // namespace yt

std::unique_ptr<app::Screen> make_youtube_search(const std::string& q) { return yt::make_search_results(q); }

}  // namespace screens
