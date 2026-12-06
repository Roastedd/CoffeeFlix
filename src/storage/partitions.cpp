// What is on a disk: a bare file system, an MBR (with extended partitions) or a GPT, and what each partition holds.
// Reads only. Every partition is judged by what its first sector says, not by the type byte of the table, which
// PC tools set loosely (0x07 is exFAT and NTFS both).
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "storage/filesystem.hpp"

namespace storage {

namespace {

inline uint16_t u16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
inline uint32_t u32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
inline uint64_t u64(const uint8_t* p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }

void say(std::vector<std::string>* log, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void say(std::vector<std::string>* log, const char* fmt, ...) {
    if (!log) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log->push_back(buf);
}

std::string size_text(uint64_t bytes) {
    char buf[32];
    if (bytes >= 1000000000000ull) snprintf(buf, sizeof buf, "%.1f TB", bytes / 1e12);
    else if (bytes >= 1000000000ull) snprintf(buf, sizeof buf, "%.1f GB", bytes / 1e9);
    else snprintf(buf, sizeof buf, "%.0f MB", bytes / 1e6);
    return buf;
}

bool plausible_fat(const uint8_t* b) {
    const uint16_t bps = u16(b + 11);
    return (b[0] == 0xEB || b[0] == 0xE9) && b[510] == 0x55 && b[511] == 0xAA &&
           (bps == 512 || bps == 1024 || bps == 2048 || bps == 4096) && b[13] && !(b[13] & (b[13] - 1)) && u16(b + 14) && b[16];
}

struct Slot {
    int index;
    uint64_t offset, bytes;
    std::string name;  // GPT partition name, when there is one
};

void inspect(const std::shared_ptr<Disk>& disk, Slot slot, const char* scheme, std::vector<Partition>& out,
             std::vector<std::string>* log) {
    Partition p;
    p.index = slot.index;
    p.offset = slot.offset;
    p.bytes = slot.bytes;
    p.scheme = scheme;
    uint8_t b[1536] = {};
    const size_t want = slot.bytes >= sizeof b ? sizeof b : 512;
    if (disk->read(slot.offset, b, want) != 0) {
        p.type = "unreadable";
        p.note = "The start of this partition could not be read.";
        say(log, "%s%.0d: %s at %" PRIu64 ": the first sector could not be read", slot.index ? "partition " : "volume", slot.index, size_text(slot.bytes).c_str(), slot.offset);
        out.push_back(std::move(p));
        return;
    }
    std::string why;
    if (std::memcmp(b + 3, "EXFAT   ", 8) == 0) {
        p.fs = mount_fat(disk, slot.offset, slot.bytes, why);
        p.type = "exFAT";
    } else if (std::memcmp(b + 3, "NTFS    ", 8) == 0) {
        p.fs = mount_ntfs(disk, slot.offset, why);
        p.type = "NTFS";
    } else if (std::memcmp(b + 3, "-FVE-FS-", 8) == 0) {
        p.type = "BitLocker";
        p.note = "This drive is encrypted with BitLocker.";
    } else if (plausible_fat(b)) {
        p.fs = mount_fat(disk, slot.offset, slot.bytes, why);
        p.type = p.fs ? p.fs->type() : "FAT";
    } else if (want >= 1536 && u16(b + 1024 + 56) == 0xEF53) {
        p.type = "ext";
        p.note = "This is a Linux (ext) drive. FAT32, exFAT and NTFS drives work.";
    } else {
        bool zero = true;
        for (size_t i = 0; i < 512 && zero; i++) zero = b[i] == 0;
        p.type = zero ? "empty" : "unknown";
        p.note = zero ? "This partition is empty." : "This drive's format isn't recognised. FAT32, exFAT and NTFS drives work.";
    }
    if (!p.fs && !why.empty()) {
        p.note = "This drive's file system is damaged or not supported.";
        say(log, "%s volume can't be read: %s", p.type.c_str(), why.c_str());
    }
    if (p.fs) {
        p.label = p.fs->label();
        if (!p.fs->warning().empty()) p.note = p.fs->warning();  // mounted, but with a word of caution
    }
    if (p.label.empty()) p.label = slot.name;
    say(log, "%s%.0d: %s, %s%s%s%s", slot.index ? "partition " : "volume", slot.index, p.type.c_str(), size_text(slot.bytes).c_str(),
        p.label.empty() ? "" : " \"", p.label.c_str(), p.label.empty() ? "" : "\"");
    if (!p.note.empty()) say(log, "  %s", p.note.c_str());
    out.push_back(std::move(p));
}

void scan_gpt(const std::shared_ptr<Disk>& disk, std::vector<Partition>& out, std::vector<std::string>* log) {
    const uint32_t ss = disk->sector_size();
    uint8_t h[512];
    if (disk->read(ss, h, sizeof h) != 0 || std::memcmp(h, "EFI PART", 8) != 0) {
        say(log, "GPT: the table header is missing");
        Partition p;
        p.scheme = "GPT";
        p.type = "unreadable";
        p.note = "The disk's partition table can't be read.";
        out.push_back(std::move(p));
        return;
    }
    const uint64_t entries_lba = u64(h + 72);
    const uint32_t count = u32(h + 80), size = u32(h + 84);
    if (count == 0 || count > 256 || size < 128 || size > 512 || (size & (size - 1))) {
        say(log, "GPT: the table is not valid (%u entries of %u bytes)", count, size);
        return;
    }
    std::vector<uint8_t> table((size_t)count * size);
    if (disk->read(entries_lba * ss, table.data(), table.size()) != 0) {
        say(log, "GPT: the partition list could not be read");
        return;
    }
    int shown = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = &table[(size_t)i * size];
        bool used = false;
        for (int k = 0; k < 16; k++) used |= e[k] != 0;
        if (!used) continue;
        const uint64_t first = u64(e + 32), last = u64(e + 40);
        if (last < first || (disk->size() && (last + 1) * ss > disk->size())) {
            say(log, "GPT partition %u lies outside the disk", i + 1);
            continue;
        }
        std::u16string name;
        for (int k = 0; k < 36; k++) {
            const char16_t c = (char16_t)u16(e + 56 + k * 2);
            if (!c) break;
            name += c;
        }
        inspect(disk, {(int)i + 1, first * ss, (last - first + 1) * ss, utf16_to_utf8(name)}, "GPT", out, log);
        if (++shown >= 16) break;
    }
}

}  // namespace

std::vector<Partition> scan_disk(const std::shared_ptr<Disk>& disk, std::vector<std::string>* log) {
    std::vector<Partition> out;
    const uint32_t ss = disk->sector_size();
    say(log, "disk: %u-byte sectors, %s", ss, disk->size() ? size_text(disk->size()).c_str() : "size unknown");
    uint8_t b[512];
    if (disk->read(0, b, sizeof b) != 0) {
        say(log, "the first sector could not be read");
        Partition p;
        p.type = "unreadable";
        p.scheme = "none";
        p.note = "The drive could not be read.";
        out.push_back(std::move(p));
        return out;
    }
    // A disk formatted without a partition table (a "superfloppy"): the file system starts at sector 0. An MBR
    // never looks like a valid boot sector (its bytes 11 on are boot code), so a plausible one is taken for one.
    if (std::memcmp(b + 3, "EXFAT   ", 8) == 0 || std::memcmp(b + 3, "NTFS    ", 8) == 0) {
        say(log, "no partition table: the file system starts at the first sector");
        inspect(disk, {0, 0, disk->size(), ""}, "none", out, log);
        return out;
    }
    if (plausible_fat(b)) {
        std::string why;
        if (auto fs = mount_fat(disk, 0, disk->size(), why)) {
            say(log, "no partition table: the file system starts at the first sector");
            Partition p;
            p.scheme = "none";
            p.bytes = disk->size();
            p.type = fs->type();
            p.label = fs->label();
            p.fs = std::move(fs);
            say(log, "volume: %s \"%s\"", p.type.c_str(), p.label.c_str());
            out.push_back(std::move(p));
            return out;
        }
    }
    if (b[510] != 0x55 || b[511] != 0xAA) {
        say(log, "no partition table and no file system signature in the first sector");
        Partition p;
        p.scheme = "none";
        p.type = "unknown";
        p.note = "This drive's format isn't recognised. FAT32, exFAT and NTFS drives work.";
        out.push_back(std::move(p));
        return out;
    }
    struct Entry { uint8_t type; uint32_t start, sectors; };
    Entry e[4];
    bool gpt = false;
    for (int i = 0; i < 4; i++) {
        const uint8_t* p = b + 446 + i * 16;
        e[i] = {p[4], u32(p + 8), u32(p + 12)};
        gpt |= p[4] == 0xEE;
    }
    if (gpt) {
        say(log, "partition table: GPT");
        scan_gpt(disk, out, log);
        return out;
    }
    say(log, "partition table: MBR");
    for (int i = 0; i < 4; i++) {
        if (e[i].type == 0 || e[i].sectors == 0) continue;
        const uint64_t off = (uint64_t)e[i].start * ss, bytes = (uint64_t)e[i].sectors * ss;
        if (disk->size() && off + bytes > disk->size()) {
            say(log, "partition %d lies outside the disk (start %u, %u sectors)", i + 1, e[i].start, e[i].sectors);
            continue;
        }
        if (e[i].type == 0x05 || e[i].type == 0x0F || e[i].type == 0x85) {
            // Extended partition: a chain of boot records, each holding one logical partition and the link to the next.
            uint64_t ebr = e[i].start;
            int logical = 5;
            for (int hops = 0; hops < 32; hops++) {
                uint8_t r[512];
                if (disk->read(ebr * ss, r, sizeof r) != 0 || r[510] != 0x55 || r[511] != 0xAA) break;
                const uint8_t* p0 = r + 446;
                const uint8_t* p1 = r + 446 + 16;
                if (p0[4] != 0 && u32(p0 + 12) != 0) {
                    const uint64_t start = (ebr + u32(p0 + 8)) * ss, len = (uint64_t)u32(p0 + 12) * ss;
                    if (!disk->size() || start + len <= disk->size()) inspect(disk, {logical++, start, len, ""}, "MBR", out, log);
                }
                if (p1[4] == 0 || u32(p1 + 8) == 0) break;
                ebr = (uint64_t)e[i].start + u32(p1 + 8);
            }
            continue;
        }
        inspect(disk, {i + 1, off, bytes, ""}, "MBR", out, log);
    }
    if (out.empty()) {
        say(log, "the partition table lists no partitions");
        Partition p;
        p.scheme = "MBR";
        p.type = "empty";
        p.note = "This drive has no partitions.";
        out.push_back(std::move(p));
    }
    return out;
}

}  // namespace storage
