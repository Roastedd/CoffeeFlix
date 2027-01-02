#include "player/dvd.hpp"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <thread>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <limits>
#include <memory>
#include <vector>

#include "core/i18n.hpp"
#include "logger/logger.hpp"
#include "platform/usb_drive.hpp"

namespace player {

namespace {

constexpr int SECTOR = 2048;
constexpr int BUFFER_SIZE = 128 << 10;  // large reads suit the SD card and USB sticks

std::string upper(std::string s) {
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    return s;
}

bool ends_with_nocase(const std::string& s, const char* tail) {
    const size_t n = strlen(tail);
    return s.size() >= n && upper(s.substr(s.size() - n)) == upper(tail);
}

std::string base_name(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string dir_name(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t le32(const uint8_t* p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }

// Where a disc's bytes come from: an image (one file or its pieces), or the disc in a USB drive.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual int64_t size() const = 0;
    // Up to n bytes at `off`: the count read (0 at the end), or -1.
    virtual int64_t read_at(int64_t off, uint8_t* buf, int64_t n) = 0;
    // The source owns this result: a USB block scan can overwrite the platform's last error.
    virtual usbdrive::ReadError read_error() const { return usbdrive::READ_MEDIA; }
    // Only a physical whole-disc source can translate title extents to drive LBAs.
    virtual bool physical_drive() const { return false; }
    virtual bool physical_sector(int64_t, uint32_t&) const { return false; }
    virtual void set_title_ranges(const std::vector<usbdrive::TitleRange>&) {}

};

// One or more OS files read as one long run of bytes (a disc image cut in pieces for FAT32).
class FileSet : public ByteSource {
public:
    ~FileSet() {
        if (fd_ >= 0) close(fd_);
    }
    bool add(const std::string& path) {
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
        paths_.push_back(path);
        total_ += (int64_t)st.st_size;
        ends_.push_back(total_);
        return true;
    }
    int64_t size() const override { return total_; }
    int64_t read_at(int64_t off, uint8_t* buf, int64_t n) override {
        if (off < 0 || off >= total_ || n <= 0) return 0;
        const size_t i = (size_t)(std::upper_bound(ends_.begin(), ends_.end(), off) - ends_.begin());
        const int64_t start = i ? ends_[i - 1] : 0;
        n = std::min(n, ends_[i] - off);
        if (fd_ < 0 || open_ != i) {
            if (fd_ >= 0) close(fd_);
            fd_ = open(paths_[i].c_str(), O_RDONLY);
            open_ = i;
            if (fd_ < 0) return -1;
        }
        if (lseek(fd_, (off_t)(off - start), SEEK_SET) < 0) return -1;
        const ssize_t r = read(fd_, buf, (size_t)n);
        return r < 0 ? -1 : (int64_t)r;
    }

private:
    std::vector<std::string> paths_;
    std::vector<int64_t> ends_;  // where each file ends in the run
    int64_t total_ = 0;
    int fd_ = -1;
    size_t open_ = 0;
};

// Read only requested metadata sectors. Within an explicitly selected title
// extent, read ahead up to32 sectors while staying inside that physical extent.
class DriveSource : public ByteSource {
public:
    static constexpr uint32_t BLOCK = 32;
    DriveSource() : size_(usbdrive::disc_sectors() * usbdrive::SECTOR), cache_((size_t)BLOCK * usbdrive::SECTOR) {}
    int64_t size() const override { return size_; }
    bool physical_drive() const override { return true; }
    bool physical_sector(int64_t off, uint32_t& lba) const override {
        if (off < 0 || off >= size_ || off % usbdrive::SECTOR || off / usbdrive::SECTOR > std::numeric_limits<int32_t>::max())
            return false;
        lba = (uint32_t)(off / usbdrive::SECTOR);
        return true;
    }
    void set_title_ranges(const std::vector<usbdrive::TitleRange>& ranges) override {
        title_ranges_ = ranges;
        cached_ = -1;
        cached_count_ = 0;
    }
    int64_t read_at(int64_t off, uint8_t* buf, int64_t n) override {
        if (off < 0 || off >= size_ || n <= 0) return 0;
        n = std::min(n, size_ - off);
        const int64_t sector = off / usbdrive::SECTOR;
        if (cached_ < 0 || sector < cached_ || sector >= cached_ + cached_count_) {
            const int64_t sectors = size_ / usbdrive::SECTOR;
            const int64_t wanted = std::min<int64_t>(n, (int64_t)BLOCK * usbdrive::SECTOR) + off % usbdrive::SECTOR;
            uint32_t count = (uint32_t)std::min<int64_t>(BLOCK, (wanted + usbdrive::SECTOR - 1) / usbdrive::SECTOR);
            for (const auto& range : title_ranges_) {
                const uint64_t end = (uint64_t)range.first_lba + range.sectors;
                if (sector >= range.first_lba && (uint64_t)sector < end) {
                    count = (uint32_t)std::min<uint64_t>(BLOCK, end - sector);
                    break;
                }
            }
            count = (uint32_t)std::min<int64_t>(count, sectors - sector);
            bad_ = 0;
            std::fill(errors_, errors_ + BLOCK, usbdrive::READ_OK);
            if (!usbdrive::read((uint32_t)sector, count, cache_.data())) {
                uint32_t good = 0;
                for (uint32_t i = 0; i < count; i++) {
                    if (read_sector((uint32_t)sector + i, cache_.data() + (size_t)i * usbdrive::SECTOR)) {
                        good++;
                    } else {
                        bad_ |= 1u << i;
                        errors_[i] = usbdrive::last_error();
                        memset(cache_.data() + (size_t)i * usbdrive::SECTOR, 0, usbdrive::SECTOR);
                    }
                }
                log_message(good == count ? LOG_OK : LOG_WARNING, "USB", "Sectors %lld-%lld read one by one: %u of %u readable",
                            (long long)sector, (long long)sector + count - 1, good, count);
            }
            cached_ = sector;
            cached_count_ = count;
        }
        const int64_t index = sector - cached_;
        if (bad_ & (1u << index)) {
            last_error_ = errors_[index];
            return -1;
        }
        last_error_ = usbdrive::READ_OK;
        const int64_t in_block = off - cached_ * usbdrive::SECTOR;
        n = std::min(n, (int64_t)cached_count_ * usbdrive::SECTOR - in_block);
        for (int64_t k = index + 1; k < (int64_t)cached_count_; k++)
            if (bad_ & (1u << k)) {
                n = std::min(n, k * usbdrive::SECTOR - in_block);
                break;
            }
        memcpy(buf, cache_.data() + in_block, (size_t)n);
        return n;
    }
    usbdrive::ReadError read_error() const override { return last_error_; }
private:
    static bool read_sector(uint32_t lba, uint8_t* out) {
        for (int attempt = 0; attempt < 3; attempt++) {
            if (usbdrive::read(lba, 1, out)) return true;
            if (usbdrive::last_error() == usbdrive::READ_PROTECTED) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(attempt == 0 ? 150 : 400));
        }
        return false;
    }
    int64_t size_;
    std::vector<uint8_t> cache_;
    std::vector<usbdrive::TitleRange> title_ranges_;
    int64_t cached_ = -1;
    uint32_t cached_count_ = 0, bad_ = 0;
    usbdrive::ReadError errors_[BLOCK] = {};
    usbdrive::ReadError last_error_ = usbdrive::READ_OK;
};

// A file of the disc: pieces of a FileSet (an image's extent, or a plain file of a folder).
struct DiscFile {
    struct Segment {
        std::shared_ptr<ByteSource> src;
        int64_t off, len;
    };
    std::vector<Segment> segs;
    int64_t size = 0;

