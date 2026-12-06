// USB disks on the Wii U: the console's raw USB devices (/dev/usb01...) read through the app's own file-server client,
// which is unlocked for raw reads with libmocha (Mocha_UnlockFSClientEx, the normal Aroma/Tiramisu way; nothing is written
// to a drive and no driver is changed). The first console test (Nov 9) showed that an ordinary client gets "not found" for
// every slot while the system itself sees the drive. Their FAT / exFAT / NTFS volumes are read by the app's own reader (storage/), and each volume offered to the C library as a read-only device named "usb<serial>0:".
// That is why every part of the app that opens a file (the player, probing, thumbnails, subtitles, photos, resume) reads
// USB files without knowing about USB.
//
// Everything that is learned from the console goes to the log under [USB] and into the Report: what the console
// answered to each request is the one thing that cannot be known without trying.
#include "platform/usb_storage.hpp"

#include <coreinit/filesystem.h>
#include <coreinit/filesystem_fsa.h>
#include <coreinit/ios.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <mocha/fsa.h>
#include <mocha/mocha.h>
#include <malloc.h>
#include <sys/iosupport.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <vector>

#include "logger/logger.hpp"
#include "storage/volumes.hpp"

namespace usbstorage {

namespace {

constexpr const char* ALIASES[] = {"/dev/usb01", "/dev/usb02", "/dev/usb03", "/dev/usb04"};
constexpr uint32_t IO_MAX = 256 * 1024;   // the buffer; reads start at 128 KB and shrink if the console refuses that
constexpr uint32_t IO_START = 128 * 1024;
constexpr uint32_t IO_MIN = 32 * 1024;

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

const char* error_name(int e) {
    switch (e) {
        case FS_ERROR_NOT_FOUND: return "not found";
        case FS_ERROR_PERMISSION_ERROR: return "permission refused";
        case FS_ERROR_ACCESS_ERROR: return "access refused";
        case FS_ERROR_MEDIA_NOT_READY: return "media not ready";
        case FS_ERROR_MEDIA_ERROR: return "media error";
        case FS_ERROR_INVALID_MEDIA: return "invalid media";
        case FS_ERROR_INVALID_PARAM: return "invalid parameter";
        case FS_ERROR_INVALID_ALIGNMENT: return "invalid alignment";
        case FS_ERROR_INVALID_BUFFER: return "invalid buffer";
        case FS_ERROR_INVALID_CLIENTHANDLE: return "invalid client";
        case FS_ERROR_UNSUPPORTED_COMMAND: return "unsupported command";
        case FS_ERROR_WRITE_PROTECTED: return "driver refused the read";
        case FS_ERROR_BUSY: return "busy";
        case FS_ERROR_ALREADY_OPEN: return "already open";
        default: return "error";
    }
}

int to_errno(int e) {
    switch (e) {
        case FS_ERROR_NOT_FOUND:
        case FS_ERROR_INVALID_CLIENTHANDLE:
            return -ENODEV;
        case FS_ERROR_MEDIA_NOT_READY:
            return -EAGAIN;  // a hard disk spinning up: waited for, not a failure
        default:
            return -EIO;
    }
}

// --- the raw device as a BlockDevice ---

class FsaDevice final : public storage::BlockDevice {
public:
    FsaDevice(int32_t client, int32_t handle, std::string alias, uint32_t sector, uint64_t sectors)
        : client_(client), handle_(handle), alias_(std::move(alias)), sector_(sector), sectors_(sectors) {
        buf_ = (uint8_t*)memalign(0x40, IO_MAX);
    }
    ~FsaDevice() override { release(); }
    uint32_t sector_size() const override { return sector_; }
    uint64_t sector_count() const override { return sectors_; }
    uint32_t max_sectors() const override { return io_bytes_.load() / sector_; }

