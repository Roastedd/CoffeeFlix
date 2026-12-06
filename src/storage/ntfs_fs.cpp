// NTFS, read only. Written from the NTFS layout as documented in the Linux kernel's and ntfs-3g's headers; it reads a volume
// through a Disk and never writes (and never replays the journal: a drive that was not ejected cleanly may show what it held
// a moment before). Supported: the master file table with its fragments, resident and non-resident files, sparse files,
// LZNT1-compressed files, attribute lists (heavily fragmented files and folders), folders of any size (the index B-tree is
// walked from its root), long names (the DOS 8.3 twins are hidden). Not supported: encrypted (EFS) files, which fail to open.
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

#include "storage/filesystem.hpp"

namespace storage {

namespace {

inline uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
inline uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
inline uint64_t u64(const uint8_t* p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }

constexpr uint32_t A_ATTRLIST = 0x20, A_VOLNAME = 0x60, A_DATA = 0x80, A_INDEX_ROOT = 0x90,
                   A_INDEX_ALLOC = 0xA0, A_END = 0xFFFFFFFFu;
constexpr uint64_t REF_MASK = 0x0000FFFFFFFFFFFFull;
constexpr size_t MAX_RECORD = 64 * 1024;

// One piece of a stream: `len` clusters from virtual cluster `vcn`, at disk cluster `lcn` (-1: a hole, reads as zeros).
struct Run {
    uint64_t vcn, len;
    int64_t lcn;
};

// What the attribute headers say about a stream, and where it is.
struct Stream {
    bool via_list = false;  // part of it was in other records, through an attribute list
    bool found = false, resident = false, compressed = false, encrypted = false, sparse = false;
    std::vector<uint8_t> value;  // resident
    std::vector<Run> runs;
    uint64_t real = 0, init = 0;
    uint32_t unit = 0;  // clusters in a compression unit (0: not compressed)
};

bool parse_runs(const uint8_t* p, const uint8_t* end, uint64_t start_vcn, std::vector<Run>& out) {
    int64_t lcn = 0;
    uint64_t vcn = start_vcn;
    while (p < end && *p) {
        const unsigned lb = *p & 15, ob = *p >> 4;
        p++;
        if (lb == 0 || lb > 8 || ob > 8 || p + lb + ob > end) return false;
        uint64_t len = 0;
        for (unsigned i = 0; i < lb; i++) len |= (uint64_t)p[i] << (8 * i);
        p += lb;
        int64_t off = 0;
        if (ob) {
            for (unsigned i = 0; i < ob; i++) off |= (int64_t)((uint64_t)p[i] << (8 * i));
            if (p[ob - 1] & 0x80 && ob < 8) off -= (int64_t)1 << (8 * ob);  // sign-extend
            p += ob;
            lcn += off;
        }
        if (len == 0 || len > (1ull << 40)) return false;
        if (ob && lcn < 0) return false;
        out.push_back({vcn, len, ob ? lcn : -1});
        vcn += len;
    }
    return true;
}

// LZNT1: 4 KB chunks, each stored or compressed with back-references whose field widths grow with the position.
bool lznt1(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_len) {
    size_t ip = 0, op = 0;
    while (ip + 2 <= in_len && op < out_len) {
        const uint16_t hdr = u16(in + ip);
        if (hdr == 0) break;
        const size_t chunk = (size_t)(hdr & 0xFFF) + 1;
        ip += 2;
        if (ip + chunk > in_len) return false;
        const size_t chunk_end = ip + chunk;
        const size_t out_start = op;
        if (!(hdr & 0x8000)) {
            const size_t n = std::min<size_t>(chunk, std::min<size_t>(4096, out_len - op));
            std::memcpy(out + op, in + ip, n);
            op += n;
            ip = chunk_end;
            continue;
        }
        while (ip < chunk_end) {
            const uint8_t flags = in[ip++];
            for (int bit = 0; bit < 8 && ip < chunk_end; bit++) {
                if (!(flags & (1 << bit))) {
                    if (op >= out_len) return true;
                    out[op++] = in[ip++];
                    continue;
                }
                if (ip + 2 > chunk_end) return false;
                const uint16_t tuple = u16(in + ip);
                ip += 2;
                const size_t pos = op - out_start;
                unsigned bits = 4;
                for (size_t l = pos ? pos - 1 : 0; l >= 0x10; l >>= 1) bits++;
                const size_t length = (tuple & ((1u << (16 - bits)) - 1)) + 3;
                const size_t offset = (tuple >> (16 - bits)) + 1;
                if (offset > pos) return false;
                for (size_t k = 0; k < length && op < out_len; k++, op++) out[op] = out[op - offset];
            }
        }
    }
    if (op < out_len) std::memset(out + op, 0, out_len - op);
    return true;
}

class NtfsFs final : public Filesystem {
public:
    NtfsFs(std::shared_ptr<Disk> disk, uint64_t base) : disk_(std::move(disk)), base_(base) {}
    bool init(std::string& why);

