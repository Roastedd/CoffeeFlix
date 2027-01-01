// "My Media": local files on the SD card (and network shares).
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <map>
#include <set>
#include <cmath>
#include <unordered_map>

#include "audio/mixer.hpp"
#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "gfx/anim.hpp"
#include "gfx/images.hpp"
#include "platform/platform.hpp"
#include "platform/usb_drive.hpp"
#include "platform/usb_storage.hpp"
#include "player/probe.hpp"
#include "player/thumbnailer.hpp"
#include "screens/media_actions.hpp"
#include "screens/screens.hpp"
#include "screens/surprise.hpp"
#include "screens/widgets.hpp"
#include "services/smb.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;
using namespace media;  // Entry, kinds, sorting and opening (shared with the SMB browser)

constexpr int IC_SORT = 0xe164, IC_NEW_FOLDER = 0xe2cc, IC_MOVE = 0xe9a1;  // Material Icons: sort, create_new_folder, drive_file_move

struct Listing {
    std::vector<Entry> entries;
    bool ok = false;
    std::string error;
};

Listing list_local(const std::string& dir, SortMode sort, const std::string& ui_language) {
    Listing out;
    DIR* d = opendir(dir.c_str());
    if (!d) {
        out.error = tr("Can't open this folder");
        return out;
    }
    std::vector<std::string> subtitles;  // for the videos, after
    while (dirent* de = readdir(d)) {
        std::string name = de->d_name;
        if (name.empty() || name[0] == '.') continue;
        Entry e;
        e.name = name;
        e.path = util::join_path(dir, name);
        struct stat st;
        if (link_stat(e.path, &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) {
            e.link = true;  // shown for what it points to, never changed
            if (stat(e.path.c_str(), &st) != 0) continue;
        }
        e.mtime = (int64_t)st.st_mtime;
        if (S_ISDIR(st.st_mode)) {
            e.kind = K_DIR;
        } else {
            e.kind = kind_of(name);
            e.size = (uint64_t)st.st_size;
            if (e.kind == K_OTHER) {  // hide subtitles, nfo, etc.
                if (is_subtitle_file(name)) subtitles.push_back(name);
                continue;
            }
        }
        out.entries.push_back(std::move(e));
    }
    closedir(d);
    for (Entry& e : out.entries) {
        if (e.kind != K_VIDEO) continue;
        e.subs = find_sidecars(dir, e.name, subtitles, ui_language);
        e.subs_listed = true;
    }
    sort_entries(out.entries, sort);
    out.ok = true;
    return out;
}

void ensure_default_folders() {
    std::string root = platform::media_root();
    for (const char* sub : {"Videos", "Music", "Photos", "Books"}) util::make_dirs(util::join_path(root, sub));
}

std::string received_folder() { return util::join_path(platform::media_root(), "Received"); }

// Files can be changed below the top of CoffeeFlix's folder, except in the app's own caches there
// (on the Wii U it is also the app's data folder).
bool editable_folder(const std::string& dir) {
    std::string root = platform::media_root();
    if (!inside(dir, root)) return false;
    std::string top = util::lower(util::split(dir.substr(root.size() + (root.back() == '/' ? 0 : 1)), '/').front());
    return top != "thumbs";
}

bool same_dir(std::string a, std::string b) {
    while (a.size() > 1 && a.back() == '/') a.pop_back();
    while (b.size() > 1 && b.back() == '/') b.pop_back();
    return a == b;
}

const char* sort_label(SortMode m) {
    switch (m) {
        case SORT_NEWEST: return tr("Newest first");
        case SORT_SIZE: return tr("Size");
        default: return tr("Name");
    }
}

std::string upper_ext(const std::string& name) {
    std::string ext = util::file_extension(name);
    for (char& c : ext) c = (char)toupper((unsigned char)c);
    return ext;
}

// Resume points are kept by path: they follow a renamed file, or the files in a renamed folder.
void move_resume_points(const std::string& from, const std::string& to, bool folder) {
    for (store::Resume r : store::resume_list(200)) {
        if (r.service != "local") continue;
        std::string id;
        if (r.id == from) id = to;
        else if (folder && util::starts_with(r.id, from + "/")) id = to + r.id.substr(from.size());
        else continue;
        store::resume_remove("local", r.id);
        if (!folder) r.title = display_name(util::file_name(to));
        r.id = id;
        store::resume_save(r);
    }
}

// --- what's in a file ------------------------------------------------------------------------

class InfoScreen : public app::Screen {
public:
    // The folder's files, for Play to go on the way it does from the folder.
    InfoScreen(std::vector<Entry> siblings, size_t index, const player::MediaInfo* known)
        : siblings_(std::move(siblings)), index_(index), e_(siblings_[index]) {
        if (known) {
            info_ = *known;
            have_ = true;
        } else if (e_.kind == K_VIDEO || e_.kind == K_AUDIO) {
            std::string path = e_.path;
            scope_.run<player::MediaInfo>([path] { return player::probe_media(path); },
                                          [this](player::MediaInfo m) {
                                              info_ = std::move(m);
                                              have_ = true;
                                          });
        }
    }

    app::Section section() const override { return app::SEC_MEDIA; }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        bool media = e_.kind == K_VIDEO || e_.kind == K_AUDIO;
        std::string image = e_.kind == K_VIDEO ? "thumb://" + e_.path : e_.kind == K_IMAGE ? e_.path : "";
        const float img_w = 400;  // the picture and Play, on the right
        float text_w = W - x0 - 60 - img_w - 40;

        float y = 64;
        y += text::draw_wrapped(font::headline, Rect(x0, y, text_w, 90), e_.name, t.text, 2) + 8;
        text::draw_fit(font::small, x0, y, text_w, util::parent_dir(e_.path), t.text3);
        y += 46;
        float button_y = 70;
        if (!image.empty()) {
            Rect ir(W - 60 - img_w, 70, img_w, img_w * 9 / 16);
            button_y = ir.y + ir.h + 24;
            const images::Image* img = images::get(image, 400, 0);
            if (img && img->ready) {
                gfx::fill_rrect(ir, 14, Color(20, 18, 24, 255));
                gfx::image_cover(img->tex, img->w, img->h, ir, 14, Color(255, 255, 255, (uint8_t)(255 * images::fade(img))));
            } else if (img && !img->failed) {
                skeleton(ir, 14);
            } else {
                gfx::fill_rrect(ir, 14, t.surface);
                text::icon(kind_icon(e_.kind), 64, ir.cx(), ir.cy(), t.text3);
            }
        }

        auto row = [&](const char* label, const std::string& value) {
            text::draw_fit(font::body, x0, y, 180, label, t.text3);
            text::draw_fit(font::body_bold, x0 + 190, y, text_w - 190, value, t.text);
            y += 40;
        };
        row(tr("Type"), upper_ext(e_.name));
        row(tr("Size"), util::format_bytes(e_.size));
        if (media && have_ && info_.ok) {
            if (info_.duration > 0) row(tr("Length"), util::format_duration(info_.duration));
            if (!info_.video_codec.empty()) row(tr("Video"), video_line());
            row(tr("Sound"), sound_line());
        }
        if (!e_.subs.empty()) {
            std::string labels;
            for (const Sidecar& s : e_.subs) labels += (labels.empty() ? "" : ", ") + s.label;
            row(tr("Subtitles"), labels);
        }
        if (media) verdict_box(x0, y + 16, text_w);

        bool plays = e_.kind == K_VIDEO || e_.kind == K_AUDIO;
        Id g = id("media_info");
        if (button(id(g, "open"), Rect(W - 60 - img_w, button_y, img_w, 52), plays ? tr("Play") : tr("Open"),
                   plays ? ic::PLAY : kind_icon(e_.kind), BTN_PRIMARY, g, F_DEFAULT))
            open_file(siblings_, index_, "local", util::file_exists, &scope_);
        hint_bar({{"A", plays ? tr("Play") : tr("Open")}, {"B", tr("Back")}});
    }

private:
    std::string video_line() const {
        const player::MediaInfo& m = info_;
        bool turned = m.rotation % 2 == 1;  // as it's shown: a phone video on its side is upright
        std::string s = player::codec_label(m.video_codec);
        if (m.width > 0) s += util::fmt(" \xC2\xB7 %d\xC3\x97%d", turned ? m.height : m.width, turned ? m.width : m.height);
        if (m.fps > 0) s += std::fabs(m.fps - std::round(m.fps)) < 0.01f ? util::fmt(" \xC2\xB7 %.0f fps", m.fps)
                                                                           : util::fmt(" \xC2\xB7 %.2f fps", m.fps);
        if (m.bit_depth > 8) s += util::fmt(" \xC2\xB7 %d-bit", m.bit_depth);
        if (m.hdr) s += " \xC2\xB7 HDR";
        return s;
    }

    std::string sound_line() const {
        const player::MediaInfo& m = info_;
        if (m.audio_tracks == 0) return tr("None");
        std::string s = player::codec_label(m.audio_codec);
        if (m.audio_tracks > 1) s += " \xC2\xB7 " + util::fmt(tr("%d tracks"), m.audio_tracks);
        if (!m.audio_supported) s += " \xC2\xB7 " + std::string(tr("not supported"));
        return s;
    }

    void verdict_box(float x, float y, float w) {
        const Theme& t = theme();
        std::string detail = have_ ? info_.reason : "";
        if (have_ && info_.verdict == player::Verdict::CONVERT && !info_.video_codec.empty())
            detail += std::string(detail.empty() ? "" : ". ") +
                      tr("Convert it to an 8-bit H.264 MP4 at 1080p or lower on your computer, then send it again.");
        Rect box(x, y, w, detail.empty() ? 88 : 150);
        gfx::fill_rrect(box, 18, t.surface);
        if (!have_) {
            spinner(box.x + 44, box.cy(), 16, t.accent, 4);
            text::draw(font::body, box.x + 84, box.cy() - 12, tr("Checking\xE2\x80\xA6"), t.text2);
            return;
        }
        player::Verdict v = info_.verdict;
        Color c = v == player::Verdict::READY ? t.good : v == player::Verdict::UNKNOWN ? t.text3 : t.warn;
        int icon = v == player::Verdict::READY     ? ic::CHECK_CIRCLE
                   : v == player::Verdict::LIMITED ? ic::INFO
                   : v == player::Verdict::CONVERT ? ic::WARNING
                                                   : ic::ERROR_OUTLINE;
        text::icon(icon, 36, box.x + 44, box.y + 44, c);
        text::draw(font::title, box.x + 84, box.y + 26, player::verdict_label(v), t.text);
        if (!detail.empty()) text::draw_wrapped(font::body, Rect(box.x + 84, box.y + 64, box.w - 110, 80), detail, t.text2, 3);
    }

    std::vector<Entry> siblings_;
    size_t index_;
    Entry e_;
    player::MediaInfo info_;
    bool have_ = false;
    tasks::Scope scope_;
};

