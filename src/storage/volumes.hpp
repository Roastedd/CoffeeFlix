// The mounted USB volumes, by name, and the file operations on them. A volume's name is "usb" + its serial number (8 hex
// digits) + one more digit that tells two disks with the same serial apart: "usb3A1F9C2B0". Its files are
// "usb3A1F9C2B0:/Movies/film.mkv" everywhere in the app. The same disk gets the same name when it comes back, so a
// resume point or a recent file still finds it.
//
// This is the whole of what the Wii U's newlib "device" (platform/wiiu/usb_storage_wiiu.cpp) needs, and what the host
// tests drive; it has no console code in it. Every call returns 0 or a negative errno and is safe from any thread.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "storage/filesystem.hpp"

namespace storage {

struct VolumeInfo {
    std::string device;  // "usb3A1F9C2B0"
    std::string root;    // "usb3A1F9C2B0:/"
    std::string label;   // "" when it has none
    std::string type;    // "exFAT"
    uint64_t bytes = 0;
    bool present = true; // false once the disk was pulled (or went silent)
};

// Mounts a file system found by scan_disk() and returns its name. A volume that was mounted before (same serial,
// place and size) gets its old name back, and its old open files fail (their disk is gone).
std::string mount_volume(const std::shared_ptr<Disk>& disk, std::shared_ptr<Filesystem> fs, uint64_t partition_offset);
// Called (with the name) the first time a name is used, so the platform can make "usb3A1F9C2B0:" a path the C library
// understands. Names are never taken back: files still open may need them.
// It returns false when it can't (then the volume is not offered at all, rather than listed and unopenable).
void set_new_device_hook(std::function<bool(const std::string&)> hook);
// Marks every volume of this disk pulled; its open files and listings start to fail with -ENODEV at once.
void drop_disk(const Disk* disk);
void drop_all();
std::vector<VolumeInfo> volumes();

// "usb3A1F9C2B0:/..." (a path of this kind, whether or not the volume is there)
bool is_volume_path(const std::string& path);
std::string device_of(const std::string& path);
// What to give FFmpeg to open a local file: "usb3A1F9C2B0:/x.mkv" looks like a network protocol to it, so these get the
// "file:" prefix that makes it open the path as it is. Any other path is returned unchanged.
inline std::string ffmpeg_name(const std::string& path) { return is_volume_path(path) ? "file:" + path : path; }

int stat_path(const std::string& path, Stat& out);

struct FileHandle;
struct DirHandle;
int open_file(const std::string& path, FileHandle** out);
int64_t read_file(FileHandle* f, void* out, size_t length);
int64_t seek_file(FileHandle* f, int64_t offset, int whence);  // the new position, or -errno
uint64_t file_size(const FileHandle* f);
size_t file_fragments(const FileHandle* f);
std::string file_describe(const FileHandle* f);
void close_file(FileHandle* f);

int open_dir(const std::string& path, DirHandle** out);
bool next_in_dir(DirHandle* d, DirItem& item);  // false at the end
void reset_dir(DirHandle* d);
void close_dir(DirHandle* d);

}  // namespace storage
