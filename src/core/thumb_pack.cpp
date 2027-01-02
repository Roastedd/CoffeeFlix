#include "core/thumb_pack.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/io_marker.hpp"
#include "core/store.hpp"
#include "core/util.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"

namespace thumb_pack {

namespace {

// Record: magic u32, key u64, stamp u64, time u32 (seconds), length u32, then `length` bytes. All little endian, written
// byte by byte (the console is big endian). Length 0 is "this one failed"; FORGOTTEN is a deletion.
constexpr uint32_t MAGIC = 0x31505443;  // "CTP1"
constexpr uint32_t FORGOTTEN = 0xFFFFFFFFu;
constexpr size_t HEADER = 28;
constexpr uint32_t MAX_PICTURE = 2u << 20;  // a "small picture" is never more than this: anything else is damage
constexpr int64_t FAILURE_SECONDS = 86400;
constexpr int64_t REFRESH_SECONDS = 7 * 86400;

struct Entry {
    uint64_t offset;  // of the picture's bytes
    uint32_t length;
    uint64_t stamp;
    uint32_t time;
};

std::mutex g_m;
std::string g_path_override;
uint64_t g_max_bytes = 40ull << 20;
size_t g_max_entries = 4000;
bool g_loaded = false;
FILE* g_file = nullptr;
uint64_t g_end = 0;  // where the last good record ends: the next one goes here
uint64_t g_last = 0;  // where that last record begins
std::unordered_map<uint64_t, Entry> g_index;

// The index file (thumbs.pack.idx): the index as it was when the pack ended at a certain place, so a start reads one small file and the
// records added since, and not the header of every picture (4000 seeks: 4 to 5 s on the console, with every picture waiting for them).
// It is a copy, written now and then and never needed: one that is missing, damaged or of another pack is ignored and made again.
//   magic u32, count u32, end u64, last record's place u64, last record's header (28 bytes: how a pack is recognized),
//   `count` times key u64, stamp u64, offset u64, length u32, time u32, then a checksum u64 of all before it.
constexpr uint32_t INDEX_MAGIC = 0x31495443;  // "CTI1"
constexpr size_t INDEX_HEAD = 24 + HEADER;
constexpr size_t INDEX_ENTRY = 32;
constexpr uint32_t INDEX_EVERY = 128;  // records added before it is written again
uint32_t g_unindexed = 0;  // records in the pack that the index file doesn't have

uint32_t g_generation = 0;  // the pack was cleared, changed: a copy under way is of something else now
bool g_compacting = false;

// The size once more, for bytes(): the main thread asks for it, and g_m is held through every read and write of the card (up to
// 5 s for a big pack without its index file). 32 bits are plenty (the pack stays near 40 MB), and all the Wii U has atomics for.
constexpr uint32_t UNKNOWN = 0xFFFFFFFFu;
std::atomic<uint32_t> g_size{UNKNOWN};
void note_size() { g_size.store((uint32_t)std::min<uint64_t>(g_end, UNKNOWN - 1)); }

std::string path() { return g_path_override.empty() ? util::join_path(platform::data_dir(), "thumbs.pack") : g_path_override; }

void put_u32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
void put_u64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
uint32_t get_u32(const uint8_t* p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
uint64_t get_u64(const uint8_t* p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }

uint32_t now32() { return (uint32_t)std::time(nullptr); }

void close_file() {
    if (g_file) fclose(g_file);
    g_file = nullptr;
}

std::string index_path() { return path() + ".idx"; }

// The index file into g_index, g_end and g_last; false (and nothing changed) if there is none to be believed.
bool load_index(uint64_t pack_size) {
    std::string data;
    if (!util::read_file(index_path(), data) || data.size() < INDEX_HEAD + 8) return false;
    const uint8_t* p = (const uint8_t*)data.data();
    const uint64_t count = get_u32(p + 4), end = get_u64(p + 8), last = get_u64(p + 16);
    if (get_u32(p) != INDEX_MAGIC || data.size() != INDEX_HEAD + count * INDEX_ENTRY + 8) return false;
    if (get_u64(p + data.size() - 8) != util::hash64(std::string_view(data.data(), data.size() - 8))) return false;
    // Of this pack: it is long enough, and the last record the index knew of is where it was, to the byte.
    uint8_t h[HEADER];
    if (end > pack_size || last + HEADER > end) return false;
    if (fseek(g_file, (long)last, SEEK_SET) != 0 || fread(h, 1, HEADER, g_file) != HEADER || memcmp(h, p + 24, HEADER) != 0) return false;
    std::unordered_map<uint64_t, Entry> index;
    index.reserve(count);
    for (uint64_t i = 0; i < count; i++) {
        const uint8_t* e = p + INDEX_HEAD + i * INDEX_ENTRY;
        const Entry entry{get_u64(e + 16), get_u32(e + 24), get_u64(e + 8), get_u32(e + 28)};
        if (entry.length > MAX_PICTURE || entry.offset < HEADER || entry.offset + entry.length > end) return false;
        index[get_u64(e)] = entry;
    }
    g_index = std::move(index);
    g_end = end;
    g_last = last;
    return true;
}

void save_index() {
    g_unindexed = 0;  // also when it can't be written: tried again after as many more
    if (!g_file || g_end == 0) return;
    // The pack first: after a power cut the index must not know of pictures that never reached the card.
    fflush(g_file);
    fsync(fileno(g_file));
    std::string data(INDEX_HEAD + g_index.size() * INDEX_ENTRY + 8, '\0');
    uint8_t* p = (uint8_t*)&data[0];
    put_u32(p, INDEX_MAGIC);
    put_u32(p + 4, (uint32_t)g_index.size());
    put_u64(p + 8, g_end);
    put_u64(p + 16, g_last);
    if (fseek(g_file, (long)g_last, SEEK_SET) != 0 || fread(p + 24, 1, HEADER, g_file) != HEADER) return;
    uint8_t* e = p + INDEX_HEAD;
    for (const auto& [key, entry] : g_index) {
        put_u64(e, key);
        put_u64(e + 8, entry.stamp);
        put_u64(e + 16, entry.offset);
        put_u32(e + 24, entry.length);
        put_u32(e + 28, entry.time);
        e += INDEX_ENTRY;
    }
    put_u64(e, util::hash64(std::string_view(data.data(), data.size() - 8)));
    util::write_file_atomic(index_path(), data);
}

// Reads the index file, then the headers of the records added since (all of them without an index file), seeking over the pictures.
// A damaged or half-written end is where the file stops being believed: the next record is written there.
void load() {
    if (g_loaded) return;
    g_loaded = true;
    g_index.clear();
    g_end = g_last = 0;
    g_unindexed = 0;
    const auto began = std::chrono::steady_clock::now();
    iomark::Scope io("read", path().c_str());
    g_file = fopen(path().c_str(), "r+b");
    if (!g_file) g_file = fopen(path().c_str(), "w+b");
    if (!g_file) return note_size();
    fseek(g_file, 0, SEEK_END);
    const uint64_t size = (uint64_t)ftell(g_file);
    const bool indexed = load_index(size);
    uint64_t at = g_end;
    uint8_t h[HEADER];
    while (at + HEADER <= size) {
        fseek(g_file, (long)at, SEEK_SET);
        if (fread(h, 1, HEADER, g_file) != HEADER || get_u32(h) != MAGIC) break;
        const uint64_t key = get_u64(h + 4), stamp = get_u64(h + 12);
        const uint32_t time = get_u32(h + 20), len = get_u32(h + 24);
        if (len != FORGOTTEN && (len > MAX_PICTURE || at + HEADER + len > size)) break;
        g_last = at;
        g_unindexed++;
        if (len == FORGOTTEN) {
            g_index.erase(key);
            at += HEADER;
            continue;
        }
        g_index[key] = Entry{at + HEADER, len, stamp, time};
        at += HEADER + len;
    }
    g_end = at;
    note_size();
    if (at < size) log_message(LOG_WARNING, "Thumbs", "The end of the thumbnail file was damaged (%llu bytes): dropped", (unsigned long long)(size - at));
    if (g_end > 0)
        log_message(LOG_OK, "Thumbs", "%zu kept pictures found in %d ms (%s, %u records read)", g_index.size(),
                    (int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count(),
                    indexed ? "from the index file" : "no index file", (unsigned)g_unindexed);
    if (g_unindexed >= INDEX_EVERY / 2) save_index();
}

// The picture at `e`, checked against its record: an index that is wrong after all must not show another film's poster.
bool read_picture(uint64_t key, const Entry& e, std::string& out) {
    out.assign(HEADER + e.length, '\0');
    const uint8_t* h = (const uint8_t*)out.data();
    if (!g_file || fseek(g_file, (long)(e.offset - HEADER), SEEK_SET) != 0 || fread(&out[0], 1, out.size(), g_file) != out.size() ||
        get_u32(h) != MAGIC || get_u64(h + 4) != key || get_u64(h + 12) != e.stamp || get_u32(h + 24) != e.length) {
        out.clear();
        return false;
    }
    out.erase(0, HEADER);
    return true;
}

bool append(uint64_t key, uint64_t stamp, uint32_t len, const std::string& bytes) {
    if (!g_file) return false;
    uint8_t h[HEADER];
    put_u32(h, MAGIC);
    put_u64(h + 4, key);
    put_u64(h + 12, stamp);
    put_u32(h + 20, now32());
    put_u32(h + 24, len);
    iomark::Scope io("write", path().c_str());
    if (fseek(g_file, (long)g_end, SEEK_SET) != 0) return false;
    if (fwrite(h, 1, HEADER, g_file) != HEADER) return false;
    if (len != 0 && len != FORGOTTEN && fwrite(bytes.data(), 1, len, g_file) != len) return false;
    fflush(g_file);
    if (len != FORGOTTEN) g_index[key] = Entry{g_end + HEADER, len == FORGOTTEN ? 0 : len, stamp, now32()};
    g_last = g_end;
    g_end += HEADER + (len == FORGOTTEN ? 0 : len);
    note_size();
    if (++g_unindexed >= INDEX_EVERY) save_index();
    return true;
}

// The newest pictures into a fresh file, the rest left behind; with `cutoff`, only those made since then (all of them
// otherwise kept, the limits aside). It copies tens of MB, so `lk` (g_m) is let go of between two pictures: those on the page come from the
// old file meanwhile, and what was added or forgotten in that time is seen to at the end.
void compact(std::unique_lock<std::mutex>& lk, uint32_t cutoff = 0) {
    if (g_compacting || !g_file) return;
    struct Item { uint64_t key; Entry e; };
    std::vector<Item> items;
    uint64_t total = 0;
    for (const auto& [key, e] : g_index)
        if (e.time >= cutoff) items.push_back({key, e});
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.e.time > b.e.time; });  // newest first
    const bool tidying = cutoff > 0;  // only age decides, not the size
    const uint64_t byte_goal = tidying ? ~0ull : g_max_bytes * 6 / 10;
    const size_t entry_goal = tidying ? ~(size_t)0 : std::max<size_t>(1, g_max_entries * 9 / 10);
    std::vector<Item> keep;
    for (const Item& it : items) {
        if (keep.size() >= entry_goal) break;
        if (it.e.length > 0 && total + it.e.length + HEADER > byte_goal) continue;
        total += it.e.length + HEADER;
        keep.push_back(it);
    }
    const std::string tmp = path() + ".new";
    FILE* out = fopen(tmp.c_str(), "wb");
    if (!out) return;
    iomark::Scope io("write", tmp.c_str());
    g_compacting = true;
    const uint32_t generation = g_generation;
    const uint64_t copied_to = g_end;  // records from here on were added while copying
    std::unordered_map<uint64_t, Entry> index;
    uint64_t at = 0, last = 0;
    bool ok = true;
    std::string bytes;
    auto write = [&](const Item& it) {
        uint8_t h[HEADER];
        put_u32(h, MAGIC);
        put_u64(h + 4, it.key);
        put_u64(h + 12, it.e.stamp);
        put_u32(h + 20, it.e.time);
        put_u32(h + 24, it.e.length);
        if (fwrite(h, 1, HEADER, out) != HEADER || (it.e.length && fwrite(bytes.data(), 1, it.e.length, out) != it.e.length)) return false;
        index[it.key] = Entry{at + HEADER, it.e.length, it.e.stamp, it.e.time};
        last = at;
        at += HEADER + it.e.length;
        return true;
    };
    for (const Item& it : keep) {
        const auto now = g_index.find(it.key);
        if (now == g_index.end() || now->second.offset != it.e.offset) continue;  // forgotten or written again meanwhile
        if (!read_picture(it.key, it.e, bytes)) continue;  // unreadable: left out
        lk.unlock();
        ok = write(it);
        std::this_thread::yield();  // a mutex is not fair: whoever waits for a picture goes first
        lk.lock();
        if (!ok || g_generation != generation) break;
    }
    if (ok && g_generation == generation)
        for (const auto& [key, e] : g_index)
            if (e.offset >= copied_to && read_picture(key, e, bytes) && !(ok = write(Item{key, e}))) break;
    ok = fclose(out) == 0 && ok;
    g_compacting = false;
    if (!ok || g_generation != generation) {
        std::remove(tmp.c_str());
        return;
    }
    close_file();
    std::remove(index_path().c_str());  // it is of the old one
    std::remove(path().c_str());
    if (std::rename(tmp.c_str(), path().c_str()) != 0) {
        std::remove(tmp.c_str());
        g_loaded = false;  // start over from whatever is there
        g_size.store(UNKNOWN);
        g_index.clear();
        return;
    }
    g_file = fopen(path().c_str(), "r+b");
    std::swap(g_index, index);  // `index`: the old one from here on
    g_end = at;
    g_last = last;
    note_size();
    std::vector<uint64_t> forgotten;  // while they were being copied
    for (const auto& [key, e] : g_index)
        if (!index.count(key)) forgotten.push_back(key);
    for (uint64_t key : forgotten) {
        g_index.erase(key);
        append(key, 0, FORGOTTEN, std::string());
    }
    save_index();
    log_message(LOG_OK, "Thumbs", "Thumbnail file tidied: %zu pictures kept, %llu KB", g_index.size(), (unsigned long long)(g_end / 1024));
}

}  // namespace

bool get(uint64_t key, uint64_t stamp, std::string& jpg, int64_t max_age_seconds) {
    std::lock_guard<std::mutex> lk(g_m);
    load();
    auto it = g_index.find(key);
    if (!g_file || it == g_index.end() || it->second.stamp != stamp || it->second.length == 0) return false;
    if (max_age_seconds > 0 && (int64_t)now32() - (int64_t)it->second.time > max_age_seconds) return false;
    iomark::Scope io("read", path().c_str());
    if (!read_picture(key, it->second, jpg)) return false;  // damaged: this one only (it is made again and written at the end)
    // One that is still being looked at is written again once a week, so tidy() keeps it.
    if ((int64_t)now32() - (int64_t)it->second.time > REFRESH_SECONDS) append(key, stamp, (uint32_t)jpg.size(), jpg);
    return true;
}

void put(uint64_t key, uint64_t stamp, const std::string& jpg) {
    if (jpg.empty() || jpg.size() > MAX_PICTURE) return;
    std::unique_lock<std::mutex> lk(g_m);
    load();
    if (!append(key, stamp, (uint32_t)jpg.size(), jpg)) return;
    if (g_end > g_max_bytes || g_index.size() > g_max_entries) compact(lk);
}

void put_failure(uint64_t key, uint64_t stamp) {
    std::lock_guard<std::mutex> lk(g_m);
    load();
    append(key, stamp, 0, std::string());
}

bool failed_recently(uint64_t key, uint64_t stamp) {
    std::lock_guard<std::mutex> lk(g_m);
    load();
    auto it = g_index.find(key);
    return it != g_index.end() && it->second.length == 0 && it->second.stamp == stamp &&
           (int64_t)now32() - (int64_t)it->second.time < FAILURE_SECONDS;
}

void forget(uint64_t key) {
    std::lock_guard<std::mutex> lk(g_m);
    load();
    if (!g_index.count(key)) return;
    g_index.erase(key);
    append(key, 0, FORGOTTEN, std::string());
}

bool enabled() { return store::get_bool("show_thumbs", true); }
void set_enabled(bool on) { store::set_bool("show_thumbs", on); }

void tidy(int days) {
    if (days <= 0) return;
    std::unique_lock<std::mutex> lk(g_m);
    load();
    const uint32_t now = now32(), cutoff = now > (uint32_t)days * 86400u ? now - (uint32_t)days * 86400u : 0;
    if (cutoff == 0) return;
    size_t old = 0;
    uint64_t kept = 0;
    for (const auto& [key, e] : g_index) {
        if (e.time < cutoff) old++;
        else kept += HEADER + e.length;
    }
    if (old == 0 || !g_file) return;
    // Dropping them means copying all the others into a new file. Once a pack is a month old some
    // picture turns too old on most days: it is done when a fifth of the file goes, not for each of them.
    if ((g_end - std::min(kept, g_end)) * 5 < g_end) return;
    log_message(LOG_OK, "Thumbs", "Dropping %zu pictures not made or seen for %d days", old, days);
    compact(lk, cutoff);
}

void clear() {
    std::lock_guard<std::mutex> lk(g_m);
    close_file();
    g_index.clear();
    g_end = 0;
    g_loaded = false;
    g_generation++;
    std::remove(path().c_str());
    std::remove((path() + ".new").c_str());
    std::remove(index_path().c_str());
    note_size();
}

bool size_known() { return g_size.load() != UNKNOWN; }

uint64_t bytes() {
    const uint32_t size = g_size.load();
    return size == UNKNOWN ? 0 : size;
}

size_t count() {
    std::lock_guard<std::mutex> lk(g_m);
    load();
    return g_index.size();
}

void remove_old_folder() {
    const std::string dir = util::join_path(platform::data_dir(), "thumbs");
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> doomed;
    bool other = false;
    while (dirent* e = readdir(d)) {
        const std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        const bool ours = (name.size() > 4 && (name.compare(name.size() - 4, 4, ".jpg") == 0 || name.compare(name.size() - 4, 4, ".png") == 0 ||
                                               name.compare(name.size() - 5, 5, ".meta") == 0)) ||
                          (name.size() > 5 && name.compare(name.size() - 5, 5, "-fail") == 0) || name.find(".tmp") != std::string::npos;
        if (ours) doomed.push_back(util::join_path(dir, name));
        else other = true;
    }
    closedir(d);
    for (const std::string& f : doomed) std::remove(f.c_str());
    if (!other) rmdir(dir.c_str());
    if (!doomed.empty()) log_message(LOG_OK, "Thumbs", "Removed %zu old thumbnail files (they are kept in thumbs.pack now)", doomed.size());
}

void configure(const std::string& path_, uint64_t max_bytes, size_t max_entries) {
    std::lock_guard<std::mutex> lk(g_m);
    close_file();
    g_index.clear();
    g_end = 0;
    g_loaded = false;
    g_generation++;
    g_size.store(UNKNOWN);
    g_path_override = path_;
    g_max_bytes = max_bytes;
    g_max_entries = max_entries;
}

}  // namespace thumb_pack
