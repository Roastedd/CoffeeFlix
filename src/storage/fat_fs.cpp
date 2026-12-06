// FAT12, FAT16, FAT32 and exFAT, read only. Written from the Microsoft FAT and exFAT specifications; it reads a volume
// through a Disk and never writes. Everything about sizes and offsets is 64-bit.
//
// How a file is read: the chain of clusters is turned into runs (first cluster, how many follow each other), built only
// as far as the read needs, so a seek far into a big file walks the table once and then jumps. An exFAT file marked
// "no FAT chain" is one run from the start. Data is read in pieces of up to the device's limit, with a read-ahead
// buffer for the short reads a player makes.
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <unordered_map>

#include "storage/filesystem.hpp"

namespace storage {

namespace {

inline uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
inline uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
inline uint64_t u64(const uint8_t* p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }

// Code page 437, the "OEM" character set of the 8.3 names.
constexpr uint16_t CP437[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

void put_utf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s += (char)cp;
    } else if (cp < 0x800) {
        s += (char)(0xC0 | cp >> 6);
        s += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s += (char)(0xE0 | cp >> 12);
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    } else {
        s += (char)(0xF0 | cp >> 18);
        s += (char)(0x80 | ((cp >> 12) & 0x3F));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    }
}

// Days since 1970-01-01 of a civil date (proleptic Gregorian).
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

int64_t to_unix(int year, int month, int day, int hour, int minute, int second) {
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;
    return days_from_civil(year, (unsigned)month, (unsigned)day) * 86400 + hour * 3600 + minute * 60 + second;
}

bool valid_cluster_size(uint32_t bytes) { return bytes >= 512 && bytes <= (32u << 20) && (bytes & (bytes - 1)) == 0; }

}  // namespace

std::string utf16_to_utf8(const std::u16string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            i++;
        } else if (c >= 0xD800 && c < 0xE000) {
            c = 0xFFFD;  // a lone surrogate
        }
        put_utf8(out, c);
    }
    return out;
}

int64_t dos_time_to_unix(uint16_t date, uint16_t time) {
    return to_unix(1980 + (date >> 9), (date >> 5) & 15, date & 31, time >> 11, (time >> 5) & 63, (time & 31) * 2);
}

std::string fold_name(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        size_t n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c >> 5) == 6 && i + 1 < s.size()) { cp = (c & 0x1F) << 6 | (s[i + 1] & 0x3F); n = 2; }
        else if ((c >> 4) == 14 && i + 2 < s.size()) { cp = (c & 0x0F) << 12 | (s[i + 1] & 0x3F) << 6 | (s[i + 2] & 0x3F); n = 3; }
        else if ((c >> 3) == 30 && i + 3 < s.size()) { cp = (c & 0x07) << 18 | (s[i + 1] & 0x3F) << 12 | (s[i + 2] & 0x3F) << 6 | (s[i + 3] & 0x3F); n = 4; }
        else { cp = c; n = 1; }
        if (cp >= 'A' && cp <= 'Z') cp += 32;
        else if ((cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) || (cp >= 0x391 && cp <= 0x3A9)) cp += 32;
        else if (cp >= 0x410 && cp <= 0x42F) cp += 32;
        else if (cp >= 0x400 && cp <= 0x40F) cp += 80;
        put_utf8(out, cp);
        i += n;
    }
    return out;
}

namespace {

class FatFs final : public Filesystem {
public:
    enum Kind { FAT12, FAT16, FAT32, EXFAT };

    FatFs(std::shared_ptr<Disk> disk, uint64_t base) : disk_(std::move(disk)), base_(base) {}

    bool init(std::string& why);

    const char* type() const override {
        switch (kind_) {
            case FAT12: return "FAT12";
            case FAT16: return "FAT16";
            case FAT32: return "FAT32";
            default: return "exFAT";
        }
    }
    std::string label() const override { return label_; }
    uint32_t serial() const override { return serial_; }
    uint64_t bytes() const override { return total_bytes_; }
    int stat(const std::string& path, Stat& out) override;
    int list(const std::string& path, std::vector<DirItem>& out) override;
    int open(const std::string& path, std::unique_ptr<FileReader>& out) override;