    void add(std::shared_ptr<ByteSource> src, int64_t off, int64_t len) {
        segs.push_back({std::move(src), off, len});
        size += len;
    }
    void add(const DiscFile& other) {
        for (const Segment& s : other.segs) add(s.src, s.off, s.len);
    }
    // Up to n bytes at `pos`: the count read (0 at the end), or -1.
    int64_t read_at(int64_t pos, uint8_t* buf, int64_t n) const {
        int64_t start = 0;
        for (const Segment& s : segs) {
            if (pos < start + s.len) return s.src->read_at(s.off + pos - start, buf, std::min(n, start + s.len - pos));
            start += s.len;
        }
        return 0;
    }
};

usbdrive::ReadError source_error(const DiscFile& f, int64_t pos) {
    for (const auto& s : f.segs) {
        if (pos < s.len) return s.src->read_error();
        pos -= s.len;
    }
    return usbdrive::READ_MEDIA;
}

bool read_exact(const DiscFile& f, int64_t pos, uint8_t* buf, int64_t n, usbdrive::ReadError* error = nullptr) {
    while (n > 0) {
        const int64_t r = f.read_at(pos, buf, n);
        if (r <= 0) {
            if (error) *error = source_error(f, pos);
            return false;
        }
        pos += r;
        buf += r;
        n -= r;
    }
    return true;
}

bool load_file(const DiscFile& f, std::vector<uint8_t>& out) {
    if (f.size <= 0 || f.size > (16 << 20)) return false;
    out.resize((size_t)f.size);
    return read_exact(f, 0, out.data(), f.size);
}

// The files of the VIDEO_TS folder of a disc, by upper-case name.
using Files = std::map<std::string, DiscFile>;

enum class DiscError { NONE, UNREADABLE, NO_FILM, PROTECTED };

// ISO 9660 (every DVD image carries it next to its UDF): volume descriptor, then directory records.
struct IsoEntry {
    std::string name;
    uint32_t lba = 0, size = 0;
    bool dir = false;
};

bool iso_list(ByteSource& img, uint32_t lba, uint32_t size, std::vector<IsoEntry>& out, bool joliet = false) {
    if (size == 0 || size > (1 << 20)) return false;
    std::vector<uint8_t> b(size);
    int64_t got = 0;
    while (got < (int64_t)size) {
        const int64_t r = img.read_at((int64_t)lba * SECTOR + got, b.data() + got, (int64_t)size - got);
        if (r <= 0) return false;
        got += r;
    }
    for (size_t p = 0; p + 34 <= b.size();) {
        const uint8_t len = b[p];
        if (len == 0) {  // records do not cross a sector: the rest of it is empty
            p = (p / SECTOR + 1) * SECTOR;
            continue;
        }
        if (p + len > b.size() || len < 34) break;
        const uint8_t name_len = b[p + 32];
        if (33u + name_len > len) break;
        IsoEntry e;
        e.lba = le32(&b[p + 2]);
        e.size = le32(&b[p + 10]);
        e.dir = (b[p + 25] & 2) != 0;
        if (!(name_len == 1 && (b[p + 33] == 0 || b[p + 33] == 1))) {  // not "." or ".."
            if (joliet) {  // UCS-2 big-endian, as UTF-8
                for (size_t k = 0; k + 1 < name_len; k += 2) {
                    const uint32_t ch = (uint32_t)b[p + 33 + k] << 8 | b[p + 34 + k];
                    if (ch < 0x80) {
                        e.name += (char)ch;
                    } else if (ch < 0x800) {
                        e.name += (char)(0xC0 | (ch >> 6));
                        e.name += (char)(0x80 | (ch & 0x3F));
                    } else {
                        e.name += (char)(0xE0 | (ch >> 12));
                        e.name += (char)(0x80 | ((ch >> 6) & 0x3F));
                        e.name += (char)(0x80 | (ch & 0x3F));
                    }
                }
            } else {
                e.name.assign((const char*)&b[p + 33], name_len);
            }
            const size_t semi = e.name.find(';');
            if (semi != std::string::npos) e.name.resize(semi);
            if (!e.name.empty() && e.name.back() == '.') e.name.pop_back();
            out.push_back(std::move(e));
        }
        p += len;
    }
    return true;
}

// n bytes at `off` of an image (a read can stop at the end of one of its pieces).
bool img_read(ByteSource& img, int64_t off, uint8_t* buf, int64_t n) {
    while (n > 0) {
        const int64_t r = img.read_at(off, buf, n);
        if (r <= 0) return false;
        off += r;
        buf += r;
        n -= r;
    }
    return true;
}

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
uint64_t le64(const uint8_t* p) { return (uint64_t)le32(p + 4) << 32 | le32(p); }

// --- UDF: what DVD-Video discs are written in. Images made without an ISO 9660 side are read through it. ----

struct UdfExtent {
    int64_t off, len;  // bytes of the image
};

// A file entry's data: where its pieces are, and whether it is a folder. UDF 1.02 (what DVD-Video uses) and
// the extended entries of later versions; data kept inside the entry (small folders) too.
bool udf_entry(ByteSource& img, uint32_t part_start, uint32_t lbn, std::vector<UdfExtent>& out, bool& dir, int64_t& size) {
    uint8_t e[SECTOR];
    if (!img_read(img, ((int64_t)part_start + lbn) * SECTOR, e, SECTOR)) return false;
    const uint16_t tag = le16(e);
    if (tag != 261 && tag != 266) return false;
    dir = e[16 + 11] == 4;
    size = (int64_t)le64(e + 56);
    const int ad_type = le16(e + 16 + 18) & 7;
    const uint32_t l_ea = le32(e + (tag == 261 ? 168 : 208)), l_ad = le32(e + (tag == 261 ? 172 : 212));
    const uint32_t ads = (tag == 261 ? 176 : 216) + l_ea;
    if (ads + l_ad > SECTOR) return false;
    if (ad_type == 3) {  // the data itself, inside the entry
        out.push_back({((int64_t)part_start + lbn) * SECTOR + ads, (int64_t)l_ad});
        return true;
    }
    const uint32_t step = ad_type == 0 ? 8 : ad_type == 1 ? 16 : 0;
    if (!step) return false;
    int64_t left = size;
    for (uint32_t p = ads; p + step <= ads + l_ad && left > 0; p += step) {
        const uint32_t raw = le32(e + p);
        const int64_t len = raw & 0x3FFFFFFF;
        if (len == 0) break;
        if ((raw >> 30) == 3) break;  // more descriptors elsewhere: not on a DVD
        const uint32_t at = le32(e + p + 4);
        if ((raw >> 30) == 0) out.push_back({((int64_t)part_start + at) * SECTOR, std::min(len, left)});
        left -= len;
    }
    return true;
}

struct UdfName {
    std::string name;
    uint32_t lbn = 0;
    bool dir = false;
};

bool udf_list(ByteSource& img, uint32_t part_start, uint32_t lbn, std::vector<UdfName>& out) {
    std::vector<UdfExtent> ext;
    bool dir = false;
    int64_t size = 0;
    if (!udf_entry(img, part_start, lbn, ext, dir, size) || !dir || size <= 0 || size > (1 << 20)) return false;
    std::vector<uint8_t> d;
    for (const UdfExtent& x : ext) {
        const size_t at = d.size();
        d.resize(at + (size_t)x.len);
        if (!img_read(img, x.off, d.data() + at, x.len)) return false;
    }
    for (size_t p = 0; p + 38 <= d.size();) {
        if (le16(&d[p]) != 257) break;  // a file identifier descriptor
        const uint8_t chars = d[p + 18], l_fi = d[p + 19];
        const uint16_t l_iu = le16(&d[p + 36]);
        const size_t name_at = p + 38 + l_iu;
        if (name_at + l_fi > d.size()) break;
        if (!(chars & (4 | 8)) && l_fi > 1) {  // not deleted, not the parent
            UdfName n;
            n.lbn = le32(&d[p + 24]);
            n.dir = (chars & 2) != 0;
            const uint8_t comp = d[name_at];
            for (size_t i = name_at + 1; i < name_at + l_fi; i += comp == 16 ? 2 : 1)
                n.name += (char)(comp == 16 ? (i + 1 < name_at + l_fi ? d[i + 1] : 0) : d[i]);
            out.push_back(std::move(n));
        }
        p += (38 + l_iu + l_fi + 3) & ~(size_t)3;
    }
    return true;
}

// Where a UDF volume's partition starts and its root folder is (logical block numbers inside the partition).
bool udf_locate(ByteSource& img, uint32_t& part_start, uint32_t& root_lbn) {
    uint8_t b[SECTOR];
    if (!img_read(img, 256LL * SECTOR, b, SECTOR) || le16(b) != 2) return false;  // the anchor
    const uint32_t vds_len = le32(b + 16), vds_at = le32(b + 20);
    uint32_t fsd_lbn = 0;
    bool have_part = false, have_volume = false;
    for (uint32_t i = 0; i < std::min<uint32_t>(vds_len / SECTOR, 64); i++) {
        if (!img_read(img, ((int64_t)vds_at + i) * SECTOR, b, SECTOR)) return false;
        const uint16_t tag = le16(b);
        if (tag == 5 && !have_part) {  // partition
            part_start = le32(b + 188);
            have_part = true;
        } else if (tag == 6) {  // logical volume: where its file set is
            fsd_lbn = le32(b + 248 + 4);
            have_volume = true;
        } else if (tag == 8) {
            break;
        }
    }
    if (!have_part || !have_volume) return false;
    if (!img_read(img, ((int64_t)part_start + fsd_lbn) * SECTOR, b, SECTOR) || le16(b) != 256) return false;
    root_lbn = le32(b + 400 + 4);
    return true;
}

DiscError udf_files(const std::shared_ptr<ByteSource>& img, Files& files) {
    uint8_t b[SECTOR];
    if (!img_read(*img, 256LL * SECTOR, b, SECTOR) || le16(b) != 2) return DiscError::UNREADABLE;  // the anchor
    const uint32_t vds_len = le32(b + 16), vds_at = le32(b + 20);
    uint32_t part_start = 0, fsd_lbn = 0;
    bool have_part = false, have_volume = false;
    for (uint32_t i = 0; i < std::min<uint32_t>(vds_len / SECTOR, 64); i++) {
        if (!img_read(*img, ((int64_t)vds_at + i) * SECTOR, b, SECTOR)) return DiscError::UNREADABLE;
        const uint16_t tag = le16(b);
        if (tag == 5 && !have_part) {  // partition
            part_start = le32(b + 188);
            have_part = true;
        } else if (tag == 6) {  // logical volume: where its file set is
            fsd_lbn = le32(b + 248 + 4);
            have_volume = true;
        } else if (tag == 8) {
            break;
        }
    }
    if (!have_part || !have_volume) return DiscError::UNREADABLE;
    if (!img_read(*img, ((int64_t)part_start + fsd_lbn) * SECTOR, b, SECTOR) || le16(b) != 256) return DiscError::UNREADABLE;
    std::vector<UdfName> root;
    if (!udf_list(*img, part_start, le32(b + 400 + 4), root)) return DiscError::UNREADABLE;
    const UdfName* video_ts = nullptr;
    for (const UdfName& n : root)
        if (n.dir && upper(n.name) == "VIDEO_TS") video_ts = &n;
    if (!video_ts) return DiscError::NO_FILM;
    std::vector<UdfName> list;
    if (!udf_list(*img, part_start, video_ts->lbn, list)) return DiscError::UNREADABLE;
    for (const UdfName& n : list) {
        if (n.dir) continue;
        std::vector<UdfExtent> ext;
        bool dir = false;
        int64_t size = 0;
        if (!udf_entry(*img, part_start, n.lbn, ext, dir, size) || ext.empty()) continue;
        DiscFile f;
        for (const UdfExtent& x : ext) f.add(img, x.off, x.len);
        files[upper(n.name)] = std::move(f);
    }
    return files.empty() ? DiscError::NO_FILM : DiscError::NONE;
}

DiscError iso9660_files(const std::shared_ptr<ByteSource>& img, Files& files) {
    // The primary volume descriptor (type 1) is among the first few of sector 16 on.
    uint8_t pvd[SECTOR];
    bool found = false;
    for (int s = 16; s < 24 && !found; s++) {
        if (!img_read(*img, (int64_t)s * SECTOR, pvd, SECTOR)) return DiscError::UNREADABLE;
        if (memcmp(pvd + 1, "CD001", 5) != 0) return DiscError::UNREADABLE;
        if (pvd[0] == 255) break;
        found = pvd[0] == 1;
    }
    if (!found) return DiscError::UNREADABLE;

    std::vector<IsoEntry> root;
    if (!iso_list(*img, le32(pvd + 156 + 2), le32(pvd + 156 + 10), root)) return DiscError::UNREADABLE;
    const IsoEntry* video_ts = nullptr;
    for (const IsoEntry& e : root)
        if (e.dir && upper(e.name) == "VIDEO_TS") video_ts = &e;
    if (!video_ts) return DiscError::NO_FILM;
    std::vector<IsoEntry> list;
    if (!iso_list(*img, video_ts->lba, video_ts->size, list)) return DiscError::UNREADABLE;
    for (const IsoEntry& e : list) {
        if (e.dir || e.size == 0) continue;
        DiscFile f;
        f.add(img, (int64_t)e.lba * SECTOR, e.size);
        files[upper(e.name)] = std::move(f);
    }
    return files.empty() ? DiscError::NO_FILM : DiscError::NONE;
}

std::shared_ptr<ByteSource> image_of(const std::string& path) {
    if (path == DVD_DRIVE_PATH) return std::make_shared<DriveSource>();
    auto img = std::make_shared<FileSet>();
    if (ends_with_nocase(path, ".001")) {  // an image cut in pieces: Name.iso.001, .002 ...
        const std::string stem = path.substr(0, path.size() - 3);
        for (int i = 1; i < 1000; i++) {
            char tail[8];
            snprintf(tail, sizeof(tail), "%03d", i);
            if (!img->add(stem + tail)) break;
        }
    } else {
        img->add(path);
    }
    return img;
}

DiscError open_iso(const std::string& path, Files& files) {
    const std::shared_ptr<ByteSource> img = image_of(path);
    if (img->size() < 257 * SECTOR) return DiscError::UNREADABLE;
    // ISO 9660 first (every disc made for players carries it), else the UDF it is written in.
    const DiscError iso = iso9660_files(img, files);
    if (iso == DiscError::NONE) return iso;
    files.clear();
    const DiscError udf = udf_files(img, files);
    return udf == DiscError::NONE || iso == DiscError::UNREADABLE ? udf : iso;
}

DiscError open_folder(const std::string& ifo_path, Files& files) {
    const std::string dir = dir_name(ifo_path);
    DIR* d = opendir(dir.c_str());
    if (!d) return DiscError::UNREADABLE;
    while (dirent* de = readdir(d)) {
        auto src = std::make_shared<FileSet>();
        if (!src->add(dir + "/" + de->d_name)) continue;
        DiscFile f;
        f.add(src, 0, src->size());
        files[upper(de->d_name)] = std::move(f);
    }
    closedir(d);
    return files.empty() ? DiscError::NO_FILM : DiscError::NONE;
}

// --- any file of a disc: a data disc is a collection of videos and music --------------------------------------------------

struct Tree {
    std::shared_ptr<ByteSource> img;
    bool udf = false, joliet = false;
    uint32_t root_lba = 0, root_size = 0;   // ISO 9660
    uint32_t part_start = 0, root_lbn = 0;  // UDF
};

// The disc's own folder tree: ISO 9660 (its Joliet one, with long names, when it has it), else UDF.
bool open_tree(const std::string& disc, Tree& t) {
    t.img = image_of(disc);
    if (t.img->size() < 17 * SECTOR) return false;
    uint8_t d[SECTOR];
    bool have_primary = false, have_joliet = false;
    uint32_t primary_lba = 0, primary_size = 0, joliet_lba = 0, joliet_size = 0;
    for (int s = 16; s < 48; s++) {
        if (!img_read(*t.img, (int64_t)s * SECTOR, d, SECTOR) || memcmp(d + 1, "CD001", 5) != 0 || d[0] == 255) break;
        if (d[0] == 1 && !have_primary) {
            have_primary = true;
            primary_lba = le32(d + 156 + 2);
            primary_size = le32(d + 156 + 10);
        } else if (d[0] == 2 && d[88] == '%' && d[89] == '/' && (d[90] == '@' || d[90] == 'C' || d[90] == 'E') && !have_joliet) {
            have_joliet = true;
            joliet_lba = le32(d + 156 + 2);
            joliet_size = le32(d + 156 + 10);
        }
    }
    if (have_joliet || have_primary) {
        t.joliet = have_joliet;
        t.root_lba = have_joliet ? joliet_lba : primary_lba;
        t.root_size = have_joliet ? joliet_size : primary_size;
        return true;
    }
    t.udf = true;
    return udf_locate(*t.img, t.part_start, t.root_lbn);
}

struct Node {
    std::string name;
    bool dir = false;
    int64_t size = 0;
    uint32_t lba = 0, size32 = 0, lbn = 0;
};

bool tree_children(Tree& t, bool root, const Node& at, std::vector<Node>& out) {
    if (!t.udf) {
        std::vector<IsoEntry> list;
        if (!iso_list(*t.img, root ? t.root_lba : at.lba, root ? t.root_size : at.size32, list, t.joliet)) return false;
        for (const IsoEntry& e : list) {
            Node n;
            n.name = e.name;
            n.dir = e.dir;
            n.size = e.size;
            n.lba = e.lba;
            n.size32 = e.size;
            out.push_back(std::move(n));
        }
        return true;
    }
    std::vector<UdfName> list;
    if (!udf_list(*t.img, t.part_start, root ? t.root_lbn : at.lbn, list)) return false;
    for (const UdfName& u : list) {
        Node n;
        n.name = u.name;
        n.dir = u.dir;
        n.lbn = u.lbn;
        out.push_back(std::move(n));
    }
    return true;
}

// The node at `path` ("/Movies/film.mkv"); the root for "/" or "".
bool tree_find(Tree& t, const std::string& path, Node& found, bool& root) {
    root = true;
    Node cur;
    size_t at = 0;
    while (at < path.size()) {
        const size_t slash = path.find('/', at);
        const std::string comp = path.substr(at, slash == std::string::npos ? std::string::npos : slash - at);
        at = slash == std::string::npos ? path.size() : slash + 1;
        if (comp.empty()) continue;
        std::vector<Node> kids;
        if (!tree_children(t, root, cur, kids)) return false;
        bool ok = false;
        for (Node& k : kids)
            if (upper(k.name) == upper(comp)) {
                cur = k;
                ok = true;
                break;
            }
        if (!ok) return false;
        root = false;
    }
    found = cur;
    return true;
}

struct FileStream {
    DiscFile file;
    int64_t pos = 0;
    int skipped = 0;
    const std::atomic<bool>* abort = nullptr;
};

int file_read_packet(void* opaque, uint8_t* buf, int size) {
    auto* s = (FileStream*)opaque;
    for (int tries = 0; tries < 16; tries++) {
        if (s->abort && s->abort->load()) return AVERROR_EXIT;
        if (s->pos >= s->file.size) return AVERROR_EOF;
        const int64_t n = s->file.read_at(s->pos, buf, std::min<int64_t>(size, s->file.size - s->pos));
        if (n > 0) {
            s->pos += n;
            return (int)n;
        }
        if (n == 0) return AVERROR_EOF;
        // A sector that cannot be read: skipped (a scratch costs a glitch, not the film), up to a point.
        s->pos += SECTOR - (s->pos % SECTOR);
        if (++s->skipped == 1 || s->skipped % 50 == 0) log_message(LOG_WARNING, "DVD", "%d unreadable sector(s) of the file skipped", s->skipped);
        if (s->skipped > 400) return AVERROR(EIO);
    }
    return AVERROR(EIO);
}

int64_t file_seek(void* opaque, int64_t offset, int whence) {
    auto* s = (FileStream*)opaque;
    if (whence & AVSEEK_SIZE) return s->file.size;
    int64_t to;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: to = offset; break;
        case SEEK_CUR: to = s->pos + offset; break;
        case SEEK_END: to = s->file.size + offset; break;
        default: return AVERROR(EINVAL);
    }
    if (to < 0) return AVERROR(EINVAL);
    s->pos = to > s->file.size ? s->file.size : to;
    return s->pos;
}

// --- the tables -------------------------------------------------------------------------------

struct Cell {
    int64_t first = 0, last = 0;  // sectors of the title's VOBs, inclusive
    double seconds = 0;
};

struct Audio {
    int kind = 0;    // 0 AC-3, 1 DTS, 2 LPCM, 3 MPEG audio
    int number = 0;  // the number in the stream's id (0x80 + n for AC-3 ...)
    std::string language;
};

struct Subpicture {
    int number = 0;  // the number in the stream's id (0x20 + n)
    std::string language;
};

struct Title {
    int vts = 0, pgc = 0;
    double seconds = 0;
    std::vector<Cell> cells;
    std::vector<double> chapters;  // where each chapter starts, in seconds of the title
    std::vector<Audio> audio;
    std::vector<Subpicture> subs;
    uint32_t palette[16] = {};  // the subtitles' colours, 0xRRGGBB
    bool has_palette = false;
};

// A colour of the disc's subtitle palette (Y, Cr, Cb) as 0xRRGGBB.
uint32_t palette_rgb(const uint8_t* e) {
    const double y = e[1], cr = e[2] - 128.0, cb = e[3] - 128.0;
    auto c = [](double v) { return (uint32_t)std::clamp((int)std::lround(v), 0, 255); };
    return c(y + 1.402 * cr) << 16 | c(y - 0.344136 * cb - 0.714136 * cr) << 8 | c(y + 1.772 * cb);
}

double bcd_time(const uint8_t* p) {
    auto bcd = [](uint8_t v) { return (v >> 4) * 10 + (v & 15); };
    const int fps_code = p[3] >> 6;
    const double fps = fps_code == 1 ? 25.0 : fps_code == 3 ? 29.97 : 0.0;
    return bcd(p[0]) * 3600.0 + bcd(p[1]) * 60.0 + bcd(p[2]) + (fps > 0 ? bcd(p[3] & 0x3F) / fps : 0.0);
}

// The title VOBs of title set `vts`, as one run of sectors.
bool vob_run(const Files& files, int vts, DiscFile& out) {
    for (int k = 1; k <= 9; k++) {
        char name[24];
        snprintf(name, sizeof(name), "VTS_%02d_%d.VOB", vts, k);
        auto it = files.find(name);
        if (it == files.end()) break;
        out.add(it->second);
    }
    return out.size >= SECTOR;
}

// Every title (entry program chain) of title set `vts` into `out`.
void titles_of(const Files& files, int vts, std::vector<Title>& out) {
    // The IFO, else its copy (BUP) when the IFO cannot be read or is not right (a scratch, or a protection that damages it).
    std::vector<uint8_t> ifo;
    for (const char* ext : {"IFO", "BUP"}) {
        char name[24];
        snprintf(name, sizeof(name), "VTS_%02d_0.%s", vts, ext);
        auto it = files.find(name);
        if (it == files.end()) continue;
        ifo.clear();
        if (load_file(it->second, ifo) && ifo.size() >= 0x260 && memcmp(ifo.data(), "DVDVIDEO-VTS", 12) == 0) break;
        ifo.clear();
    }
    if (ifo.empty()) return;

    const uint64_t pgcit_at = (uint64_t)be32(&ifo[0xCC]) * SECTOR;
    if (be32(&ifo[0xCC]) == 0 || pgcit_at + 8 > ifo.size()) return;
    const uint8_t* pgcit = &ifo[pgcit_at];
    const size_t pgcit_size = ifo.size() - pgcit_at;
    const int count = be16(pgcit);

    const bool wide = ((ifo[0x200] >> 2) & 3) == 3;  // 16:9 picture: the subtitles made for it
    // ...and its subtitles: the language of each.
    const int n_subp = std::min<int>(be16(&ifo[0x254]), 32);
    std::vector<std::string> subp_lang(n_subp);
    for (int i = 0; i < n_subp && 0x256 + 6 * i + 6 <= (int)ifo.size(); i++) {
        const uint8_t* a = &ifo[0x256 + 6 * i];
        if ((a[0] & 3) == 1 && std::isalpha(a[2]) && std::isalpha(a[3])) {
            subp_lang[i] += (char)std::tolower(a[2]);
            subp_lang[i] += (char)std::tolower(a[3]);
        }
    }

    // What the disc says about its sound: the attribute of each stream.
    const int n_audio = std::min<int>(be16(&ifo[0x202]), 8);
    std::vector<Audio> attrs(n_audio);
    std::vector<bool> attr_ok(n_audio, false);
    for (int i = 0; i < n_audio; i++) {
        const uint8_t* a = &ifo[0x204 + 8 * i];
        const int coding = a[0] >> 5;
        switch (coding) {
            case 0: attrs[i].kind = 0; attr_ok[i] = true; break;
            case 6: attrs[i].kind = 1; attr_ok[i] = true; break;
            case 4: attrs[i].kind = 2; attr_ok[i] = true; break;
            case 2:
            case 3: attrs[i].kind = 3; attr_ok[i] = true; break;
        }
        if (((a[0] >> 2) & 3) == 1 && std::isalpha(a[2]) && std::isalpha(a[3])) {
            attrs[i].language += (char)std::tolower(a[2]);
            attrs[i].language += (char)std::tolower(a[3]);
        }
    }

    for (int i = 0; i < count && 8 + 8 * (i + 1) <= (int)pgcit_size; i++) {
        const uint8_t* srp = pgcit + 8 + 8 * i;
        if (!(srp[0] & 0x80)) continue;  // not a title's entry
        const uint32_t start = be32(srp + 4);
        if ((uint64_t)start + 0xEC > pgcit_size) continue;
        const uint8_t* pgc = pgcit + start;
        const size_t pgc_size = pgcit_size - start;
        const int n_cells = pgc[3];
        const uint16_t cells_at = be16(pgc + 0xE8);
        if (n_cells == 0 || cells_at == 0 || (size_t)cells_at + 24u * n_cells > pgc_size) continue;

        Title t;
        t.vts = vts;
        t.pgc = i + 1;
        std::vector<double> cell_start(n_cells + 1, 0.0);  // seconds of the title before each cell
        for (int c = 0; c < n_cells; c++) {
            cell_start[c] = t.seconds;
            const uint8_t* e = pgc + cells_at + 24 * c;
            const int block_mode = e[0] >> 6, block_type = (e[0] >> 4) & 3;
            if (block_type == 1 && block_mode != 1) continue;  // another angle's cell: the first angle only
            Cell cell;
            cell.first = be32(e + 8);
            cell.last = be32(e + 0x14);
            cell.seconds = bcd_time(e + 4);
            if (cell.last < cell.first) continue;
            t.seconds += cell.seconds;
            t.cells.push_back(cell);
        }
        cell_start[n_cells] = t.seconds;
        if (t.cells.empty()) continue;

        // Chapters: each program of the chain starts at one of its cells.
        const int n_programs = pgc[2];
        const uint16_t programs_at = be16(pgc + 0xE6);
        if (programs_at != 0 && (size_t)programs_at + n_programs <= pgc_size) {
            for (int p = 0; p < n_programs; p++) {
                const int cell_no = pgc[programs_at + p];  // counted from 1
                if (cell_no < 1 || cell_no > n_cells) continue;
                const double at = cell_start[cell_no - 1];
                if (t.chapters.empty() || at > t.chapters.back() + 0.5) t.chapters.push_back(at);
            }
        }
        if (t.chapters.empty() || t.chapters.front() > 0.5) t.chapters.insert(t.chapters.begin(), 0.0);

        // The subtitles this chain shows, under which number (the one made for the picture's shape).
        for (int a = 0; a < n_subp; a++) {
            const uint32_t ctrl = be32(pgc + 0x1C + 4 * a);
            if (!(ctrl >> 31)) continue;
            Subpicture sp;
            sp.number = wide ? (ctrl >> 16) & 0x1F : (ctrl >> 24) & 0x1F;
            sp.language = subp_lang[a];
            bool seen = false;
            for (const Subpicture& o : t.subs) seen = seen || o.number == sp.number;
            if (!seen) t.subs.push_back(sp);
        }
        for (int c = 0; c < 16; c++) {
            t.palette[c] = palette_rgb(pgc + 0xA4 + 4 * c);
            t.has_palette = t.has_palette || t.palette[c] != 0;
        }

        // Which of the sound streams this chain plays, and under which number.
        bool any = false;
        for (int a = 0; a < n_audio; a++) {
            const uint16_t ctrl = be16(pgc + 0x0C + 2 * a);
            if (!(ctrl >> 15) || !attr_ok[a]) continue;
            Audio au = attrs[a];
            au.number = (ctrl >> 8) & 7;
            t.audio.push_back(au);
            any = true;
        }
        if (!any)
            for (int a = 0; a < n_audio; a++)
                if (attr_ok[a]) {
                    Audio au = attrs[a];
                    au.number = a;
                    t.audio.push_back(au);
                }
        out.push_back(std::move(t));
    }
}

// Map only selected cell/segment intersections to physical disc sectors. A
// fragment's first sector is its key anchor, so a cell/key change cannot inherit
// a previous cell's key. Ambiguous overlaps disable the optimization entirely.
std::vector<usbdrive::TitleRange> physical_title_ranges(const DiscFile& vobs, const std::vector<Cell>& cells) {
    std::vector<usbdrive::TitleRange> ranges;
    constexpr uint64_t LIMIT = (uint64_t)std::numeric_limits<int32_t>::max();
    for (const Cell& cell : cells) {
        if (cell.first < 0 || cell.last < cell.first || cell.first >= vobs.size / SECTOR) continue;
        const int64_t from = cell.first * SECTOR;
        const int64_t end = (std::min<int64_t>(cell.last, vobs.size / SECTOR - 1) + 1) * SECTOR;
        int64_t start = 0;
        for (const auto& seg : vobs.segs) {
            if (seg.off < 0 || seg.len < 0 || start > std::numeric_limits<int64_t>::max() - seg.len) return {};
            const int64_t a = std::max(from, start), b = std::min(end, start + seg.len);
            if (a < b) {
                if ((a - start) % SECTOR || (b - a) % SECTOR || seg.off > std::numeric_limits<int64_t>::max() - (b - start)) return {};
                const int64_t physical = seg.off + a - start;
                uint32_t first = 0, last = 0;
                const uint64_t count = (uint64_t)(b - a) / SECTOR;
                if (!count || !seg.src->physical_sector(physical, first) ||
                    !seg.src->physical_sector(physical + (int64_t)(count - 1) * SECTOR, last) ||
                    (uint64_t)first + count - 1 != last || (uint64_t)first + count > LIMIT) return {};
                ranges.push_back({first, (uint32_t)count, first});
                if (ranges.size() > 4096) return {};
            }
            start += seg.len;
        }
    }
    std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) {
        return a.first_lba != b.first_lba ? a.first_lba < b.first_lba : a.sectors < b.sectors;
    });
    std::vector<usbdrive::TitleRange> unique;
    for (const auto& range : ranges) {
        if (!unique.empty()) {
            auto& previous = unique.back();
            const uint64_t end = (uint64_t)previous.first_lba + previous.sectors;
            if (range.first_lba < end && range.title_lba != previous.title_lba) {
                log_message(LOG_WARNING, "DVD", "Overlapping title extents use different key anchors; keeping conservative reads.");
                return {};
            }
            if (range.first_lba <= end && range.title_lba == previous.title_lba) {
                previous.sectors = (uint32_t)(std::max(end, (uint64_t)range.first_lba + range.sectors) - previous.first_lba);
                continue;
            }
        }
        unique.push_back(range);
    }
    return unique;
}
void register_title_ranges(const DiscFile& vobs, const std::vector<Cell>& cells) {
    const auto ranges = physical_title_ranges(vobs, cells);
    bool physical = false;
    for (const auto& seg : vobs.segs) if (seg.src->physical_drive()) {
        seg.src->set_title_ranges(ranges);
        physical = true;
    }
    // Inspecting a file image must not alter an independently playing USB disc.
    if (physical) usbdrive::set_title_ranges(ranges);
}

