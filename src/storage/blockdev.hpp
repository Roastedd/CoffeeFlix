// A disk read in sectors, and the cached byte reader on top of it. Read-only: nothing in storage/ writes to a disk.
//
// Implementations of BlockDevice: a disk image file (tests, and the desktop stand-in) and the Wii U's raw USB device
// (platform/wiiu/usb_storage_wiiu.cpp). Everything above this (partitions, FAT, exFAT) is plain C++ and runs the same
// on the desktop, which is where it is tested against disk images made by the operating system's own formatting tools.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace storage {

class BlockDevice {
public:
    virtual ~BlockDevice() = default;
    virtual uint32_t sector_size() const = 0;  // bytes: 512 or 4096
    virtual uint64_t sector_count() const = 0; // 0 when the device does not say
    // The most sectors one read() may ask for.
    virtual uint32_t max_sectors() const = 0;
    // Reads `count` (1..max_sectors()) sectors from `lba` into `out` (count * sector_size() bytes).
    // 0 on success, else a negative errno: -EIO (the read failed), -ENODEV (the device is gone), -EAGAIN (not ready: a disk
    // that is spinning up).
    virtual int read(uint64_t lba, uint32_t count, void* out) = 0;
};

// A disk image file. `sector` is the sector size to present (512 unless the image is of a 4Kn disk).
std::shared_ptr<BlockDevice> open_image(const char* path, uint32_t sector = 512);

// Bytes of a disk, anywhere, with a small cache for the many short reads that tables and directories make. Long reads
// (file data) go straight to the device in the biggest pieces it takes. One reader at a time (the device is one), safe
// from any thread. A device that goes away (or fails again and again) turns the Disk "dead": every read then fails at
// once with -ENODEV, so a pulled drive can't leave a player waiting.
class Disk {
public:
    explicit Disk(std::shared_ptr<BlockDevice> device);

    uint32_t sector_size() const { return sector_; }
    uint64_t size() const { return size_; }  // bytes, 0 when unknown
    // 0 on success, else a negative errno.
    int read(uint64_t offset, void* out, size_t length);
    // File data: straight from the device in the exact sectors it needs, never through (or into) the metadata cache. A file that
    // lies in many small pieces would otherwise cost a 32 KB cache fill for each one.
    int read_data(uint64_t offset, void* out, size_t length);

    // Reads the first sector from the device itself (never from the cache): whether the disk is still there, and the
    // bytes of it, to tell a swapped disk from the one that was scanned. A disk that went "dead" from failed reads is read again here, and lives again when this succeeds.
    // -EAGAIN: it is there, but not ready (a hard disk spinning up).
    int ping(void* first_sector);

    // Dead: gone, or failing again and again. Killed (by kill()) is for good; a disk that only failed may come back (ping()).
    bool dead() const { return dead_.load() || killed_.load(); }
    // Whether the device answered a read within the last `ms` milliseconds: proof enough that it is still there (and the same).
    bool read_recently(int ms) const;
    void kill() { killed_ = true; }

    struct Stats {
        uint64_t requests = 0, bytes = 0, failures = 0, cache_hits = 0, retries = 0;
    };
    Stats stats() const;

private:
    struct Chunk {
        uint64_t index = ~0ull;
        uint64_t stamp = 0;
        std::vector<uint8_t> data;
    };
    int device_read(uint64_t lba, uint32_t count, void* out);  // with the failure bookkeeping; io_ held
    int cached(uint64_t offset, uint8_t* out, size_t length);  // io_ held
    int load_chunk(Chunk& c, uint64_t index);

    std::shared_ptr<BlockDevice> dev_;
    uint32_t sector_ = 512;
    uint64_t size_ = 0;
    std::atomic<bool> dead_{false}, killed_{false};
    std::atomic<uint32_t> last_ok_ms_{0};  // 32 bits: the console's CPU has no 64-bit atomics (a difference of two is wrap-safe)
    mutable std::mutex io_;
    std::vector<Chunk> chunks_;
    uint64_t clock_ = 0;
    int consecutive_failures_ = 0;
    Stats stats_;
};

}  // namespace storage