// --- where to move a file or folder -----------------------------------------------------------------

// A page of folders to walk through: A opens one, "Move here" puts the file or folder in the one on show. Starts where the
// item is. A folder can't be moved into itself, and the app's own folders (like thumbs) aren't offered.
class MovePicker : public app::Screen {
public:
    MovePicker(Entry e, std::string start, std::function<void(const std::string&)> done)
        : e_(std::move(e)), done_(std::move(done)) {
        go(std::move(start));
    }

    app::Section section() const override { return app::SEC_MEDIA; }

    void frame() override {
        const Theme& t = theme();
        const float x0 = content_x(), w = std::min(W - x0 - 60.0f, 900.0f);
        const std::string root = platform::media_root();
        Id g = id("move_picker");
        page_.begin(id(g, "page"));
        float y = page_.y(48);
        text::draw(font::display, x0, y, tr("Move"), t.text);
        y += 70;
        text::draw_fit(font::body_bold, x0, y, w, display_name(e_.name), t.text);
        y += 36;
        {
            std::string shown = same_dir(dir_, root) ? std::string(tr("CoffeeFlix folder")) : dir_.substr(root.size() + (root.back() == '/' ? 0 : 1));
            text::draw_fit(font::body, x0, y, w, util::fmt(tr("To: %s"), shown.c_str()), t.text2);
        }
        y += 50;
        const bool same = same_dir(dir_, util::parent_dir(e_.path));
        if (same) {
            text::draw(font::small, x0, y + 14, tr("It is already in this folder"), t.text3);
        } else if (button(id(g, "here"), Rect(x0, y, 300, 52), tr("Move here"), IC_MOVE, BTN_PRIMARY, g, F_DEFAULT)) {
            auto done = done_;
            const std::string dest = dir_;
            app::pop();
            if (done) done(dest);
            return;
        }
        if (button(id(g, "newfolder"), Rect(x0 + 316, y, 260, 52), tr("New folder"), IC_NEW_FOLDER, BTN_NORMAL, g)) ask_new_folder();
        if (focus_pending_ && !loading_) {  // in a new folder: on "Move here", the thing most often wanted
            set_focus(id(g, same ? "newfolder" : "here"));
            focus_pending_ = false;
        }
        y += 74;
        if (!same_dir(dir_, root)) {
            const Id iid = id(g, "up");
            if (value_row(iid, Rect(x0, y, w, 60), tr("Up one level"), "", ic::ARROW_BACK, g, F_WRAP)) {
                go(util::parent_dir(dir_));
                return;
            }
            if (focused() == iid) page_.focus_range(y + page_.scroll() - 40, y + 60 + page_.scroll() + 20);
            y += 68;
        }
        if (loading_) {
            loading_indicator(x0 + 30, y + 40);
            y += 90;
        } else if (folders_.empty()) {
            text::draw(font::body, x0, y + 10, tr("No folders here"), t.text3);
            y += 60;
        }
        for (size_t i = 0; i < folders_.size(); i++) {
            const Id iid = id(g, (int64_t)i + 1);
            if (value_row(iid, Rect(x0, y, w, 60), folders_[i].c_str(), "", ic::FOLDER, g, F_WRAP)) {
                go(util::join_path(dir_, folders_[i]));
                return;
            }
            if (focused() == iid) page_.focus_range(y + page_.scroll() - 40, y + 60 + page_.scroll() + 20);
            y += 68;
        }
        page_.end(y + page_.scroll() + 40);
        hint_bar({{"A", tr("Select")}, {"B", tr("Cancel")}});
    }

private:
    void go(std::string dir) {
        dir_ = std::move(dir);
        loading_ = true;
        focus_pending_ = true;
        folders_.clear();
        const std::string root = platform::media_root(), moving = e_.kind == K_DIR ? e_.path : std::string(), at = dir_;
        const bool at_root = same_dir(dir_, root);
        scope_.run<std::vector<std::string>>(
            [at, at_root, moving, root] {
                std::vector<std::string> out;
                if (DIR* d = opendir(at.c_str())) {
                    while (dirent* de = readdir(d)) {
                        const std::string name = de->d_name;
                        if (name.empty() || name[0] == '.') continue;
                        const std::string path = util::join_path(at, name);
                        struct stat st;
                        if (link_stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;  // folders, and never a link
                        if (!moving.empty() && (same_dir(path, moving) || inside(path, moving))) continue;  // not into itself
                        if (at_root && !editable_folder(path)) continue;                                    // the app's own
                        out.push_back(name);
                    }
                    closedir(d);
                }
                std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return util::lower(a) < util::lower(b); });
                return out;
            },
            [this, at](std::vector<std::string> names) {
                if (at != dir_) return;  // another folder was opened meanwhile
                folders_ = std::move(names);
                loading_ = false;
            }, tasks::LOCAL);
    }

    void ask_new_folder() {
        prompt_text(tr("New folder"), "", tr("Folder name"), [this](std::string typed) {
            const std::string problem = name_problem(typed);
            if (!problem.empty()) return toast(problem, ic::ERROR_OUTLINE, theme().warn);
            const std::string root = platform::media_root(), parent = dir_;
            scope_.run<FileOp>([root, parent, typed] { return make_folder(root, parent, typed); },
                               [this](FileOp r) {
                                   if (!r.ok) return toast(r.error, ic::ERROR_OUTLINE, theme().warn);
                                   go(r.path);  // and into it: that is where it will be wanted
                               });
        });
    }

    Entry e_;
    std::function<void(const std::string&)> done_;
    std::string dir_;
    std::vector<std::string> folders_;
    bool loading_ = true, focus_pending_ = true;
    tasks::Scope scope_;
    Page page_;
};