    int read(uint64_t lba, uint32_t count, void* out) override {
        std::lock_guard<std::mutex> lk(m_);
        if (handle_ < 0 || !buf_) return -ENODEV;
        uint8_t* dst = (uint8_t*)out;
        while (count) {
            const uint32_t n = std::min<uint32_t>(count, io_bytes_.load() / sector_);
            const FSError e = FSAEx_RawReadEx(client_, buf_, sector_, n, lba, handle_);
            if (e < 0) {
                if (io_bytes_.load() > IO_MIN && e != FS_ERROR_NOT_FOUND && e != FS_ERROR_INVALID_CLIENTHANDLE && e != FS_ERROR_MEDIA_NOT_READY) {  // maybe the size: try half
                    io_bytes_ = std::max(IO_MIN, io_bytes_.load() / 2);
                    log_message(LOG_WARNING, "USB", "%s: reading %u sectors failed (%d: %s); trying %u KB reads", alias_.c_str(), n, (int)e,
                                error_name((int)e), io_bytes_.load() / 1024);
                    continue;
                }
                if (failures_++ < 12)
                    log_message(LOG_WARNING, "USB", "%s: reading sector %llu (x%u) failed (%d: %s)", alias_.c_str(), (unsigned long long)lba, n,
                                (int)e, error_name((int)e));
                return to_errno((int)e);
            }
            std::memcpy(dst, buf_, (size_t)n * sector_);
            dst += (size_t)n * sector_;
            lba += n;
            count -= n;
        }
        return 0;
    }