    const char* type() const override { return "NTFS"; }
    std::string label() const override { return label_; }
    uint32_t serial() const override { return serial_; }
    uint64_t bytes() const override { return total_bytes_; }
    std::string warning() const override {
        return dirty_ ? "Windows did not close this drive cleanly, so the newest files may be missing." : std::string();
    }
    int stat(const std::string& path, Stat& out) override;
    int list(const std::string& path, std::vector<DirItem>& out) override;
    int open(const std::string& path, std::unique_ptr<FileReader>& out) override;

    // --- for NtfsFile ---
    uint32_t cluster_bytes() const { return cb_; }
    int read_runs(const std::vector<Run>& runs, uint64_t off, uint8_t* out, size_t len, size_t& got, uint64_t limit, bool data = false);
    int read_unit(const Stream& s, uint64_t unit_index, std::vector<uint8_t>& out, uint64_t limit);
    Disk& disk() { return *disk_; }

private:
    struct Item {
        std::string name;
        bool dir = false;
        uint64_t size = 0, mft = 0;
        int64_t mtime = 0;
    };
    struct Dir {
        std::vector<Item> items;
        std::unordered_map<std::string, uint32_t> exact, folded;
    };

    int load_record(uint64_t n, std::vector<uint8_t>& rec);
    int read_at_lcn(int64_t lcn, uint64_t within, void* out, size_t len, bool data = false) {
        const uint64_t at = base_ + (uint64_t)lcn * cb_ + within;
        return data ? disk_->read_data(at, out, len) : disk_->read(at, out, len);
    }
    int fixup(uint8_t* rec, size_t size, const char* magic);
    // The stream of type `type` named `name` (UTF-16, "" for the unnamed one) of record `n`, with the pieces that sit in
    // other records through its attribute list.
    int load_stream(uint64_t n, const std::vector<uint8_t>& rec, uint32_t type, const std::u16string& name, Stream& out);
    int collect(const std::vector<uint8_t>& rec, uint32_t type, const std::u16string& name, std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& attrs);
    int stream_bytes(const Stream& s, std::vector<uint8_t>& out, size_t max);
    std::shared_ptr<const Dir> load_dir(uint64_t mft, int& err);
    int walk_entries(const uint8_t* base, size_t region_off, size_t region_end, size_t avail, const Stream& alloc, bool have_alloc,
                     uint64_t vcn_unit, uint32_t block_size, Dir& dir, std::set<uint64_t>& visited, int depth);
    int resolve(const std::string& path, Item& out);

    std::shared_ptr<Disk> disk_;
    uint64_t base_;
    uint32_t bps_ = 512, cb_ = 0, record_size_ = 1024, index_size_ = 4096;
    uint64_t clusters_ = 0, total_bytes_ = 0, mft_lcn_ = 0;
    uint32_t serial_ = 0;
    std::string label_;
    bool dirty_ = false;  // the volume's "dirty" flag: not unmounted cleanly (or Windows' fast start-up kept it)
    Stream mft_;

