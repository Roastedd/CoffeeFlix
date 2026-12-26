// A USB DVD drive on the Wii U, through the system's USB host stack (nsysuhs, /dev/uhs): the drive's mass storage
// interface is taken over and spoken to in SCSI over bulk-only transport (31-byte command block, data, 13-byte status),
// the way WiiMC reads USB drives on the Wii. Some interfaces cannot be acquired; a read-only FSA fallback remains.
//
// Every step is logged under [USB]: what the console does with a drive is only known from trying.
#include "platform/usb_drive.hpp"
#include "platform/usb_storage.hpp"
#include "platform/usb_bot.hpp"
#include "platform/usb_raw_volume.hpp"

#include <malloc.h>
#include <nsysuhs/uhs.h>
#include <coreinit/filesystem.h>
#include <coreinit/ios.h>
#include <coreinit/thread.h>
#include <mocha/fsa.h>
#include <mocha/mocha.h>
#include <coreinit/time.h>

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "core/util.hpp"
#include "logger/logger.hpp"

namespace usbdrive {
// Normal builds do not decrypt optical media; selected-title hints are optional.
void set_title_ranges(const std::vector<TitleRange>&) {}


namespace {

constexpr int32_t TIMEOUT = 10000;             // UHS timeout parameter; its units still need hardware verification
constexpr uint32_t MAX_SECTORS = 32;           // the most per READ(10): 64 KB
constexpr uint32_t IO_SIZE = MAX_SECTORS * SECTOR;
// Sectors per READ(10) this drive and stack take: 8 (16 KB, what libogc uses on the Wii) until a larger read worked.
uint32_t g_chunk = 8;

std::recursive_mutex g_m;
// Set while close() waits for the lock: a look for the drive that is under way stops waiting for a disc to spin up, so leaving the
// screen or closing the app (HOME, 10 s watchdog) is not held up by a drive that never gets ready.
std::atomic<bool> g_closing{false};
alignas(0x40) uint8_t g_cfg_buf[0x1380];
UhsConfig g_cfg;
UhsHandle g_uhs;
bool g_client = false;

struct Drive {
    uint32_t if_handle = 0;
    uint8_t if_number = 0;
    uint8_t subclass = 0;
    uint8_t ep_in = 0, ep_out = 0;  // endpoint numbers
    uint8_t lun = 0;
    bool acquired = false;
    std::string name;
    int64_t sectors = 0;
};
Drive g_drive;
bool g_ready = false;
// If direct interface acquisition is refused, read blocks through the system file server as a raw device.
// The refusal alone does not establish why the USB stack denied access.
bool g_system = false;
int g_fsa = -1;                 // ordinary /dev/fsa client; existing process capabilities only
int32_t g_raw = -1;             // the raw device
uint32_t g_raw_block = SECTOR;  // bytes a "sector" has in the raw calls: 2048 or 512
std::vector<std::string> g_unsure;  // storage devices that may be the drive (the last probe could not tell)
uint32_t g_tag = 1;
int32_t g_class_driver = -1;
UhsInterfaceFilter g_drive_filter{};
std::atomic<uint32_t> g_registration_target{0};
std::atomic<bool> g_registration_seen{false};

// Transfer buffers where the USB stack wants them: 64-byte aligned, whole cache lines.
uint8_t* g_io = nullptr;   // data
uint8_t* g_cbw = nullptr;  // command (31 bytes) and status (13 bytes)
alignas(0x40) UhsInterfaceProfile g_profiles[16];

void say(const std::function<void(const std::string&)>* step, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_message(LOG_OK, "USB", "%s", buf);
    if (step && *step) (*step)(buf);
}

bool buffers() {
    if (!g_io) g_io = (uint8_t*)memalign(0x40, IO_SIZE);
    if (!g_cbw) g_cbw = (uint8_t*)memalign(0x40, 0x40);
    return g_io && g_cbw;
}

// Acquire is synchronous. This callback reports interface lifecycle events; it is not a success acknowledgement.
// Its event values are not documented by wut, so retain the raw values instead of guessing their meaning.
void interface_event(void*, int32_t interface_handle, int32_t event) {
    log_message(LOG_WARNING, "USB", "Interface lifecycle event: handle %08x, event %08x",
                (unsigned)interface_handle, (unsigned)event);
}

// The callback stack is small. Registration only observes the already selected interface; commands stay on the worker.
void drive_registered(void*, UhsInterfaceProfile* profile) {
    if (profile && profile->if_handle == g_registration_target.load()) g_registration_seen.store(true);
}

uint32_t g_ep_mask = 0;

void release_drive() {
    if (g_client && g_drive.acquired && g_ep_mask) UhsAdministerEndpoint(&g_uhs, g_drive.if_handle, UHS_ADMIN_EP_DISABLE, g_ep_mask, 1, IO_SIZE);
    if (g_client && g_drive.acquired) UhsReleaseInterface(&g_uhs, g_drive.if_handle, false);
    g_ep_mask = 0;
    g_drive = Drive();
    g_ready = false;
}

void close_client() {
    release_drive();
    if (g_client && g_class_driver >= 0) UhsClassDrvUnReg(&g_uhs, (uint32_t)g_class_driver);
    g_class_driver = -1;
    g_registration_target = 0;
    g_registration_seen = false;
    if (g_client) UhsClientClose(&g_uhs);
    g_client = false;
}

bool open_client(uint32_t controller) {
    close_client();
    memset(&g_uhs, 0, sizeof(g_uhs));
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.controller_num = controller;
    g_cfg.buffer = g_cfg_buf;
    g_cfg.buffer_size = 0x137f;
    const UHSStatus r = UhsClientOpen(&g_uhs, &g_cfg);
    g_client = r == UHS_STATUS_OK;
    if (!g_client) log_message(LOG_WARNING, "USB", "Controller %u: could not be opened (%08x)", controller, (unsigned)r);
    return g_client;
}

// One bulk transfer; the bytes moved, or -1.
int32_t bulk(uint8_t ep, int32_t dir, void* buf, int32_t len) {
    const int32_t r = (int32_t)UhsSubmitBulkRequest(&g_uhs, g_drive.if_handle, ep, dir, buf, len, TIMEOUT);
    if (r < 0) {
        log_message(LOG_WARNING, "USB", "Bulk %s of %d bytes on endpoint %u failed (%08x)", dir == ENDPOINT_TRANSFER_IN ? "in" : "out",
                    (int)len, ep, (unsigned)r);
        UhsClearEndpointHalt(&g_uhs, g_drive.if_handle, ep, dir);
        return -1;
    }
    return r;
}

void reset_recovery();

// A SCSI command over bulk-only transport. `data` (len bytes) goes to the drive or comes from it; `status` is the
// drive's answer (0 good, 1 failed: ask for sense, 2 phase error); -1 when the transfer itself failed.
int scsi(const uint8_t* cdb, int cdb_len, void* data, uint32_t len, bool in) {
    const int wire_length = bot::command_length(cdb_len, g_drive.subclass);
    if (!cdb || !wire_length || len > IO_SIZE || (len && !data)) return -1;
    memset(g_cbw, 0, 0x40);
    const uint32_t tag = g_tag++;
    g_cbw[0] = 'U', g_cbw[1] = 'S', g_cbw[2] = 'B', g_cbw[3] = 'C';
    for (int i = 0; i < 4; i++) g_cbw[4 + i] = (uint8_t)(tag >> (8 * i));
    for (int i = 0; i < 4; i++) g_cbw[8 + i] = (uint8_t)(len >> (8 * i));
    g_cbw[12] = in ? 0x80 : 0x00;
    g_cbw[13] = g_drive.lun;
    g_cbw[14] = (uint8_t)wire_length;
    memcpy(g_cbw + 15, cdb, cdb_len);  // the remaining ATAPI command bytes stay zero
    if (bulk(g_drive.ep_out, ENDPOINT_TRANSFER_OUT, g_cbw, 31) != 31) {
        reset_recovery();
        return -1;
    }
    int32_t moved = 0;
    if (len) {
        if (in) memset(g_io, 0, len);
        else if (data != g_io) memmove(g_io, data, len);
        moved = bulk(in ? g_drive.ep_in : g_drive.ep_out, in ? ENDPOINT_TRANSFER_IN : ENDPOINT_TRANSFER_OUT,
                     g_io, (int32_t)len);
        // A failed/stalled data stage still ends with a CSW. Keep its command-failed status so REQUEST SENSE works.
    }
    memset(g_cbw, 0, 0x40);
    int32_t got = bulk(g_drive.ep_in, ENDPOINT_TRANSFER_IN, g_cbw, 13);
    if (got < 0) got = bulk(g_drive.ep_in, ENDPOINT_TRANSFER_IN, g_cbw, 13);  // after clearing a status-stage stall
    const bot::Completion completion = bot::validate(g_cbw, got < 0 ? 0 : (size_t)got, tag, len, moved);
    if (completion == bot::Completion::command_failed) return 1;
    if (completion != bot::Completion::success) {
        log_message(LOG_WARNING, "USB", "Command %02x transport failed: CSW %d bytes, tag %08x/%08x, residue %u, data %d/%u, status %u",
                    cdb[0], (int)got, bot::le32(g_cbw + 4), tag, bot::le32(g_cbw + 8), (int)moved, len, g_cbw[12]);
        reset_recovery();
        return -1;
    }
    // Only expose a complete, successful reply. In particular, do not copy unfilled/stale bytes on a short read.
    if (in && len && data != g_io) memmove(data, g_io, len);
    return 0;
}

// Bulk-only reset recovery (as libogc does it): the drive and both endpoints back to a clean state.
void reset_recovery() {
    const int32_t r = (int32_t)UhsSubmitControlRequest(&g_uhs, g_drive.if_handle, nullptr, 0xFF, 0x21, 0, g_drive.if_number, 0, TIMEOUT);
    OSSleepTicks(OSMillisecondsToTicks(60));
    UhsClearEndpointHalt(&g_uhs, g_drive.if_handle, g_drive.ep_in, ENDPOINT_TRANSFER_IN);
    OSSleepTicks(OSMillisecondsToTicks(10));
    UhsClearEndpointHalt(&g_uhs, g_drive.if_handle, g_drive.ep_out, ENDPOINT_TRANSFER_OUT);
    log_message(LOG_WARNING, "USB", "Reset the drive's transport (%08x)", (unsigned)r);
}

using Sense = bot::Sense;

Sense request_sense() {
    const uint8_t cdb[6] = {0x03, 0, 0, 0, 18, 0};
    uint8_t s[18] = {};
    if (scsi(cdb, 6, s, sizeof(s), true) != 0) return {};
    return bot::parse_sense(s, sizeof(s));
}

// A read-only capability probe. This reports the disc's copyright system and allowed-region mask, but allocates
// no CSS session, sends no keys and never changes the drive's persistent region setting.
void copyright_probe(const std::function<void(const std::string&)>* st) {
    const uint8_t cdb[12] = {0xAD, 0, 0, 0, 0, 0, 0, 0x01, 0, 8, 0, 0};
    uint8_t info[8] = {};
    const int result = scsi(cdb, sizeof(cdb), info, sizeof(info), true);
    if (result == 0) {
        const uint16_t declared = (uint16_t)info[0] << 8 | info[1];
        if (declared < 6) {
            say(st, "DVD copyright query returned an incomplete descriptor (%u bytes).", declared);
            return;
        }
        say(st, "DVD copyright: system %u (%s), prohibited-region mask %02x. Authentication and decryption are not implemented.",
            info[4], info[4] == 1 ? "CSS" : info[4] == 0 ? "none" : "other", info[5]);
    } else if (result == 1) {
        const Sense sense = request_sense();
        if (sense.valid) say(st, "DVD copyright query refused: sense %X/%02X/%02X (a data CD may not support it).",
                             sense.key, sense.asc, sense.ascq);
        else say(st, "DVD copyright query refused; no valid sense reply.");
    } else {
        say(st, "DVD copyright query could not complete through the direct USB transport.");
    }
}

ReadError g_last_error = READ_OK;

ReadError classify(int fs_error) {
    switch (fs_error) {
        case FS_ERROR_WRITE_PROTECTED: return READ_PROTECTED;  // Includes SCSI Illegal Request; not proof of CSS.
        case FS_ERROR_MEDIA_NOT_READY: return READ_NOT_READY;
        case FS_ERROR_MEDIA_ERROR:
        case FS_ERROR_INVALID_MEDIA: return READ_MEDIA;
        default: return READ_OTHER;
    }
}

// Through the system's file server (g_system): the blocks of the raw device, 0x40-aligned.
bool read_system(uint32_t lba, uint32_t count, uint8_t* out) {
    while (count > 0) {
        const uint32_t n = std::min(count, g_chunk);
        const uint32_t per = SECTOR / g_raw_block;  // raw blocks in a disc sector
        const FSError e = FSAEx_RawReadEx(g_fsa, g_io, g_raw_block, n * per, (uint64_t)lba * per, g_raw);
        if (e < 0) {
            g_last_error = classify((int)e);
            // Bound repeated diagnostics; some discs produce a refusal for many consecutive reads.
            static int told = 0;
            if (told++ < 40 || g_last_error != READ_PROTECTED)
                log_message(LOG_WARNING, "USB", "Raw read of sector %u (%u x %u bytes) failed (%d: %s)", lba, n * per, g_raw_block, (int)e,
                            g_last_error == READ_PROTECTED ? "driver refused read" : g_last_error == READ_NOT_READY ? "not ready" : g_last_error == READ_MEDIA ? "media error" : "other");
            return false;
        }
        g_last_error = READ_OK;
        memcpy(out, g_io, (size_t)n * SECTOR);
        lba += n;
        count -= n;
        out += (size_t)n * SECTOR;
    }
    return true;
}

bool read_locked(uint32_t lba, uint32_t count, uint8_t* out) {
    if (g_system) return read_system(lba, count, out);
    g_last_error = READ_OK;
    while (count > 0) {
        const uint32_t n = std::min(count, g_chunk);
        const uint8_t cdb[10] = {0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
                                 0, (uint8_t)(n >> 8), (uint8_t)n, 0};
        int st = -1;
        for (int attempt = 0; attempt < 3 && st != 0; attempt++) {
            st = scsi(cdb, 10, out, n * SECTOR, true);
            if (st == 1) {
                const Sense sense = request_sense();
                if (sense.valid) {
                    log_message(LOG_WARNING, "USB", "Reading sector %u: sense %X/%02X/%02X", lba, sense.key, sense.asc, sense.ascq);
                    if (bot::authentication_required(sense)) {
                        g_last_error = READ_PROTECTED;
                        return false;
                    }
                    if (sense.key == 2) g_last_error = READ_NOT_READY;
                    else if (sense.key == 3) g_last_error = READ_MEDIA;
                    else g_last_error = READ_OTHER;
                    if (sense.key == 3 || sense.key == 5) return false;
                } else {
                    g_last_error = READ_OTHER;
                    log_message(LOG_WARNING, "USB", "Reading sector %u failed without valid sense data", lba);
                }
                OSSleepTicks(OSMillisecondsToTicks(200));
            } else if (st < 0) {
                g_last_error = READ_OTHER;
                OSSleepTicks(OSMillisecondsToTicks(100));
            }
        }
        if (st != 0) return false;
        g_last_error = READ_OK;
        lba += n;
        count -= n;
        out += (size_t)n * SECTOR;
    }
    return true;
}

}  // namespace

#ifdef COFFEEFLIX_NO_USB
bool supported() { return false; }  // the public build leaves the USB DVD drive out (make NO_USB=1)
#else
bool supported() { return true; }
#endif

// The raw USB devices exist only for an unlocked client: on the console a bare /dev/fsa client was answered "not found" for
// every slot with the drive plugged in (the USB stick, Nov 9), and unlocking the app's own client with libmocha is what made
// them appear. The same step the USB disk reader takes; read-only use, nothing is written and no driver is touched.
bool g_mocha_started = false;

bool open_system_client(const std::function<void(const std::string&)>* st = nullptr) {
    if (g_fsa >= 0) return true;
    if (usbstorage::raw_disabled()) {  // an emulator: no devices, and it can crash on the raw request
        say(st, "Raw USB devices are not tried here (an emulator).");
        return false;
    }
    static bool initialized = false;  // callers hold g_m
    if (!initialized) {
        FSInit();  // ordinary filesystem-library initialization, never a capability override
        initialized = true;
    }
    g_fsa = IOS_Open("/dev/fsa", IOS_OPEN_READWRITE);
    if (g_fsa < 0) {
        say(st, "File-server access is unavailable (%d).", g_fsa);
        return false;
    }
    say(st, "File-server client opened.");
    const MochaUtilsStatus init = Mocha_InitLibrary();  // already started by the USB disk reader: also a success
    if (init != MOCHA_RESULT_SUCCESS) {
        say(st, "Mocha could not be started (%d: %s); the raw USB devices will probably not be visible.", (int)init, Mocha_GetStatusStr(init));
        return true;
    }
    g_mocha_started = true;
    const MochaUtilsStatus un = Mocha_UnlockFSClientEx(g_fsa);
    if (un == MOCHA_RESULT_SUCCESS) say(st, "The app's own file-server connection is unlocked for read-only USB access.");
    else say(st, "The file-server connection could not be unlocked (%d: %s).", (int)un, Mocha_GetStatusStr(un));
    return true;
}

rawvolume::Volume inspect_raw(int32_t handle, uint32_t block, bool wait_ready,
                             const std::function<void(const std::string&)>* st = nullptr) {
    bool waited = false;
    int waits = 0;
    return rawvolume::inspect([&](uint32_t lba, uint8_t* out) {
        const uint32_t per = SECTOR / block;
        FSError status = FSAEx_RawReadEx(g_fsa, g_io, block, per, uint64_t(lba) * per, handle);
        // The foreground probe may wait for spin-up; background detection never does.
        while (wait_ready && status < 0 && classify(int(status)) == READ_NOT_READY && waits++ < 12 && !g_closing) {
            if (!waited) say(st, "The drive is not ready; waiting for spin-up.");
            waited = true;
            OSSleepTicks(OSMillisecondsToTicks(1000));
            status = FSAEx_RawReadEx(g_fsa, g_io, block, per, uint64_t(lba) * per, handle);
        }
        if (status >= 0 && out != g_io) std::memcpy(out, g_io, SECTOR);
        return int(status);
    }, g_io);
}

void close_system_disc() {
    if (g_fsa >= 0 && g_raw >= 0) FSAEx_RawCloseEx(g_fsa, g_raw);
    g_raw = -1;
    if (g_system) {
        g_system = false;
        g_ready = false;
        g_drive = Drive();
    }
}

Peek peek() {
    static Peek last;
    std::unique_lock<std::recursive_mutex> lk(g_m, std::try_to_lock);
    if (!lk.owns_lock()) return last;  // a foreground drive operation is under way
    if (!buffers()) return last;
    Peek now;
    // Home does not poll during playback. Re-read the header even after a probe:
    // a remembered g_ready flag cannot establish that the same disc is still in.
    if (g_ready && !g_system && g_client && g_drive.acquired) {
        now.available = true;
        const uint8_t capacity[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        uint8_t cap[8] = {};
        if (scsi(capacity, 10, cap, sizeof(cap), true) == 0 && rawvolume::big32(cap + 4) == SECTOR) {
            const auto volume = rawvolume::inspect([](uint32_t lba, uint8_t* out) {
                return read_locked(lba, 1, out) ? 0 : -1;
            }, g_io);
            // A directly owned optical drive provides its capacity. Successful
            // sector reads establish media presence even for UDF-only or other
            // data discs, whose first descriptor is not an ISO primary volume.
            now.disc = volume.read_status >= 0;
            now.name = volume.name;
            if (now.disc) g_drive.sectors = int64_t(rawvolume::big32(cap)) + 1;
        }
        if (!now.disc) close_client();
    } else if (open_system_client()) {
        now.available = true;
        if (g_system) {
            const auto volume = inspect_raw(g_raw, g_raw_block, false);
            now.disc = volume.valid;
            now.name = volume.name;
            if (now.disc) {
                g_drive.sectors = volume.sectors;  // a disc may be replaced without disconnecting the drive
                g_last_error = READ_OK;
            } else close_system_disc();
        }
        if (!now.disc) {
            for (const char* path : {"/dev/usb01", "/dev/usb02", "/dev/usb03", "/dev/usb04"}) {
                if (usbstorage::holds(path)) continue;  // a USB disk the app is reading: not a disc
                int32_t handle = -1;
                const FSError opened = FSAEx_RawOpenEx(g_fsa, path, &handle);
                if (opened < 0) {
                    // Said once: a console that denies raw access would otherwise look like "no disc" for ever.
                    static bool told_refusal = false;
                    if (!told_refusal) {
                        told_refusal = true;
                        log_message(LOG_WARNING, "USB", "%s: the raw open was refused or is unavailable (%d); a disc in a USB drive cannot be noticed this way (the connection is %s)", path, int(opened), g_mocha_started ? "unlocked" : "not unlocked");
                    }
                    continue;
                }
                for (uint32_t block : {2048u, 512u}) {
                    const auto volume = inspect_raw(handle, block, false);
                    if (volume.valid) {
                        now.disc = true;
                        now.name = volume.name;
                        break;
                    }
                }
                FSAEx_RawCloseEx(g_fsa, handle);
                if (now.disc) break;
            }
        }
    }
    if (now.disc != last.disc || now.name != last.name)
        log_message(LOG_OK, "USB", "%s", now.disc ? ("A disc is in the USB drive: " + now.name).c_str() : "No readable disc in a USB drive");
    last = now;
    return last;
}

// The drive the system holds: read-only raw aliases through the app's own unlocked client. Never replaces the native driver.
bool probe_system(const std::function<void(const std::string&)>* st) {
    if (!open_system_client(st)) return false;
    bool refused = false;
    for (const char* path : {"/dev/usb01", "/dev/usb02", "/dev/usb03", "/dev/usb04"}) {
        if (usbstorage::holds(path)) {
            say(st, "%s: a USB disk the app is reading; skipped", path);
            continue;
        }
        int32_t handle = -1;
        const FSError opened = FSAEx_RawOpenEx(g_fsa, path, &handle);
        if (opened < 0) {
            say(st, "%s: raw open refused or unavailable (%d)", path, int(opened));
            refused = true;
            continue;
        }
        say(st, "%s: opened", path);
        for (uint32_t block : {2048u, 512u}) {
            const auto volume = inspect_raw(handle, block, true, st);
            say(st, "  ISO header in %u-byte blocks: %s (status %d)", block,
                volume.valid ? "valid primary descriptor" : "not a readable ISO volume", volume.read_status);
            if (!volume.valid) continue;
            g_raw = handle;
            g_raw_block = block;
            g_system = true;
            g_drive.name = "USB DVD drive (system)";
            g_drive.sectors = volume.sectors;
            say(st, "Disc %s: %u sectors (%.1f GB); primary descriptor at sector %u.",
                volume.name.c_str(), volume.sectors, volume.sectors * 2048.0 / 1e9, volume.descriptor_lba);
            break;
        }
        if (g_system) break;
        FSAEx_RawCloseEx(g_fsa, handle);
    }
    if (!g_system) {
        say(st, refused ? "The console did not let the app read a disc from the USB drive. Check the log lines above (is the connection unlocked?), the disc and the drive."
                        : "No readable ISO volume found. Check the disc and tray, wait for spin-up, and look again.");
        return false;
    }
    g_chunk = MAX_SECTORS;
    std::vector<uint8_t> big(size_t(MAX_SECTORS) * SECTOR);
    if (g_drive.sectors > 64 + MAX_SECTORS && read_system(64, MAX_SECTORS, big.data())) {
        say(st, "64 KB reads work");
    } else {
        g_chunk = 8;
        say(st, "16 KB reads");
    }
    // The capability probe may have encountered an unrelated refusal. Movie
    // protection is classified by actual movie reads, not this size experiment.
    g_last_error = READ_OK;
    g_ready = true;
    return true;
}

bool probe(const std::function<void(const std::string&)>& step, int choose) {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    const auto* st = &step;
    // Every failed probe releases its raw handle, acquired interface and client.
    // Retaining an acquired interface after "no disc" would obstruct later apps.
    struct ProbeScope {
        bool success = false;
        ~ProbeScope() { if (!success) close(); }
    } probe_scope;
    close();
    g_last_error = READ_OK;
    g_chunk = 8;
    if (!buffers()) {
        say(st, "No memory for the drive's buffers.");
        return false;
    }
    // Every USB device the console sees. Only one that says it is an optical drive is taken: a USB disk or stick is the
    // system's (games, data), and taking it from the system could hurt what it holds. What a device is shows before
    // anything is taken: its interface subclass (02 and 05 are for CD/DVD drives) and its name.
    struct Candidate {
        UhsInterfaceProfile profile;
        std::string name;
        int verdict = 0;  // 1 optical drive, -1 a disk or stick, 0 can't tell
    };
    std::vector<Candidate> storage;
    if (open_client(0)) {  // controller 0 is the console's USB ports (1 is its own inside devices, kept for the system)
        UhsInterfaceFilter any;
        memset(&any, 0, sizeof(any));
        any.match_params = MATCH_ANY;
        const int32_t n = (int32_t)UhsQueryInterfaces(&g_uhs, &any, g_profiles, 16);
        say(st, "%d USB interface(s)", n < 0 ? 0 : n);
        for (int32_t i = 0; i < n && i < 16; i++) {
            const UhsInterfaceProfile& p = g_profiles[i];
            Candidate c;
            c.profile = p;
            if (p.if_desc.bInterfaceClass == USBCLASS_STORAGE) {
                alignas(0x40) static uint8_t text[0x100];
                for (uint8_t index : {p.dev_desc.iManufacturer, p.dev_desc.iProduct}) {
                    if (!index) continue;
                    memset(text, 0, sizeof(text));
                    if ((int32_t)UhsGetDescriptorString(&g_uhs, p.if_handle, index, FALSE, text, sizeof(text) - 1) < 0) continue;
                    if (!c.name.empty()) c.name += ' ';
                    c.name += util::trim(std::string((const char*)text));
                }
            }
            say(st, "  %04x:%04x \"%s\", class %02x/%02x/%02x", p.dev_desc.idVendor, p.dev_desc.idProduct, c.name.c_str(),
                p.if_desc.bInterfaceClass, p.if_desc.bInterfaceSubClass, p.if_desc.bInterfaceProtocol);
            if (p.if_desc.bInterfaceClass != USBCLASS_STORAGE || p.if_desc.bInterfaceProtocol != 0x50) continue;
            std::string up = c.name;
            for (char& ch : up) ch = (char)toupper((unsigned char)ch);
            auto has = [&up](std::initializer_list<const char*> words) {
                for (const char* w : words)
                    if (up.find(w) != std::string::npos) return true;
                return false;
            };
            if (p.if_desc.bInterfaceSubClass == 0x02 || p.if_desc.bInterfaceSubClass == 0x05 ||
                has({"DVD", "BD-", "BLU-RAY", "BLURAY", "CD-", "CDROM", "CD ROM", "OPTICAL", "ODD", "SUPER MULTI", "SUPERMULTI",
                     "RECORDER", "REWRITER", "BURNER", "WRITER", "GP6", "GP5", "SE-208", "SE-218", "DVDRAM", "DVDRW", "SLIMTYPE"}))
                c.verdict = 1;
            else if (has({"DISK", "HDD", "SSD", "FLASH", "CRUZER", "ELEMENTS", "PASSPORT", "EXPANSION", "SANDISK", "KINGSTON",
                          "TOSHIBA EXT", "PORTABLE", "STICK", "THUMB", "CARD READER", "STORAGE DEVICE"}))
                c.verdict = -1;
            storage.push_back(c);
        }
    }
    const Candidate* pick = nullptr;
    for (const Candidate& c : storage)
        if (c.verdict == 1 && !pick) pick = &c;
    // The devices that don't say what they are, in the order the stack lists them (a drive with a card reader built
    // in shows as two or three: the reader says "storage device" and the drive often only a bridge chip's name).
    std::vector<const Candidate*> unsure;
    for (const Candidate& c : storage)
        if (c.verdict == 0) unsure.push_back(&c);
    if (!pick && choose >= 0 && choose < (int)unsure.size()) pick = unsure[choose];  // the user said which
    g_unsure.clear();
    if (!pick) {
        for (const Candidate* c : unsure) g_unsure.push_back(c->name.empty() ? std::string("USB storage device") : c->name);
        if (storage.empty()) say(st, "No USB storage device found. Is the drive plugged in (and powered: some need a Y cable or their own power)?");
        else if (!g_unsure.empty()) say(st, "%d device(s) may be the drive but don't say so: left alone until you choose one.", (int)g_unsure.size());
        else say(st, "No DVD drive among the USB storage devices (disks and sticks are left alone).");
        close_client();
        return false;
    }
    UhsInterfaceProfile drive_profile = pick->profile;
    say(st, "The drive: \"%s\"", pick->name.c_str());

    // Its bulk endpoints.
    g_drive.if_handle = drive_profile.if_handle;
    g_drive.if_number = drive_profile.if_desc.bInterfaceNumber;
    g_drive.subclass = drive_profile.if_desc.bInterfaceSubClass;
    for (int i = 0; i < 16; i++) {
        UhsEndpointDescriptor& in = drive_profile.in_endpoints[i];
        UhsEndpointDescriptor& out = drive_profile.out_endpoints[i];
        if (!g_drive.ep_in && in.bLength && (in.bmAttributes & 3) == 2) g_drive.ep_in = (uint8_t)UHSEndpointGetNum(&in);
        if (!g_drive.ep_out && out.bLength && (out.bmAttributes & 3) == 2) g_drive.ep_out = (uint8_t)UHSEndpointGetNum(&out);
    }
    say(st, "Storage interface %u (subclass %02x): bulk in %u, out %u", g_drive.if_number, drive_profile.if_desc.bInterfaceSubClass,
        g_drive.ep_in, g_drive.ep_out);
    if (!g_drive.ep_in || !g_drive.ep_out) {
        say(st, "Its endpoints were not found.");
        close_client();
        return false;
    }

    // Try the registration path used by working native UHS clients, filtered to this optical candidate.
    // It is a capability experiment, not a force-claim: no resets, device destruction or IOSU patches.
    g_drive_filter = {};
    g_drive_filter.match_params = MATCH_DEV_VID | MATCH_DEV_PID | MATCH_IF_CLASS | MATCH_IF_SUBCLASS | MATCH_IF_PROTOCOL;
    g_drive_filter.vid = drive_profile.dev_desc.idVendor;
    g_drive_filter.pid = drive_profile.dev_desc.idProduct;
    g_drive_filter.if_class = drive_profile.if_desc.bInterfaceClass;
    g_drive_filter.if_subclass = drive_profile.if_desc.bInterfaceSubClass;
    g_drive_filter.if_protocol = drive_profile.if_desc.bInterfaceProtocol;
    g_registration_target = g_drive.if_handle;
    g_registration_seen = false;
    g_class_driver = (int32_t)UhsClassDrvReg(&g_uhs, &g_drive_filter, nullptr, drive_registered);
    say(st, "Registering selected optical interface %04x:%04x %02x/%02x/%02x: %08x",
        g_drive_filter.vid, g_drive_filter.pid, g_drive_filter.if_class, g_drive_filter.if_subclass,
        g_drive_filter.if_protocol, (unsigned)g_class_driver);
    if (g_class_driver >= 0) {
        for (int i = 0; i < 10 && !g_registration_seen.load(); i++) OSSleepTicks(OSMillisecondsToTicks(25));
        say(st, "Selected-interface registration callback: %s", g_registration_seen.load() ? "seen" : "not seen");
    }
    UHSStatus r = UhsAcquireInterface(&g_uhs, g_drive.if_handle, nullptr, interface_event);
    say(st, "Taking the interface: %s (%08x)", r == UHS_STATUS_OK ? "acquired" : "refused", (unsigned)r);
    if (r != UHS_STATUS_OK) {
        say(st, "Direct DVD commands unavailable: acquire returned %08x (reason not decoded). Trying read-only file-server access.", (unsigned)r);
        close_client();
        probe_scope.success = probe_system(st);
        return probe_scope.success;
    }
    g_drive.acquired = true;
    uint32_t mask = 0;
    for (int i = 0; i < 16; i++) {
        if (drive_profile.in_endpoints[i].bLength && UHSEndpointGetNum(&drive_profile.in_endpoints[i]) == g_drive.ep_in)
            mask |= UHSEndpointGetMask(&drive_profile.in_endpoints[i]);
        if (drive_profile.out_endpoints[i].bLength && UHSEndpointGetNum(&drive_profile.out_endpoints[i]) == g_drive.ep_out)
            mask |= UHSEndpointGetMask(&drive_profile.out_endpoints[i]);
    }
    r = UhsAdministerEndpoint(&g_uhs, g_drive.if_handle, UHS_ADMIN_EP_ENABLE, mask, 4, IO_SIZE);
    say(st, "Switching its endpoints on (mask %08x): %s (%08x)", (unsigned)mask, r == UHS_STATUS_OK ? "done" : "failed", (unsigned)r);
    if (r != UHS_STATUS_OK) {
        say(st, "Direct DVD commands unavailable: endpoint setup failed. Trying read-only file-server access.");
        close_client();
        probe_scope.success = probe_system(st);
        return probe_scope.success;
    }
    g_ep_mask = mask;
    {   // how many drives it has inside (LUNs): the first is used
        alignas(0x40) static uint8_t lun[0x40];
        lun[0] = 0;
        const int32_t lr = (int32_t)UhsSubmitControlRequest(&g_uhs, g_drive.if_handle, lun, 0xFE, 0xA1, 0, g_drive.if_number, 1, TIMEOUT);
        say(st, "Max LUN: %d (%08x)", lr >= 0 ? lun[0] : -1, (unsigned)lr);
    }

    // What it is.
    const uint8_t inquiry[6] = {0x12, 0, 0, 0, 36, 0};
    uint8_t id[36] = {};
    int s = scsi(inquiry, 6, id, 36, true);
    if (s != 0) {
        say(st, "The device did not answer an INQUIRY (%d).", s);
        close_client();
        return false;
    }
    const int type = id[0] & 0x1F;
    g_drive.name = util::trim(std::string((const char*)id + 8, 8)) + " " + util::trim(std::string((const char*)id + 16, 16));
    say(st, "Device: %s, type %d (%s)", g_drive.name.c_str(), type, type == 5 ? "CD/DVD drive" : type == 0 ? "disk" : "other");
    if (type != 5) {
        say(st, "This is not an optical drive: given back to the console.");
        close_client();
        return false;
    }

    // The disc: spun up and ready (a few seconds after closing the tray).
    const uint8_t start_unit[6] = {0x1B, 0, 0, 0, 0x01, 0};
    scsi(start_unit, 6, nullptr, 0, false);
    bool ready = false;
    for (int i = 0; i < 40 && !ready && !g_closing; i++) {  // up to 20 s
        const uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
        s = scsi(tur, 6, nullptr, 0, false);
        if (s == 0) {
            ready = true;
            break;
        }
        const Sense sense = request_sense();
        if (s < 0) say(st, "Waiting for the disc: no answer");
        else if (!sense.valid) say(st, "Waiting for the disc: command failed without valid sense data");
        else if (i == 0 || i % 10 == 0 || sense.key != 2) say(st, "Waiting for the disc: sense %X/%02X/%02X", sense.key, sense.asc, sense.ascq);
        if (sense.valid && sense.key == 2 && sense.asc == 0x3A) {  // no disc
            say(st, "The drive has no disc in it.");
            return false;
        }
        OSSleepTicks(OSMillisecondsToTicks(500));
    }
    if (!ready) {
        say(st, "The disc did not get ready.");
        return false;
    }
    const uint8_t capacity[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t cap[8] = {};
    if (scsi(capacity, 10, cap, 8, true) != 0) {
        say(st, "The drive did not say how big the disc is.");
        return false;
    }
    const uint32_t last = (uint32_t)cap[0] << 24 | cap[1] << 16 | cap[2] << 8 | cap[3];
    const uint32_t block = (uint32_t)cap[4] << 24 | cap[5] << 16 | cap[6] << 8 | cap[7];
    g_drive.sectors = (int64_t)last + 1;
    say(st, "Disc: %lld sectors of %u bytes (%.1f GB)", (long long)g_drive.sectors, block, g_drive.sectors * 2048.0 / 1e9);
    if (block != SECTOR) {
        say(st, "Not a data disc (a music CD?).");
        return false;
    }
    copyright_probe(st);
    // A first read: the volume descriptor area.
    uint8_t first[SECTOR];
    const double t0 = util::now_seconds();
    if (!read_locked(16, 1, first)) {
        say(st, "Reading the disc failed.");
        return false;
    }
    say(st, "First read in %.0f ms: %.5s", (util::now_seconds() - t0) * 1000, (const char*)first + 1);
    // Larger reads, if the stack takes them: 64 KB at a time reads a film with fewer commands.
    std::vector<uint8_t> big((size_t)MAX_SECTORS * SECTOR);
    g_chunk = MAX_SECTORS;
    const double t1 = util::now_seconds();
    if (g_drive.sectors > 64 + MAX_SECTORS && read_locked(64, MAX_SECTORS, big.data())) {
        say(st, "64 KB reads work (%.0f ms for one)", (util::now_seconds() - t1) * 1000);
    } else {
        g_chunk = 8;
        say(st, "64 KB reads failed: 16 KB at a time");
    }
    g_last_error = READ_OK;
    g_ready = true;
    probe_scope.success = true;
    return true;
}

std::vector<std::string> unsure_devices() {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    return g_unsure;
}

std::string name() {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    return g_drive.name;
}

ReadError last_error() {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    return g_last_error;
}

int64_t disc_sectors() {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    return g_ready ? g_drive.sectors : 0;
}

bool read(uint32_t lba, uint32_t count, void* out) {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (!g_ready || (int64_t)lba + count > g_drive.sectors || (count && !out)) {
        g_last_error = READ_OTHER;
        return false;
    }
    return read_locked(lba, count, (uint8_t*)out);
}

bool can_eject() {
    // Asked by the page in every frame: while a drive is being read or looked for, which can take many seconds, it is not waited for.
    std::unique_lock<std::recursive_mutex> lk(g_m, std::try_to_lock);
    if (!lk.owns_lock()) return false;
    return !g_system && g_client && g_drive.acquired;
}

bool eject() {
    std::lock_guard<std::recursive_mutex> lk(g_m);
    if (g_system) return false;  // the system's driver has the drive: its tray button does it
    if (!g_client || !g_drive.acquired) return false;
    const uint8_t cdb[6] = {0x1B, 0, 0, 0, 0x02, 0};  // stop, and open the tray
    const bool ok = scsi(cdb, 6, nullptr, 0, false) == 0;
    g_ready = false;
    log_message(LOG_OK, "USB", "Eject: %s", ok ? "done" : "failed");
    return ok;
}

void close() {
    g_closing = true;  // before taking the lock: a look that holds it gives up waiting
    std::lock_guard<std::recursive_mutex> lk(g_m);
    close_system_disc();
    if (g_fsa >= 0) IOS_Close(g_fsa);
    g_fsa = -1;
    if (g_mocha_started) Mocha_DeInitLibrary();
    g_mocha_started = false;
    close_client();
    g_closing = false;
}

}  // namespace usbdrive
