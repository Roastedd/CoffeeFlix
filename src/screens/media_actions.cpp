#include "screens/media_actions.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>

#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/thumb_pack.hpp"
#include "core/util.hpp"
#include "player/dvd.hpp"
#include "player/player.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "services/smb.hpp"
#include "ui/ui.hpp"

namespace screens::media {

int kind_icon(Kind k) {
    switch (k) {
        case K_DIR: return ic::FOLDER;
        case K_VIDEO: return ic::MOVIE;
        case K_AUDIO: return ic::MUSIC;
        case K_IMAGE: return ic::PHOTO;
        case K_BOOK: return ic::BOOK;
        default: return ic::DESCRIPTION;
    }
}

namespace {

// "1:32:10 · 18 chapters"
std::string title_detail(const player::DiscTitle& t) {
    std::string d = util::format_duration(t.seconds);
    if (t.chapters > 1) d += " \xC2\xB7 " + util::fmt(tr("%d chapters"), t.chapters);
    return d;
}

}  // namespace

const std::string& FolderArt::of(const std::string& song) {
    const std::string folder = util::parent_dir(song);
    auto it = known_.find(folder);
    if (it != known_.end()) return it->second;
    std::string found;
    for (const char* art : {"cover.jpg", "folder.jpg", "cover.png", "Folder.jpg", "Cover.jpg"}) {
        const std::string p = util::join_path(folder, art);
        if (exists_(p)) {
            found = p;
            break;
        }
    }
    return known_.emplace(folder, std::move(found)).first->second;
}

namespace {

// The disc whose titles are being read now, and for whom. Main thread only.
struct DiscLook {
    unsigned number = 0;
    bool reading = false;
    const app::Screen* screen = nullptr;
    bool scoped = false;
    std::weak_ptr<std::atomic<bool>> alive;  // the scope of the screen that asked