// --- a folder --------------------------------------------------------------------------------------

// A folder of a USB drive as the drive's name and the path in it ("MOVIES/Action"), not "usb3A1F9C2B0:/Action".
std::string shown_path(const std::string& path) {
    if (!storage::is_volume_path(path)) return path;
    for (const storage::VolumeInfo& v : storage::volumes())
        if (v.device == storage::device_of(path))
            return (v.label.empty() ? std::string(tr("USB drive")) : v.label) + path.substr(13);
    return path;
}

class MediaScreen : public app::Screen {
public:
    explicit MediaScreen(std::string path = "", std::string title = "") : path_(std::move(path)), title_(std::move(title)) {
        root_ = path_.empty();
        dir_ = root_ ? platform::media_root() : path_;
        received_ = same_dir(dir_, received_folder());
        editable_ = editable_folder(dir_);
        sort_ = sort_from_key(store::get_str(sort_setting()), received_ ? SORT_NEWEST : SORT_NAME);
        reload();
    }

    app::Section section() const override { return app::SEC_MEDIA; }

    void on_enter() override {
        roots_.at = -1;
        reload();
    }

    void frame() override {
        const Theme& t = theme();
        float x0 = content_x();
        Id g = id(path_.empty() ? "media_root" : path_.c_str());
        Id grid_id = id(g, "grid");
        page_.begin(id(g, "page"));

        float y = page_.y(64);
        float title_right = W - 60;
        if (root_) {
            if (button(id(g, "receive"), Rect(W - 340, y + 18, 280, 48), tr("Receive files"), ic::FILE_UPLOAD, BTN_PRIMARY, g))
                app::push(make_receive_files());
            const float sw = measure_button(tr("Surprise me"), ic::SHUFFLE);
            const float sx = W - 340 - 16 - sw;
            if (button(id(g, "surprise"), Rect(sx, y + 18, sw, 48), tr("Surprise me"), ic::SHUFFLE, BTN_NORMAL, g)) surprise_menu();
            title_right = sx - 20;
        } else {
            // Header buttons, from the right.
            const char* sl = sort_label(sort_);
            float sw = measure_button(sl, IC_SORT);
            title_right -= sw;
            if (button(id(g, "sort"), Rect(title_right, y + 10, sw, 48), sl, IC_SORT, BTN_NORMAL, g)) choose_sort();
            if (editable_) {
                float nw = measure_button(tr("New folder"), IC_NEW_FOLDER);
                title_right -= nw + 14;
                if (button(id(g, "newfolder"), Rect(title_right, y + 10, nw, 48), tr("New folder"), IC_NEW_FOLDER, BTN_NORMAL, g))
                    ask_new_folder();
            }
            title_right -= 20;
        }
        text::draw_fit(font::display, x0, y, title_right - x0, root_ ? tr("My Media") : title_, t.text);
        y += 66;
        if (!root_) {
            text::draw_fit(font::small, x0, y, W - x0 - 60, shown_path(path_), t.text3);
            y += 40;
        } else {
            text::draw(font::body, x0, y, tr("Your videos, music and photos on the SD card and network."), t.text2);
            y += 50;
            y = draw_roots(x0, y, g);
            text::draw(font::title, x0, y, tr("CoffeeFlix folder"), t.text);
            const char* sl = sort_label(sort_);
            float sw = measure_button(sl, IC_SORT);
            if (button(id(g, "sort"), Rect(W - 60 - sw, y - 6, sw, 44), sl, IC_SORT, BTN_GHOST, g)) choose_sort();
            y += 50;
        }

        if (root_) watch_usb();
        if (restore_focus_ && !loading_) apply_focus(grid_id);
        int focused = -1;
        if (!loading_ && !listing_.ok) {
            empty_state(Rect(x0, y, W - x0 - 60, 260), ic::ERROR_OUTLINE, listing_.error.c_str(), "");
            y += 280;
        } else if (!loading_ && listing_.entries.empty()) {
            if (storage::is_volume_path(path_))
                empty_state(Rect(x0, y, W - x0 - 60, 260), ic::FOLDER, tr("Nothing to play here"), tr("This folder has no videos or music."));
            else
                empty_state(Rect(x0, y, W - x0 - 60, 260), ic::FOLDER, tr("Nothing here yet"),
                            tr("Use Receive files in My Media to send files over Wi-Fi."));
            y += 300;
        } else {
            GridSpec gs;
            gs.count = (int)listing_.entries.size();
            gs.cols = 4;
            gs.item_w = 252;
            gs.loading = loading_;
            gs.shape = CARD_WIDE;
            gs.item = [this](int i) { return card_for(listing_.entries[i]); };
            gs.on_click = [this](int i) { open((size_t)i); };
            gs.on_focus = [&focused](int i) { focused = i; };
            gs.on_x = [this](int i) {
                if (has_more(listing_.entries[i])) more((size_t)i);
            };
            y += grid(grid_id, x0, y, gs, &page_);
        }
        page_.end(y + page_.scroll());
        pump_probes();
        if (focused >= 0 && has_more(listing_.entries[focused]))
            hint_bar({{"A", tr("Open")}, {"X", tr("More")}, {"B", tr("Back")}});
        else if (focused >= 0) hint_bar({{"A", tr("Open")}, {"B", tr("Back")}});
        else hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
    }

private:
    // While My Media is open, a drive that is plugged in or pulled shows up on its own: a quiet look every few seconds.
    void watch_usb() {
        if (!usbstorage::supported() || usb_looking_) return;
        const double now = util::now_seconds();
        if (now - usb_last_look_ < 4.0) return;
        usb_last_look_ = now;
        usb_looking_ = true;
        usb_scope_.run<usbstorage::Report>([] { return usbstorage::scan(true); }, [this](usbstorage::Report r) {
            usb_looking_ = false;
            std::map<std::string, std::string> now_present;  // device -> what to call it
            for (const storage::VolumeInfo& v : r.volumes) {
                now_present[v.device] = v.label.empty() ? std::string(tr("USB drive")) : v.label;
                if (!usb_present_.count(v.device) && usb_known_)
                    ui::toast(util::fmt(tr("USB drive connected: %s"), (v.label.empty() ? std::string(tr("USB drive")) : v.label).c_str()), ic::USB);
            }
            if (usb_known_)
                for (const auto& [d, name] : usb_present_)
                    if (!now_present.count(d)) ui::toast(util::fmt(tr("USB drive removed: %s"), name.c_str()), ic::USB);
            usb_present_ = std::move(now_present);
            usb_known_ = true;
            if (!r.volumes.empty()) store::set_int("usb_used", 1);
        });
    }