// A failed read is not evidence of CSS. Keep scrambling observed in MPEG packets,
// a driver's refusal, and ordinary media/transport failures separate.
DiscFilmStatus probe_film(const DiscFile& vobs, const std::vector<Cell>& cells) {
    if (cells.empty()) return DiscFilmStatus::NOT_CHECKED;
    uint8_t sector[SECTOR];
    const Cell& c = cells.front();
    const int64_t n = std::min<int64_t>(c.last - c.first + 1, 64);
    int unreadable = 0, refused = 0, nav = 0, plain = 0, scrambled_sectors = 0;
    std::string map;
    for (int64_t s = 0; s < n; s++) {
        usbdrive::ReadError error = usbdrive::READ_OK;
        if (!read_exact(vobs, (c.first + s) * SECTOR, sector, SECTOR, &error)) {
            unreadable++;
            if (error == usbdrive::READ_PROTECTED) {
                refused++;
                map += 'r';
            } else {
                map += 'x';
            }
            continue;
        }
        if (sector[0] != 0 || sector[1] != 0 || sector[2] != 1 || sector[3] != 0xBA) {
            map += '?';
            continue;
        }
        // MPEG-2 packs can have stuffing before the first packet, and a system header.
        size_t at = 14 + (sector[13] & 7);
        if (at + 6 <= SECTOR && sector[at] == 0 && sector[at + 1] == 0 && sector[at + 2] == 1 && sector[at + 3] == 0xBB)
            at += 6 + be16(sector + at + 4);
        const bool packet = at + 7 <= SECTOR && sector[at] == 0 && sector[at + 1] == 0 && sector[at + 2] == 1;
        if (packet && sector[at + 3] == 0xBF) {
            nav++;
            map += 'n';
        } else if (packet && ((sector[at + 3] & 0xF0) == 0xE0 || sector[at + 3] == 0xBD) &&
                   (sector[at + 6] & 0xC0) == 0x80 && (sector[at + 6] & 0x30)) {
            scrambled_sectors++;
            map += 'S';
        } else {
            plain++;
            map += '.';
        }
    }
    log_message(LOG_OK, "DVD", "The film's first %zu of %lld sectors: %s (%d navigation, %d plain, %d scrambled, %d unreadable, %d read refusals)",
                map.size(), (long long)n, map.c_str(), nav, plain, scrambled_sectors, unreadable, refused);
    if (scrambled_sectors) return DiscFilmStatus::SCRAMBLED;
    if (refused) {
        log_message(LOG_WARNING, "DVD", "The drive refused movie sectors; CSS protection is not confirmed by this read error.");
        return DiscFilmStatus::READ_REFUSED;
    }
    if (unreadable == n || nav + plain + scrambled_sectors == 0) return DiscFilmStatus::UNREADABLE;
    if (unreadable) log_message(LOG_WARNING, "DVD", "The movie has read errors; no scrambling was found in the readable sample.");
    return DiscFilmStatus::READABLE;
}