    // Lets the raw device go (after any read in progress). Later reads fail with -ENODEV.
    void release() {
        std::lock_guard<std::mutex> lk(m_);
        if (handle_ >= 0) {
            FSAEx_RawCloseEx(client_, handle_);
            handle_ = -1;
        }
        free(buf_);  // nothing reads after the handle is gone (read() checks it first)
        buf_ = nullptr;
    }
    // The same without waiting: false when a read is in progress (the app is closing and must not wait for a drive).
    bool try_release() {
        std::unique_lock<std::mutex> lk(m_, std::try_to_lock);
        if (!lk.owns_lock()) return false;
        if (handle_ >= 0) {
            FSAEx_RawCloseEx(client_, handle_);
            handle_ = -1;
        }
        free(buf_);
        buf_ = nullptr;
        return true;
    }
    const std::string& alias() const { return alias_; }

private:
    std::mutex m_;
    int32_t client_, handle_;
    std::string alias_;
    uint32_t sector_;
    uint64_t sectors_;
    uint8_t* buf_ = nullptr;
    std::atomic<uint32_t> io_bytes_{IO_START};
    int failures_ = 0;
};

// --- what is mounted ---

struct Mounted {
    std::string alias;
    std::shared_ptr<FsaDevice> device;
    std::shared_ptr<storage::Disk> disk;
    std::vector<uint8_t> fingerprint;  // the first sector, to tell a different disk in the same place
    int volumes = 0;
    std::vector<std::string> notes;  // cautions about what is mounted (shown on every look)
};

std::mutex g_scan_mutex;   // one scan at a time
std::mutex g_state_mutex;  // g_last, g_mounted
Report g_last;
std::vector<Mounted> g_mounted;
int32_t g_client = -1;
bool g_told_hook = false;
std::atomic<bool> g_quiet{false};   // a repeating look: debug lines are not logged
std::atomic<bool> g_closing{false};  // the app is closing: a scan under way stops looking

void line(Report& rep, LogLevel level, const std::string& text);

int32_t g_info_client = -1;  // a second, registered file-server client: the console answers device-information questions only to those
bool g_mocha_ready = false;
bool g_listed = false;  // the device folders were listed once in this client's life
bool g_unlocked = false;

// Raw device requests need an unlocked client; libmocha does that for this app's own connection only. Every answer is logged
// (and shown on the USB drives screen) because the first console run is the first time this is known to work.
void unlock_client(Report& rep) {
    const MochaUtilsStatus init = Mocha_InitLibrary();
    if (init != MOCHA_RESULT_SUCCESS) {
        line(rep, LOG_WARNING, fmt("Mocha could not be started (%d: %s); raw USB reads will probably be refused", (int)init, Mocha_GetStatusStr(init)));
        return;
    }
    g_mocha_ready = true;
    uint32_t api = 0;
    const MochaUtilsStatus ver = Mocha_CheckAPIVersion(&api);
    line(rep, LOG_OK, ver == MOCHA_RESULT_SUCCESS ? fmt("Mocha started (API version %u)", (unsigned)api) : std::string("Mocha started"));
    const MochaUtilsStatus un = Mocha_UnlockFSClientEx(g_client);
    g_unlocked = un == MOCHA_RESULT_SUCCESS;
    line(rep, g_unlocked ? LOG_OK : LOG_WARNING,
         g_unlocked ? std::string("The app's own file-server connection is unlocked for read-only USB access")
                    : fmt("The file-server connection could not be unlocked (%d: %s)", (int)un, Mocha_GetStatusStr(un)));
    // The raw connection above is a bare /dev/fsa handle, and the console answers "invalid client" to a device-information
    // question on it (first console run, Nov 9), so the size of the disk was unknown. A registered client answers.
    g_info_client = FSAAddClient(nullptr);
    if (g_info_client >= 0) {
        if (g_unlocked) Mocha_UnlockFSClientEx(g_info_client);
    } else {
        line(rep, LOG_DEBUG, fmt("A second file-server client could not be added (%d); disk sizes will be found by reading", (int)g_info_client));
        g_info_client = -1;
    }
}

// When no slot opens, list what the console shows in a few folders, so the real device names are in the log.
void list_folder(Report& rep, const char* path) {
    FSADirectoryHandle dir = 0;
    const FSError o = FSAOpenDir(g_client, path, &dir);
    if (o < 0) {
        line(rep, LOG_DEBUG, fmt("%s: cannot be listed (%d: %s)", path, (int)o, error_name((int)o)));
        return;
    }
    std::string names;
    FSADirectoryEntry entry;
    for (int n = 0; n < 40 && FSAReadDir(g_client, dir, &entry) >= 0; ++n) {
        if (!names.empty()) names += ", ";
        names += entry.name;
    }
    FSACloseDir(g_client, dir);
    line(rep, LOG_OK, fmt("%s: %s", path, names.empty() ? "(empty)" : names.c_str()));
}

bool open_client(Report& rep) {
    if (g_client >= 0) {
        rep.opened_client = true;
        return true;
    }
    FSInit();  // ordinary file-library start-up, never a permission change
    g_client = IOS_Open("/dev/fsa", IOS_OPEN_READWRITE);
    if (g_client < 0) {
        rep.log.push_back(fmt("The file server could not be reached (%d).", g_client));
        log_message(LOG_WARNING, "USB", "The file server could not be reached (%d)", g_client);
        g_client = -1;
        return false;
    }
    rep.opened_client = true;
    log_message(LOG_OK, "USB", "File-server client opened");
    unlock_client(rep);
    return true;
}

void line(Report& rep, LogLevel level, const std::string& text) {
    rep.log.push_back(text);
    if (g_quiet && level == LOG_DEBUG) return;
    log_message(level, "USB", "%s", text.c_str());
}

// --- the C library's view: read-only devices named usb<serial>0 ---

void fill_stat(struct stat* st, const storage::Stat& s) {
    std::memset(st, 0, sizeof *st);
    st->st_mode = s.dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    st->st_nlink = 1;
    st->st_size = (off_t)s.size;
    st->st_blksize = 32768;
    st->st_blocks = (blkcnt_t)((s.size + 511) / 512);
    st->st_atime = st->st_mtime = st->st_ctime = (time_t)s.mtime;
}

int d_open(struct _reent* r, void* file, const char* path, int flags, int) {
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND))) {
        r->_errno = EROFS;
        return -1;
    }
    storage::FileHandle* f = nullptr;
    const int e = storage::open_file(path, &f);
    if (e != 0) {
        r->_errno = -e;
        return -1;
    }
    *(storage::FileHandle**)file = f;
    return 0;
}
int d_close(struct _reent*, void* file) {
    storage::close_file(*(storage::FileHandle**)file);
    *(storage::FileHandle**)file = nullptr;
    return 0;
}
ssize_t d_read(struct _reent* r, void* file, char* ptr, size_t len) {
    const int64_t n = storage::read_file(*(storage::FileHandle**)file, ptr, len);
    if (n < 0) {
        r->_errno = (int)-n;
        return -1;
    }
    return (ssize_t)n;
}
ssize_t d_write(struct _reent* r, void*, const char*, size_t) {
    r->_errno = EROFS;
    return -1;
}
off_t d_seek(struct _reent* r, void* file, off_t pos, int dir) {
    const int64_t n = storage::seek_file(*(storage::FileHandle**)file, pos, dir);
    if (n < 0) {
        r->_errno = (int)-n;
        return -1;
    }
    return (off_t)n;
}
int d_fstat(struct _reent*, void* file, struct stat* st) {
    storage::FileHandle* f = *(storage::FileHandle**)file;
    storage::Stat s;
    s.size = storage::file_size(f);
    fill_stat(st, s);
    return 0;
}
int d_stat(struct _reent* r, const char* path, struct stat* st) {
    storage::Stat s;
    const int e = storage::stat_path(path, s);
    if (e != 0) {
        r->_errno = -e;
        return -1;
    }
    fill_stat(st, s);
    return 0;
}
int d_readonly(struct _reent* r) {
    r->_errno = EROFS;
    return -1;
}
int d_link(struct _reent* r, const char*, const char*) { return d_readonly(r); }
int d_unlink(struct _reent* r, const char*) { return d_readonly(r); }
int d_chdir(struct _reent* r, const char*) {
    r->_errno = ENOSYS;
    return -1;
}
int d_rename(struct _reent* r, const char*, const char*) { return d_readonly(r); }
int d_mkdir(struct _reent* r, const char*, int) { return d_readonly(r); }
int d_ftruncate(struct _reent* r, void*, off_t) { return d_readonly(r); }
int d_fsync(struct _reent*, void*) { return 0; }
int d_chmod(struct _reent* r, const char*, mode_t) { return d_readonly(r); }
int d_fchmod(struct _reent* r, void*, mode_t) { return d_readonly(r); }
int d_rmdir(struct _reent* r, const char*) { return d_readonly(r); }
int d_utimes(struct _reent* r, const char*, const struct timeval[2]) { return d_readonly(r); }
int d_statvfs(struct _reent* r, const char*, struct statvfs*) {
    r->_errno = ENOSYS;
    return -1;
}
long d_fpathconf(struct _reent* r, void*, int) {
    r->_errno = ENOSYS;
    return -1;
}
long d_pathconf(struct _reent* r, const char*, int) {
    r->_errno = ENOSYS;
    return -1;
}
int d_symlink(struct _reent* r, const char*, const char*) { return d_readonly(r); }
ssize_t d_readlink(struct _reent* r, const char*, char*, size_t) {
    r->_errno = EINVAL;
    return -1;
}

