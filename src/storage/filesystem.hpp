// Read-only views of the file systems found on a disk: FAT12/16/32 and exFAT (the ones PC-formatted USB sticks and
// disks carry). Paths are absolute and use '/', whatever the file system does inside ("/Movies/film.mkv").
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "storage/blockdev.hpp"

namespace storage {

struct Stat {
    bool dir = false;
    uint64_t size = 0;  // bytes; 64-bit all the way (exFAT files pass 4 GiB)
    int64_t mtime = 0;  // unix seconds (the card's local time, taken as it reads)
};

struct DirItem {
    std::string name;  // UTF-8
    Stat st;
};

class FileReader {
public:
    virtual ~FileReader() = default;
    virtual uint64_t size() const = 0;
    // Reads up to `length` bytes at `offset`: the count read (0 at or past the end), or a negative errno.
    virtual int64_t read(uint64_t offset, void* out, size_t length) = 0;
    // How many separate pieces the part of the file mapped so far lies in (for the log and the tests).
    virtual size_t fragments() const { return 0; }
    virtual std::string describe() const { return std::string(); }  // how the file is stored, for the log and the tests
};

class Filesystem {
public:
    virtual ~Filesystem() = default;
    virtual const char* type() const = 0;  // "FAT32", "exFAT"...
    virtual std::string label() const = 0; // "" when the volume has none
    virtual uint32_t serial() const = 0;   // volume serial number (never 0)
    virtual uint64_t bytes() const = 0;    // size of the volume
    // 0 on success, else a negative errno (-ENOENT, -ENOTDIR, -EISDIR, -EIO, -ENODEV...).
    // "" or a plain-words warning about the volume as it was found (NTFS: Windows did not close it cleanly).
    virtual std::string warning() const { return std::string(); }
    virtual int stat(const std::string& path, Stat& out) = 0;
    virtual int list(const std::string& path, std::vector<DirItem>& out) = 0;
    virtual int open(const std::string& path, std::unique_ptr<FileReader>& out) = 0;
};

// What was found on a disk.
struct Partition {
    int index = 0;           // 1-based as the partition table lists them; 0 for a disk with no table
    uint64_t offset = 0;     // bytes
    uint64_t bytes = 0;
    std::string scheme;      // "none", "MBR", "GPT"
    std::string type;        // "FAT32", "exFAT", "NTFS", "unknown"
    std::string label;
    std::unique_ptr<Filesystem> fs;  // null when this kind isn't readable
    std::string note;        // why not, in plain words (log, and the USB screen)
};

// Looks at the disk's first sector, its partition table (MBR with extended partitions, or GPT) and what each
// partition holds. `log` gets one line per step. Never writes.
std::vector<Partition> scan_disk(const std::shared_ptr<Disk>& disk, std::vector<std::string>* log = nullptr);

// Mounts the FAT or exFAT volume that starts at `offset`; null (with `why`) when it is not one.
std::unique_ptr<Filesystem> mount_fat(const std::shared_ptr<Disk>& disk, uint64_t offset, uint64_t bytes, std::string& why);

// Mounts the NTFS volume that starts at `offset` (read only, no journal replay); null (with `why`) when it is not one or is damaged.
std::unique_ptr<Filesystem> mount_ntfs(const std::shared_ptr<Disk>& disk, uint64_t offset, std::string& why);

// Exposed for the tests.
std::string utf16_to_utf8(const std::u16string& s);
int64_t dos_time_to_unix(uint16_t date, uint16_t time);
std::string fold_name(const std::string& utf8);  // for comparing names without case

}  // namespace storage
