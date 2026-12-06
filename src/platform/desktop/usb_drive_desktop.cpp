// Desktop: no USB drive access. COFFEEFLIX_FAKE_DRIVE=<disc image> stands in for a drive with that disc, so the
// disc reader, the drive screen and playback from a drive can be tried without a console.
#include "platform/usb_drive.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "logger/logger.hpp"

namespace usbdrive {
// Normal builds do not decrypt optical media; selected-title hints are optional.
void set_title_ranges(const std::vector<TitleRange>&) {}


namespace {
std::mutex g_m;
FILE* g_f = nullptr;
ReadError g_last_error = READ_OK;
int64_t g_sectors = 0;
}  // namespace

#ifdef COFFEEFLIX_NO_USB
bool supported() { return false; }
#else
bool supported() { return getenv("COFFEEFLIX_FAKE_DRIVE") != nullptr; }
#endif

bool probe(const std::function<void(const std::string&)>& step, int) {
    std::lock_guard<std::mutex> lk(g_m);
    if (g_f) fclose(g_f);
    g_f = nullptr;
    g_sectors = 0;
    const char* path = getenv("COFFEEFLIX_FAKE_DRIVE");
    if (!path) {
        step("No USB drive access on this computer.");
        return false;
    }
    g_f = fopen(path, "rb");
    if (!g_f) {
        step("The stand-in disc image could not be opened.");
        return false;
    }
    fseeko(g_f, 0, SEEK_END);
    g_sectors = ftello(g_f) / SECTOR;
    step("Stand-in drive: a disc image as the disc.");
    log_message(LOG_OK, "USB", "Stand-in drive with %s (%lld sectors)", path, (long long)g_sectors);
    return g_sectors > 0;
}

std::vector<std::string> unsure_devices() { return {}; }
ReadError last_error() { return g_last_error; }

Peek peek() {
    Peek p;
    const char* path = getenv("COFFEEFLIX_FAKE_DRIVE");
    if (!path) return p;
    p.available = true;
    if (FILE* f = fopen(path, "rb")) {
        uint8_t b[SECTOR];
        if (fseeko(f, (off_t)16 * SECTOR, SEEK_SET) == 0 && fread(b, 1, SECTOR, f) == SECTOR && b[0] == 1 && memcmp(b + 1, "CD001", 5) == 0) {
            p.disc = true;
            p.name.assign((const char*)b + 40, 32);
            while (!p.name.empty() && (p.name.back() == ' ' || p.name.back() == 0)) p.name.pop_back();
        }
        fclose(f);
    }
    return p;
}
std::string name() { return g_f ? "Stand-in drive" : ""; }
int64_t disc_sectors() { return g_sectors; }

bool read(uint32_t lba, uint32_t count, void* out) {
    std::lock_guard<std::mutex> lk(g_m);
    if (!g_f || (int64_t)lba + count > g_sectors) return false;
    // COFFEEFLIX_FAKE_BAD=<sector>: every second sector from there on cannot be read, as on a copy-protected disc.
    if (const char* bad = getenv("COFFEEFLIX_FAKE_BAD")) {
        const long long from = atoll(bad);
        for (uint32_t i = 0; i < count; i++)
            if ((long long)lba + i >= from && ((lba + i) & 1) == 0) {
                g_last_error = READ_PROTECTED;
                return false;
            }
    }
    if (fseeko(g_f, (off_t)lba * SECTOR, SEEK_SET) != 0) return false;
    g_last_error = READ_OK;
    return fread(out, SECTOR, count, g_f) == count;
}

bool can_eject() { return false; }

bool eject() {
    close();
    return true;
}

void close() {
    std::lock_guard<std::mutex> lk(g_m);
    if (g_f) fclose(g_f);
    g_f = nullptr;
    g_sectors = 0;
}

}  // namespace usbdrive
