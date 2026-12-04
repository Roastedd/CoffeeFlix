// My Media > USB drives: sticks and disks formatted on a PC (FAT32, exFAT) that are plugged into the console. The app reads
// them itself; each one shows as a folder you open like the SD card. It looks for the drives as it opens (and when you ask),
// says what it found, and, because only the console can tell whether an app may read a USB device, lists exactly what the
// console answered below (the same lines go to the log under [USB]).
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
#include "platform/usb_storage.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;

// The reader and the platform code write their findings in English; these are shown in the language of the app.
const char* const NOTES[] = {
    N_("This drive is encrypted with BitLocker."),
    N_("This is a Linux (ext) drive. FAT32, exFAT and NTFS drives work."),
    N_("This partition is empty."),
    N_("This drive's format isn't recognised. FAT32, exFAT and NTFS drives work."),
    N_("The start of this partition could not be read."),
    N_("The drive could not be read."),
    N_("The disk's partition table can't be read."),
    N_("This drive has no partitions."),
    N_("A USB device was found but the console would not let the app read it."),
    N_("A USB drive was found, but it has nothing the app can read. FAT32, exFAT and NTFS drives work."),
    N_("The console did not let the app read the USB device."),
    N_("No USB drive found. Plug one in and look again."),
    N_("The console's file server could not be reached, so USB drives can't be read."),
    N_("This drive's file system is damaged or not supported."),
    N_("Windows did not close this drive cleanly, so the newest files may be missing."),
};

std::string note_text(const std::string& note) {
    for (const char* known : NOTES)
        if (note == known) return tr(known);
    return note;
}

std::string size_text(uint64_t bytes) { return util::format_bytes(bytes); }

class UsbStorageScreen : public app::Screen {
public:
    UsbStorageScreen() { look(); }

    app::Section section() const override { return app::SEC_MEDIA; }

    void frame() override {
        const Theme& t = theme();
        const float x0 = content_x(), w = W - x0 - 60;
        const Id g = id("usbstorage");
        page_.begin(id(g, "page"));
        float y = page_.y(64);
        text::draw_fit(font::display, x0, y, w, tr("USB drives"), t.text);
        y += 66;
        const bool have = !report_.volumes.empty();
        const char* status = looking_ ? tr("Looking for USB drives\xE2\x80\xA6")
                             : have   ? tr("Choose a drive")
                                      : tr("No readable drive");
        text::draw(font::body, x0, y, status, have ? t.accent : t.text2);
        y += 62;

        if (have) {
            ShelfSpec ss;
            ss.count = (int)report_.volumes.size();
            ss.shape = CARD_WIDE;
            ss.item_w = 300;
            ss.first_default = true;
            ss.placeholder_default = false;
            const auto vols = report_.volumes;
            ss.item = [vols](int i) {
                CardInfo c;
                c.title = vols[i].label.empty() ? std::string(tr("USB drive")) : vols[i].label;
                c.icon = ic::USB;
                c.subtitle = vols[i].type + " \xC2\xB7 " + size_text(vols[i].bytes);
                return c;
            };
            ss.on_click = [vols](int i) {
                app::push(make_media_folder(vols[i].root, vols[i].label.empty() ? std::string(tr("USB drive")) : vols[i].label));
            };
            y += shelf(id(g, "drives"), x0, y, ss, &page_) + 10;
        }
        if (!looking_) {
            for (const std::string& n : report_.notes) {
                y += text::draw_wrapped(font::body, Rect(x0, y, std::min(w, 900.0f), 60), note_text(n), t.text2, 2) + 12;
            }
            if (!have && report_.notes.empty()) {
                text::draw_wrapped(font::body, Rect(x0, y, std::min(w, 900.0f), 60), tr("Plug in a USB drive and look again."), t.text2, 2);
                y += 70;
            }
            if (!have && report_.notes.empty())
                y += text::draw_wrapped(font::small, Rect(x0, y, std::min(w, 900.0f), 80),
                                        tr("Videos and music are played straight from the drive and nothing is written to it. "
                                           "FAT32, exFAT and NTFS drives work."),
                                        t.text3, 3) + 12;
            if (!have)
                y += text::draw_wrapped(font::small, Rect(x0, y, std::min(w, 900.0f), 60),
                                        tr("A hard drive that needs its own power supply may not work from the console's USB port: use a powered USB hub."),
                                        t.text3, 2) + 24;
            y += have ? 8 : 12;
            if (have) {
                y += text::draw_wrapped(font::small, Rect(x0, y, std::min(w, 900.0f), 60),
                                        tr("Nothing is ever written to a drive, so you can unplug it whenever nothing is playing."), t.text3, 2) + 20;
            }
            const float bw = measure_button(tr("Look again"), ic::REFRESH);
            if (button(id(g, "again"), Rect(x0, y, bw, 56), tr("Look again"), ic::REFRESH, have ? BTN_NORMAL : BTN_PRIMARY, g,
                       have ? 0 : F_DEFAULT))
                look();
            y += 84;
        }

        // What the console said, step by step (the same as the log's [USB] lines).
        if (!report_.log.empty() && !looking_) {
            text::draw(font::small_bold, x0, y, tr("What the console said"), t.text3);
            y += 30;
            const size_t first = report_.log.size() > 16 ? report_.log.size() - 16 : 0;
            for (size_t i = first; i < report_.log.size(); i++) {
                text::draw_fit(font::small, x0, y, w, report_.log[i], t.text3);
                y += 26;
            }
        }
        page_.end(y + page_.scroll());
        hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
    }

private:
    void look() {
        looking_ = true;
        scope_.run<usbstorage::Report>([] { return usbstorage::scan(); }, [this](usbstorage::Report r) {
            report_ = std::move(r);
            looking_ = false;
            if (!report_.volumes.empty()) store::set_int("usb_used", 1);  // looked for again when the app starts
            reset_focus();
        });
    }

    bool looking_ = false;
    usbstorage::Report report_ = usbstorage::last();
    tasks::Scope scope_;
    Page page_;
};

}  // namespace

std::unique_ptr<app::Screen> make_usb_storage() { return std::make_unique<UsbStorageScreen>(); }

}  // namespace screens