struct Range {
    int64_t from = 0;  // byte offset in the title's VOBs
    int64_t len = 0;
    int64_t at = 0;  // where it starts in the stream
};

struct DvdStream {
    DiscFile vobs;
    std::vector<Range> ranges;
    int64_t total = 0, pos = 0;
    size_t hint = 0;  // the range of the last read
    int skipped = 0;  // unreadable sectors left out so far
    const std::atomic<bool>* abort = nullptr;
    Title title;
};

// The disc's titles in their order on it, a title that only repeats another's pictures left out.
DiscError load_titles(const std::string& path, Files& files, std::vector<Title>& titles) {
    DiscError err = upper(base_name(path)) == "VIDEO_TS.IFO" ? open_folder(path, files) : open_iso(path, files);
    if (err != DiscError::NONE) return err;
    std::vector<Title> all;
    for (int vts = 1; vts <= 99; vts++) titles_of(files, vts, all);
    for (Title& t : all) {
        bool repeat = false;
        for (const Title& o : titles)
            repeat = repeat || (o.vts == t.vts && o.cells.front().first == t.cells.front().first &&
                                o.cells.back().last == t.cells.back().last && std::fabs(o.seconds - t.seconds) < 1);
        if (!repeat) titles.push_back(std::move(t));
    }
    return titles.empty() ? DiscError::NO_FILM : DiscError::NONE;
}