    std::mutex mutex_;  // the record and folder caches
    std::map<uint64_t, std::shared_ptr<const std::vector<uint8_t>>> records_;
    std::list<uint64_t> record_order_;
    std::map<uint64_t, std::shared_ptr<const Dir>> dirs_;
    std::list<uint64_t> dir_order_;
};

// Applies the update sequence array: the last two bytes of each 512-byte piece were replaced by a check value.
int NtfsFs::fixup(uint8_t* rec, size_t size, const char* magic) {
    if (size < 48 || std::memcmp(rec, magic, 4) != 0) return -EIO;
    const size_t usa = u16(rec + 4), count = u16(rec + 6);
    if (count < 2 || usa + count * 2 > size || (count - 1) * 512 > size) return -EIO;
    const uint16_t usn = u16(rec + usa);
    for (size_t i = 1; i < count; i++) {
        uint8_t* tail = rec + i * 512 - 2;
        if (u16(tail) != usn) return -EIO;  // a torn write
        tail[0] = rec[usa + i * 2];
        tail[1] = rec[usa + i * 2 + 1];
    }
    return 0;
}

int NtfsFs::read_runs(const std::vector<Run>& runs, uint64_t off, uint8_t* out, size_t len, size_t& got, uint64_t limit, bool data) {
    got = 0;
    if (off >= limit) return 0;
    len = (size_t)std::min<uint64_t>(len, limit - off);
    while (got < len) {
        const uint64_t pos = off + got, vcn = pos / cb_;
        auto it = std::upper_bound(runs.begin(), runs.end(), vcn, [](uint64_t v, const Run& r) { return v < r.vcn; });
        if (it == runs.begin()) {  // before the first run: a hole
            std::memset(out + got, 0, len - got);
            got = len;
            break;
        }
        const Run& r = *(it - 1);
        if (vcn >= r.vcn + r.len) {  // between runs, or past the last one: nothing stored
            const uint64_t next = it == runs.end() ? ~0ull : it->vcn * cb_;
            const size_t n = (size_t)std::min<uint64_t>(len - got, next - pos);
            std::memset(out + got, 0, n);
            got += n;
            continue;
        }
        const uint64_t into = pos - r.vcn * cb_;
        const size_t n = (size_t)std::min<uint64_t>(len - got, r.len * cb_ - into);
        if (r.lcn < 0) {
            std::memset(out + got, 0, n);
        } else {
            if ((uint64_t)r.lcn + r.len > clusters_) return got ? 0 : -EIO;
            const int rr = read_at_lcn(r.lcn, into, out + got, n, data);
            if (rr != 0) return got ? 0 : rr;
        }
        got += n;
    }
    return 0;
}

// One compression unit (a few clusters that were compressed together) as its plain bytes.
int NtfsFs::read_unit(const Stream& s, uint64_t k, std::vector<uint8_t>& out, uint64_t limit) {
    const uint64_t unit = s.unit, first = k * unit;
    const size_t unit_bytes = (size_t)(unit * cb_);
    out.assign(unit_bytes, 0);
    if (first * cb_ >= limit) return 0;
    uint64_t stored = 0;  // clusters on disk
    std::vector<Run> mine;
    for (const Run& r : s.runs) {
        const uint64_t a = std::max<uint64_t>(r.vcn, first), b = std::min<uint64_t>(r.vcn + r.len, first + unit);
        if (a >= b) continue;
        mine.push_back({a - first, b - a, r.lcn < 0 ? -1 : r.lcn + (int64_t)(a - r.vcn)});
        if (r.lcn >= 0) stored += b - a;
    }
    if (stored == 0) return 0;
    size_t got = 0;
    if (stored == unit) return read_runs(mine, 0, out.data(), unit_bytes, got, ~0ull, true);  // not compressed after all
    std::vector<uint8_t> raw((size_t)(stored * cb_));
    // The compressed data is the first `stored` clusters of the unit, in order.
    size_t at = 0;
    for (const Run& r : mine) {
        if (r.lcn < 0) continue;
        const int rr = read_at_lcn(r.lcn, 0, raw.data() + at, (size_t)(r.len * cb_), true);
        if (rr != 0) return rr;
        at += (size_t)(r.len * cb_);
    }
    return lznt1(raw.data(), raw.size(), out.data(), unit_bytes) ? 0 : -EIO;
}

int NtfsFs::load_record(uint64_t n, std::vector<uint8_t>& rec) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = records_.find(n);
        if (it != records_.end()) {
            rec = *it->second;
            record_order_.remove(n);
            record_order_.push_front(n);
            return 0;
        }
    }
    rec.assign(record_size_, 0);
    size_t got = 0;
    const int r = read_runs(mft_.runs, n * record_size_, rec.data(), record_size_, got, mft_.real);
    if (r != 0) return r;
    if (got != record_size_) return -EIO;
    if (const int f = fixup(rec.data(), rec.size(), "FILE")) return f;
    std::lock_guard<std::mutex> lk(mutex_);
    records_[n] = std::make_shared<const std::vector<uint8_t>>(rec);
    record_order_.remove(n);
    record_order_.push_front(n);
    while (record_order_.size() > 256) {
        records_.erase(record_order_.back());
        record_order_.pop_back();
    }
    return 0;
}

