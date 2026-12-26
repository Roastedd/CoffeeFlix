// My Media > DVD drive: a USB DVD drive plugged into the console. It looks for the drive and its disc as it opens
// (what it finds, step by step, shows below, and goes to the log), and plays the disc like a disc image: the film,
// or a choice of titles.
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "app/app.hpp"
#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "gfx/text.hpp"
#include "platform/usb_drive.hpp"
#include "player/dvd.hpp"
#include "player/player.hpp"
#include "screens/media_actions.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;

struct Found {
    bool ready = false;     // a DVD-Video that can be played
    bool browse = false;    // files on the disc that can be looked at
    bool is_protected = false;  // a commercial disc that scrambles its film
    std::string volume, error;
    std::vector<std::string> unsure;
    std::vector<player::DiscTitle> titles;
};

class UsbDriveScreen : public app::Screen {
public:
    explicit UsbDriveScreen(bool look_now) {
        if (look_now) look();
    }

    app::Section section() const override { return app::SEC_MEDIA; }

    void frame() override {
        const Theme& t = theme();
        const float x0 = content_x(), w = 760;
        const Id g = id("usbdrive");
        float y = 52;
        text::draw(font::display, x0, y, tr("DVD drive"), t.text);
        y += 78;

        std::vector<std::string> steps;
        {
            std::lock_guard<std::mutex> lk(steps_->m);
            steps = steps_->lines;
        }
        const char* status = looking_ ? tr("Looking for the drive\xE2\x80\xA6")
                             : found_.ready ? tr("Ready to play")
                             : found_.is_protected ? tr("Copy-protected disc")
                             : found_.browse ? tr("Disc with files")
                             : !looked_    ? tr("Plug in the drive")
                                            : tr("No disc to play");
        text::draw(font::title, x0, y, status, found_.ready || found_.browse ? t.accent : t.text2);
        y += 52;
        if (found_.ready || found_.browse || found_.is_protected) {
            const std::string what = disc_display_name(found_.volume);
            text::draw(font::body_bold, x0, y, what.empty() ? tr("DVD") : what, t.text);
            y += 40;
            if (found_.is_protected) {
                text::draw_wrapped(font::body, Rect(x0, y, w, 60), found_.error, t.warn, 2);
                y += 60;
                text::draw_wrapped(font::body, Rect(x0, y, w, 60), tr("Your own copy of a disc, as an image (.iso) or a VIDEO_TS folder on a USB stick or SD card, plays from Media."), t.text2, 2);
                y += 70;
            }
        } else if (!looking_ && !found_.error.empty()) {
            text::draw_wrapped(font::body, Rect(x0, y, w, 60), found_.error, t.warn, 2);
            y += 60;
            if (!found_.titles.empty()) {
                text::draw_wrapped(font::body, Rect(x0, y, w, 60), tr("Your own copy of a disc, as an image (.iso) or a VIDEO_TS folder on a USB stick or SD card, plays from Media."), t.text2, 2);
                y += 70;
            }
        } else if (!looked_) {
            text::draw_wrapped(font::body, Rect(x0, y, w, 120),
                               tr("Your USB disks and sticks can stay plugged in: only a device that says it is a DVD drive is used. "
                                  "A drive without its own power may need a Y cable. Discs with copy protection can't be played."),
                               t.text2, 4);
            y += 120;
        }

        float bx = x0;
        if (found_.ready && !looking_) {
            if (button(id(g, "play"), Rect(bx, y, 220, 60), tr("Play disc"), ic::PLAY, BTN_PRIMARY, g, F_DEFAULT)) play();
            bx += 236;
        }
        if (found_.browse && !looking_ && !found_.is_protected) {
            if (button(id(g, "browse"), Rect(bx, y, 250, 60), tr("Browse files"), ic::FOLDER, found_.ready ? BTN_NORMAL : BTN_PRIMARY, g,
                       found_.ready ? 0 : F_DEFAULT))
                app::push(make_disc_browser("/", disc_display_name(found_.volume), "disc:" + found_.volume));
            bx += 266;
        }
        if (!looking_) {
            if (button(id(g, "again"), Rect(bx, y, 300, 60), looked_ ? tr("Look again") : tr("Look for the drive"), ic::REFRESH,
                       looked_ ? BTN_NORMAL : BTN_PRIMARY, g, found_.ready || found_.browse ? 0 : F_DEFAULT))
                look();
            bx += 316;
            if (!found_.ready && !found_.browse && !found_.is_protected) {  // one button for each device that doesn't say what it is
                for (size_t i = 0; i < unsure_.size() && i < 3; i++) {
                    if (button(id(id(g, "unsure"), (int64_t)i), Rect(bx, y, 440, 60), util::fmt(tr("It's my DVD drive: %s"), unsure_[i].c_str()).c_str(),
                               ic::USB, BTN_NORMAL, g))
                        look((int)i);
                    y += 72;
                }
            }
            if ((found_.ready || found_.browse || found_.is_protected) && usbdrive::can_eject() &&
                button(id(g, "eject"), Rect(bx, y, 220, 60), tr("Open the tray"), ic::LOGOUT, BTN_NORMAL, g))
                eject();
        }
        y += 84;

        // What it found, step by step (the same as the log's [USB] lines).
        text::draw(font::small_bold, x0, y, tr("What the drive said"), t.text3);
        y += 30;
        const size_t first = steps.size() > 14 ? steps.size() - 14 : 0;
        for (size_t i = first; i < steps.size(); i++) {
            text::draw_fit(font::small, x0, y, w + 300, steps[i], t.text2);
            y += 26;
        }
        hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
    }

private:
    // Lines the worker adds while the screen draws them.
    struct Steps {
        std::mutex m;
        std::vector<std::string> lines;
    };