    // What the cards at the top say. Not asked again for every frame: the volumes can take a look at the disk (not on the Wii U), and
    // each count reads its saved list through. Once a second.
    struct Roots {
        std::vector<platform::Volume> volumes;
        size_t shares = 0;
        double at = -1;
    };
    const Roots& roots() {
        const double now = util::now_seconds();
        if (roots_.at >= 0 && now - roots_.at < 1.0) return roots_;
        platform::Volume vols[8];
        const int n = platform::volumes(vols, 8);
        roots_.volumes.assign(vols, vols + n);
        roots_.shares = smb::saved_shares().size();
        roots_.at = now;
        return roots_;
    }

    float draw_roots(float x0, float y, Id g) {
        const Roots& known = roots();
        const std::vector<platform::Volume> v = known.volumes;
        const int n = (int)v.size();
        const size_t nshares = known.shares;
        ShelfSpec ss;
        const bool usb = usbstorage::supported();  // USB sticks and disks formatted on a PC
        const bool drive = usbdrive::supported();  // a USB DVD drive: last, where it can be
        ss.count = n + 3 + (usb ? 1 : 0) + (drive ? 1 : 0);
        ss.shape = CARD_WIDE;
        ss.item_w = 230;
        const bool usb_in = usb && usbstorage::mounted();
        std::vector<std::string> usb_names;  // what is plugged in: "MOVIES \xC2\xB7 465.7 GB"
        if (usb_in)
            for (const storage::VolumeInfo& vi : storage::volumes())
                if (vi.present) usb_names.push_back((vi.label.empty() ? std::string(tr("USB drive")) : vi.label) + " \xC2\xB7 " + util::format_bytes(vi.bytes));
        ss.item = [v, nshares, usb, usb_in, usb_names](int i) {
            CardInfo c;
            const int usb_at = (int)v.size() + 3;
            if (i < (int)v.size()) {
                c.title = v[i].label;
                c.icon = v[i].icon;
                c.subtitle = v[i].path;
            } else if (i == (int)v.size()) {
                c.title = tr("Network shares");
                c.icon = ic::LAN;
                c.subtitle = nshares == 0 ? tr("Add a PC or NAS") : util::fmt(tr("%zu saved"), nshares);
            } else if (i == (int)v.size()+1) {
                c.title = tr("Received files"); c.icon = ic::FOLDER; c.subtitle = tr("Sent from your devices");
            } else if (i == (int)v.size() + 2) {
                c.title = tr("Media servers");
                c.icon = ic::DNS;
                c.subtitle = tr("Found automatically (DLNA)");
            } else if (usb && i == usb_at) {
                c.title = tr("USB drives");
                c.icon = ic::USB;
                if (!usb_in) {
                    c.subtitle = tr("FAT32, exFAT and NTFS");
                } else if (usb_names.size() == 1) {
                    c.subtitle = usb_names[0];
                } else {
                    c.subtitle = util::fmt(tr("%d drives"), (int)usb_names.size());
                }
            } else {
                c.title = tr("DVD drive");
                c.icon = ic::ALBUM;
                c.subtitle = tr("A USB drive with a disc");
            }
            return c;
        };
        ss.on_click = [v, usb](int i) {
            if (i < (int)v.size()) app::push(make_media_folder(v[i].path, v[i].label));
            else if (i == (int)v.size()) app::push(smb_browser_screen());
            else if (i == (int)v.size() + 1) app::push(make_media_folder(received_folder(), tr("Received files")));
            else if (i == (int)v.size() + 2) app::push(dlna_servers_screen());
            else if (usb && i == (int)v.size() + 3) app::push(make_usb_storage());
            else app::push(make_usb_drive());
        };
        return y + shelf(id(g, "roots"), x0, y, ss, &page_) + 10;
    }