// The longest title: the film.
size_t film_of(const std::vector<Title>& titles) {
    size_t best = 0;
    for (size_t i = 1; i < titles.size(); i++)
        if (titles[i].seconds > titles[best].seconds) best = i;
    return best;
}

int read_packet(void* opaque, uint8_t* buf, int size) {
    auto* s = (DvdStream*)opaque;
    // A sector that cannot be read (a scratch; a bad sector left in on purpose) is skipped, as a player skips a damaged
    // spot: the next pack start picks the stream up again. Too many, and the disc is given up on.
    for (int tries = 0; tries < 64; tries++) {
        if (s->abort && s->abort->load()) return AVERROR_EXIT;
        if (s->pos >= s->total) return AVERROR_EOF;
        size_t i = s->hint < s->ranges.size() ? s->hint : 0;
        if (s->pos < s->ranges[i].at || s->pos >= s->ranges[i].at + s->ranges[i].len) {
            i = (size_t)(std::upper_bound(s->ranges.begin(), s->ranges.end(), s->pos,
                                          [](int64_t p, const Range& r) { return p < r.at; }) - s->ranges.begin()) - 1;
            s->hint = i;
        }
        const Range& r = s->ranges[i];
        const int64_t in_range = s->pos - r.at;
        const int64_t n = s->vobs.read_at(r.from + in_range, buf, std::min<int64_t>(size, r.len - in_range));
        if (n > 0) {
            s->pos += n;
            return (int)n;
        }
        if (n == 0) return AVERROR_EOF;  // a file shorter than the disc said
        const int64_t skip = SECTOR - ((r.from + in_range) % SECTOR);
        s->pos += skip;
        if (++s->skipped == 1 || s->skipped % 100 == 0)
            log_message(LOG_WARNING, "DVD", "%d unreadable sector(s) skipped so far, the last one %lld", s->skipped,
                        (long long)((r.from + in_range) / SECTOR));
        if (s->skipped > 2000) {
            log_message(LOG_ERROR, "DVD", "Too many unreadable sectors: giving up");
            return AVERROR(EIO);
        }
    }
    return AVERROR(EIO);
}

