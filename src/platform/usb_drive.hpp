// A USB DVD (or CD / Blu-ray) drive, talked to directly: SCSI commands over USB mass storage (bulk-only transport),
// as WiiMC does on the Wii. On the Wii U through the system's USB host stack (nsysuhs); elsewhere there is no drive,
// except a disc image named by COFFEEFLIX_FAKE_DRIVE (desktop tests read it as if it were a drive).
//
// Everything here blocks on the drive (a disc spinning up takes seconds): call it from worker threads. One drive at a
// time; the calls are serialised.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace usbdrive {

constexpr int SECTOR = 2048;

// Whether this build can look for a drive at all.
bool supported();
// Looks for a drive and its disc, from scratch. Every step goes to the log ([USB]) and to `step` (for the screen).
// True when a drive answered with a disc that can be read. Only a device that says it is an optical drive (by its
// kind or its name) is taken from the system: USB disks and sticks are the console's and stay untouched. `choose`:
// the user picked number `choose` of the devices that don't say what they are (unsure_devices()), -1 for none.
bool probe(const std::function<void(const std::string&)>& step, int choose = -1);
// After a probe that found no drive: the storage devices that may be it (a drive with a card reader built in shows
// as two), by name.
std::vector<std::string> unsure_devices();
// A quick look for a data disc in a drive (for the Home screen): no new acquisition or permission changes;
// bounded ISO header reads using existing access. `available` false: ordinary access cannot be opened (or no stand-in).
// `disc`: a readable data disc
// (a DVD or a data CD) is in; `name`: its volume name ("INDIANA_JONES").
struct Peek {
    bool available = false, disc = false;
    std::string name;
};
Peek peek();
// After probe(): the drive's name ("HL-DT-ST DVDRAM GP65NB60"), the disc's sectors (0: no disc).
std::string name();
int64_t disc_sectors();
// Reads `count` sectors at `lba` into `out` (count * SECTOR bytes). False when the drive failed (logged).
bool read(uint32_t lba, uint32_t count, void* out);
// Known physical extents of the selected DVD title. Each range has a bounded
// key-selection anchor; unrelated metadata and other titles are excluded.
// Normal non-authenticating backends ignore these hints. Empty clears them.
struct TitleRange { uint32_t first_lba = 0, sectors = 0, title_lba = 0; };
void set_title_ranges(const std::vector<TitleRange>& ranges);
// Why the last read() failed. PROTECTED means the platform reported a protection-related
// refusal (for example "write protected"); it does not establish that the disc uses CSS.
// NOT_READY: no disc/spin-up/open tray; MEDIA: damaged or unreadable data; OTHER: transport/error.
enum ReadError { READ_OK = 0, READ_PROTECTED, READ_NOT_READY, READ_MEDIA, READ_OTHER };
ReadError last_error();
// Whether the tray can be opened from here (the console's own driver holds the drive when it can't: its button does it).
bool can_eject();
// Opens the tray (and forgets the disc).
bool eject();
// Lets the drive go (the app is closing or the drive screen is left with nothing playing).
void close();

}  // namespace usbdrive
