#include "core/thumb_pack.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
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
std::unordered_map<uint64_t, Entry> g_index;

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

// Reads the record headers (seeking over the pictures) into the index. A damaged or half-written end is where the
// file stops being believed: the next record is written there.
void load() {
    if (g_loaded) return;
    g_loaded = true;
    g_index.clear();
    g_end = 0;
    iomark::Scope io("read", path().c_str());
    g_file = fopen(path().c_str(), "r+b");
    if (!g_file) g_file = fopen(path().c_str(), "w+b");
    if (!g_file) return;
    fseek(g_file, 0, SEEK_END);
    const uint64_t size = (uint64_t)ftell(g_file);
    uint64_t at = 0;
    uint8_t h[HEADER];
    while (at + HEADER <= size) {
        fseek(g_file, (long)at, SEEK_SET);
        if (fread(h, 1, HEADER, g_file) != HEADER || get_u32(h) != MAGIC) break;
        const uint64_t key = get_u64(h + 4), stamp = get_u64(h + 12);
        const uint32_t time = get_u32(h + 20), len = get_u32(h + 24);
        if (len == FORGOTTEN) {
            g_index.erase(key);
            at += HEADER;
            continue;
        }
        if (len > MAX_PICTURE || at + HEADER + len > size) break;
        g_index[key] = Entry{at + HEADER, len, stamp, time};
        at += HEADER + len;
    }
    g_end = at;
    if (at < size) log_message(LOG_WARNING, "Thumbs", "The end of the thumbnail file was damaged (%llu bytes): dropped", (unsigned long long)(size - at));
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
    g_end += HEADER + (len == FORGOTTEN ? 0 : len);
    return true;
}

// The newest pictures into a fresh file, the rest left behind; with `cutoff`, only those made since then (all of them
// otherwise kept, the limits aside).
void compact(uint32_t cutoff = 0) {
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
    std::unordered_map<uint64_t, Entry> index;
    uint64_t at = 0;
    bool ok = true;
    std::string bytes;
    for (const Item& it : keep) {
        bytes.assign(it.e.length, '\0');
        if (it.e.length) {
            fseek(g_file, (long)it.e.offset, SEEK_SET);
            if (fread(&bytes[0], 1, it.e.length, g_file) != it.e.length) continue;  // unreadable: left out
        }
        uint8_t h[HEADER];
        put_u32(h, MAGIC);
        put_u64(h + 4, it.key);
        put_u64(h + 12, it.e.stamp);
        put_u32(h + 20, it.e.time);
        put_u32(h + 24, it.e.length);
        if (fwrite(h, 1, HEADER, out) != HEADER || (it.e.length && fwrite(bytes.data(), 1, it.e.length, out) != it.e.length)) {
            ok = false;
            break;
        }
        index[it.key] = Entry{at + HEADER, it.e.length, it.e.stamp, it.e.time};
        at += HEADER + it.e.length;
    }
    fclose(out);
    if (!ok) {
        std::remove(tmp.c_str());
        return;
    }
    close_file();
    std::remove(path().c_str());
    if (std::rename(tmp.c_str(), path().c_str()) != 0) {
        std::remove(tmp.c_str());
        g_loaded = false;  // start over from whatever is there
        g_index.clear();
        return;
    }
    g_file = fopen(path().c_str(), "r+b");
    g_index = std::move(index);
    g_end = at;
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
    jpg.assign(it->second.length, '\0');
    if (fseek(g_file, (long)it->second.offset, SEEK_SET) != 0 || fread(&jpg[0], 1, it->second.length, g_file) != it->second.length) {
        jpg.clear();
        return false;
    }
    // One that is still being looked at is written again once a week, so tidy() keeps it.
    if ((int64_t)now32() - (int64_t)it->second.time > REFRESH_SECONDS) append(key, stamp, (uint32_t)jpg.size(), jpg);
    return true;
}

void put(uint64_t key, uint64_t stamp, const std::string& jpg) {
    if (jpg.empty() || jpg.size() > MAX_PICTURE) return;
    std::lock_guard<std::mutex> lk(g_m);
    load();
    if (!append(key, stamp, (uint32_t)jpg.size(), jpg)) return;
    if (g_end > g_max_bytes || g_index.size() > g_max_entries) compact();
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
    std::lock_guard<std::mutex> lk(g_m);
    load();
    const uint32_t now = now32(), cutoff = now > (uint32_t)days * 86400u ? now - (uint32_t)days * 86400u : 0;
    if (cutoff == 0) return;
    size_t old = 0;
    for (const auto& [key, e] : g_index) old += e.time < cutoff;
    if (old == 0 || !g_file) return;
    log_message(LOG_OK, "Thumbs", "Dropping %zu pictures not made or seen for %d days", old, days);
    compact(cutoff);
}

void clear() {
    std::lock_guard<std::mutex> lk(g_m);
    close_file();
    g_index.clear();
    g_end = 0;
    g_loaded = false;
    std::remove(path().c_str());
    std::remove((path() + ".new").c_str());
}

uint64_t bytes() {
    std::lock_guard<std::mutex> lk(g_m);
    load();
    return g_end;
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
    g_path_override = path_;
    g_max_bytes = max_bytes;
    g_max_entries = max_entries;
}

}  // namespace thumb_pack
