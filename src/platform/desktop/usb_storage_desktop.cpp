// Desktop: no USB access of its own. For the tests and the screens, COFFEEFLIX_FAKE_USB=<disk image> mounts a disk image
// through the same reader the console uses, and COFFEEFLIX_FAKE_USB_DIR=<folder> says where its files appear in My Media
// (the desktop has no "usb<serial>0:" device names, so the folder stands in for the volume's root).
#include <cstdlib>
#include <mutex>

#include "platform/usb_storage.hpp"

namespace usbstorage {

namespace {
std::mutex g_mutex;
Report g_last;
std::vector<std::shared_ptr<storage::Disk>> g_disks;

const char* image() {
    const char* p = getenv("COFFEEFLIX_FAKE_USB");
    return p && *p ? p : nullptr;
}
}  // namespace

#ifdef COFFEEFLIX_NO_USB
bool supported() { return false; }
#else
bool supported() { return image() != nullptr; }
#endif
bool mounted() { return !last().volumes.empty(); }
Report last() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_last;
}

Report scan(bool) {
    Report rep;
    rep.supported = supported();
    rep.opened_client = true;
    if (const char* path = image()) {
        std::lock_guard<std::mutex> lk(g_mutex);
        {  // looked at afresh each time, as on the console
            if (auto dev = storage::open_image(path, getenv("COFFEEFLIX_FAKE_USB_4K") ? 4096 : 512)) {
                auto disk = std::make_shared<storage::Disk>(dev);
                std::vector<std::string> log;
                auto parts = storage::scan_disk(disk, &log);
                rep.log = log;
                rep.any_device = true;
                for (auto& p : parts) {
                    if (p.fs) {
                        if (!p.note.empty()) rep.notes.push_back(p.note);
                        storage::mount_volume(disk, std::move(p.fs), p.offset);
                    } else if (!p.note.empty()) {
                        rep.notes.push_back(p.note);
                    }
                }
                g_disks.assign(1, disk);
            } else {
                rep.notes.push_back("No USB drive found. Plug one in and look again.");
            }
        }
        const char* dir = getenv("COFFEEFLIX_FAKE_USB_DIR");
        for (storage::VolumeInfo v : storage::volumes()) {
            if (!v.present) continue;
            if (dir && *dir) v.root = dir;
            rep.volumes.push_back(v);
        }
    }
    std::lock_guard<std::mutex> lk(g_mutex);
    g_last = rep;
    return rep;
}

void close() {
    std::lock_guard<std::mutex> lk(g_mutex);
    storage::drop_all();
    g_disks.clear();
}

}  // namespace usbstorage