DIR_ITER* d_diropen(struct _reent* r, DIR_ITER* state, const char* path) {
    storage::DirHandle* d = nullptr;
    const int e = storage::open_dir(path, &d);
    if (e != 0) {
        r->_errno = -e;
        return nullptr;
    }
    *(storage::DirHandle**)state->dirStruct = d;
    return state;
}
int d_dirreset(struct _reent*, DIR_ITER* state) {
    storage::reset_dir(*(storage::DirHandle**)state->dirStruct);
    return 0;
}
int d_dirnext(struct _reent* r, DIR_ITER* state, char* filename, struct stat* st) {
    storage::DirHandle* d = *(storage::DirHandle**)state->dirStruct;
    storage::DirItem item;
    while (storage::next_in_dir(d, item)) {
        if (item.name.size() > 255) continue;  // a name the C library's directory entry can't hold
        std::memcpy(filename, item.name.c_str(), item.name.size() + 1);
        fill_stat(st, item.st);
        return 0;
    }
    r->_errno = ENOENT;
    return -1;
}
int d_dirclose(struct _reent*, DIR_ITER* state) {
    storage::close_dir(*(storage::DirHandle**)state->dirStruct);
    *(storage::DirHandle**)state->dirStruct = nullptr;
    return 0;
}

constexpr int MAX_DEVICES = 16;
devoptab_t g_tabs[MAX_DEVICES];
char g_names[MAX_DEVICES][16];
int g_tab_count = 0;
std::mutex g_tab_mutex;