// Every attribute of this type and name in a record (a copy of each, with the first virtual cluster it covers).
int NtfsFs::collect(const std::vector<uint8_t>& rec, uint32_t type, const std::u16string& name,
                    std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& attrs) {
    if (rec.size() < 0x30) return -EIO;
    size_t p = u16(rec.data() + 0x14);
    const size_t used = std::min<size_t>(u32(rec.data() + 0x18), rec.size());
    while (p + 16 <= used) {
        const uint32_t t = u32(&rec[p]);
        if (t == A_END) break;
        const uint32_t len = u32(&rec[p + 4]);
        if (len < 16 || p + len > used || (len & 7)) return -EIO;
        if (t == type) {
            if (len < (rec[p + 8] ? 0x40u : 0x18u)) return -EIO;  // shorter than its own header (resident 0x18, non-resident 0x40)
            const uint8_t* a = &rec[p];
            const unsigned nlen = a[9];
            const size_t noff = u16(a + 10);
            std::u16string n;
            if (nlen && noff + nlen * 2 <= len)
                for (unsigned i = 0; i < nlen; i++) n += (char16_t)u16(a + noff + i * 2);
            if (n == name) attrs.emplace_back(a[8] ? u64(a + 0x10) : 0, std::vector<uint8_t>(a, a + len));
        }
        p += len;
    }
    return 0;
}

