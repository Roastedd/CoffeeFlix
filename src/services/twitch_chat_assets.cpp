#include "services/twitch_chat_assets.hpp"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <set>

#include "core/http.hpp"
#include "core/json.hpp"
#include "core/util.hpp"
#include "services/twitch_account.hpp"

namespace twitch_chat_assets {
namespace {

constexpr size_t MAX_EMOTES = 1536, MAX_BADGES = 1024;
constexpr size_t MAX_JSON_BYTES = 2 * 1024 * 1024;
constexpr size_t MAX_SEVEN_ROOM_JSON_BYTES = 4 * 1024 * 1024;
constexpr size_t MAX_CACHE_ENTRIES = 24;  // four globals, four rooms' providers and a few personal inventories
constexpr double SUCCESS_TTL = 300, FAILURE_TTL = 120;  // a provider that failed is not asked again for two minutes

struct Cached {
    Assets assets;
    double expires = 0, used = 0;
};
std::mutex g_cache_m;
std::map<std::string, Cached> g_cache;

bool stopped(const std::shared_ptr<std::atomic<bool>>& alive) { return alive && !alive->load(); }

bool identifier(const std::string& value) {
    return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

bool room_id(const std::string& value) {
    return value.size() <= 24 && std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

bool word(const std::string& value, size_t maximum = 64) {
    return !value.empty() && value.size() <= maximum && std::none_of(value.begin(), value.end(), [](unsigned char c) {
        return c <= 0x20 || c == 0x7f;
    });
}

std::string string_field(json_t* root, const char* key) {
    json_t* value = json_is_object(root) ? json_object_get(root, key) : nullptr;
    return json_is_string(value) ? json::str(value) : std::string();
}

int64_t integer_field(json_t* root, const char* key) {
    json_t* value = json_is_object(root) ? json_object_get(root, key) : nullptr;
    return json_is_integer(value) ? json_integer_value(value) : 0;
}

void unavailable(Assets& out, const std::string& provider) {
    if (std::find(out.unavailable_providers.begin(), out.unavailable_providers.end(), provider) == out.unavailable_providers.end())
        out.unavailable_providers.push_back(provider);
}

void put_emote(Assets& out, Emote emote) {
    if (!word(emote.name) || emote.url.empty()) return;
    if (out.emotes.size() == MAX_EMOTES && !out.emotes.count(emote.name)) { out.truncated = true; return; }
    const auto key = emote.name;
    out.emotes.insert_or_assign(key, std::move(emote));
}

void merge(Assets& out, const Assets& add) {
    for (const auto& [_, emote] : add.emotes) put_emote(out, emote);
    for (const auto& [key, url] : add.badges) {
        if (out.badges.size() == MAX_BADGES && !out.badges.count(key)) { out.truncated = true; continue; }
        out.badges[key] = url;
    }
    for (const auto& provider : add.unavailable_providers) unavailable(out, provider);
    out.truncated |= add.truncated;
}

bool cached(const std::string& key, Assets& assets) {
    std::lock_guard<std::mutex> lock(g_cache_m);
    const auto it = g_cache.find(key);
    const double now = util::now_seconds();
    if (it == g_cache.end() || now >= it->second.expires) return false;
    it->second.used = now;
    assets = it->second.assets;
    return true;
}

void remember(const std::string& key, const Assets& assets) {
    std::lock_guard<std::mutex> lock(g_cache_m);
    const double now = util::now_seconds();
    const auto room_of = [](const std::string& entry) {
        if (!entry.starts_with("room:")) return std::string();
        return entry.substr(5, entry.find(':', 5) - 5);
    };
    const std::string room = room_of(key);
    if (!room.empty()) {
        std::map<std::string, double> rooms;
        for (const auto& [entry, cached] : g_cache) {
            const auto other = room_of(entry);
            if (!other.empty()) rooms[other] = std::max(rooms[other], cached.used);
        }
        if (!rooms.count(room) && rooms.size() >= 4) {
            const auto oldest = std::min_element(rooms.begin(), rooms.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
            for (auto it = g_cache.begin(); it != g_cache.end();) {
                if (room_of(it->first) == oldest->first) it = g_cache.erase(it);
                else ++it;
            }
        }
    }
    if (!g_cache.count(key) && g_cache.size() >= MAX_CACHE_ENTRIES) {
        // Keep the small global catalogs and evict least-recent room/user data.
        auto victim = g_cache.end();
        for (auto it = g_cache.begin(); it != g_cache.end(); ++it) {
            if (it->first.starts_with("global:")) continue;
            if (victim == g_cache.end() || it->second.used < victim->second.used) victim = it;
        }
        if (victim == g_cache.end()) victim = g_cache.begin();
        g_cache.erase(victim);
    }
    g_cache[key] = {assets, now + (assets.unavailable_providers.empty() ? SUCCESS_TTL : FAILURE_TTL), now};
}

size_t response_limit(const std::string& url) {
    // A real 999-emote room returned 2.3 MiB. Only this public catalog gets
    // extra room; official account responses and other providers keep 2 MiB.
    return url.starts_with("https://7tv.io/v3/users/twitch/") ? MAX_SEVEN_ROOM_JSON_BYTES : MAX_JSON_BYTES;
}

http::Response request(const std::string& url, const std::shared_ptr<std::atomic<bool>>& alive,
                       const twitch_account::Auth* auth = nullptr) {
    http::Request r;
    r.url = url;
    // A channel's 7TV answer is about 450 KB: more than 6 s on this Wi-Fi, which timed out every try for the whole stream.
    r.timeout = url.find("/users/twitch/") != std::string::npos ? 25 : 10;
    r.max_bytes = response_limit(url);
    r.require_tls = true;
    r.follow_redirects = false;
    if (alive) r.keep_going = [alive](double) { return alive->load(); };
    // Only fixed official API URLs reach this branch. Never attach these headers
    // to BTTV, 7TV, or any image/CDN request.
    if (auth && (url.starts_with("https://api.twitch.tv/helix/chat/badges") ||
                 url.starts_with("https://api.twitch.tv/helix/chat/emotes/user?"))) {
        r.headers = {{"Client-Id", auth->client}, {"Authorization", "Bearer " + auth->access}};
        r.private_url = true;
        r.keep_going = [alive, owner = *auth](double) { return !stopped(alive) && twitch_account::current(owner); };
    }
    return http::perform(r);
}

bool bttv_array(json_t* values, Assets& assets) {
    if (!json_is_array(values)) return false;
    const size_t count = json_array_size(values);
    if (count > MAX_EMOTES) assets.truncated = true;
    for (size_t i = 0; i < std::min(count, MAX_EMOTES); ++i) {
        json_t* item = json_array_get(values, i);
        const auto id = string_field(item, "id");
        if (!identifier(id)) continue;
        const bool animated = json::boolean(item, {"animated"}) || string_field(item, "imageType") == "gif";
        put_emote(assets, {string_field(item, "code"), "https://cdn.betterttv.net/emote/" + id +
                          (animated ? "/static/1x.webp" : "/1x.webp"), "BTTV", json::boolean(item, {"modifier"})});
    }
    return true;
}

std::string seven_host(std::string host) {
    if (host.starts_with("//")) host = "https:" + host;
    while (!host.empty() && host.back() == '/') host.pop_back();
    for (const char* prefix : {"https://cdn.7tv.app/emote/", "https://cdn.7tv.io/emote/"}) {
        const std::string base = prefix;
        if (host.starts_with(base) && identifier(host.substr(base.size()))) return host;
    }
    return {};
}

std::string seven_image(json_t* host) {
    const auto base = seven_host(string_field(host, "url"));
    json_t* files = json::at(host, {"files"});
    if (base.empty() || !json_is_array(files)) return {};
    std::string selected;
    int best = 100;
    for (size_t i = 0; i < std::min<size_t>(json_array_size(files), 32); ++i) {
        json_t* file = json_array_get(files, i);
        auto name = string_field(file, "static_name");
        if (name.empty() && integer_field(file, "frame_count") == 1) name = string_field(file, "name");
        if (integer_field(file, "frame_count") > 1 && name.find("_static.") == std::string::npos) continue;
        const int score = name == "1x.png" || name == "1x_static.png" ? 0 :
                          name == "1x.webp" || name == "1x_static.webp" ? 1 : 100;
        const auto width = integer_field(file, "width"), height = integer_field(file, "height");
        if (score < best && width > 0 && width <= 256 && height > 0 && height <= 256) {
            best = score;
            selected = base + "/" + name;
        }
    }
    return selected;
}

bool seven_array(json_t* values, Assets& assets) {
    if (!json_is_array(values)) return false;
    const size_t count = json_array_size(values);
    if (count > MAX_EMOTES) assets.truncated = true;
    for (size_t i = 0; i < std::min(count, MAX_EMOTES); ++i) {
        json_t* item = json_array_get(values, i);
        json_t* data = json::at(item, {"data"});
        const bool zero = (integer_field(item, "flags") & 1) || (integer_field(data, "flags") & (1 << 8));
        put_emote(assets, {string_field(item, "name"), seven_image(json::at(data, {"host"})), "7TV", zero});
    }
    return true;
}

bool ffz_set(json_t* root, int64_t set_id, Assets& assets) {
    if (set_id <= 0) return false;
    json_t* sets = json::at(root, {"sets"});
    const std::string key = std::to_string(set_id);
    json_t* values = json::at(json_is_object(sets) ? json_object_get(sets, key.c_str()) : nullptr, {"emoticons"});
    if (!json_is_array(values)) return false;
    const size_t count = json_array_size(values);
    if (count > MAX_EMOTES) assets.truncated = true;
    for (size_t i = 0; i < std::min(count, MAX_EMOTES); ++i) {
        json_t* emote = json_array_get(values, i);
        const auto number = integer_field(emote, "id");
        if (number <= 0) continue;
        const std::string id = std::to_string(number);
        std::string image;
        for (const char* scale : {"1", "2", "4"}) {
            auto url = string_field(json::at(emote, {"urls"}), scale);
            if (url.starts_with("//")) url = "https:" + url;
            // Only static URLs from the documented CDN path. The separate
            // animated map is deliberately not requested or decoded.
            if (url == "https://cdn.frankerfacez.com/emote/" + id + "/" + scale) { image = std::move(url); break; }
        }
        put_emote(assets, {string_field(emote, "name"), image, "FFZ"});
    }
    return true;
}

bool ffz_catalog(json_t* root, bool global, Assets& assets) {
    if (!global) return ffz_set(root, integer_field(json::at(root, {"room"}), "set"), assets);
    json_t* defaults = json::at(root, {"default_sets"});
    if (!json_is_array(defaults)) return false;
    if (json_array_size(defaults) > 32) assets.truncated = true;
    for (size_t i = 0; i < std::min<size_t>(json_array_size(defaults), 32); ++i) {
        json_t* value = json_array_get(defaults, i);
        if (!json_is_integer(value) || !ffz_set(root, json_integer_value(value), assets)) return false;
    }
    return true;
}

std::string badge_url(const std::string& value) {
    constexpr const char* prefix = "https://static-cdn.jtvnw.net/badges/v1/";
    if (!value.starts_with(prefix)) return {};
    const std::string tail = value.substr(std::char_traits<char>::length(prefix));
    const auto slash = tail.find('/');
    if (slash == std::string::npos || !identifier(tail.substr(0, slash))) return {};
    const auto scale = tail.substr(slash + 1);
    return scale == "1" || scale == "2" || scale == "3" ? value : std::string();
}

bool badges_array(json_t* values, Assets& assets) {
    if (!json_is_array(values)) return false;
    size_t scanned = 0;
    for (size_t i = 0; i < std::min<size_t>(json_array_size(values), MAX_BADGES); ++i) {
        json_t* set = json_array_get(values, i);
        const auto set_id = string_field(set, "set_id");
        json_t* versions = json::at(set, {"versions"});
        if (!json_is_array(versions)) continue;
        for (size_t j = 0; j < std::min<size_t>(json_array_size(versions), MAX_BADGES); ++j) {
            if (scanned++ == MAX_BADGES) { assets.truncated = true; return true; }
            if (assets.badges.size() >= MAX_BADGES) { assets.truncated = true; return true; }
            json_t* version = json_array_get(versions, j);
            const auto key = badge_key(set_id, string_field(version, "id"));
            std::string url;
            for (const char* field : {"image_url_1x", "image_url_2x", "image_url_4x"}) {
                url = badge_url(string_field(version, field));
                if (!url.empty()) break;
            }
            if (!key.empty() && !url.empty()) assets.badges[key] = std::move(url);
        }
    }
    if (json_array_size(values) > MAX_BADGES) assets.truncated = true;
    return true;
}

enum Provider { BTTV, FFZ, SEVEN, TWITCH };

Assets load(Provider provider, const std::string& room, const std::shared_ptr<std::atomic<bool>>& alive,
            const twitch_account::Auth* auth) {
    Assets assets;
    const bool global = room.empty();
    const std::string label = provider == BTTV ? "BTTV" : provider == FFZ ? "FFZ" : provider == SEVEN ? "7TV" : "Twitch badges";
    const std::string key = (global ? "global:" : "room:" + room + ":") + label;
    if (cached(key, assets)) return assets;
    if (stopped(alive)) { assets.cancelled = true; return assets; }
    if (provider == TWITCH && (!auth || auth->access.empty() || !twitch_account::current(*auth))) {
        unavailable(assets, label);
        return assets;  // missing credentials are not a public-provider failure to cache
    }
    const std::string url = provider == BTTV ? (global ? "https://api.betterttv.net/3/cached/emotes/global" :
                                                               "https://api.betterttv.net/3/cached/users/twitch/" + room) :
                            provider == FFZ ? (global ? "https://api.frankerfacez.com/v1/set/global" :
                                                              "https://api.frankerfacez.com/v1/room/id/" + room) :
                            provider == SEVEN ? (global ? "https://7tv.io/v3/emote-sets/global" :
                                                                "https://7tv.io/v3/users/twitch/" + room) :
                            global ? "https://api.twitch.tv/helix/chat/badges/global" :
                                     "https://api.twitch.tv/helix/chat/badges?broadcaster_id=" + room;
    const auto response = request(url, alive, provider == TWITCH ? auth : nullptr);
    if (stopped(alive)) { assets.cancelled = true; return assets; }
    if (provider == TWITCH && !twitch_account::current(*auth)) { unavailable(assets, label); return assets; }
    // No provider account/channel is a valid empty catalog, not an outage.
    bool ok = !global && provider != TWITCH && response.status == 404;
    if (response.ok() && response.body.size() <= response_limit(url)) {
        const auto doc = json::Doc::parse(response.body);
        if (provider == BTTV) {
            if (global) ok = bttv_array(doc.get(), assets);
            else ok = bttv_array(json::at(doc.get(), {"channelEmotes"}), assets) &&
                      bttv_array(json::at(doc.get(), {"sharedEmotes"}), assets);
        } else if (provider == FFZ) ok = ffz_catalog(doc.get(), global, assets);
        else if (provider == SEVEN) {
            json_t* set = global ? doc.get() : json::at(doc.get(), {"emote_set"});
            ok = !global && json_is_null(set);
            if (!ok) ok = seven_array(json::at(set, {"emotes"}), assets);
        } else ok = badges_array(json::at(doc.get(), {"data"}), assets);
    }
    if (!ok) unavailable(assets, label);
    if (!stopped(alive)) remember(key, assets);
    return assets;
}

}  // namespace

std::string native_emote_url(const std::string& id) {
    return identifier(id) ? "https://static-cdn.jtvnw.net/emoticons/v2/" + id + "/static/dark/1.0" : std::string();
}

std::string badge_key(const std::string& set, const std::string& version) {
    if (!word(set, 128) || !word(version, 128) || set.find_first_of("/,") != std::string::npos ||
        version.find_first_of("/,") != std::string::npos) return {};
    return set + "/" + version;
}

void clear_cache() { std::lock_guard<std::mutex> lock(g_cache_m); g_cache.clear(); }

Assets fetch_user_emotes(const std::string& channel_id, std::shared_ptr<std::atomic<bool>> alive) {
    Assets out;
    const std::string label = "Twitch emotes";
    if (stopped(alive)) { out.cancelled = true; return out; }
    if (!room_id(channel_id)) { unavailable(out, label); return out; }
    std::string error;
    const auto auth = twitch_account::authorize(false, error, alive);
    if (stopped(alive)) { out.cancelled = true; return out; }
    if (auth.access.empty() || auth.user.empty() || !room_id(auth.user) || !twitch_account::current(auth)) {
        unavailable(out, label);
        return out;
    }
    if (std::find(auth.scopes.begin(), auth.scopes.end(), "user:read:emotes") == auth.scopes.end()) {
        out.permission_required = true;
        return out;
    }
    // No access tokens in keys or returned metadata. A different account, client,
    // profile generation or room can never reuse another inventory.
    const std::string key = "user:" + std::to_string(auth.generation) + ":" + auth.client + ":" + auth.user + ":" + channel_id;
    if (cached(key, out)) {
        if (stopped(alive) || !twitch_account::current(auth)) { out = {}; out.cancelled = true; }
        return out;
    }
    const std::string base = "https://api.twitch.tv/helix/chat/emotes/user?user_id=" + auth.user +
                             (channel_id.empty() ? "" : "&broadcaster_id=" + channel_id);
    std::string cursor;
    std::set<std::string> seen;
    size_t scanned = 0;
    for (size_t page = 0; page < 10; ++page) {
        if (stopped(alive) || !twitch_account::current(auth)) { out = {}; out.cancelled = true; return out; }
        const auto response = request(base + (cursor.empty() ? "" : "&after=" + util::url_encode(cursor)), alive, &auth);
        if (stopped(alive) || !twitch_account::current(auth)) { out = {}; out.cancelled = true; return out; }
        const auto doc = response.ok() && response.body.size() <= MAX_JSON_BYTES ? json::Doc::parse(response.body) : json::Doc{};
        json_t* values = json::at(doc.get(), {"data"});
        if (!json_is_array(values)) {
            // In particular, a 401 here does not revoke the main account or
            // affect followed channels/chat. Let a later explicit retry recover.
            out = {};
            unavailable(out, label);
            remember(key, out);
            return out;
        }
        const size_t count = json_array_size(values), remaining = MAX_EMOTES - scanned;
        for (size_t i = 0; i < std::min(count, remaining); ++i) {
            json_t* item = json_array_get(values, i);
            json_t* formats = json::at(item, {"format"});
            bool has_static = false;
            for (size_t f = 0; f < std::min<size_t>(json_array_size(formats), 8); ++f)
                has_static |= json::str(json_array_get(formats, f)) == "static";
            if (has_static) put_emote(out, {string_field(item, "name"), native_emote_url(string_field(item, "id")), "Twitch"});
        }
        scanned += std::min(count, remaining);
        cursor = string_field(json::at(doc.get(), {"pagination"}), "cursor");
        if (count > remaining || (scanned == MAX_EMOTES && !cursor.empty()) || (page == 9 && !cursor.empty())) {
            out.truncated = true;
            break;
        }
        if (cursor.empty()) break;
        if (!word(cursor, 2048) || !seen.insert(cursor).second) { out.truncated = true; break; }
    }
    if (stopped(alive) || !twitch_account::current(auth)) { out = {}; out.cancelled = true; return out; }
    remember(key, out);
    return out;
}

Assets fetch(const std::string& channel_id, std::shared_ptr<std::atomic<bool>> alive) {
    Assets out;
    if (stopped(alive)) { out.cancelled = true; return out; }
    if (!room_id(channel_id)) {
        unavailable(out, "Channel metadata");
        return out;
    }
    // Badge metadata is public data, but Helix requires an app/user token. Use
    // the ordinary account API and keep tokens exclusively on its fixed host.
    std::string error;
    twitch_account::Auth auth;
    bool auth_loaded = false;
    for (bool global : {true, false}) {
        if (!global && channel_id.empty()) break;
        for (Provider provider : {BTTV, FFZ, SEVEN, TWITCH}) {
            if (stopped(alive)) { out = {}; out.cancelled = true; return out; }
            if (provider == TWITCH && !auth_loaded) {
                // Public cached artwork needs no new authentication request.
                Assets ready;
                const std::string key = (global ? "global:" : "room:" + channel_id + ":") + std::string("Twitch badges");
                if (cached(key, ready)) { merge(out, ready); continue; }
                auth_loaded = true;
                auth = twitch_account::authorize(false, error, alive);
            }
            const auto data = load(provider, global ? "" : channel_id, alive, &auth);
            if (data.cancelled || stopped(alive)) { out = {}; out.cancelled = true; return out; }
            merge(out, data);
        }
    }
    return out;
}

}  // namespace twitch_chat_assets