    // --- shared with FatFile ---
    struct Run {
        uint32_t first;  // first cluster of the run
        uint32_t count;  // clusters in it
        uint64_t index;  // position of its first cluster in the file
    };
    struct Chain {
        uint32_t head = 0;
        std::vector<Run> runs;
        uint64_t mapped = 0;  // clusters in runs
        uint32_t last = 0;    // the last mapped cluster
        bool done = false;    // the end of the chain is mapped
        bool broken = false;
    };
    void contiguous_chain(Chain& c, uint32_t head, uint64_t bytes) const {
        c.head = head;
        c.runs.clear();
        const uint64_t n = (bytes + cb_ - 1) / cb_;
        if (n) c.runs.push_back({head, (uint32_t)std::min<uint64_t>(n, 0xFFFFFFFFu), 0});
        c.mapped = n;
        c.done = true;
    }
    // `data`: file data (read straight from the device) rather than a folder (through the metadata cache).
    int read_chain(Chain& c, uint64_t limit, uint64_t off, uint8_t* out, size_t len, size_t& got, bool data = false);

private:
    struct Item {
        std::string name;
        bool dir = false;
        uint64_t size = 0;
        uint64_t valid = 0;
        uint32_t cluster = 0;
        bool contiguous = false;  // exFAT: no FAT chain
        int64_t mtime = 0;
    };
    struct Dir {
        std::vector<Item> items;
        std::unordered_map<std::string, uint32_t> exact, folded;
    };
    struct Ref {
        uint32_t cluster = 0;
        bool contiguous = false;
        uint64_t size = 0;
        bool fixed_root = false;
    };

    bool init_fat(const uint8_t* b, std::string& why);
    bool init_exfat(const uint8_t* b, std::string& why);
    // A 4 KB piece of the FAT kept while a chain is walked, so a million entries cost a thousand reads, not a million.
    struct FatWindow {
        uint64_t at = ~0ull;
        uint8_t data[4096];
    };
    int fat_entry(uint32_t cluster, uint32_t& value, FatWindow* window = nullptr);
    bool is_end(uint32_t v) const;
    int extend(Chain& c, uint64_t need);
    std::shared_ptr<const Dir> load_dir(const Ref& ref, int& err);
    void parse_fat(const std::vector<uint8_t>& data, std::vector<Item>& items, std::string* label);
    void parse_exfat(const std::vector<uint8_t>& data, std::vector<Item>& items, std::string* label);
    int resolve(const std::string& path, Item& out);
    Ref ref_of(const Item& it) const {
        Ref r;
        r.cluster = it.cluster;
        r.contiguous = it.contiguous;
        r.size = it.size;
        r.fixed_root = false;
        return r;
    }
    Ref root_ref() const {
        Ref r;
        r.cluster = kind_ == FAT32 || kind_ == EXFAT ? root_cluster_ : 0;
        r.fixed_root = kind_ == FAT12 || kind_ == FAT16;
        return r;
    }

    std::shared_ptr<Disk> disk_;
    uint64_t base_;
    Kind kind_ = FAT32;
    uint32_t bps_ = 512, cb_ = 0;
    uint64_t fat_off_ = 0, fat_bytes_ = 0, data_off_ = 0, root16_off_ = 0, root16_bytes_ = 0, total_bytes_ = 0;
    uint32_t clusters_ = 0, root_cluster_ = 0, serial_ = 0;
    std::string label_;