int NtfsFs::load_stream(uint64_t n, const std::vector<uint8_t>& rec, uint32_t type, const std::u16string& name, Stream& out) {
    out = Stream();
    bool out_via_list = false;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> attrs;
    int r = collect(rec, type, name, attrs);
    if (r != 0) return r;
    // Pieces in other records, listed by the attribute list.
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> lists;
    collect(rec, A_ATTRLIST, std::u16string(), lists);
    if (!lists.empty()) {
        Stream list;
        const std::vector<uint8_t>& a = lists[0].second;
        if (!a[8]) {
            const size_t vlen = u32(&a[0x10]), voff = u16(&a[0x14]);
            if (voff + vlen <= a.size()) list.value.assign(a.begin() + voff, a.begin() + voff + vlen);
            list.resident = true;
        } else {
            list.real = u64(&a[0x30]);
            const size_t lmp = u16(&a[0x20]);
            if (lmp < 0x40 || lmp >= a.size() || !parse_runs(a.data() + lmp, a.data() + a.size(), u64(&a[0x10]), list.runs)) return -EIO;
            if (list.real > (4u << 20)) return -EIO;
            list.value.resize((size_t)list.real);
            size_t got = 0;
            r = read_runs(list.runs, 0, list.value.data(), list.value.size(), got, list.real);
            if (r != 0) return r;
        }
        std::set<uint64_t> seen;
        for (size_t p = 0; p + 0x1A <= list.value.size();) {
            const uint8_t* e = &list.value[p];
            const uint16_t elen = u16(e + 4);
            if (elen < 0x1A || p + elen > list.value.size()) break;
            p += elen;
            if (u32(e) != type) continue;
            const unsigned nlen = e[6], noff = e[7];
            std::u16string en;
            for (unsigned i = 0; i < nlen && noff + (i + 1) * 2 <= elen; i++) en += (char16_t)u16(e + noff + i * 2);
            if (en != name) continue;
            const uint64_t ref = u64(e + 0x10) & REF_MASK;
            if (ref == n || !seen.insert(ref).second) continue;  // this record's own are already in `attrs`
            std::vector<uint8_t> ext;
            r = load_record(ref, ext);
            if (r != 0) return r;
            if ((u64(ext.data() + 0x20) & REF_MASK) != n) continue;  // not an extension of this file
            collect(ext, type, name, attrs);
            out_via_list = true;
        }
    }
    if (attrs.empty()) return 0;
    out.via_list = out_via_list;
    std::stable_sort(attrs.begin(), attrs.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    out.found = true;
    const std::vector<uint8_t>& head = attrs[0].second;
    if (!head[8]) {  // resident
        out.resident = true;
        const size_t vlen = u32(&head[0x10]), voff = u16(&head[0x14]);
        if (voff + vlen > head.size()) return -EIO;
        out.value.assign(head.begin() + voff, head.begin() + voff + vlen);
        out.real = out.init = vlen;
        return 0;
    }
    const uint16_t flags = u16(&head[12]);
    out.compressed = flags & 0x0001;
    out.encrypted = flags & 0x4000;
    out.sparse = flags & 0x8000;
    out.unit = out.compressed ? (1u << u16(&head[0x22])) : 0;
    out.real = u64(&head[0x30]);
    out.init = u64(&head[0x38]);
    if (out.unit > 4096) return -EIO;
    for (auto& [start, a] : attrs) {
        if (!a[8]) continue;
        const size_t mp = u16(&a[0x20]);
        if (mp < 0x40 || mp >= a.size() || !parse_runs(a.data() + mp, a.data() + a.size(), u64(&a[0x10]), out.runs)) return -EIO;
    }
    // Runs must follow each other; a gap is a hole.
    uint64_t next = 0;
    for (const Run& run : out.runs) {
        if (run.vcn < next) return -EIO;
        next = run.vcn + run.len;
    }
    return 0;
}

int NtfsFs::stream_bytes(const Stream& s, std::vector<uint8_t>& out, size_t max) {
    if (s.resident) {
        out = s.value;
        return 0;
    }
    if (s.real > max) return -EIO;
    out.resize((size_t)s.real);
    size_t got = 0;
    return read_runs(s.runs, 0, out.data(), out.size(), got, s.real);
}

bool NtfsFs::init(std::string& why) {
    uint8_t b[512];
    if (disk_->read(base_, b, sizeof b) != 0) {
        why = "the first sector could not be read";
        return false;
    }
    if (std::memcmp(b + 3, "NTFS    ", 8) != 0 || b[510] != 0x55 || b[511] != 0xAA) {
        why = "not an NTFS boot sector";
        return false;
    }
    bps_ = u16(b + 11);
    unsigned spc = b[13];
    if (spc > 0x80) spc = spc >= 0xF0 ? 1u << (256 - spc) : 0;  // above 0x80 (128 sectors, 64 KB at 512 bytes) it is written as a power of two
    if (bps_ < 512 || bps_ > 4096 || (bps_ & (bps_ - 1)) || spc == 0 || (spc & (spc - 1))) {
        why = "unusual sector or cluster size";
        return false;
    }
    cb_ = bps_ * spc;
    const uint64_t sectors = u64(b + 0x28);
    mft_lcn_ = u64(b + 0x30);
    const int8_t rec = (int8_t)b[0x40], idx = (int8_t)b[0x44];
    if (rec < -16 || idx < -16 || rec == 0 || idx == 0) {  // a negative value is a power of two (-10: 1024 bytes)
        why = "the NTFS record sizes are not valid";
        return false;
    }
    record_size_ = rec > 0 ? (uint32_t)rec * cb_ : 1u << -rec;
    index_size_ = idx > 0 ? (uint32_t)idx * cb_ : 1u << -idx;
    if (record_size_ < 512 || record_size_ > MAX_RECORD || index_size_ < 512 || index_size_ > MAX_RECORD || sectors == 0) {
        why = "the NTFS record sizes are not valid";
        return false;
    }
    clusters_ = sectors * bps_ / cb_;
    total_bytes_ = sectors * bps_;
    const uint64_t sn = u64(b + 0x48);
    serial_ = (uint32_t)(sn ^ (sn >> 32));
    if (!serial_) serial_ = 1;
    if (mft_lcn_ >= clusters_) {
        why = "the file table is outside the volume";
        return false;
    }
    // Record 0 is the file table's own record: it tells where the rest of the table is.
    std::vector<uint8_t> r0(record_size_);
    if (read_at_lcn((int64_t)mft_lcn_, 0, r0.data(), r0.size()) != 0) {
        why = "the file table could not be read";
        return false;
    }
    if (fixup(r0.data(), r0.size(), "FILE") != 0) {
        why = "the file table is damaged";
        return false;
    }
    // Until its own runs are known, the file table is taken to be 256 KB from its start (where its first records are), so that
    // an attribute list in record 0 can be followed to the extension records that describe the rest.
    mft_ = Stream();
    mft_.runs.push_back({0, (256 * 1024 + cb_ - 1) / cb_, (int64_t)mft_lcn_});
    mft_.real = mft_.runs[0].len * cb_;
    Stream full;
    if (load_stream(0, r0, A_DATA, std::u16string(), full) != 0 || !full.found || full.resident || full.runs.empty()) {
        why = "the file table's own record is damaged";
        return false;
    }
    mft_ = full;
    std::vector<uint8_t> root;
    if (load_record(5, root) != 0 || !(u16(root.data() + 0x16) & 2)) {
        why = "the root folder is damaged";
        return false;
    }
    std::vector<uint8_t> vol;  // record 3: the volume's name
    if (load_record(3, vol) == 0) {
        std::vector<std::pair<uint64_t, std::vector<uint8_t>>> names;
        collect(vol, A_VOLNAME, std::u16string(), names);
        if (!names.empty() && !names[0].second[8]) {
            const auto& a = names[0].second;
            const size_t vlen = u32(&a[0x10]), voff = u16(&a[0x14]);
            if (voff + vlen <= a.size()) {
                std::u16string n;
                for (size_t i = 0; i + 1 < vlen; i += 2) n += (char16_t)u16(&a[voff + i]);
                label_ = utf16_to_utf8(n);
            }
        }
        std::vector<std::pair<uint64_t, std::vector<uint8_t>>> info;  // $VOLUME_INFORMATION: major, minor, flags
        collect(vol, 0x70, std::u16string(), info);
        if (!info.empty() && !info[0].second[8]) {
            const auto& a = info[0].second;
            const size_t voff = u16(&a[0x14]);
            if (u32(&a[0x10]) >= 12 && voff + 12 <= a.size()) dirty_ = u16(&a[voff + 10]) & 0x0001;
        }
    }
    return true;
}

// One folder level of the index B-tree: its entries, and the sub-blocks they point to.
int NtfsFs::walk_entries(const uint8_t* base, size_t region_off, size_t region_end, size_t avail, const Stream& alloc, bool have_alloc,
                         uint64_t vcn_unit, uint32_t block_size, Dir& dir, std::set<uint64_t>& visited, int depth) {
    if (depth > 24 || region_end > avail || region_off > region_end) return -EIO;
    for (size_t p = region_off; p + 16 <= region_end;) {
        const uint8_t* e = base + p;
        const uint16_t elen = u16(e + 8), klen = u16(e + 10), flags = u16(e + 12);
        if (elen < 16 || (elen & 7) || p + elen > region_end) return -EIO;
        if (!(flags & 2) && klen >= 0x42) {  // not the end marker: a file name
            const uint8_t* k = e + 16;
            const unsigned nlen = k[0x40], ns = k[0x41];
            if (nlen && 0x42 + nlen * 2 <= klen && 16 + klen <= elen && ns != 2) {  // 2: the DOS twin of a long name
                const uint64_t mft = u64(e) & REF_MASK;
                if (mft >= 24) {
                    std::u16string n;
                    for (unsigned i = 0; i < nlen; i++) n += (char16_t)u16(k + 0x42 + i * 2);
                    Item it;
                    it.name = utf16_to_utf8(n);
                    it.mft = mft;
                    it.dir = u32(k + 0x38) & 0x10000000;
                    it.size = it.dir ? 0 : u64(k + 0x30);
                    const uint64_t ft = u64(k + 0x10);  // modified, 100 ns since 1601
                    it.mtime = ft > 116444736000000000ull ? (int64_t)((ft - 116444736000000000ull) / 10000000ull) : 0;
                    dir.items.push_back(std::move(it));
                }
            }
        }
        if ((flags & 1) && elen >= 24) {  // a sub-block
            const uint64_t vcn = u64(e + elen - 8);
            if (!have_alloc) return -EIO;
            if (!visited.insert(vcn).second || visited.size() > 200000) return -EIO;  // a loop
            std::vector<uint8_t> blk(block_size);
            size_t got = 0;
            int r = read_runs(alloc.runs, vcn * vcn_unit, blk.data(), blk.size(), got, alloc.real);
            if (r != 0) return r;
            if (got != blk.size()) return -EIO;
            if ((r = fixup(blk.data(), blk.size(), "INDX")) != 0) return r;
            const size_t off = u32(&blk[0x18]), total = u32(&blk[0x1C]);
            r = walk_entries(blk.data() + 0x18, off, total, blk.size() - 0x18, alloc, have_alloc, vcn_unit, block_size, dir, visited, depth + 1);
            if (r != 0) return r;
        }
        if (flags & 2) break;
        p += elen;
    }
    return 0;
}

std::shared_ptr<const NtfsFs::Dir> NtfsFs::load_dir(uint64_t mft, int& err) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = dirs_.find(mft);
        if (it != dirs_.end()) {
            dir_order_.remove(mft);
            dir_order_.push_front(mft);
            return it->second;
        }
    }
    std::vector<uint8_t> rec;
    err = load_record(mft, rec);
    if (err != 0) return nullptr;
    if (!(u16(rec.data() + 0x16) & 2)) {
        err = -ENOTDIR;
        return nullptr;
    }
    const std::u16string i30 = u"$I30";
    Stream root, alloc;
    err = load_stream(mft, rec, A_INDEX_ROOT, i30, root);
    if (err != 0 || !root.found || !root.resident || root.value.size() < 0x20) {
        err = err ? err : -EIO;
        return nullptr;
    }
    err = load_stream(mft, rec, A_INDEX_ALLOC, i30, alloc);
    if (err != 0) return nullptr;
    const uint32_t block = u32(root.value.data() + 8);
    if (block < 512 || block > MAX_RECORD) {
        err = -EIO;
        return nullptr;
    }
    const uint64_t vcn_unit = cb_ <= block ? cb_ : 512;  // index blocks are numbered in clusters, or in 512-byte pieces when a cluster is bigger
    auto dir = std::make_shared<Dir>();
    std::set<uint64_t> visited;
    const uint8_t* node = root.value.data() + 0x10;
    err = walk_entries(node, u32(node), u32(node + 4), root.value.size() - 0x10, alloc, alloc.found && !alloc.resident, vcn_unit, block, *dir,
                       visited, 0);
    if (err != 0) return nullptr;
    for (uint32_t i = 0; i < dir->items.size(); i++) {
        dir->exact.emplace(dir->items[i].name, i);
        dir->folded.emplace(fold_name(dir->items[i].name), i);
    }
    std::lock_guard<std::mutex> lk(mutex_);
    dirs_[mft] = dir;
    dir_order_.remove(mft);
    dir_order_.push_front(mft);
    while (dir_order_.size() > 24) {
        dirs_.erase(dir_order_.back());
        dir_order_.pop_back();
    }
    err = 0;
    return dir;
}

