#include "storage/volumes.hpp"

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <map>
#include <mutex>

namespace storage {

namespace {

struct Volume {
    std::string device, identity;
    std::shared_ptr<Disk> disk;
    std::shared_ptr<Filesystem> fs;
    std::atomic<bool> gone{false};
    bool usable() const { return !gone.load() && !disk->dead(); }
};

std::mutex g_mutex;
std::map<std::string, std::shared_ptr<Volume>> g_volumes;  // by device name
std::function<bool(const std::string&)> g_hook;

std::shared_ptr<Volume> find(const std::string& device) {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto it = g_volumes.find(device);
    return it == g_volumes.end() ? nullptr : it->second;
}

// Splits "usb3A1F9C2B0:/a/b" into the volume and "/a/b".
int split(const std::string& path, std::shared_ptr<Volume>& vol, std::string& inner) {
    if (!is_volume_path(path)) return -ENOENT;
    vol = find(device_of(path));
    if (!vol) return -ENOENT;
    inner = path.substr(path.find(':') + 1);
    if (inner.empty()) inner = "/";
    if (!vol->usable()) return -ENODEV;
    return 0;
}

bool hex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'); }

}  // namespace

struct FileHandle {
    std::shared_ptr<Volume> vol;
    std::unique_ptr<FileReader> reader;
    uint64_t pos = 0;
};

struct DirHandle {
    std::shared_ptr<Volume> vol;
    std::vector<DirItem> items;
    size_t next = 0;
};

bool is_volume_path(const std::string& path) {
    // "usb" + 9 hex digits + ":"
    if (path.size() < 13 || path.compare(0, 3, "usb") != 0 || path[12] != ':') return false;
    for (int i = 3; i < 12; i++)
        if (!hex(path[i])) return false;
    return true;
}

std::string device_of(const std::string& path) { return is_volume_path(path) ? path.substr(0, 12) : std::string(); }

std::string mount_volume(const std::shared_ptr<Disk>& disk, std::shared_ptr<Filesystem> fs, uint64_t partition_offset) {
    char serial[16];
    snprintf(serial, sizeof serial, "%08X", (unsigned)fs->serial());
    const std::string identity = std::string(serial) + "/" + std::to_string(partition_offset) + "/" + std::to_string(fs->bytes());
    std::string device;
    bool added = false;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (int d = 0; d < 16 && device.empty(); d++) {
            std::string name = std::string("usb") + serial + "0123456789ABCDEF"[d];
            auto it = g_volumes.find(name);
            // The same disk coming back (or its old mount gone) keeps its name; another live disk with the same serial gets the next digit.
            if (it == g_volumes.end() || (it->second->identity == identity && (it->second->disk == disk || !it->second->usable()))) {
                device = name;
                added = it == g_volumes.end();
            }
        }
        if (device.empty()) return "";
        auto vol = std::make_shared<Volume>();
        vol->device = device;
        vol->identity = identity;
        vol->disk = disk;
        vol->fs = std::move(fs);
        auto old = g_volumes.find(device);
        if (old != g_volumes.end()) old->second->gone = true;  // open files on the old mount of it are over
        g_volumes[device] = std::move(vol);
    }
    std::function<bool(const std::string&)> hook;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        hook = g_hook;
    }
    if (added && hook && !hook(device)) {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_volumes[device]->gone = true;
        return "";
    }
    return device;
}

void set_new_device_hook(std::function<bool(const std::string&)> hook) {
    std::vector<std::string> existing;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_hook = hook;
        for (auto& v : g_volumes) existing.push_back(v.first);
    }
    if (hook)
        for (const std::string& name : existing) hook(name);
}

void drop_disk(const Disk* disk) {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& v : g_volumes)
        if (v.second->disk.get() == disk) {
            v.second->gone = true;
            v.second->disk->kill();
        }
}

void drop_all() {
    std::lock_guard<std::mutex> lk(g_mutex);
    for (auto& v : g_volumes) {
        v.second->gone = true;
        v.second->disk->kill();
    }
}

std::vector<VolumeInfo> volumes() {
    std::lock_guard<std::mutex> lk(g_mutex);
    std::vector<VolumeInfo> out;
    for (auto& [name, v] : g_volumes) {
        VolumeInfo i;
        i.device = name;
        i.root = name + ":/";
        i.label = v->fs->label();
        i.type = v->fs->type();
        i.bytes = v->fs->bytes();
        i.present = v->usable();
        out.push_back(std::move(i));
    }
    return out;
}

int stat_path(const std::string& path, Stat& out) {
    std::shared_ptr<Volume> vol;
    std::string inner;
    const int r = split(path, vol, inner);
    if (r != 0) return r;
    return vol->fs->stat(inner, out);
}

int open_file(const std::string& path, FileHandle** out) {
    std::shared_ptr<Volume> vol;
    std::string inner;
    int r = split(path, vol, inner);
    if (r != 0) return r;
    std::unique_ptr<FileReader> reader;
    r = vol->fs->open(inner, reader);
    if (r != 0) return r;
    auto* f = new FileHandle();
    f->vol = std::move(vol);
    f->reader = std::move(reader);
    *out = f;
    return 0;
}

int64_t read_file(FileHandle* f, void* out, size_t length) {
    if (!f->vol->usable()) return -ENODEV;
    const int64_t n = f->reader->read(f->pos, out, length);
    if (n > 0) f->pos += (uint64_t)n;
    return n;
}

int64_t seek_file(FileHandle* f, int64_t offset, int whence) {
    int64_t base = 0;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = (int64_t)f->pos; break;
        case SEEK_END: base = (int64_t)f->reader->size(); break;
        default: return -EINVAL;
    }
    const int64_t to = base + offset;
    if (to < 0) return -EINVAL;
    f->pos = (uint64_t)to;  // past the end is allowed: reads there return 0
    return to;
}

uint64_t file_size(const FileHandle* f) { return f->reader->size(); }

size_t file_fragments(const FileHandle* f) { return f->reader->fragments(); }

std::string file_describe(const FileHandle* f) { return f->reader->describe(); }

void close_file(FileHandle* f) { delete f; }

int open_dir(const std::string& path, DirHandle** out) {
    std::shared_ptr<Volume> vol;
    std::string inner;
    int r = split(path, vol, inner);
    if (r != 0) return r;
    auto* d = new DirHandle();
    r = vol->fs->list(inner, d->items);
    if (r != 0) {
        delete d;
        return r;
    }
    d->vol = std::move(vol);
    *out = d;
    return 0;
}

bool next_in_dir(DirHandle* d, DirItem& item) {
    if (d->next >= d->items.size()) return false;
    item = d->items[d->next++];
    return true;
}

void reset_dir(DirHandle* d) { d->next = 0; }

void close_dir(DirHandle* d) { delete d; }

}  // namespace storage