int64_t seek(void* opaque, int64_t offset, int whence) {
    auto* s = (DvdStream*)opaque;
    if (whence & AVSEEK_SIZE) return s->total;
    int64_t to;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: to = offset; break;
        case SEEK_CUR: to = s->pos + offset; break;
        case SEEK_END: to = s->total + offset; break;
        default: return AVERROR(EINVAL);
    }
    if (to < 0) return AVERROR(EINVAL);
    s->pos = to > s->total ? s->total : to;
    return s->pos;
}

const char* kind_name(DiscError e) {
    switch (e) {
        case DiscError::PROTECTED: return N_("This disc is copy-protected, so CoffeeFlix cannot play it.");
        case DiscError::NO_FILM: return N_("No film was found on this disc.");
        default: return N_("This disc image could not be read.");
    }
}

}  // namespace

bool dvd_is_disc_path(const std::string& path) {
    if (path == DVD_DRIVE_PATH) return true;
    if (path.compare(0, strlen(DVD_DRIVE_PATH) + 1, std::string(DVD_DRIVE_PATH) + "/") == 0) return false;  // a file on the disc
    const std::string name = base_name(path);
    if (ends_with_nocase(name, ".iso")) return true;
    if (name.size() > 8 && ends_with_nocase(name, ".001")) return ends_with_nocase(name.substr(0, name.size() - 4), ".iso");
    return upper(name) == "VIDEO_TS.IFO";
}