int NtfsFs::resolve(const std::string& path, Item& out) {
    out = Item();
    out.dir = true;
    out.mft = 5;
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
        auto dir = load_dir(out.mft, err);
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
    }
    return 0;
}

int NtfsFs::stat(const std::string& path, Stat& st) {
    Item it;
    const int r = resolve(path, it);
    if (r != 0) return r;
    st.dir = it.dir;
    st.size = it.dir ? 0 : it.size;
    st.mtime = it.mtime;
    return 0;
}

int NtfsFs::list(const std::string& path, std::vector<DirItem>& out) {
    Item it;
    int r = resolve(path, it);
    if (r != 0) return r;
    if (!it.dir) return -ENOTDIR;
    auto dir = load_dir(it.mft, r);
    if (!dir) return r ? r : -EIO;
    out.clear();
    out.reserve(dir->items.size());
    for (const Item& item : dir->items) {
        DirItem d;
        d.name = item.name;
        d.st.dir = item.dir;
        d.st.size = item.size;
        d.st.mtime = item.mtime;
        out.push_back(std::move(d));
    }
    return 0;
}

// A file: its stream, a read-ahead buffer, and the last decompressed unit.
class NtfsFile final : public FileReader {
public:
    NtfsFile(NtfsFs* fs, std::shared_ptr<Disk> keep, Stream s) : fs_(fs), keep_(std::move(keep)), s_(std::move(s)) {}
    uint64_t size() const override { return s_.real; }
    int64_t read(uint64_t off, void* out, size_t len) override;
    size_t fragments() const override { return s_.runs.size(); }
    std::string describe() const override;

private:
    static constexpr size_t RA_MIN = 32 * 1024, RA_MAX = 256 * 1024, PER_CALL = 1 << 20;
    int raw(uint64_t off, uint8_t* out, size_t len, size_t& got);
    NtfsFs* fs_;
    std::shared_ptr<Disk> keep_;
    Stream s_;
    std::mutex m_;
    std::vector<uint8_t> ra_, unit_;
    uint64_t ra_off_ = 0, unit_index_ = ~0ull, last_end_ = ~0ull;
    size_t ra_len_ = 0, ra_size_ = RA_MIN;
};