bool register_device(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_tab_mutex);
    for (int i = 0; i < g_tab_count; i++)
        if (name == g_names[i]) return true;
    if (g_tab_count >= MAX_DEVICES) {
        log_message(LOG_WARNING, "USB", "Too many different USB volumes this session; %s can't be offered", name.c_str());
        return false;
    }
    const int i = g_tab_count;
    snprintf(g_names[i], sizeof g_names[i], "%s", name.c_str());
    devoptab_t& t = g_tabs[i];
    std::memset(&t, 0, sizeof t);
    t.name = g_names[i];
    t.structSize = sizeof(void*);
    t.open_r = d_open;
    t.close_r = d_close;
    t.write_r = d_write;
    t.read_r = d_read;
    t.seek_r = d_seek;
    t.fstat_r = d_fstat;
    t.stat_r = d_stat;
    t.link_r = d_link;
    t.unlink_r = d_unlink;
    t.chdir_r = d_chdir;
    t.rename_r = d_rename;
    t.mkdir_r = d_mkdir;
    t.dirStateSize = sizeof(void*);
    t.diropen_r = d_diropen;
    t.dirreset_r = d_dirreset;
    t.dirnext_r = d_dirnext;
    t.dirclose_r = d_dirclose;
    t.statvfs_r = d_statvfs;
    t.ftruncate_r = d_ftruncate;
    t.fsync_r = d_fsync;
    t.chmod_r = d_chmod;
    t.fchmod_r = d_fchmod;
    t.rmdir_r = d_rmdir;
    t.lstat_r = d_stat;
    t.utimes_r = d_utimes;
    t.fpathconf_r = d_fpathconf;
    t.pathconf_r = d_pathconf;
    t.symlink_r = d_symlink;
    t.readlink_r = d_readlink;
    const int added = AddDevice(&t);
    if (added < 0) {
        log_message(LOG_WARNING, "USB", "%s: the C library has no room for another device (%d)", name.c_str(), added);
        return false;
    }
    g_tab_count++;
    log_message(LOG_OK, "USB", "%s: offered to the app as a read-only folder", name.c_str());
    return true;
}

bool holds_alias(const char* alias) {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    for (const Mounted& m : g_mounted)
        if (m.alias == alias) return true;
    return false;
}

// --- finding the disks ---

// The sector size and count the console reports, or by trying to read the first sector.
bool geometry(Report& rep, const char* alias, int32_t handle, uint32_t& sector, uint64_t& sectors) {
    FSADeviceInfo info;
    std::memset(&info, 0, sizeof info);
    const FSError e = FSAGetDeviceInfo(g_info_client >= 0 ? g_info_client : g_client, alias, &info);
    if (e >= 0 && info.deviceSectorSize >= 512 && info.deviceSizeInSectors) {
        sector = info.deviceSectorSize;
        sectors = info.deviceSizeInSectors;
        line(rep, LOG_OK, fmt("%s: the console reports %u-byte sectors, %llu of them (%.1f GB)", alias, sector, (unsigned long long)sectors,
                              sector * (double)sectors / 1e9));
        return true;
    }
    line(rep, LOG_WARNING, fmt("%s: no device information (%d: %s); finding the sector size by reading", alias, (int)e, error_name((int)e)));
    uint8_t* probe = (uint8_t*)memalign(0x40, 4096);
    bool ok = false;
    for (uint32_t size : {512u, 4096u}) {
        const FSError r = FSAEx_RawReadEx(g_client, probe, size, 1, 0, handle);
        line(rep, r >= 0 ? LOG_OK : LOG_WARNING, fmt("%s: reading the first %u-byte block: %s (%d)", alias, size, r >= 0 ? "ok" : error_name((int)r), (int)r));
        if (r >= 0) {
            sector = size;
            sectors = 0;
            ok = true;
            break;
        }
    }
    free(probe);
    return ok;
}