    // The screen that asked is still there and on top. (A screen's address alone could be a new one's.)
    bool wanted() const {
        if (app::top() != screen) return false;
        if (!scoped) return true;
        const auto a = alive.lock();
        return a && a->load();
    }
} g_look;

}  // namespace

void play_disc(const player::Source& base, const tasks::Scope* scope) {
    ui::toast(tr("Looking at the disc\xE2\x80\xA6"), ic::ALBUM);
    if (g_look.reading && g_look.wanted()) return;  // pressed again while it looks
    g_look.reading = true;
    g_look.screen = app::top();
    g_look.scoped = scope != nullptr;
    if (scope) g_look.alive = scope->token();
    const unsigned number = ++g_look.number;
    tasks::submit(tasks::API, [base, number]() -> std::function<void()> {
        std::string error;
        auto titles = std::make_shared<std::vector<player::DiscTitle>>(player::dvd_titles(base.url, error));
        return [base, number, titles] {
            if (number != g_look.number) return;  // another disc was opened since, from another screen
            g_look.reading = false;
            if (g_look.wanted()) play_disc(base, std::move(*titles));
        };
    });
}

void play_disc(const player::Source& base, std::vector<player::DiscTitle> listed) {
    std::vector<player::DiscTitle> titles;
    for (const player::DiscTitle& t : listed)
        if (t.seconds >= 60) titles.push_back(t);  // menus, logos and trailers of seconds left out
    if (titles.size() < 2) {
        play_video(base);
        return;
    }
    // Each title remembers its own place; the film keeps the disc's own (as before there was a choice).
    auto source_of = [base](const player::DiscTitle& t) {
        player::Source s = base;
        if (!t.film) {
            s.disc_title = t.number;
            s.id = base.id + "#title" + std::to_string(t.number);
            s.title = base.title + " \xC2\xB7 " + util::fmt(tr("Title %d"), t.number);
            s.start = store::resume_position(base.service, s.id);
        }
        return s;
    };
    std::vector<MenuItem> items;
    for (const player::DiscTitle& t : titles)
        if (t.film) items.push_back({tr("Play the film"), ic::MOVIE, [s = source_of(t)] { play_video(s); }, title_detail(t)});
    {
        std::vector<player::Source> all;
        for (const player::DiscTitle& t : titles) all.push_back(source_of(t));
        items.push_back({tr("Play all, one after another"), ic::PLAYLIST_PLAY,
                         [all] { play_video_queue(all, 0); },
                         util::fmt(tr("%d titles"), (int)all.size())});
    }
    for (const player::DiscTitle& t : titles)
        if (!t.film)
            items.push_back({util::fmt(tr("Title %d"), t.number), ic::VIDEO_LIBRARY, [s = source_of(t)] { play_video(s); },
                             title_detail(t)});
    show_menu(base.title, tr("Choose what to play"), std::move(items));
}

CardInfo entry_card(const Entry& e, const char* service) {
    CardInfo c;
    c.title = e.kind == K_DIR ? e.name : display_name(e.name);
    c.icon = kind_icon(e.kind);
    const bool pictures = thumb_pack::enabled();  // Settings > Show thumbnails
    if (e.kind == K_IMAGE && pictures) {
        c.image = e.path;
        c.image_w = 360;
    } else if (e.kind == K_VIDEO && !smb::is_url(e.path) && pictures) {
        c.image = "thumb://" + e.path;  // a frame from the video (local files only)
        c.image_w = 320;
    }
    if (e.kind == K_DIR) {
        c.subtitle = tr("Folder");
    } else {
        std::string ext = util::file_extension(e.name);
        for (auto& ch : ext) ch = (char)toupper((unsigned char)ch);
        c.subtitle = ext + " \xC2\xB7 " + util::format_bytes(e.size);
    }
    if (e.kind == K_VIDEO && store::resume_position(service, e.path) > 0) c.badge = tr("Resume");
    return c;
}

void open_file(const std::vector<Entry>& siblings, size_t index, const char* service,
               const std::function<bool(const std::string&)>& exists, const tasks::Scope* scope) {
    const Entry& e = siblings[index];
    switch (e.kind) {
        case K_VIDEO: {
            player::Source s;
            s.url = e.path;
            s.title = display_name(e.name);
            s.subtitle = util::file_name(util::parent_dir(e.path));
            s.service = service;
            s.id = e.path;
            s.start = store::resume_position(service, e.path);
            std::vector<Sidecar> subs = e.subs;
            if (!e.subs_listed) {
                // Network shares: the usual names, looked up one by one.
                std::string base = strip_ext(e.name);
                for (const char* ext : {".srt", ".vtt", ".ass", ".ssa", ".en.srt"}) {
                    Sidecar sc;
                    std::string path = util::parent_dir(e.path) + "/" + base + ext;
                    if (!exists(path) || !match_sidecar(e.name, base + ext, sc)) continue;
                    sc.path = path;
                    subs.push_back(std::move(sc));
                }
                order_sidecars(subs, i18n::current().code);
            }
            for (const Sidecar& sc : subs) s.external_subs.push_back({sc.label, sc.path});
            if (player::dvd_is_disc_path(e.path) && !smb::is_url(e.path)) play_disc(s, scope);  // a DVD: which title
            else play_video(s);
            break;
        }
        case K_AUDIO: {
            std::vector<player::Source> q;
            FolderArt art(exists);
            int idx = 0;
            for (const Entry& o : siblings) {
                if (o.kind != K_AUDIO) continue;
                if (o.path == e.path) idx = (int)q.size();
                player::Source s;
                s.url = o.path;
                s.service = service;
                s.id = o.path;
                if (util::starts_with(o.path, player::DVD_DRIVE_PATH)) s.title = strip_ext(o.name);  // a song on a disc: its file name
                s.remember_position = false;
                // Folder art (cover.jpg / folder.jpg) if there is no embedded cover.
                s.artwork = art.of(o.path);
                q.push_back(std::move(s));
            }
            play_audio_queue(std::move(q), idx);
            break;
        }
        case K_IMAGE: {
            std::vector<std::string> paths;
            int idx = 0;
            for (const Entry& o : siblings) {
                if (o.kind != K_IMAGE) continue;
                if (o.path == e.path) idx = (int)paths.size();
                paths.push_back(o.path);
            }
            app::push(make_photo_viewer(std::move(paths), idx));
            break;
        }
        case K_BOOK:
            // The reader opens documents from the SD card only.
            if (smb::is_url(e.path)) ui::toast(tr("Copy books to the SD card to read them"), ic::BOOK);
            else app::push(make_reader(e.path));
            break;
        default: break;
    }
}

}  // namespace screens::media