    const char* sort_setting() const { return received_ ? "media_sort_received" : "media_sort"; }

    CardInfo card_for(const Entry& e) const {
        CardInfo c = entry_card(e, "local");
        auto it = infos_.find(e.path);
        if (it == infos_.end()) return c;
        const player::MediaInfo& m = it->second;
        if (m.duration >= 1) c.subtitle += " \xC2\xB7 " + util::format_duration(m.duration);
        if (m.verdict == player::Verdict::CONVERT) {
            c.tag = player::verdict_label(m.verdict);
            c.tag_color = theme().warn;
        } else if (m.verdict == player::Verdict::LIMITED) {
            c.tag = player::verdict_label(m.verdict);
            c.tag_text = theme().warn;
        }
        return c;
    }

    void open(size_t i) {
        const Entry& e = listing_.entries[i];
        if (e.kind == K_DIR) app::push(std::make_unique<MediaScreen>(e.path, e.name));
        else open_file(listing_.entries, i, "local", util::file_exists, &ops_);
    }

    void open_path(const std::string& path) {
        for (size_t i = 0; i < listing_.entries.size(); i++)
            if (listing_.entries[i].path == path) return open(i);
    }

    // Files in CoffeeFlix's folders can be renamed and deleted; links and the top folders aren't.
    bool can_change(const Entry& e) const {
        return editable_ && !e.link && e.kind != K_OTHER && inside(e.path, platform::media_root());
    }