bool still_there(Mounted& m) {
    if (m.disk->read_recently(3000)) return true;  // it just answered a read (a video is playing from it): no need to seek to sector 0
    uint8_t now[512];
    int r = m.disk->ping(now);
    if (r == -EAGAIN) return true;  // there, but still spinning up
    if (r != 0) {
        OSSleepTicks(OSMillisecondsToTicks(250));
        r = m.disk->ping(now);
        if (r == -EAGAIN) return true;
    }
    if (r != 0) return false;
    return m.fingerprint.size() == sizeof now && std::memcmp(m.fingerprint.data(), now, sizeof now) == 0;
}

void scan_alias(Report& rep, const char* alias, std::vector<Mounted>& found) {
    int32_t handle = -1;
    const FSError opened = FSAEx_RawOpenEx(g_client, alias, &handle);
    if (opened < 0) {
        line(rep, LOG_DEBUG, fmt("%s: %s (%d)", alias, opened == FS_ERROR_NOT_FOUND ? "nothing there" : error_name((int)opened), (int)opened));
        if (opened != FS_ERROR_NOT_FOUND) rep.refused = true;
        return;
    }
    rep.any_device = true;
    line(rep, LOG_OK, fmt("%s: opened", alias));
    uint32_t sector = 512;
    uint64_t sectors = 0;
    if (!geometry(rep, alias, handle, sector, sectors)) {
        FSAEx_RawCloseEx(g_client, handle);
        rep.refused = true;
        rep.notes.push_back("A USB device was found but the console would not let the app read it.");
        return;
    }
    if (sector == 2048) {  // an optical drive: the DVD drive screen's business
        FSAEx_RawCloseEx(g_client, handle);
        line(rep, LOG_OK, fmt("%s: 2048-byte sectors, an optical drive; left to the DVD drive screen", alias));
        return;
    }
    auto device = std::make_shared<FsaDevice>(g_client, handle, alias, sector, sectors);
    auto disk = std::make_shared<storage::Disk>(device);
    std::vector<std::string> log;
    auto parts = storage::scan_disk(disk, &log);
    for (const std::string& l : log) line(rep, LOG_OK, std::string(alias) + ": " + l);
    Mounted m;
    m.alias = alias;
    m.device = device;
    m.disk = disk;
    m.fingerprint.resize(512);
    if (disk->ping(m.fingerprint.data()) != 0) m.fingerprint.clear();
    int unreadable = 0;
    for (storage::Partition& p : parts) {
        if (p.fs) {
            if (!p.note.empty()) m.notes.push_back(p.note);  // a caution about a volume that is mounted
            const std::string name = storage::mount_volume(disk, std::move(p.fs), p.offset);
            if (!name.empty()) {
                m.volumes++;
                line(rep, LOG_OK, fmt("%s: %s \"%s\" is %s:/", alias, p.type.c_str(), p.label.c_str(), name.c_str()));
            }
        } else if (!p.note.empty()) {
            rep.notes.push_back(p.note);
            if (p.type == "unreadable") unreadable++;
        }
    }
    if (m.volumes == 0) {
        device->release();
        if (unreadable) rep.refused = true;
        if (parts.empty() || (rep.notes.empty() && !unreadable))
            rep.notes.push_back("A USB drive was found, but it has nothing the app can read. FAT32, exFAT and NTFS drives work.");
        return;
    }
    found.push_back(std::move(m));
}

}  // namespace

#ifdef COFFEEFLIX_NO_USB
bool supported() { return false; }  // the public build leaves USB drives out (make NO_USB=1)
#else
bool supported() { return true; }
#endif

bool mounted() {
    for (const storage::VolumeInfo& v : storage::volumes())
        if (v.present) return true;
    return false;
}

Report last() {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    return g_last;
}