std::string NtfsFile::describe() const {
    std::string d = s_.resident ? "resident" : "non-resident, " + std::to_string(s_.runs.size()) + " runs";
    if (s_.via_list) d += ", through an attribute list";
    if (s_.compressed) d += ", compressed";
    if (s_.sparse) d += ", sparse";
    for (const Run& r : s_.runs)
        if (r.lcn < 0) {
            d += ", has holes";
            break;
        }
    return d;
}

// The bytes of the stream, whatever it is stored as.
int NtfsFile::raw(uint64_t off, uint8_t* out, size_t len, size_t& got) {
    got = 0;
    if (s_.resident) {
        if (off >= s_.value.size()) return 0;
        got = std::min<size_t>(len, s_.value.size() - (size_t)off);
        std::memcpy(out, s_.value.data() + off, got);
        return 0;
    }
    const uint64_t valid = std::min(s_.real, s_.init);  // past the initialised part the file reads as zeros
    if (!s_.compressed) {
        const int r = fs_->read_runs(s_.runs, off, out, (size_t)std::min<uint64_t>(len, valid > off ? valid - off : 0), got, valid, true);
        if (r == 0 && got < len && off + got < s_.real) {  // the zero tail
            const size_t n = (size_t)std::min<uint64_t>(len - got, s_.real - (off + got));
            std::memset(out + got, 0, n);
            got += n;
        }
        return r;
    }
    const uint64_t unit_bytes = (uint64_t)s_.unit * fs_->cluster_bytes();
    while (got < len && off + got < s_.real) {
        const uint64_t pos = off + got, k = pos / unit_bytes;
        if (k != unit_index_) {
            const int r = fs_->read_unit(s_, k, unit_, ~0ull);
            if (r != 0) {
                unit_index_ = ~0ull;
                return got ? 0 : r;
            }
            unit_index_ = k;
        }
        const size_t within = (size_t)(pos - k * unit_bytes);
        const size_t n = (size_t)std::min<uint64_t>({len - got, unit_bytes - within, s_.real - pos});
        std::memcpy(out + got, unit_.data() + within, n);
        got += n;
    }
    return 0;
}