    // --- the X menu ----------------------------------------------------------------------------

    bool has_more(const Entry& e) const { return e.kind != K_DIR || can_change(e); }  // more than Open

    void more(size_t i) {
        const Entry e = listing_.entries[i];
        std::vector<MenuItem> items;
        bool plays = e.kind == K_VIDEO || e.kind == K_AUDIO;
        items.push_back({plays ? tr("Play") : tr("Open"), plays ? ic::PLAY : e.kind == K_DIR ? ic::FOLDER : kind_icon(e.kind),
                         [this, path = e.path] { open_path(path); }});
        if (e.kind != K_DIR) items.push_back({tr("Info"), ic::INFO, [this, path = e.path] { show_info(path); }});
        if (can_change(e)) {
            items.push_back({tr("Rename"), ic::EDIT, [this, e] { ask_rename(e); }});
            if (e.kind != K_DIR || inside(util::parent_dir(e.path), platform::media_root()))  // the top folders stay where they are
                items.push_back({tr("Move to…"), IC_MOVE, [this, e, i] { ask_move(e, i); }, tr("Pick another folder")});
            items.push_back({tr("Delete"), ic::DELETE, [this, e, i] { confirm_delete(e, i); }});
        }
        CardInfo c = card_for(e);
        show_menu(e.name, c.subtitle, std::move(items));
    }

    void show_info(const std::string& path) {
        for (size_t i = 0; i < listing_.entries.size(); i++) {
            if (listing_.entries[i].path != path) continue;
            auto it = infos_.find(path);
            return app::push(std::make_unique<InfoScreen>(listing_.entries, i, it == infos_.end() ? nullptr : &it->second));
        }
    }

    void choose_sort() {
        std::vector<MenuItem> items;
        for (SortMode m : {SORT_NAME, SORT_NEWEST, SORT_SIZE})
            items.push_back({sort_label(m), m == sort_ ? ic::RADIO_CHECKED : ic::RADIO_UNCHECKED, [this, m] { set_sort(m); }});
        show_menu(tr("Sort by"), received_ ? tr("Received files") : root_ ? tr("CoffeeFlix folder") : title_, std::move(items));
    }

    void set_sort(SortMode m) {
        if (m == sort_) return;
        sort_ = m;
        store::set_str(sort_setting(), sort_key(m));
        sort_entries(listing_.entries, m);
        forget_group(ui::id(ui::id(id(path_.empty() ? "media_root" : path_.c_str()), "grid"), "cells"));
    }

    void ask_rename(const Entry& e) {
        bool dir = e.kind == K_DIR;
        prompt_text(tr("Rename"), dir ? e.name : strip_ext(e.name), dir ? tr("Folder name") : tr("File name"),
                    [this, e](std::string typed) {
                        std::string problem = name_problem(renamed(e.name, typed, e.kind == K_DIR));
                        if (util::trim(typed).empty()) problem = tr("Enter a name");
                        if (!problem.empty()) return toast(problem, ic::ERROR_OUTLINE, theme().warn);
                        std::string root = platform::media_root();
                        ops_.run<FileOp>(
                            [root, e, typed] {
                                FileOp r = rename_entry(root, e, typed);
                                if (r.ok && r.path != e.path && e.kind == K_VIDEO) player::forget_thumbnail(e.path);
                                return r;
                            },
                            [this, e](FileOp r) {
                                if (!r.ok) return toast(r.error, ic::ERROR_OUTLINE, theme().warn);
                                if (r.path == e.path) return;
                                move_resume_points(e.path, r.path, e.kind == K_DIR);
                                focus_path_ = r.path;
                                reload();
                            });
                    });
    }

    // Moving: pick the folder, then one rename on the card.
    void ask_move(const Entry& e, size_t index) {
        app::push(std::make_unique<MovePicker>(e, dir_, [this, e, index](const std::string& dest) { move_to(e, index, dest); }));
    }

    void move_to(const Entry& e, size_t index, const std::string& dest) {
        const std::string root = platform::media_root();
        ops_.run<FileOp>(
            [root, e, dest] {
                FileOp r = move_entry(root, e, dest);
                if (r.ok && e.kind == K_VIDEO) player::forget_thumbnail(e.path);
                return r;
            },
            [this, e, index, dest](FileOp r) {
                if (!r.ok) return toast(r.error, ic::ERROR_OUTLINE, theme().warn);
                move_resume_points(e.path, r.path, e.kind == K_DIR);  // a resume point follows the file
                infos_.erase(e.path);
                const std::string root = platform::media_root();
                const std::string where = same_dir(dest, root) ? std::string(tr("the CoffeeFlix folder")) : util::file_name(dest);
                toast(util::fmt(tr("Moved %s to %s"), e.name.c_str(), where.c_str()), IC_MOVE);
                focus_index_ = (int)index;  // the next one takes its place in the grid
                reload();
            });
    }

