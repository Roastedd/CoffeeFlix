#include "services/yt_feed_cache.hpp"

#include <algorithm>
#include <cstdio>
#include <chrono>
#include <ctime>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "core/json.hpp"
#include "core/store.hpp"
#include "core/util.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"

namespace yt_feed_cache {

namespace {

constexpr size_t MAX_FEEDS = 32, MAX_ITEMS = 40;
constexpr int64_t MAX_AGE = 14 * 86400;  // older than that is not worth showing as "last time's"

struct Kept {
    int64_t at = 0;
    std::vector<youtube::Video> items;
};

std::mutex g_m;
std::string g_path;
bool g_loaded = false, g_dirty = false, g_flush_pending = false;
double g_written = -1e9;
std::map<std::string, Kept> g_feeds;

std::string path() { return g_path.empty() ? util::join_path(platform::data_dir(), "yt-feeds.json") : g_path; }

void load_locked() {
    if (g_loaded) return;
    g_loaded = true;
    std::string text;
    if (!util::read_file(path(), text)) return;
    json::Doc doc = json::Doc::parse(text);
    json_t* feeds = json::at(doc.get(), {"feeds"});
    const char* key;
    json_t* feed;
    if (!json_is_object(feeds)) return;
    json_object_foreach(feeds, key, feed) {
        Kept k;
        k.at = json::num(feed, {"at"});
        json_t* items = json::at(feed, {"items"});
        size_t i;
        json_t* it;
        json_array_foreach(items, i, it) {
            if (!json_is_array(it) || json_array_size(it) < 8) continue;
            youtube::Video v;
            v.id = json::str(json_array_get(it, 0));
            v.title = json::str(json_array_get(it, 1));
            v.channel = json::str(json_array_get(it, 2));
            v.channel_id = json::str(json_array_get(it, 3));
            v.duration = json::str(json_array_get(it, 4));
            v.views = json::str(json_array_get(it, 5));
            v.published = json::str(json_array_get(it, 6));
            v.live = json::num(json_array_get(it, 7)) != 0;
            if (!v.id.empty()) k.items.push_back(std::move(v));
        }
        if (!k.items.empty()) g_feeds[key] = std::move(k);
    }
}

void write_locked() {
    json_t* feeds = json_object();
    for (const auto& [key, k] : g_feeds) {
        json_t* items = json_array();
        for (const youtube::Video& v : k.items) {
            json_t* it = json_array();
            for (const std::string* s : {&v.id, &v.title, &v.channel, &v.channel_id, &v.duration, &v.views, &v.published})
                json_array_append_new(it, json_string(s->c_str()));
            json_array_append_new(it, json_integer(v.live ? 1 : 0));
            json_array_append_new(items, it);
        }
        json_t* feed = json_object();
        json_object_set_new(feed, "at", json_integer(k.at));
        json_object_set_new(feed, "items", items);
        json_object_set_new(feeds, key.c_str(), feed);
    }
    json_t* root = json_object();
    json_object_set_new(root, "feeds", feeds);
    char* dumped = json_dumps(root, JSON_COMPACT);
    if (dumped) {
        util::write_file_atomic(path(), dumped);
        free(dumped);
    }
    json_decref(root);
    g_dirty = false;
    g_written = util::now_seconds();
}

}  // namespace

bool load(const std::string& key, youtube::Results& out, int64_t& age_seconds) {
    if (store::kids_profile()) return false;
    std::lock_guard<std::mutex> lk(g_m);
    load_locked();
    auto it = g_feeds.find(key);
    if (it == g_feeds.end()) return false;
    age_seconds = (int64_t)std::time(nullptr) - it->second.at;
    if (age_seconds > MAX_AGE) return false;
    out = youtube::Results();
    out.items = it->second.items;
    out.ok = true;
    return true;
}

void save(const std::string& key, const youtube::Results& res) {
    if (store::kids_profile() || res.items.empty()) return;
    std::lock_guard<std::mutex> lk(g_m);
    load_locked();
    Kept k;
    k.at = (int64_t)std::time(nullptr);
    k.items.assign(res.items.begin(), res.items.begin() + (long)std::min(res.items.size(), MAX_ITEMS));
    g_feeds[key] = std::move(k);
    while (g_feeds.size() > MAX_FEEDS) {  // the oldest goes
        auto oldest = g_feeds.begin();
        for (auto it = g_feeds.begin(); it != g_feeds.end(); ++it)
            if (it->second.at < oldest->second.at) oldest = it;
        g_feeds.erase(oldest);
    }
    g_dirty = true;
    const double wait = 10.0 - (util::now_seconds() - g_written);
    if (wait <= 0) {
        write_locked();
    } else if (!g_flush_pending) {
        // Written soon, not at every shelf: a page's feeds arrive within seconds of each other.
        g_flush_pending = true;
        std::thread([wait] {
            std::this_thread::sleep_for(std::chrono::duration<double>(wait));
            std::lock_guard<std::mutex> lk(g_m);
            g_flush_pending = false;
            if (g_dirty) write_locked();
        }).detach();
    }
}

void clear() {
    std::lock_guard<std::mutex> lk(g_m);
    g_feeds.clear();
    g_loaded = true;
    g_dirty = false;
    std::remove(path().c_str());
}

void configure(const std::string& p) {
    std::lock_guard<std::mutex> lk(g_m);
    g_path = p;
    g_feeds.clear();
    g_loaded = false;
    g_dirty = false;
    g_written = -1e9;
}

}  // namespace yt_feed_cache
