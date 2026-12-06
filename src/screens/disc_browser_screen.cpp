// The files on the disc in the USB drive (a data CD or DVD: a collection of videos and music): folders, and the videos and songs
// in them, opened the way My Media opens them.
#include <algorithm>
#include <unordered_set>

#include "core/i18n.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "player/dvd.hpp"
#include "screens/media_actions.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;
using namespace media;

struct Listing {
    std::vector<Entry> entries;  // folders, videos and songs
    bool ok = false;
    std::string error;
};

Listing list_disc(const std::string& dir) {
    Listing out;
    std::vector<player::DiscEntry> items;
    if (!player::disc_list(player::DVD_DRIVE_PATH, dir, items, out.error)) return out;
    for (const player::DiscEntry& d : items) {
        Entry e;
        e.name = d.name;
        e.path = std::string(player::DVD_DRIVE_PATH) + (dir == "/" ? "" : dir) + "/" + d.name;
        e.size = d.size > 0 ? (uint64_t)d.size : 0;
        e.kind = d.dir ? K_DIR : kind_of(d.name);
        if (e.kind != K_DIR && e.kind != K_VIDEO && e.kind != K_AUDIO) continue;  // pictures, books and the rest are not read from a disc
        e.subs_listed = true;  // none: they are not looked for by name on a disc
        out.entries.push_back(std::move(e));
    }
    sort_entries(out.entries);
    out.ok = true;
    return out;
}

class DiscFolder : public app::Screen {
public:
    DiscFolder(std::string dir, std::string title, std::string service)
        : dir_(std::move(dir)), title_(std::move(title)), service_(std::move(service)) {}

    app::Section section() const override { return app::SEC_MEDIA; }

    void on_enter() override { reload(); }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id(("disc" + dir_).c_str());
        page_.begin(id(g, "page"));
        float y = page_.y(64);
        text::draw_fit(font::display, x0, y, W - x0 - 60, title_, t.text);
        y += 66;
        text::draw_fit(font::small, x0, y, W - x0 - 60, dir_, t.text3);
        y += 40;
        const bool failed = !loading_ && !listing_.ok;
        if (failed) {
            empty_state(Rect(x0, y, W - x0 - 60, 260), ic::ERROR_OUTLINE, listing_.error.c_str(), "");
            y += 280;
            float bw = measure_button(tr("Try again"), ic::REFRESH);
            if (button(id(g, "retry"), Rect(x0 + (W - x0 - 60 - bw) * 0.5f, y, bw, 56), tr("Try again"), ic::REFRESH)) reload();
            y += 80;
        } else if (!loading_ && listing_.entries.empty()) {
            empty_state(Rect(x0, y, W - x0 - 60, 260), ic::FOLDER, tr("Nothing to play here"),
                        tr("This folder has no videos or music."));
            y += 300;
        } else {
            GridSpec gs;
            gs.count = (int)listing_.entries.size();
            gs.cols = 4;
            gs.item_w = 252;
            gs.loading = loading_;
            gs.shape = CARD_WIDE;
            gs.item = [this](int i) {
                CardInfo c = entry_card(listing_.entries[i], service_.c_str());
                c.image.clear();  // no frame from a disc: it would be a read of the disc for each
                return c;
            };
            gs.on_click = [this](int i) { open((size_t)i); };
            y += grid(id(g, "grid"), x0, y, gs, &page_);
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", failed ? tr("Try again") : tr("Open")}, {"B", tr("Back")}});
    }

private:
    void open(size_t i) {
        const Entry& e = listing_.entries[i];
        if (e.kind == K_DIR) {
            const std::string inner = (dir_ == "/" ? "" : dir_) + "/" + e.name;
            app::push(std::make_unique<DiscFolder>(inner, e.name, service_));
            return;
        }
        open_file(listing_.entries, i, service_.c_str(), [](const std::string&) { return false; });
    }

    void reload() {
        std::string dir = dir_;
        loading_ = listing_.entries.empty();
        scope_.reset();
        scope_.run<Listing>([dir] { return list_disc(dir); }, [this](Listing l) {
            listing_ = std::move(l);
            loading_ = false;
        });
    }

    std::string dir_, title_, service_;
    bool loading_ = true;
    Listing listing_;
    tasks::Scope scope_;
    Page page_;
};

}  // namespace

std::unique_ptr<app::Screen> make_disc_browser(const std::string& dir, const std::string& title, const std::string& service) {
    return std::make_unique<DiscFolder>(dir, title, service);
}

}  // namespace screens
