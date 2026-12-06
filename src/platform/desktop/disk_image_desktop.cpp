// A disk image file as a BlockDevice: the desktop stand-in (COFFEEFLIX_FAKE_USB) and the reader tests. Not in the console
// build (its C library has no pread), where the raw USB device is the only kind of disk.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

#include "storage/blockdev.hpp"

namespace storage {

namespace {

class ImageDevice final : public BlockDevice {
public:
    ImageDevice(int fd, uint64_t bytes, uint32_t sector) : fd_(fd), sectors_(bytes / sector), sector_(sector) {}
    ~ImageDevice() override { ::close(fd_); }
    uint32_t sector_size() const override { return sector_; }
    uint64_t sector_count() const override { return sectors_; }
    uint32_t max_sectors() const override { return 256 * 1024 / sector_; }
    int read(uint64_t lba, uint32_t count, void* out) override {
        if (lba >= sectors_ || count > sectors_ - lba) return -EIO;
        size_t want = (size_t)count * sector_, got = 0;
        while (got < want) {
            ssize_t n = ::pread(fd_, (uint8_t*)out + got, want - got, (off_t)(lba * sector_ + got));
            if (n <= 0) return -EIO;
            got += (size_t)n;
        }
        return 0;
    }

private:
    int fd_;
    uint64_t sectors_;
    uint32_t sector_;
};

}  // namespace

std::shared_ptr<BlockDevice> open_image(const char* path, uint32_t sector) {
    int fd = ::open(path, O_RDONLY);
    if (fd < 0) return nullptr;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sector) {
        ::close(fd);
        return nullptr;
    }
    return std::make_shared<ImageDevice>(fd, (uint64_t)st.st_size, sector);
}

}  // namespace storage