std::vector<DiscTitle> dvd_titles(const std::string& path, std::string& error) {
    Files files;
    std::vector<Title> titles;
    const DiscError err = load_titles(path, files, titles);
    std::vector<DiscTitle> out;
    if (err != DiscError::NONE) {
        error = tr(kind_name(err));
        return out;
    }
    const size_t film = film_of(titles);
    for (size_t i = 0; i < titles.size(); i++) {
        DiscTitle d;
        d.number = (int)i + 1;
        d.seconds = titles[i].seconds;
        d.chapters = (int)titles[i].chapters.size();
        d.film = i == film;
        out.push_back(d);
    }
    return out;
}

bool disc_file_path(const std::string& url, std::string& inner) {
    const std::string prefix = std::string(DVD_DRIVE_PATH) + "/";
    if (url.compare(0, prefix.size(), prefix) != 0) return false;
    inner = url.substr(prefix.size() - 1);  // "/Movies/film.mkv"
    return true;
}

bool disc_list(const std::string& disc, const std::string& dir, std::vector<DiscEntry>& out, std::string& error) {
    Tree t;
    if (!open_tree(disc, t)) {
        error = tr(kind_name(DiscError::UNREADABLE));
        return false;
    }
    Node at;
    bool root = true;
    if (!tree_find(t, dir, at, root) || (!root && !at.dir)) {
        error = tr(kind_name(DiscError::UNREADABLE));
        return false;
    }
    std::vector<Node> kids;
    if (!tree_children(t, root, at, kids)) {
        error = tr(kind_name(DiscError::UNREADABLE));
        return false;
    }
    int sized = 0;
    for (Node& k : kids) {
        DiscEntry e;
        e.name = k.name;
        e.dir = k.dir;
        e.size = k.size;
        if (t.udf && !k.dir && sized < 400) {  // UDF has a file's size in the file's own entry
            std::vector<UdfExtent> ext;
            bool d = false;
            int64_t sz = 0;
            sized++;
            if (udf_entry(*t.img, t.part_start, k.lbn, ext, d, sz)) e.size = sz;
        }
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const DiscEntry& a, const DiscEntry& b) {
        if (a.dir != b.dir) return a.dir;
        return upper(a.name) < upper(b.name);
    });
    return true;
}

AVIOContext* disc_file_open(const std::string& disc, const std::string& file, const std::atomic<bool>* abort, std::string& error) {
    Tree t;
    Node at;
    bool root = true;
    if (!open_tree(disc, t) || !tree_find(t, file, at, root) || root || at.dir) {
        error = tr(kind_name(DiscError::UNREADABLE));
        return nullptr;
    }
    auto s = std::make_unique<FileStream>();
    s->abort = abort;
    if (!t.udf) {
        s->file.add(t.img, (int64_t)at.lba * SECTOR, at.size32);
    } else {
        std::vector<UdfExtent> ext;
        bool d = false;
        int64_t sz = 0;
        if (!udf_entry(*t.img, t.part_start, at.lbn, ext, d, sz) || ext.empty()) {
            error = tr(kind_name(DiscError::UNREADABLE));
            return nullptr;
        }
        for (const UdfExtent& x : ext) s->file.add(t.img, x.off, x.len);
    }
    uint8_t* buf = (uint8_t*)av_malloc(BUFFER_SIZE);
    AVIOContext* pb = buf ? avio_alloc_context(buf, BUFFER_SIZE, 0, s.get(), file_read_packet, nullptr, file_seek) : nullptr;
    if (!pb) {
        av_free(buf);
        error = tr("Out of memory");
        return nullptr;
    }
    s.release();
    return pb;
}

DiscFilmStatus dvd_film_status(const std::string& path) {
    Files files;
    std::vector<Title> titles;
    if (load_titles(path, files, titles) != DiscError::NONE) return DiscFilmStatus::NOT_CHECKED;
    const Title& t = titles[film_of(titles)];
    DiscFile vobs;
    if (!vob_run(files, t.vts, vobs)) return DiscFilmStatus::NOT_CHECKED;
    std::vector<Cell> cells;
    for (const Cell& c : t.cells)
        if (c.first < vobs.size / SECTOR) cells.push_back(c);
    register_title_ranges(vobs, cells);
    return probe_film(vobs, cells);
}

bool dvd_film_protected(const std::string& path) {
    return dvd_film_status(path) == DiscFilmStatus::SCRAMBLED;
}