    void confirm_delete(const Entry& e, size_t index) {
        if (e.kind == K_DIR) {
            // An empty folder goes at once. One with things in it asks first, with what is in it: nothing is deleted by accident.
            const std::string root = platform::media_root();
            ops_.run<FolderContents>([root, e] { return folder_contents(root, e.path); },
                                     [this, e, index](FolderContents c) {
                                         if (!c.ok || (c.files == 0 && c.folders == 0)) return remove_entry(e, index, false);  // says why it can't, if so
                                         std::string what = util::fmt(c.files == 1 ? tr("%d file") : tr("%d files"), c.files);
                                         if (c.folders > 0) what += " " + util::fmt(c.folders == 1 ? tr("in %d folder") : tr("in %d folders"), c.folders);
                                         what += " · " + util::format_bytes(c.bytes);
                                         show_menu(util::fmt(tr("Delete \"%s\" and everything in it?"), e.name.c_str()),
                                                   what,
                                                   {{tr("Cancel"), ic::CLOSE, [] {}},
                                                    {tr("Delete everything"), ic::DELETE, [this, e, index] { remove_entry(e, index, true); }, tr("It can't be brought back.")}});
                                     });
            return;
        }
        show_menu(util::fmt(tr("Delete \"%s\"?"), e.name.c_str()),
                  e.subs.empty() ? tr("It can't be brought back.") : tr("Its subtitle files are deleted too."),
                  {{tr("Cancel"), ic::CLOSE, [] {}}, {tr("Delete"), ic::DELETE, [this, e, index] { remove_entry(e, index, false); }}});
    }

    void remove_entry(const Entry& e, size_t index, bool tree) {
        std::string root = platform::media_root();
        ops_.run<FileOp>(
            [root, e, tree] {
                FileOp r = e.kind == K_DIR ? (tree ? delete_folder_tree(root, e.path) : delete_folder(root, e.path)) : delete_file(root, e);
                if (r.ok && e.kind == K_VIDEO) player::forget_thumbnail(e.path);
                for (const std::string& f : r.removed_files) player::forget_thumbnail(f);
                return r;
            },
            [this, e, index](FileOp r) {
                for (const std::string& f : r.removed_files) {  // what was inside: no resume points to nowhere
                    store::resume_remove("local", f);
                    infos_.erase(f);
                }
                if (!r.ok) {
                    if (!r.removed_files.empty()) reload();  // part of it may be gone
                    return toast(r.error, ic::ERROR_OUTLINE, theme().warn);
                }
                store::resume_remove("local", e.path);
                infos_.erase(e.path);
                toast(util::fmt(tr("Deleted %s"), e.name.c_str()), ic::DELETE);
                focus_index_ = (int)index;
                reload();
            });
    }

    void ask_new_folder() {
        prompt_text(tr("New folder"), "", tr("Folder name"), [this](std::string typed) {
            std::string problem = name_problem(typed);
            if (!problem.empty()) return toast(problem, ic::ERROR_OUTLINE, theme().warn);
            std::string root = platform::media_root(), dir = dir_;
            ops_.run<FileOp>([root, dir, typed] { return make_folder(root, dir, typed); },
                             [this](FileOp r) {
                                 if (!r.ok) return toast(r.error, ic::ERROR_OUTLINE, theme().warn);
                                 focus_path_ = r.path;
                                 reload();
                             });
        });
    }

    // After a change: the renamed or new item, else the one that took the deleted one's place.
    void apply_focus(Id grid_id) {
        restore_focus_ = false;
        int idx = -1;
        for (size_t i = 0; i < listing_.entries.size() && !focus_path_.empty(); i++)
            if (listing_.entries[i].path == focus_path_) idx = (int)i;
        if (idx < 0 && focus_index_ >= 0 && !listing_.entries.empty())
            idx = std::min(focus_index_, (int)listing_.entries.size() - 1);
        if (idx >= 0) set_focus(ui::id(ui::id(grid_id, "cells"), (int64_t)idx));
        else if (focus_index_ >= 0) reset_focus();
        focus_path_.clear();
        focus_index_ = -1;
    }

    // --- durations and verdicts, one file at a time ------------------------------------------------

    void queue_probes() {
        probe_scope_.reset();
        probing_ = false;
        probe_queue_.clear();
        probe_next_ = 0;
        for (const Entry& e : listing_.entries)
            if (e.kind == K_VIDEO) probe_queue_.push_back(e.path);
    }

    // Called while the folder is on screen: leaving it (a subfolder, the player) pauses the queue.
    void pump_probes() {
        if (probing_ || probe_next_ >= probe_queue_.size()) return;
        probing_ = true;
        size_t end = std::min(probe_queue_.size(), probe_next_ + 48);
        std::vector<std::string> batch(probe_queue_.begin() + probe_next_, probe_queue_.begin() + end);
        using Results = std::vector<std::pair<std::string, player::MediaInfo>>;
        probe_scope_.run<Results>(
            [batch] {
                // Those already known at once, else one file read.
                Results out;
                for (const std::string& path : batch) {
                    player::MediaInfo m;
                    if (player::probe_cached(path, m)) {
                        out.emplace_back(path, std::move(m));
                        continue;
                    }
                    if (out.empty()) out.emplace_back(path, player::probe_media(path));
                    break;
                }
                return out;
            },
            [this](Results results) {
                probing_ = false;
                probe_next_ += std::max<size_t>(1, results.size());
                for (auto& r : results) infos_[r.first] = std::move(r.second);
                if (probe_next_ >= probe_queue_.size())
                    tasks::submit(tasks::API, [] {
                        player::flush_probe_cache();
                        return std::function<void()>();
                    });
            });
    }