    std::mutex dir_mutex_;
    std::map<uint32_t, std::shared_ptr<const Dir>> dirs_;
    std::list<uint32_t> dir_order_;  // most recent first
};

bool FatFs::is_end(uint32_t v) const {
    switch (kind_) {
        case FAT12: return v >= 0xFF8;
        case FAT16: return v >= 0xFFF8;
        case FAT32: return v >= 0x0FFFFFF8;
        default: return v >= 0xFFFFFFF8u;
    }
}

int FatFs::fat_entry(uint32_t c, uint32_t& v, FatWindow* w) {
    if (c < 2 || c >= clusters_ + 2) return -EIO;
    uint8_t small[4];
    const uint8_t* b = small;
    uint64_t off;
    size_t n;
    switch (kind_) {
        case FAT12: off = (uint64_t)c + c / 2; n = 2; break;
        case FAT16: off = (uint64_t)c * 2; n = 2; break;
        default: off = (uint64_t)c * 4; n = 4; break;
    }
    if (off + n > fat_bytes_) return -EIO;
    if (w && kind_ != FAT12) {  // (entries of 2 and 4 bytes never straddle a 4 KB boundary)
        const uint64_t piece = off & ~uint64_t(4095);
        if (w->at != piece) {
            const size_t len = (size_t)std::min<uint64_t>(4096, fat_bytes_ - piece);
            const int r = disk_->read(fat_off_ + piece, w->data, len);
            if (r != 0) return r;
            w->at = piece;
        }
        b = w->data + (off - piece);
    } else {
        const int r = disk_->read(fat_off_ + off, small, n);
        if (r != 0) return r;
    }
    switch (kind_) {
        case FAT12: v = (c & 1) ? (uint32_t)u16(b) >> 4 : (uint32_t)u16(b) & 0xFFF; break;
        case FAT16: v = u16(b); break;
        case FAT32: v = u32(b) & 0x0FFFFFFF; break;
        default: v = u32(b); break;
    }
    return 0;
}

// Maps the chain until cluster number `need` (0-based within the file) is in a run, or the chain ends.
int FatFs::extend(Chain& c, uint64_t need) {
    if (c.broken) return -EIO;
    FatWindow window;
    while (c.mapped <= need && !c.done) {
        if (c.runs.empty()) {
            if (c.head < 2 || c.head >= clusters_ + 2) {
                c.broken = true;
                return -EIO;
            }
            c.runs.push_back({c.head, 1, 0});
            c.mapped = 1;
            c.last = c.head;
            continue;
        }
        uint32_t v = 0;
        const int r = fat_entry(c.last, v, &window);
        if (r != 0) return r;  // the disk, not the chain, failed: try again later
        if (is_end(v)) {
            c.done = true;
            break;
        }
        if (v < 2 || v >= clusters_ + 2 || c.mapped >= clusters_) {  // free, bad, out of range, or a loop
            c.broken = true;
            return -EIO;
        }
        Run& run = c.runs.back();
        if (v == c.last + 1 && run.count < 0xFFFFFFFFu) run.count++;
        else c.runs.push_back({v, 1, c.mapped});
        c.mapped++;
        c.last = v;
    }
    return 0;
}

int FatFs::read_chain(Chain& c, uint64_t limit, uint64_t off, uint8_t* out, size_t len, size_t& got, bool data) {
    got = 0;
    if (off >= limit) return 0;
    len = (size_t)std::min<uint64_t>(len, limit - off);
    // Map the whole range first: a chain is mapped lazily, one cluster at a time, so without this each run would be one cluster
    // long and a long read would go to the device a cluster at a time.
    if (const int er = extend(c, (off + len - 1) / cb_)) return er;
    while (got < len) {
        const uint64_t pos = off + got;
        const uint64_t k = pos / cb_;
        const int r = extend(c, k);
        if (r != 0) return got ? 0 : r;
        if (k >= c.mapped) return got ? 0 : -EIO;  // the chain is shorter than the size says
        auto it = std::upper_bound(c.runs.begin(), c.runs.end(), k, [](uint64_t v, const Run& run) { return v < run.index; });
        const Run& run = *(it - 1);
        const uint64_t into = pos - run.index * cb_;
        const uint64_t avail = (uint64_t)run.count * cb_ - into;
        const size_t n = (size_t)std::min<uint64_t>(len - got, avail);
        const uint64_t phys = data_off_ + (uint64_t)(run.first - 2) * cb_ + into;
        const int rr = data ? disk_->read_data(phys, out + got, n) : disk_->read(phys, out + got, n);
        if (rr != 0) return got ? 0 : rr;
        got += n;
    }
    return 0;
}

bool FatFs::init(std::string& why) {
    uint8_t b[512];
    if (disk_->read(base_, b, sizeof b) != 0) {
        why = "the first sector could not be read";
        return false;
    }
    if (b[510] != 0x55 || b[511] != 0xAA) {
        why = "no boot sector signature";
        return false;
    }
    const bool ok = std::memcmp(b + 3, "EXFAT   ", 8) == 0 ? init_exfat(b, why) : init_fat(b, why);
    if (!ok) return false;
    // The volume label lives in the root directory (and, less reliably, in the boot sector).
    int err = 0;
    auto root = load_dir(root_ref(), err);
    if (!root) {
        why = "the root folder could not be read";
        return false;
    }
    if (serial_ == 0) {
        uint32_t h = 2166136261u;
        for (int i = 0; i < 512; i++) h = (h ^ b[i]) * 16777619u;
        serial_ = h ? h : 1;
    }
    return true;
}

bool FatFs::init_fat(const uint8_t* b, std::string& why) {
    bps_ = u16(b + 11);
    const uint32_t spc = b[13], reserved = u16(b + 14), nfats = b[16], root_entries = u16(b + 17);
    const uint32_t total = u16(b + 19) ? u16(b + 19) : u32(b + 32);
    const uint32_t fat16 = u16(b + 22);
    const uint32_t fat_sectors = fat16 ? fat16 : u32(b + 36);
    if (bps_ < 512 || bps_ > 4096 || (bps_ & (bps_ - 1)) || spc == 0 || (spc & (spc - 1)) || reserved == 0 || nfats == 0 ||
        nfats > 4 || fat_sectors == 0 || total == 0) {
        why = "not a FAT boot sector";
        return false;
    }
    cb_ = bps_ * spc;
    if (!valid_cluster_size(cb_)) {
        why = "unusual cluster size";
        return false;
    }
    const uint32_t root_sectors = (root_entries * 32 + bps_ - 1) / bps_;
    const uint64_t overhead = (uint64_t)reserved + (uint64_t)nfats * fat_sectors + root_sectors;
    if (overhead >= total) {
        why = "the FAT layout is inconsistent";
        return false;
    }
    clusters_ = (uint32_t)((total - overhead) / spc);
    kind_ = clusters_ < 4085 ? FAT12 : clusters_ < 65525 ? FAT16 : FAT32;
    if ((kind_ == FAT32) != (fat16 == 0)) {
        why = "the FAT size does not match its cluster count";
        return false;
    }
    fat_off_ = base_ + (uint64_t)reserved * bps_;
    fat_bytes_ = (uint64_t)fat_sectors * bps_;
    if (kind_ == FAT32) {
        const uint16_t flags = u16(b + 40);
        if ((flags & 0x80) && (flags & 15) < nfats) fat_off_ += (uint64_t)(flags & 15) * fat_bytes_;  // one FAT in use
        root_cluster_ = u32(b + 44);
        if (root_cluster_ < 2 || root_cluster_ >= clusters_ + 2) {
            why = "the root folder is outside the volume";
            return false;
        }
        if (b[66] == 0x29) {
            serial_ = u32(b + 67);
            label_.assign((const char*)b + 71, 11);
        }
    } else {
        root16_off_ = base_ + ((uint64_t)reserved + (uint64_t)nfats * fat_sectors) * bps_;
        root16_bytes_ = (uint64_t)root_entries * 32;
        if (b[38] == 0x29) {
            serial_ = u32(b + 39);
            label_.assign((const char*)b + 43, 11);
        }
    }
    data_off_ = base_ + overhead * bps_;
    total_bytes_ = (uint64_t)total * bps_;
    // The boot-sector label is OEM text, padded with spaces; the root folder's label (read next) wins.
    while (!label_.empty() && (label_.back() == ' ' || label_.back() == '\0')) label_.pop_back();
    if (label_ == "NO NAME") label_.clear();
    std::string utf8;
    for (unsigned char ch : label_) put_utf8(utf8, ch < 0x80 ? ch : CP437[ch - 0x80]);
    label_ = utf8;
    return true;
}

bool FatFs::init_exfat(const uint8_t* b, std::string& why) {
    const unsigned bshift = b[108], sshift = b[109];
    if (bshift < 9 || bshift > 12 || sshift > 25 - bshift || b[110] == 0 || b[110] > 2) {
        why = "not an exFAT boot sector";
        return false;
    }
    bps_ = 1u << bshift;
    cb_ = bps_ << sshift;
    const uint64_t fat_off = u32(b + 80), fat_len = u32(b + 84), heap_off = u32(b + 88);
    clusters_ = u32(b + 92);
    root_cluster_ = u32(b + 96);
    serial_ = u32(b + 100);
    const uint64_t vol_sectors = u64(b + 72);
    if (clusters_ == 0 || root_cluster_ < 2 || root_cluster_ >= clusters_ + 2 || fat_off == 0 || heap_off < fat_off + fat_len) {
        why = "the exFAT layout is inconsistent";
        return false;
    }
    fat_off_ = base_ + fat_off * bps_;
    fat_bytes_ = fat_len * bps_;
    if (fat_bytes_ < ((uint64_t)clusters_ + 2) * 4) {
        why = "the exFAT table is too small";
        return false;
    }
    data_off_ = base_ + heap_off * bps_;
    kind_ = EXFAT;
    total_bytes_ = vol_sectors * bps_;
    return true;
}

void FatFs::parse_fat(const std::vector<uint8_t>& data, std::vector<Item>& items, std::string* label) {
    std::u16string lfn;
    unsigned expected = 0;
    uint8_t sum = 0;
    bool lfn_ok = false;
    for (size_t pos = 0; pos + 32 <= data.size(); pos += 32) {
        const uint8_t* e = &data[pos];
        if (e[0] == 0x00) break;
        if (e[0] == 0xE5) {
            lfn_ok = false;
            continue;
        }
        const uint8_t attr = e[11];
        if ((attr & 0x3F) == 0x0F) {  // a piece of a long name
            const unsigned ord = e[0] & 0x3F;
            if (e[0] & 0x40) {
                if (ord == 0 || ord > 20) { lfn_ok = false; continue; }
                lfn.assign(ord * 13, u'\xFFFF');
                expected = ord;
                sum = e[13];
                lfn_ok = true;
            } else if (!lfn_ok || ord != expected - 1 || ord == 0 || e[13] != sum) {
                lfn_ok = false;
                continue;
            } else {
                expected = ord;
            }
            static const int at[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            for (int i = 0; i < 13; i++) lfn[(ord - 1) * 13 + i] = (char16_t)u16(e + at[i]);
            continue;
        }
        if (attr & 0x08) {  // the volume label
            if (label) {
                std::string raw((const char*)e, 11), out;
                while (!raw.empty() && raw.back() == ' ') raw.pop_back();
                for (unsigned char ch : raw) put_utf8(out, ch < 0x80 ? ch : CP437[ch - 0x80]);
                *label = out;
            }
            lfn_ok = false;
            continue;
        }
        Item it;
        const bool use_long = lfn_ok && expected == 1;
        if (use_long) {
            uint8_t s = 0;
            for (int i = 0; i < 11; i++) s = (uint8_t)(((s & 1) << 7) + (s >> 1) + e[i]);
            if (s != sum) lfn_ok = false;
        }
        if (use_long && lfn_ok) {
            std::u16string name = lfn;
            const size_t end = name.find(char16_t(0));
            if (end != std::u16string::npos) name.resize(end);
            while (!name.empty() && name.back() == u'\xFFFF') name.pop_back();
            it.name = utf16_to_utf8(name);
        } else {
            std::string base((const char*)e, 8), ext((const char*)e + 8, 3);
            if ((unsigned char)e[0] == 0x05) base[0] = (char)0xE5;
            while (!base.empty() && base.back() == ' ') base.pop_back();
            while (!ext.empty() && ext.back() == ' ') ext.pop_back();
            auto convert = [](const std::string& s, bool lower) {
                std::string out;
                for (unsigned char ch : s) {
                    if (ch < 0x80) out += (char)(lower && ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
                    else put_utf8(out, CP437[ch - 0x80]);
                }
                return out;
            };
            it.name = convert(base, e[12] & 0x08);
            if (!ext.empty()) it.name += "." + convert(ext, e[12] & 0x10);
        }
        lfn_ok = false;
        if (it.name.empty() || it.name == "." || it.name == "..") continue;
        it.dir = attr & 0x10;
        it.size = it.dir ? 0 : u32(e + 28);
        it.valid = it.size;
        it.cluster = u16(e + 26) | (kind_ == FAT32 ? (uint32_t)u16(e + 20) << 16 : 0);
        it.mtime = dos_time_to_unix(u16(e + 24), u16(e + 22));
        items.push_back(std::move(it));
    }
}

void FatFs::parse_exfat(const std::vector<uint8_t>& data, std::vector<Item>& items, std::string* label) {
    const size_t n = data.size() / 32;
    for (size_t i = 0; i < n; i++) {
        const uint8_t* e = &data[i * 32];
        if (e[0] == 0x00) break;
        if (e[0] == 0x83) {  // volume label
            if (label) {
                std::u16string s;
                for (int k = 0; k < e[1] && k < 11; k++) s += (char16_t)u16(e + 2 + k * 2);
                *label = utf16_to_utf8(s);
            }
            continue;
        }
        if (e[0] != 0x85) continue;
        const unsigned secondary = e[1];
        if (secondary < 2 || i + secondary >= n) continue;
        // The set checksum covers all its entries except the checksum field itself.
        uint16_t sum = 0;
        for (size_t k = 0; k < (size_t)(secondary + 1) * 32; k++) {
            if (k == 2 || k == 3) continue;
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + data[i * 32 + k]);
        }
        const uint8_t* s = e + 32;
        if (sum != u16(e + 2) || s[0] != 0xC0) {
            i += secondary;
            continue;
        }
        Item it;
        const unsigned name_len = s[3];
        std::u16string name;
        for (unsigned k = 2; k <= secondary && name.size() < name_len; k++) {
            const uint8_t* f = e + k * 32;
            if (f[0] != 0xC1) break;
            for (int c = 0; c < 15 && name.size() < name_len; c++) name += (char16_t)u16(f + 2 + c * 2);
        }
        it.name = utf16_to_utf8(name);
        it.dir = u16(e + 4) & 0x10;
        it.contiguous = s[1] & 2;
        it.valid = u64(s + 8);
        it.cluster = u32(s + 20);
        it.size = u64(s + 24);
        const uint32_t ts = u32(e + 12);
        it.mtime = to_unix(1980 + (int)(ts >> 25), (ts >> 21) & 15, (ts >> 16) & 31, (ts >> 11) & 31, (ts >> 5) & 63, (int)(ts & 31) * 2);
        i += secondary;
        if (!it.name.empty()) items.push_back(std::move(it));
    }
}

std::shared_ptr<const FatFs::Dir> FatFs::load_dir(const Ref& ref, int& err) {
    const uint32_t key = ref.fixed_root ? 0 : ref.cluster;
    {
        std::lock_guard<std::mutex> lk(dir_mutex_);
        auto it = dirs_.find(key);
        if (it != dirs_.end()) {
            dir_order_.remove(key);
            dir_order_.push_front(key);
            return it->second;
        }
    }
    std::vector<uint8_t> data;
    if (ref.fixed_root) {
        data.resize((size_t)root16_bytes_);
        err = disk_->read(root16_off_, data.data(), data.size());
        if (err != 0) return nullptr;
    } else {
        Chain chain;
        if (ref.cluster < 2) {  // an entry that points to cluster 0 is the root
            err = -EIO;
            return nullptr;
        }
        if (ref.contiguous) {
            contiguous_chain(chain, ref.cluster, ref.size);
        } else {
            chain.head = ref.cluster;
            err = extend(chain, (64u << 20) / cb_);  // a folder of more than 64 MB is not read whole
            if (err != 0) return nullptr;
        }
        const uint64_t bytes = std::min<uint64_t>(chain.mapped * cb_, 64u << 20);
        data.resize((size_t)bytes);
        size_t got = 0;
        err = read_chain(chain, bytes, 0, data.data(), data.size(), got);
        if (err != 0) return nullptr;
        data.resize(got);
    }
    auto dir = std::make_shared<Dir>();
    if (kind_ == EXFAT) parse_exfat(data, dir->items, key == root_ref().cluster && !ref.fixed_root ? &label_ : nullptr);
    else parse_fat(data, dir->items, ref.fixed_root || key == root_cluster_ ? &label_ : nullptr);
    for (uint32_t i = 0; i < dir->items.size(); i++) {
        dir->exact.emplace(dir->items[i].name, i);
        dir->folded.emplace(fold_name(dir->items[i].name), i);
    }
    std::lock_guard<std::mutex> lk(dir_mutex_);
    dirs_[key] = dir;
    dir_order_.remove(key);
    dir_order_.push_front(key);
    while (dir_order_.size() > 24) {  // recent folders only
        dirs_.erase(dir_order_.back());
        dir_order_.pop_back();
    }
    err = 0;
    return dir;
}

int FatFs::resolve(const std::string& path, Item& out) {
    out = Item();
    out.dir = true;
    Ref ref = root_ref();
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') i++;
        if (i >= path.size()) break;
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        const std::string part = path.substr(i, j - i);
        i = j;
        if (part == ".") continue;
        if (!out.dir) return -ENOTDIR;
        int err = 0;
        auto dir = load_dir(ref, err);
        if (!dir) return err ? err : -EIO;
        uint32_t index;
        auto exact = dir->exact.find(part);
        if (exact != dir->exact.end()) {
            index = exact->second;
        } else {
            auto folded = dir->folded.find(fold_name(part));
            if (folded == dir->folded.end()) return -ENOENT;
            index = folded->second;
        }
        out = dir->items[index];
        ref = ref_of(out);
        if (out.dir && out.cluster == 0 && kind_ != EXFAT) ref = root_ref();  // ".." back to the root, in some images
    }
    return 0;
}

int FatFs::stat(const std::string& path, Stat& st) {
    Item it;
    const int r = resolve(path, it);
    if (r != 0) return r;
    st.dir = it.dir;
    st.size = it.dir ? 0 : it.size;
    st.mtime = it.mtime;
    return 0;
}

int FatFs::list(const std::string& path, std::vector<DirItem>& out) {
    Item it;
    int r = resolve(path, it);
    if (r != 0) return r;
    if (!it.dir) return -ENOTDIR;
    Ref ref = path.find_first_not_of('/') == std::string::npos ? root_ref() : ref_of(it);
    if (it.dir && it.cluster == 0 && kind_ != EXFAT) ref = root_ref();
    auto dir = load_dir(ref, r);
    if (!dir) return r ? r : -EIO;
    out.clear();
    out.reserve(dir->items.size());
    for (const Item& item : dir->items) {
        DirItem d;
        d.name = item.name;
        d.st.dir = item.dir;
        d.st.size = item.dir ? 0 : item.size;
        d.st.mtime = item.mtime;
        out.push_back(std::move(d));
    }
    return 0;
}

// A file: its chain, and a read-ahead buffer.
class FatFile final : public FileReader {
public:
    FatFile(FatFs* fs, std::shared_ptr<Disk> keep, uint32_t head, bool contiguous, uint64_t size, uint64_t valid)
        : fs_(fs), keep_(std::move(keep)), size_(size), valid_(std::min(valid, size)) {
        if (size_ == 0) return;
        if (contiguous) fs_->contiguous_chain(chain_, head, size_);
        else chain_.head = head;
    }
    uint64_t size() const override { return size_; }
    int64_t read(uint64_t off, void* out, size_t len) override;
    size_t fragments() const override { return chain_.runs.size(); }

private:
    static constexpr size_t RA_MIN = 32 * 1024, RA_MAX = 256 * 1024, PER_CALL = 1 << 20;
    FatFs* fs_;
    std::shared_ptr<Disk> keep_;  // the disk outlives the file even if the volume is dropped
    uint64_t size_, valid_;
    FatFs::Chain chain_;
    std::mutex m_;
    std::vector<uint8_t> ra_;
    uint64_t ra_off_ = 0;
    size_t ra_len_ = 0, ra_size_ = RA_MIN;
    uint64_t last_end_ = ~0ull;
};

int64_t FatFile::read(uint64_t off, void* out, size_t len) {
    std::lock_guard<std::mutex> lk(m_);
    if (off >= size_ || len == 0) return 0;
    len = (size_t)std::min<uint64_t>({len, size_ - off, PER_CALL});
    uint8_t* o = (uint8_t*)out;
    const uint64_t start = off;
    size_t got = 0;
    if (ra_len_ && off >= ra_off_ && off < ra_off_ + ra_len_) {
        const size_t n = (size_t)std::min<uint64_t>(len, ra_off_ + ra_len_ - off);
        std::memcpy(o, ra_.data() + (off - ra_off_), n);
        got = n;
    }
    const bool sequential = start == last_end_ || got > 0;
    int err = 0;
    if (got < len) {
        const uint64_t at = off + got;
        const size_t rem = len - got;
        size_t read = 0;
        if (rem >= RA_MAX) {
            err = fs_->read_chain(chain_, size_, at, o + got, rem, read, true);
            got += read;
        } else {
            if (sequential) ra_size_ = std::min(RA_MAX, ra_size_ * 2);
            else ra_size_ = RA_MIN;
            // Round the piece read out to 4 KB (sector) boundaries: an unaligned long read costs the device an extra piece each time.
            const uint64_t from = at & ~uint64_t(4095);
            const uint64_t want_end = std::min<uint64_t>(at + std::max(ra_size_, rem), size_);
            const uint64_t to = std::min<uint64_t>((want_end + 4095) & ~uint64_t(4095), size_);
            const size_t fill = (size_t)(to - from);
            if (ra_.size() < fill) ra_.resize(RA_MAX + 8192);
            ra_len_ = 0;
            err = fs_->read_chain(chain_, size_, from, ra_.data(), fill, read, true);
            if (read > at - from) {
                ra_off_ = from;
                ra_len_ = read;
                const size_t n = std::min<size_t>(rem, read - (size_t)(at - from));
                std::memcpy(o + got, ra_.data() + (at - from), n);
                got += n;
            }
        }
    }
    if (got == 0) return err ? err : -EIO;
    last_end_ = start + got;
    if (valid_ < size_ && start + got > valid_) {  // exFAT: past the valid length a file reads as zeros
        const uint64_t from = std::max(valid_, start);
        std::memset(o + (from - start), 0, (size_t)(start + got - from));
    }
    return (int64_t)got;
}

int FatFs::open(const std::string& path, std::unique_ptr<FileReader>& out) {
    Item it;
    const int r = resolve(path, it);
    if (r != 0) return r;
    if (it.dir) return -EISDIR;
    if (it.size && it.cluster < 2) return -EIO;
    out = std::make_unique<FatFile>(this, disk_, it.cluster, it.contiguous, it.size, it.valid);
    return 0;
}

}  // namespace

std::unique_ptr<Filesystem> mount_fat(const std::shared_ptr<Disk>& disk, uint64_t offset, uint64_t /*bytes*/, std::string& why) {
    auto fs = std::make_unique<FatFs>(disk, offset);
    if (!fs->init(why)) return nullptr;
    return fs;
}

}  // namespace storage