std::string dvd_volume_name(const std::string& path) {
    const std::shared_ptr<ByteSource> img = image_of(path);
    uint8_t b[SECTOR];
    auto tidy = [](const uint8_t* p, size_t n) {
        std::string v;
        for (size_t i = 0; i < n && p[i]; i++) v += (char)p[i];
        while (!v.empty() && v.back() == ' ') v.pop_back();
        return v;
    };
    // ISO 9660's volume name, else UDF's logical volume name (OSTA compressed: a byte that says 8 or 16 bits first).
    for (int s = 16; s < 24 && img_read(*img, (int64_t)s * SECTOR, b, SECTOR) && memcmp(b + 1, "CD001", 5) == 0; s++)
        if (b[0] == 1) return tidy(b + 40, 32);
    if (!img_read(*img, 256LL * SECTOR, b, SECTOR) || le16(b) != 2) return "";
    const uint32_t vds_len = le32(b + 16), vds_at = le32(b + 20);
    for (uint32_t i = 0; i < std::min<uint32_t>(vds_len / SECTOR, 64); i++) {
        if (!img_read(*img, ((int64_t)vds_at + i) * SECTOR, b, SECTOR)) break;
        if (le16(b) != 6) continue;
        const uint8_t* id = b + 84;  // 128 bytes, the last one its length
        const int len = std::min<int>(id[127], 127);
        std::string v;
        for (int k = 1; k < len; k += id[0] == 16 ? 2 : 1) v += (char)(id[0] == 16 ? id[k + 1] : id[k]);
        return v;
    }
    return "";
}

AVIOContext* dvd_io_open(const std::string& path, int title, const std::atomic<bool>* abort, std::string& error) {
    Files files;
    std::vector<Title> titles;
    DiscError err = load_titles(path, files, titles);
    auto s = std::make_unique<DvdStream>();
    s->abort = abort;
    if (err == DiscError::NONE) {
        const size_t pick = title >= 1 && title <= (int)titles.size() ? (size_t)title - 1 : film_of(titles);
        s->title = titles[pick];
        const Title& t = s->title;
        if (!vob_run(files, t.vts, s->vobs)) {
            err = DiscError::NO_FILM;
        } else {
            const int64_t sectors = s->vobs.size / SECTOR;
            for (const Cell& c : t.cells) {
                if (c.first >= sectors) continue;
                Range r;
                r.from = c.first * SECTOR;
                r.len = (std::min(c.last, sectors - 1) - c.first + 1) * SECTOR;
                r.at = s->total;
                s->total += r.len;
                s->ranges.push_back(r);
            }
            if (s->ranges.empty()) err = DiscError::NO_FILM;
            else {
                register_title_ranges(s->vobs, t.cells);
                const DiscFilmStatus status = probe_film(s->vobs, t.cells);
                if (status == DiscFilmStatus::SCRAMBLED) err = DiscError::PROTECTED;
                else if (status == DiscFilmStatus::READ_REFUSED) {
                    error = tr("The drive refused the movie data. Copy protection is possible, but has not been confirmed.");
                    return nullptr;
                } else if (status == DiscFilmStatus::UNREADABLE) err = DiscError::UNREADABLE;
            }
        }
    }
    if (err != DiscError::NONE) {
        error = tr(kind_name(err));
        return nullptr;
    }
    uint8_t* buf = (uint8_t*)av_malloc(BUFFER_SIZE);
    AVIOContext* pb = buf ? avio_alloc_context(buf, BUFFER_SIZE, 0, s.get(), read_packet, nullptr, seek) : nullptr;
    if (!pb) {
        av_free(buf);
        error = tr("Out of memory");
        return nullptr;
    }
    s.release();  // owned by pb until dvd_io_free()
    return pb;
}

void dvd_io_describe(AVFormatContext* fmt) {
    if (!fmt || !fmt->pb || fmt->pb->read_packet != read_packet) return;
    auto* s = (DvdStream*)fmt->pb->opaque;
    if (s->title.seconds > 0) fmt->duration = (int64_t)(s->title.seconds * AV_TIME_BASE);
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVStream* st = fmt->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        const int id = st->id & 0xFF;
        int kind = -1, number = 0;
        if (id >= 0x80 && id <= 0x87) kind = 0, number = id - 0x80;
        else if (id >= 0x88 && id <= 0x8F) kind = 1, number = id - 0x88;
        else if (id >= 0xA0 && id <= 0xA7) kind = 2, number = id - 0xA0;
        else if (id >= 0xC0 && id <= 0xC7) kind = 3, number = id - 0xC0;
        if (kind < 0) continue;
        for (const Audio& a : s->title.audio)
            if (a.kind == kind && a.number == number && !a.language.empty()) {
                av_dict_set(&st->metadata, "language", a.language.c_str(), 0);
                break;
            }
    }
}

static const DvdStream* stream_of(const AVFormatContext* fmt) {
    return fmt && fmt->pb && fmt->pb->read_packet == read_packet ? (const DvdStream*)fmt->pb->opaque : nullptr;
}

bool dvd_io_is(const AVFormatContext* fmt) { return stream_of(fmt) != nullptr; }

std::vector<double> dvd_io_chapters(const AVFormatContext* fmt) {
    const DvdStream* s = stream_of(fmt);
    return s && s->title.chapters.size() > 1 ? s->title.chapters : std::vector<double>();
}

std::vector<DiscSubtitle> dvd_io_subtitles(const AVFormatContext* fmt) {
    std::vector<DiscSubtitle> out;
    if (const DvdStream* s = stream_of(fmt))
        for (const Subpicture& sp : s->title.subs) out.push_back(DiscSubtitle{0x20 + sp.number, sp.language});
    return out;
}

void dvd_io_prepare_subtitle(const AVFormatContext* fmt, AVStream* st) {
    const DvdStream* s = stream_of(fmt);
    if (!s || !s->title.has_palette || !st || st->codecpar->extradata) return;
    // What FFmpeg's DVD subtitle decoder reads: "palette: rrggbb, rrggbb, ..." (16 colours).
    std::string text = "palette: ";
    for (int i = 0; i < 16; i++) {
        char hex[12];
        snprintf(hex, sizeof(hex), i ? ", %06x" : "%06x", (unsigned)s->title.palette[i]);
        text += hex;
    }
    text += "\n";
    uint8_t* data = (uint8_t*)av_mallocz(text.size() + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!data) return;
    memcpy(data, text.data(), text.size());
    st->codecpar->extradata = data;
    st->codecpar->extradata_size = (int)text.size();
}

int dvd_open_input(AVFormatContext** fmt, const std::string& path, AVDictionary** opts) {
    std::string error;
    AVIOContext* pb = dvd_io_open(path, 0, nullptr, error);
    if (!pb) return AVERROR_INVALIDDATA;
    AVFormatContext* f = avformat_alloc_context();
    if (!f) {
        dvd_io_free(pb);
        return AVERROR(ENOMEM);
    }
    f->pb = pb;
    f->flags |= AVFMT_FLAG_CUSTOM_IO;
    const int r = avformat_open_input(&f, path.c_str(), nullptr, opts);  // frees f when it fails
    if (r < 0) {
        dvd_io_free(pb);
        return r;
    }
    *fmt = f;
    return r;
}

void dvd_close_input(AVFormatContext** fmt) {
    AVIOContext* pb = *fmt && ((*fmt)->flags & AVFMT_FLAG_CUSTOM_IO) ? (*fmt)->pb : nullptr;
    avformat_close_input(fmt);
    dvd_io_free(pb);
}

bool dvd_io_free(AVIOContext* pb) {
    if (pb && pb->read_packet == file_read_packet) {
        delete (FileStream*)pb->opaque;
        av_freep(&pb->buffer);
        avio_context_free(&pb);
        return true;
    }
    if (!pb || pb->read_packet != read_packet) return false;
    delete (DvdStream*)pb->opaque;
    av_freep(&pb->buffer);  // FFmpeg may have replaced the original buffer
    avio_context_free(&pb);
    return true;
}

}  // namespace player