    std::string path_, title_, dir_;
    // "Surprise me": the kind of surprise, the search (on a worker, so the screen stays alive), and what it found.
    void surprise_menu() {
        struct Kind { const char* label; int icon; SurpriseScope scope; };
        std::vector<Kind> kinds = {{tr("Everything"), ic::SHUFFLE, SURPRISE_ALL},
                                   {tr("Videos"), ic::MOVIE, SURPRISE_VIDEOS},
                                   {tr("Music"), ic::LIBRARY_MUSIC, SURPRISE_MUSIC},
                                   {tr("Photos"), ic::IMAGE, SURPRISE_PHOTOS}};
        const int last = (int)store::get_int("surprise_scope", SURPRISE_ALL);  // the one chosen last comes first
        std::stable_sort(kinds.begin(), kinds.end(), [last](const Kind& a, const Kind& b) { return (a.scope == last) > (b.scope == last); });
        std::vector<MenuItem> items;
        for (const Kind& k : kinds) items.push_back({k.label, k.icon, [this, s = k.scope] { surprise_start(s); }, ""});
        show_menu(tr("Surprise me"), tr("What kind of surprise?"), std::move(items));
    }

    void surprise_start(SurpriseScope scope) {
        if (searching_) return;
        store::set_int("surprise_scope", scope);
        searching_ = true;
        ui::toast(tr("Looking for something\xE2\x80\xA6"), ic::SHUFFLE);
        audio::play(audio::SFX_SHUFFLE);
        SurpriseOptions o;
        o.roots.push_back(platform::media_root());  // the CoffeeFlix folder first, then the card
        platform::Volume vols[8];
        const int n = platform::volumes(vols, 8);
        for (int i = 0; i < n; i++)
            if (vols[i].path != platform::media_root()) o.roots.push_back(vols[i].path);
        for (const storage::VolumeInfo& usb : usbstorage::last().volumes) o.roots.push_back(usb.root);  // USB drives that are plugged in
        o.skip_top = default_skip_top();  // the console's own files and the app's caches are not media
        o.scope = scope;
        o.seed = (uint64_t)(util::now_seconds() * 1e6) ^ (uint64_t)util::unix_time() * 0x9E3779B97F4A7C15ull;
        o.avoid = recent_surprises();
        surprise_scope_.run<Surprise>([o] { return pick_surprise(o); }, [this, scope](Surprise p) {
            searching_ = false;
            surprise_present(p, scope);
        });
    }

    void surprise_present(const Surprise& p, SurpriseScope scope) {
        if (!p.ok) {
            ui::toast(tr("Nothing found. Try another kind."), ic::INFO);
            return;
        }
        remember_surprise(p.path);
        const std::string path = p.path;
        std::vector<MenuItem> items;
        items.push_back({tr("Open"), kind_icon(p.kind), [this, path] { surprise_open(path); }, ""});
        items.push_back({tr("Another one"), ic::SHUFFLE, [this, scope] { surprise_start(scope); }, ""});
        show_menu(display_name(util::file_name(path)), util::file_name(util::parent_dir(path)), std::move(items));
    }

    void surprise_open(const std::string& path) {
        surprise_scope_.run<SurpriseFolder>([path] { return surprise_folder(path); }, [this](SurpriseFolder f) {
            if (app::top() == this) open_file(f.files, f.index, "local", util::file_exists, &surprise_scope_);
        });
    }

    bool searching_ = false;
    tasks::Scope surprise_scope_;
    tasks::Scope usb_scope_;
    bool usb_looking_ = false, usb_known_ = false;
    double usb_last_look_ = 0;
    std::map<std::string, std::string> usb_present_;
    bool root_ = false, received_ = false, editable_ = false;
    bool folders_made_ = false;
    Roots roots_;
    bool loading_ = true;
    SortMode sort_ = SORT_NAME;
    Listing listing_;
    tasks::Scope scope_, ops_, probe_scope_;
    Page page_;

    std::unordered_map<std::string, player::MediaInfo> infos_;  // by path
    std::vector<std::string> probe_queue_;
    size_t probe_next_ = 0;
    bool probing_ = false;

    bool restore_focus_ = false;
    std::string focus_path_;
    int focus_index_ = -1;

    void reload() {
        std::string dir = dir_;
        SortMode sort = sort_;
        std::string lang = i18n::current().code;
        loading_ = listing_.entries.empty();
        scope_.reset();
        // The folders that are always there are made first, once a visit (not again after one has been deleted here).
        const bool defaults = root_ && !folders_made_, received = received_ && !folders_made_;
        scope_.run<Listing>([dir, sort, lang, defaults, received] {
                                if (defaults) ensure_default_folders();
                                if (received) util::make_dirs(dir);
                                return list_local(dir, sort, lang);
                            },
                            [this](Listing l) {
                                listing_ = std::move(l);
                                folders_made_ = true;
                                loading_ = false;
                                if (!focus_path_.empty() || focus_index_ >= 0) restore_focus_ = true;
                                queue_probes();
                            }, tasks::LOCAL);
    }
};

}  // namespace

std::unique_ptr<app::Screen> make_media() { return std::make_unique<MediaScreen>(); }
std::unique_ptr<app::Screen> make_media_folder(const std::string& path, const std::string& title) {
    return std::make_unique<MediaScreen>(path, title);
}

}  // namespace screens