int64_t NtfsFile::read(uint64_t off, void* out, size_t len) {
    std::lock_guard<std::mutex> lk(m_);
    if (off >= s_.real || len == 0) return 0;
    len = (size_t)std::min<uint64_t>({len, s_.real - off, PER_CALL});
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
        if (rem >= RA_MAX || s_.resident) {
            err = raw(at, o + got, rem, read);
            got += read;
        } else {
            ra_size_ = sequential ? std::min(RA_MAX, ra_size_ * 2) : RA_MIN;
            const uint64_t from = at & ~uint64_t(4095);
            const uint64_t want_end = std::min<uint64_t>(at + std::max(ra_size_, rem), s_.real);
            const uint64_t to = std::min<uint64_t>((want_end + 4095) & ~uint64_t(4095), s_.real);
            const size_t fill = (size_t)(to - from);
            if (ra_.size() < fill) ra_.resize(RA_MAX + 8192);
            ra_len_ = 0;
            err = raw(from, ra_.data(), fill, read);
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
    return (int64_t)got;
}

int NtfsFs::open(const std::string& path, std::unique_ptr<FileReader>& out) {
    Item it;
    int r = resolve(path, it);
    if (r != 0) return r;
    if (it.dir) return -EISDIR;
    std::vector<uint8_t> rec;
    r = load_record(it.mft, rec);
    if (r != 0) return r;
    Stream s;
    r = load_stream(it.mft, rec, A_DATA, std::u16string(), s);
    if (r != 0) return r;
    if (!s.found) {  // a file with no data at all
        s.found = s.resident = true;
    }
    if (s.encrypted) return -EACCES;  // EFS: the key is the user's, not the drive's
    out = std::make_unique<NtfsFile>(this, disk_, std::move(s));
    return 0;
}

}  // namespace

std::unique_ptr<Filesystem> mount_ntfs(const std::shared_ptr<Disk>& disk, uint64_t offset, std::string& why) {
    auto fs = std::make_unique<NtfsFs>(disk, offset);
    if (!fs->init(why)) return nullptr;
    return fs;
}

}  // namespace storage