Report scan(bool quiet) {
    std::lock_guard<std::mutex> scan_lock(g_scan_mutex);
    g_quiet = quiet;
    if (raw_disabled()) {
        Report off;
        off.supported = true;
        off.log.push_back("Raw USB devices are not tried here (this looks like an emulator, which has none).");
        off.notes.push_back("No USB drive found. Plug one in and look again.");
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_last = off;
        return off;
    }
    g_closing = false;  // a scan that starts is wanted; only one already running when close() comes gives up
    Report rep;
    rep.supported = true;
    if (!g_told_hook) {
        g_told_hook = true;
        holds_hook() = holds_alias;
        storage::set_new_device_hook(register_device);
    }
    if (!open_client(rep)) {
        rep.refused = true;
        rep.notes.push_back("The console's file server could not be reached, so USB drives can't be read.");
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_last = rep;
        return rep;
    }
    // Disks that were mounted: still the same?
    std::vector<Mounted> keep;
    {
        std::vector<Mounted> before;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            before = g_mounted;
        }
        for (Mounted& m : before) {
            if (still_there(m)) {
                keep.push_back(m);
                continue;
            }
            line(rep, LOG_WARNING, fmt("%s: the drive was removed or changed", m.alias.c_str()));
            storage::drop_disk(m.disk.get());
            m.device->release();
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_mounted = keep;
    }
    for (const char* alias : ALIASES) {
        if (g_closing) break;
        if (holds_alias(alias)) {
            rep.any_device = true;
            line(rep, LOG_DEBUG, fmt("%s: mounted", alias));
            continue;
        }
        std::vector<Mounted> found;
        scan_alias(rep, alias, found);
        if (!found.empty()) {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            for (Mounted& m : found) g_mounted.push_back(std::move(m));
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        for (const Mounted& m : g_mounted)
            for (const std::string& n : m.notes) rep.notes.push_back(n);
    }
    for (const storage::VolumeInfo& v : storage::volumes())
        if (v.present) rep.volumes.push_back(v);
    if (!rep.any_device && !rep.refused) {
        line(rep, quiet ? LOG_DEBUG : LOG_WARNING,
             g_unlocked ? "No raw USB device could be opened even with the connection unlocked. If a drive is plugged in, the slot names may differ."
                        : "No raw USB device could be opened. If a drive is plugged in, the console may be hiding it from this app.");
        if (!g_listed && !quiet) {  // once: where the console really keeps its devices
            g_listed = true;
            list_folder(rep, "/dev");
            list_folder(rep, "/vol");
        }
    }
    if (rep.volumes.empty() && rep.notes.empty()) {
        if (rep.refused) rep.notes.push_back("The console did not let the app read the USB device.");
        else rep.notes.push_back("No USB drive found. Plug one in and look again.");
    }
    std::lock_guard<std::mutex> lk(g_state_mutex);
    g_last = rep;
    return rep;
}

// The app is closing: never wait for a drive. Every volume is marked gone at once (so nothing starts a new read), and what can
// be let go without waiting is; a read that is stuck in the console is left to the process ending.
void close() {
    g_closing = true;
    storage::drop_all();
    std::unique_lock<std::mutex> scan_lock(g_scan_mutex, std::try_to_lock);
    std::vector<Mounted> mounted;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        mounted.swap(g_mounted);
    }
    std::vector<Mounted> stuck;  // kept, so a later close() or scan() lets them go
    for (Mounted& m : mounted)
        if (!m.device->try_release()) stuck.push_back(m);
    const bool all_released = stuck.empty();
    if (!stuck.empty()) {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_mounted = stuck;
    }
    if (all_released && scan_lock.owns_lock() && g_client >= 0) {
        IOS_Close(g_client);
        g_client = -1;
        if (g_info_client >= 0) FSADelClient(g_info_client);
        g_info_client = -1;
        g_unlocked = false;
        g_listed = false;
        if (g_mocha_ready) Mocha_DeInitLibrary();
        g_mocha_ready = false;
    }
}

}  // namespace usbstorage