    // `choose`: the user said that one of the devices that don't say what they are is the drive.
    void look(int choose = -1) {
        looking_ = true;
        looked_ = true;
        unsure_.clear();
        found_ = Found();
        {
            std::lock_guard<std::mutex> lk(steps_->m);
            steps_->lines.clear();
        }
        std::shared_ptr<Steps> steps = steps_;
        scope_.run<Found>(
            [steps, choose] {
                Found f;
                auto step = [steps](const std::string& line) {
                    std::lock_guard<std::mutex> lk(steps->m);
                    steps->lines.push_back(line);
                };
                if (!usbdrive::probe(step, choose)) {
                    f.unsure = usbdrive::unsure_devices();
                    f.error = !f.unsure.empty() ? tr("A USB device doesn't say whether it is a DVD drive. If it is, choose it below.")
                                                : tr("Plug the drive into the console, put a DVD or a data disc in, and look again. Music CDs can't be played.");
                    return f;
                }
                f.volume = player::dvd_volume_name(player::DVD_DRIVE_PATH);
                f.titles = player::dvd_titles(player::DVD_DRIVE_PATH, f.error);
                std::vector<player::DiscEntry> top;
                std::string ignore;
                f.browse = player::disc_list(player::DVD_DRIVE_PATH, "/", top, ignore) && !top.empty();
                if (!f.titles.empty()) {
                    step(util::fmt(tr("%d titles on the disc"), (int)f.titles.size()));
                    step(tr("Checking the film..."));
                    const auto status = player::dvd_film_status(player::DVD_DRIVE_PATH);
                    f.is_protected = status == player::DiscFilmStatus::SCRAMBLED;
                    f.ready = status == player::DiscFilmStatus::READABLE;
                    if (f.is_protected) {
                        f.error = tr("This disc is copy-protected, so CoffeeFlix cannot play it.");
                    } else if (status == player::DiscFilmStatus::READ_REFUSED) {
                        f.error = tr("The drive refused the movie data. Copy protection is possible, but has not been confirmed.");
                        f.browse = false;
                    } else if (!f.ready) {
                        f.error = tr("The movie data could not be read. Check the disc and drive, then try again.");
                        f.browse = false;
                    }
                    if (!f.error.empty()) step(f.error);
                } else {
                    f.error = f.browse ? std::string() : f.error;
                    step(f.browse ? tr("A disc with files, no DVD-Video") : f.error);
                }
                return f;
            },
            [this](Found f) {
                looking_ = false;
                unsure_ = f.unsure;
                found_ = std::move(f);
                if (found_.ready || found_.browse) reset_focus();  // to Play disc, or Browse files
            });
    }

    void play() {
        player::Source s;
        s.url = player::DVD_DRIVE_PATH;
        s.title = disc_display_name(found_.volume);
        if (s.title.empty()) s.title = tr("DVD");
        s.subtitle = usbdrive::name();
        s.service = "local";
        // A drive plays many discs: each keeps its own place, by its name and size.
        s.id = std::string(player::DVD_DRIVE_PATH) + found_.volume + ":" + std::to_string(usbdrive::disc_sectors());
        s.start = store::resume_position("local", s.id);
        media::play_disc(s, found_.titles);
    }

    void eject() {
        scope_.run<bool>([] { return usbdrive::eject(); }, [this](bool) {
            found_ = Found();
            found_.error = tr("Put a disc in, close the tray and look again.");
        });
    }

    bool looking_ = false, looked_ = false;
    std::vector<std::string> unsure_;  // the storage devices that may be the drive
    Found found_;
    std::shared_ptr<Steps> steps_ = std::make_shared<Steps>();
    tasks::Scope scope_;
};

}  // namespace

// "ZOOLANDER_WS" -> "Zoolander Ws": a disc's name as a title.
std::string disc_display_name(const std::string& volume) {
    if (volume.size() <= 4) return volume;  // "DVD", "CD": as it is
    std::string out;
    bool start = true;
    for (char c : volume) {
        if (c == '_' || c == ' ') {
            if (!out.empty() && out.back() != ' ') out += ' ';
            start = true;
            continue;
        }
        out += start ? (char)toupper((unsigned char)c) : (char)tolower((unsigned char)c);
        start = false;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::unique_ptr<app::Screen> make_usb_drive(bool look_now) { return std::make_unique<UsbDriveScreen>(look_now); }

}  // namespace screens

