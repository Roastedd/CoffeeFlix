// USB disks and sticks as folders in My Media: FAT12/16/32 and exFAT volumes, read only, read by the app itself
// (storage/) from the console's raw USB devices, then reachable everywhere as "usb<serial>0:/path" files.
//
// Why not the console's own file system for them: the Wii U only mounts drives it formatted itself (a format the PC
// can't read), so a PC-formatted stick is not a folder to anything but the system. Whether the console lets an app
// read the raw device is the one thing that can only be learned on the console; scan() says exactly what it was told.
#pragma once

#include <string>
#include <vector>

#include "storage/volumes.hpp"

namespace usbstorage {

struct Report {
    bool supported = false;
    bool opened_client = false;   // the console's file server could be reached at all
    bool refused = false;         // a raw device was there but the console would not open or read it
    bool any_device = false;      // at least one raw USB device opened
    std::vector<storage::VolumeInfo> volumes;  // the readable ones, as they are mounted now
    std::vector<std::string> notes;            // in plain words: what was found that can't be read, or why nothing was
    std::vector<std::string> log;              // the technical lines, one per step (also in the log file)
};

bool supported();
// Looks at the USB devices: opens each raw device, reads its partition table, mounts the FAT and exFAT volumes found
// and lets go of the ones that left. Blocks for a moment (a disk may be spinning up): call it from a worker thread.
// Safe to call again whenever.
// `quiet`: for the look that repeats while My Media is open (no log line for what is merely still the same).
Report scan(bool quiet = false);
// The report of the last scan(), without touching a device.
Report last();
// Whether the drive of a "usb<serial>0:/..." path is plugged in and mounted now (no look at the devices).
inline bool present(const std::string& path) {
    for (const storage::VolumeInfo& v : storage::volumes())
        if (v.device == storage::device_of(path) && v.present) return true;
    return false;
}
// Makes sure that drive is mounted, looking for the drives (blocking) when it is not: a recent file or a resume point on
// a stick that was plugged in after the app started. Any other path: true at once.
inline bool ensure(const std::string& path) {
    if (!storage::is_volume_path(path)) return true;
    if (present(path)) return true;
    scan();
    return present(path);
}

// Whether any volume is mounted and present now.
bool mounted();
// The app is closing: files and devices let go.
void close();

// Set at start-up when raw USB reads must not be tried (an emulator, which has no USB devices and may crash on the request).
inline bool& raw_disabled() {
    static bool off = false;
    return off;
}

// The DVD drive code leaves the raw devices that hold a mounted volume alone (see holds()).
using HoldsFn = bool (*)(const char* alias);
inline HoldsFn& holds_hook() {
    static HoldsFn fn = nullptr;
    return fn;
}
inline bool holds(const char* alias) { return holds_hook() && holds_hook()(alias); }

}  // namespace usbstorage
