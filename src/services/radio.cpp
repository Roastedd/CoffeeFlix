#include "services/radio.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include "core/http.hpp"
#include "core/i18n.hpp"
#include "core/json.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "gfx/text.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"
#include "player/player.hpp"

namespace radio {

namespace {

// Mirrors of the API; the first reachable one is remembered. "all" is the directory's own round robin over the servers that
// are up; fi1, nl1 and at1 no longer answer (each cost a 15 s timeout before the next was tried).
const char* SERVERS[] = {"https://all.api.radio-browser.info", "https://de1.api.radio-browser.info",
                         "https://de2.api.radio-browser.info"};
std::mutex g_m;
int g_server = 0;
std::mutex g_now_m;  // the station that was last made a source (see now_playing())
Station g_now;
constexpr const char* ANCHOR_ID = "coffeeflix-builtin-the-anchor-iloilo";
constexpr const char* ANCHOR_DIRECTORY_ID = "34580269-56e0-4cd5-997a-fd136452e1af";
constexpr const char* ANCHOR_OPERATOR_ID = "09f2c389-6404-4f82-98d7-41e98a5414d1";
constexpr const char* ANCHOR_STREAM_HOST = "https://icecast.theanchor.app";
constexpr const char* ANCHOR_CONFIG = "https://api.theanchor.app/api/v2/radio/stations/09f2c389-6404-4f82-98d7-41e98a5414d1";

bool safe_mount(const std::string& mount) {
    return !mount.empty() && mount.size() <= 64 && std::all_of(mount.begin(), mount.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

std::string anchor_recording_path(std::string path) {
    const std::string host = ANCHOR_STREAM_HOST;
    if (path.starts_with(host + "/")) path.erase(0, host.size());
    const std::string prefix = "/" + std::string(ANCHOR_OPERATOR_ID) + "/";
    if (!path.starts_with(prefix) || path.size() > 320 || !path.ends_with(".mp3") ||
        path.find("..") != std::string::npos || path.find("//") != std::string::npos) return {};
    if (!std::all_of(path.begin(), path.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '/' || c == '_' || c == '-' || c == '.';
    })) return {};
    return path;
}

bool resolve_anchor(player::Source& src, StationSource choice, std::string& error) {
    constexpr size_t MAX_CONFIG = 256 * 1024;
    src.url.clear();
    if (src.resolve_cancel && src.resolve_cancel->load()) { error = tr("The request was cancelled."); return false; }
    http::Request request;
    request.url = ANCHOR_CONFIG;
    request.require_tls = true;
    request.follow_redirects = false;
    request.timeout = 10;
    request.max_bytes = MAX_CONFIG;
    request.cancel = src.resolve_cancel;
    const auto response = http::perform(request);
    if (src.resolve_cancel && src.resolve_cancel->load()) { error = tr("The request was cancelled."); return false; }
    const auto doc = response.ok() && response.body.size() <= MAX_CONFIG ? json::Doc::parse(response.body) : json::Doc{};
    json_t* station = json::at(doc.get(), {"data", "station"});
    const auto field = [station](const char* key) {
        json_t* value = json_is_object(station) ? json_object_get(station, key) : nullptr;
        return json_is_string(value) && json_string_length(value) <= 512 ? json::str(value) : std::string();
    };
    std::string host = field("stationStreamURL");
    if (host.ends_with('/')) host.pop_back();
    if (!json::boolean(doc.get(), {"success"}) || field("id") != ANCHOR_OPERATOR_ID ||
        field("stationCallSign") != "DYLJ" || field("stationSubDomain") != "dylj" || host != ANCHOR_STREAM_HOST) {
        error = tr("Couldn't load the station's published sources. Try again.");
        return false;
    }
    const auto mount = field("stationStreamMount");
    const auto recording = anchor_recording_path(field("stationFallback"));
    if ((choice == StationSource::LIVE_FEED && !safe_mount(mount)) ||
        (choice == StationSource::RECORDING && recording.empty())) {
        error = tr("The station's selected source is unavailable. Choose another source.");
        return false;
    }
    src.url = host + (choice == StationSource::RECORDING ? recording : "/" + mount);
    log_message(LOG_OK, "Radio", "Selected %s from the station's published sources: %s",
                choice == StationSource::RECORDING ? "finite station recording" : "live feed", src.url.c_str());
    return true;
}

Station parse(json_t* j) {
    Station s;
    s.uuid = json::str(j, {"stationuuid"});
    s.name = util::trim(json::str(j, {"name"}));
    s.url = json::str(j, {"url_resolved"});
    if (s.url.empty()) s.url = json::str(j, {"url"});
    s.favicon = json::str(j, {"favicon"});
    s.country = json::str(j, {"country"});
    s.countrycode = json::str(j, {"countrycode"});
    s.tags = json::str(j, {"tags"});
    s.codec = json::str(j, {"codec"});
    s.homepage = json::str(j, {"homepage"});
    s.bitrate = (int)json::num(j, {"bitrate"});
    s.votes = (int)json::num(j, {"votes"});
    s.hls = json::num(j, {"hls"}) != 0;
    return s;
}

// Codecs the player can decode (radio-browser lists many exotic ones).
bool playable(const Station& s) {
    if (s.url.empty() || s.name.empty()) return false;
    std::string c = util::lower(s.codec);
    return c.empty() || c == "mp3" || c == "aac" || c == "aac+" || c == "ogg" || c == "opus" || c == "flac" ||
           c == "unknown" || c.find("mp3") != std::string::npos || c.find("aac") != std::string::npos;
}

// What makes two entries one station: the name without what is in brackets ("(128k)", "[MP3]"), letters and digits only,
// and the country.
std::string same_station_key(const Station& s) {
    std::string key, name = util::lower(s.name);
    int depth = 0;
    for (char c : name) {
        if (c == '(' || c == '[') depth++;
        else if (c == ')' || c == ']') depth = std::max(0, depth - 1);
        else if (!depth && std::isalnum((unsigned char)c)) key += c;
    }
    if (key.empty()) key = name;
    return key + "|" + s.countrycode;
}

// The directory's answers are kept on the card for a little while: opening Radio again is then at once (the directory takes
// 3 to 7 seconds on this Wi-Fi), and when the directory does not answer the last answer is shown rather than nothing.
constexpr double LIST_FRESH_SECONDS = 15 * 60;
constexpr size_t LIST_FILES = 60;

std::string list_cache_file(const std::string& path) {
    const uint64_t h = util::hash64(path);
    std::string name;
    for (int i = 60; i >= 0; i -= 4) name += "0123456789abcdef"[(h >> i) & 15];
    return util::join_path(util::join_path(platform::data_dir(), "radio-lists"), name + ".json");
}

// The kept answer, "" when there is none; `age` is how old it is, in seconds.
std::string read_list_cache(const std::string& path, double& age) {
    const std::string file = list_cache_file(path);
    struct stat st;
    std::string body;
    if (stat(file.c_str(), &st) != 0 || !util::read_file(file, body) || body.empty()) return "";
    age = std::max(0.0, util::now_seconds() - (double)st.st_mtime);
    return body;
}

void write_list_cache(const std::string& path, const std::string& body) {
    if (body.size() < 20 || body.size() > (2u << 20)) return;
    const std::string dir = util::join_path(platform::data_dir(), "radio-lists");
    util::make_dirs(dir);
    util::write_file_atomic(list_cache_file(path), body);
    static int writes = 0;
    if (++writes % 20 != 1) return;
    struct Item { std::string path; time_t mtime; };
    std::vector<Item> items;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* de = readdir(d)) {
            const std::string name = de->d_name;
            if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) continue;
            struct stat st;
            const std::string f = util::join_path(dir, name);
            if (stat(f.c_str(), &st) == 0) items.push_back({f, st.st_mtime});
        }
        closedir(d);
    }
    if (items.size() <= LIST_FILES) return;
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.mtime < b.mtime; });
    for (size_t i = 0; i + LIST_FILES * 9 / 10 < items.size(); i++) remove(items[i].path.c_str());
}

// The stations of an answer of the directory (a JSON array), without the repeats and what the player can't play.
List stations_of_answer(const std::string& body) {
    List list;
    json::Doc doc = json::Doc::parse(body);
    // The directory lists one station several times ("BBC Radio 4", "BBC Radio 4 (128k)", ...): the first of them, which
    // is the most listened to, is kept.
    std::set<std::string> seen;
    for (size_t j = 0; j < json::size(doc.get()); j++) {
        Station s = parse(json_array_get(doc.get(), j));
        if (!playable(s)) continue;
        if (!seen.insert(same_station_key(s)).second) continue;
        list.items.push_back(std::move(s));
    }
    list.ok = true;
    return list;
}

List fetch(const std::string& path) {
    if (store::kids_profile()) {  // the open directory isn't for a kids profile
        List blocked;
        blocked.error = tr("Not in a kids profile");
        return blocked;
    }
    List list;
    double age = 0;
    const std::string kept = read_list_cache(path, age);
    if (!kept.empty() && age < LIST_FRESH_SECONDS) {
        List fresh = stations_of_answer(kept);
        if (!fresh.items.empty()) return fresh;
    }
    int start;
    {
        std::lock_guard<std::mutex> lk(g_m);
        start = g_server;
    }
    int n = (int)(sizeof(SERVERS) / sizeof(SERVERS[0]));
    for (int k = 0; k < n; k++) {
        int i = (start + k) % n;
        std::string base = util::env_or("COFFEEFLIX_RADIO_API", SERVERS[i]);
        http::Response r = http::get(base + path, {{"User-Agent", "CoffeeFlix/2.0"}}, 15);
        if (!r.ok()) {
            list.error = r.error;
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(g_m);
            g_server = i;
        }
        write_list_cache(path, r.body);
        list = stations_of_answer(r.body);
        list.error.clear();
        return list;
    }
    // The directory did not answer: the last answer, however old, is better than an empty page.
    if (!kept.empty()) {
        List old = stations_of_answer(kept);
        if (!old.items.empty()) return old;
    }
    return list;
}

std::string common(int limit) { return util::fmt("limit=%d&hidebroken=true&order=clickcount&reverse=true", limit); }

std::string serialize(const Station& s) {
    json_t* o = json_object();
    json_object_set_new(o, "url", json_string(s.url.c_str()));
    json_object_set_new(o, "country", json_string(s.country.c_str()));
    json_object_set_new(o, "tags", json_string(s.tags.c_str()));
    json_object_set_new(o, "codec", json_string(s.codec.c_str()));
    json_object_set_new(o, "bitrate", json_integer(s.bitrate));
    json_object_set_new(o, "hls", json_boolean(s.hls));
    std::string out = json::dump(o);
    json_decref(o);
    return out;
}

// Taste: genre tag -> weight, kept in the store and faded a little with every play so it follows what is played lately.
std::map<std::string, double> load_taste() {
    std::map<std::string, double> t;
    json::Doc d = json::Doc::parse(store::get_str("radio_taste", "{}"));
    const char* key;
    json_t* v;
    if (json_is_object(d.get()))
        json_object_foreach(d.get(), key, v) t[key] = json_number_value(v);
    return t;
}

// Tags worth learning from: not a country or a codec, not too short.
std::vector<std::string> tags_of(const Station& s) {
    std::vector<std::string> out;
    std::string cur;
    std::string all = util::lower(s.tags) + ",";
    for (char c : all) {
        if (c == ',') {
            cur = util::trim(cur);
            if (cur.size() >= 3 && cur.size() <= 24 && cur != util::lower(s.country) && cur != "radio" && cur != "fm" &&
                cur != "am" && cur != "online" && cur != "music" && cur != "internet" && cur != "stream" &&
                std::find(out.begin(), out.end(), cur) == out.end())
                out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
        if (out.size() >= 6) break;
    }
    return out;
}

void learn(const Station& s, double amount) {
    std::vector<std::string> tags = tags_of(s);
    if (tags.empty()) return;
    std::lock_guard<std::mutex> lk(g_m);
    auto t = load_taste();
    for (auto& kv : t) kv.second *= 0.97;
    for (auto& tag : tags) t[tag] += amount;
    // Keep the strongest 40.
    std::vector<std::pair<std::string, double>> v(t.begin(), t.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    if (v.size() > 40) v.resize(40);
    json_t* o = json_object();
    for (auto& kv : v)
        if (kv.second > 0.05) json_object_set_new(o, kv.first.c_str(), json_real(kv.second));
    store::set_str("radio_taste", json::dump(o));
    json_decref(o);
}

}  // namespace

bool has_taste() { return !load_taste().empty(); }

List for_you(int limit) {
    if (store::kids_profile()) return List{};
    List out;
    out.ok = true;
    std::map<std::string, double> t;
    {
        std::lock_guard<std::mutex> lk(g_m);
        t = load_taste();
    }
    std::vector<std::pair<std::string, double>> top_tags(t.begin(), t.end());
    std::sort(top_tags.begin(), top_tags.end(), [](auto& a, auto& b) { return a.second > b.second; });
    if (top_tags.size() > 4) top_tags.resize(4);
    std::set<std::string> have;
    for (auto& f : favorites()) have.insert(f.uuid);
    // Stations of each of the strongest tags, scored by how many of the learned tags they carry, then by votes.
    struct Scored { Station s; double score; };
    std::vector<Scored> pool;
    for (auto& tg : top_tags) {
        List l = by_tag(tg.first, 40);
        if (!l.ok) {
            if (pool.empty()) out.error = l.error;
            continue;
        }
        for (auto& s : l.items) {
            if (have.count(s.uuid)) continue;
            have.insert(s.uuid);
            double score = 0;
            for (auto& st : tags_of(s)) {
                auto it = t.find(st);
                if (it != t.end()) score += it->second;
            }
            score = score * 10 + std::min(s.votes, 5000) / 500.0;
            pool.push_back({std::move(s), score});
        }
    }
    std::sort(pool.begin(), pool.end(), [](const Scored& a, const Scored& b) { return a.score > b.score; });
    for (auto& p : pool) {
        if ((int)out.items.size() >= limit) break;
        out.items.push_back(std::move(p.s));
    }
    if (out.items.empty() && !out.error.empty()) out.ok = false;
    return out;
}

List top(int limit) { return fetch("/json/stations/topclick/" + std::to_string(limit) + "?hidebroken=true"); }

List by_country(const std::string& cc, int limit) {
    List list = fetch("/json/stations/bycountrycodeexact/" + util::url_encode(cc) + "?" + common(limit));
    std::vector<Station> mine;
    for (const Station& s : built_in())
        if (util::lower(s.countrycode) == util::lower(cc) && !store::kids_profile()) mine.push_back(s);
    if (!mine.empty()) {
        list.items.erase(std::remove_if(list.items.begin(), list.items.end(),
                                        [&mine](const Station& s) {
                                            for (const Station& m : mine)
                                                if (m.url == s.url || util::lower(m.name) == util::lower(s.name)) return true;
                                            return false;
                                        }),
                         list.items.end());
        list.items.insert(list.items.begin(), mine.begin(), mine.end());
        list.ok = true;
    }
    return list;
}

List by_tag(const std::string& tag, int limit) {
    return fetch("/json/stations/bytag/" + util::url_encode(tag) + "?" + common(limit));
}

// The BBC's own playlists of its radio streams (UK and worldwide, by station), a.files.bbci.co.uk/.../hls/uk/... and .../nonuk/....
const char* const BBC_SIMULCAST = "https://a.files.bbci.co.uk/ms6/live/3441A116-B12E-4D2F-ACA8-C1984642FA4B/audio/simulcast/hls/";

const std::vector<Station>& built_in() {
    static const std::vector<Station> stations = [] {
        std::vector<Station> v;
        Station s;
        s.uuid = ANCHOR_ID;
        s.name = "The Anchor 103.5 FM (Iloilo)";
        s.url = "https://icecast.theanchor.app/dylj";
        s.favicon = util::join_path(platform::content_dir(), "radio/the-anchor.png");  // original artwork from the station's Radio Addict listing
        s.homepage = "https://dylj.theanchor.app/";
        s.country = "Philippines";
        s.countrycode = "PH";
        s.tags = "christian,religious,iloilo,anchor,103.5";
        s.codec = "MP3";
        s.bitrate = 256;
        v.push_back(std::move(s));
        return v;
    }();
    return stations;
}

const std::vector<Station>& bbc_local() {
    static const std::vector<Station> local = [] {
        static const struct { const char* slug; const char* name; } STATIONS[] = {
        {"bbc_radio_berkshire", "BBC Radio Berkshire"},
        {"bbc_radio_bristol", "BBC Radio Bristol"},
        {"bbc_radio_cambridge", "BBC Radio Cambridgeshire"},
        {"bbc_radio_cornwall", "BBC Radio Cornwall"},
        {"bbc_radio_cumbria", "BBC Radio Cumbria"},
        {"bbc_radio_derby", "BBC Radio Derby"},
        {"bbc_radio_devon", "BBC Radio Devon"},
        {"bbc_radio_essex", "BBC Essex"},
        {"bbc_radio_gloucestershire", "BBC Radio Gloucestershire"},
        {"bbc_radio_guernsey", "BBC Radio Guernsey"},
        {"bbc_radio_hereford_worcester", "BBC Hereford & Worcester"},
        {"bbc_radio_humberside", "BBC Radio Humberside"},
        {"bbc_radio_jersey", "BBC Radio Jersey"},
        {"bbc_radio_kent", "BBC Radio Kent"},
        {"bbc_radio_lancashire", "BBC Radio Lancashire"},
        {"bbc_radio_leeds", "BBC Radio Leeds"},
        {"bbc_radio_leicester", "BBC Radio Leicester"},
        {"bbc_radio_lincolnshire", "BBC Radio Lincolnshire"},
        {"bbc_london", "BBC Radio London"},
        {"bbc_radio_manchester", "BBC Radio Manchester"},
        {"bbc_radio_merseyside", "BBC Radio Merseyside"},
        {"bbc_radio_newcastle", "BBC Radio Newcastle"},
        {"bbc_radio_norfolk", "BBC Radio Norfolk"},
        {"bbc_radio_northampton", "BBC Radio Northampton"},
        {"bbc_radio_nottingham", "BBC Radio Nottingham"},
        {"bbc_radio_oxford", "BBC Radio Oxford"},
        {"bbc_radio_sheffield", "BBC Radio Sheffield"},
        {"bbc_radio_shropshire", "BBC Radio Shropshire"},
        {"bbc_radio_solent", "BBC Radio Solent"},
        {"bbc_radio_stoke", "BBC Radio Stoke"},
        {"bbc_radio_suffolk", "BBC Radio Suffolk"},
        {"bbc_radio_surrey", "BBC Radio Surrey"},
        {"bbc_radio_sussex", "BBC Radio Sussex"},
        {"bbc_tees", "BBC Radio Tees"},
        {"bbc_three_counties_radio", "BBC Three Counties Radio"},
        {"bbc_radio_wiltshire", "BBC Radio Wiltshire"},
        {"bbc_wm", "BBC WM 95.6"},
        {"bbc_radio_york", "BBC Radio York"},
        {"bbc_radio_scotland_fm", "BBC Radio Scotland"},
        {"bbc_radio_scotland_mw", "BBC Radio Scotland MW"},
        {"bbc_radio_nan_gaidheal", "BBC Radio nan Gàidheal"},
        {"bbc_radio_wales_fm", "BBC Radio Wales"},
        {"bbc_radio_cymru", "BBC Radio Cymru"},
        {"bbc_radio_cymru_2", "BBC Radio Cymru 2"},
        {"bbc_radio_ulster", "BBC Radio Ulster"},
        {"bbc_radio_foyle", "BBC Radio Foyle"}
        };
        std::vector<Station> v;
        for (const auto& b : STATIONS) {
            Station s;
            s.uuid = std::string("coffeeflix-pick-bbc-") + b.slug;
            s.name = b.name;
            s.url = std::string(BBC_SIMULCAST) + "nonuk/pc_hd_abr_v2/ak/" + b.slug + ".m3u8";
            s.country = "United Kingdom";
            s.countrycode = "GB";
            s.tags = "bbc,local,news,talk";
            s.codec = "AAC";
            s.bitrate = 96;
            s.hls = true;
            v.push_back(std::move(s));
        }
        return v;
    }();
    return local;
}

List search(const std::string& q, int limit) {
    List out = fetch("/json/stations/search?name=" + util::url_encode(q) + "&" + common(limit));
    // The built-in and BBC local stations that match the words (name, place or tag) come first, once.
    const std::string needle = util::lower(q);
    std::vector<Station> found;
    std::vector<Station> all = built_in();
    all.insert(all.end(), bbc_local().begin(), bbc_local().end());
    for (const Station& p : all) {
        const std::string hay = util::lower(p.name + " " + p.tags + " " + p.country);
        bool all = !needle.empty();
        size_t at = 0;
        while (all && at < needle.size()) {  // every word of the search is somewhere in the pick
            size_t end = needle.find(' ', at);
            if (end == std::string::npos) end = needle.size();
            const std::string word = needle.substr(at, end - at);
            if (!word.empty() && hay.find(word) == std::string::npos) all = false;
            at = end + 1;
        }
        if (!all) continue;
        auto same = [&p](const Station& s) { return s.url == p.url || util::lower(s.name) == util::lower(p.name); };
        out.items.erase(std::remove_if(out.items.begin(), out.items.end(), same), out.items.end());
        found.push_back(p);
    }
    if (!found.empty()) {
        out.items.insert(out.items.begin(), found.begin(), found.end());
        out.ok = true;
    }
    return out;
}

const std::vector<Genre>& genres() {
    static const std::vector<Genre> g = {
        {N_("Pop"), "pop", ic::MUSIC},           {N_("Rock"), "rock", ic::ALBUM},
        {N_("Jazz"), "jazz", ic::MUSIC},         {N_("Classical"), "classical", ic::QUEUE_MUSIC},
        {N_("Electronic"), "electronic", ic::GRAPHIC_EQ}, {N_("Hip hop"), "hip hop", ic::MIC},
        {N_("Lo-fi"), "lofi", ic::LOCAL_CAFE},   {N_("News"), "news", ic::NEWSPAPER},
        {N_("Talk"), "talk", ic::PEOPLE},        {N_("Chill"), "chillout", ic::AUTO_AWESOME},
    };
    return g;
}

// BBC stations in the directory are the BBC's worldwide streams (as-hls-ww-live ... /live/ww/<station>/, or .../hls/nonuk/...),
// which are for listeners outside the UK; in the UK the BBC has UK streams for the same stations. The BBC's own simulcast
// playlists, a.files.bbci.co.uk/.../hls/uk/... and .../hls/nonuk/..., name the right stream for every station (UK or
// worldwide, whichever pool it is in), so those are the other one to try. "" for a stream that is not the BBC's.

std::string bbc_other_stream(const std::string& url) {
    std::string u = url;
    auto swap = [&u](const std::string& from, const std::string& to) {
        const size_t at = u.find(from);
        if (at == std::string::npos) return false;
        u.replace(at, from.size(), to);
        return true;
    };
    // The station's name in the BBC's own streams: /live/ww/bbc_radio_two/ or /live/uk/bbc_radio_two/.
    auto station = [&url](const char* marker) {
        const size_t at = url.find(marker);
        if (at == std::string::npos) return std::string();
        const size_t from = at + strlen(marker), end = url.find('/', from);
        return end == std::string::npos ? std::string() : url.substr(from, end - from);
    };
    if (url.find("as-hls-ww-live.akamaized.net/pool_") != std::string::npos) {
        const std::string name = station("/live/ww/");
        return name.empty() ? "" : std::string(BBC_SIMULCAST) + "uk/pc_hd_abr_v2/ak/" + name + ".m3u8";
    }
    if (url.find("as-hls-uk-live.akamaized.net/pool_") != std::string::npos) {
        const std::string name = station("/live/uk/");
        return name.empty() ? "" : std::string(BBC_SIMULCAST) + "nonuk/pc_hd_abr_v2/ak/" + name + ".m3u8";
    }
    if (url.find("bbci.co.uk/") != std::string::npos) {
        if (swap("/hls/nonuk/", "/hls/uk/")) return u;
        if (swap("/hls/uk/", "/hls/nonuk/")) return u;
    }
    return "";
}

// Whether a BBC stream really plays from here. The BBC blocks the audio of a stream, not the playlist that names it, for
// listeners in the wrong country (a playlist from the other country downloads fine): so the first stream the playlist
// names has to answer with a playlist of its own too.
bool bbc_plays_here(const std::string& url) {
    const http::Response r = http::get(url, {{"User-Agent", http::user_agent()}}, 8);
    if (!r.ok() || r.body.compare(0, 7, "#EXTM3U") != 0) return false;
    std::string line;
    size_t at = 0;
    std::string stream;
    while (at < r.body.size() && stream.empty()) {
        const size_t end = r.body.find('\n', at);
        line = r.body.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = end == std::string::npos ? r.body.size() : end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line[0] != '#') stream = line;
    }
    if (stream.empty()) return true;  // a playlist of the audio itself
    if (!util::starts_with(stream, "http")) stream = url.substr(0, url.rfind('/') + 1) + stream;
    const http::Response v = http::get(stream, {{"User-Agent", http::user_agent()}}, 8);
    return v.ok() && v.body.compare(0, 7, "#EXTM3U") == 0;
}

bool has_source_choice(const Station& s) { return s.uuid == ANCHOR_ID || s.uuid == ANCHOR_DIRECTORY_ID; }

player::Source make_source(const Station& s, StationSource choice) {
    player::Source src;
    if (choice != StationSource::LIVE_FEED && choice != StationSource::RECORDING) {
        src.resolve = [](player::Source& src, std::string& error) {
            src.url.clear();
            error = tr("The station's selected source is unavailable. Choose another source.");
            return false;
        };
        return src;
    }
    src.url = s.url;
    const bool anchor = has_source_choice(s), recording = anchor && choice == StationSource::RECORDING;
    log_message(LOG_OK, "Radio", "Opening %s (%s%s, %d kbit): %s", s.name.c_str(), s.codec.c_str(), s.hls ? ", HLS" : "", s.bitrate,
                anchor ? (recording ? "station recording (resolving published source)" : "live feed (resolving published source)") : s.url.c_str());
    if (anchor) {
        src.url.clear();  // no stale URL is opened when metadata resolution fails
        src.http_only = true;
        src.resolve = [choice](player::Source& src, std::string& error) { return resolve_anchor(src, choice, error); };
    } else if (!bbc_other_stream(s.url).empty()) {
        // Before playing: the stream the directory has, else the BBC's other one (UK or worldwide), whichever plays here.
        src.resolve = [](player::Source& src, std::string&) {
            const bool first = bbc_plays_here(src.url);
            if (first) {
                log_message(LOG_OK, "Radio", "BBC stream plays from here: %s", src.url.c_str());
                return true;
            }
            const std::string other = bbc_other_stream(src.url);
            const bool second = bbc_plays_here(other);
            log_message(LOG_OK, "Radio", "BBC stream %s does not play from here; the other one %s %s", src.url.c_str(),
                        other.c_str(), second ? "does" : "does not either");
            if (second) src.url = other;
            return true;  // the player says what is wrong when neither plays
        };
    }
    src.title = s.name;
    src.subtitle = recording ? tr("Station recording") : s.country.empty() ? s.tags : s.country;
    src.artwork = s.favicon;
    src.live = !recording;
    src.service = "radio";
    src.require_previous_close = true;
    src.id = s.uuid;
    src.remember_position = false;
    learn(s, 1.0);
    {
        std::lock_guard<std::mutex> lk(g_now_m);
        g_now = s;
    }
    store::fav_set("radio_recent", store::Fav{s.uuid, s.name, s.country, s.favicon, serialize(s)}, true);  // at the front, once
    store::fav_trim("radio_recent", 12);
    // Count the click (helps the directory rank stations); fire and forget. Not for the picks, which it does not have.
    std::string uuid = s.uuid;
    if (!util::starts_with(uuid, "coffeeflix-") && !util::starts_with(uuid, "custom-")) tasks::submit(tasks::API, [uuid]() -> std::function<void()> {
        http::get(util::env_or("COFFEEFLIX_RADIO_API", SERVERS[0]) + "/json/url/" + uuid, {{"User-Agent", "CoffeeFlix/2.0"}}, 8);
        return nullptr;
    });
    return src;
}

bool is_favorite(const Station& s) { return store::fav_has("radio", s.uuid); }

bool toggle_favorite(const Station& s) {
    bool on = store::fav_toggle("radio", store::Fav{s.uuid, s.name, s.country, s.favicon, serialize(s)});
    if (on) learn(s, 2.0);
    return on;
}

namespace {
std::vector<Station> stations_of(const char* service) {
    std::vector<Station> out;
    for (auto& f : store::favs(service)) {
        // App-owned picks keep their current bundled artwork and stream after
        // an update; saved favorites may still name a retired asset path.
        const auto& own = built_in();
        const auto current = std::find_if(own.begin(), own.end(), [&](const Station& s) { return s.uuid == f.id; });
        if (current != own.end()) { out.push_back(*current); continue; }
        Station s;
        s.uuid = f.id;
        s.name = f.title;
        s.favicon = f.image;
        json::Doc d = json::Doc::parse(f.extra);
        s.url = json::str(d.get(), {"url"});
        s.country = json::str(d.get(), {"country"}, f.subtitle);
        s.tags = json::str(d.get(), {"tags"});
        s.codec = json::str(d.get(), {"codec"});
        s.bitrate = (int)json::num(d.get(), {"bitrate"});
        s.hls = json::boolean(d.get(), {"hls"});
        if (!s.url.empty()) out.push_back(std::move(s));
    }
    return out;
}
}  // namespace

std::vector<Station> favorites() { return stations_of("radio"); }

std::vector<Station> recent() { return stations_of("radio_recent"); }

bool now_playing(Station& out) {
    std::lock_guard<std::mutex> lk(g_now_m);
    if (g_now.uuid.empty()) return false;
    out = g_now;
    return true;
}

bool make_custom(const std::string& name, const std::string& url, Station& out, std::string& error) {
    std::string u = util::trim(url), n = util::trim(name);
    if (!util::starts_with(u, "http://") && !util::starts_with(u, "https://")) {
        if (u.find("://") == std::string::npos && u.find('.') != std::string::npos) u = "http://" + u;  // "stream.example.com:8000/live"
        else {
            error = tr("That is not a web address (it starts with http:// or https://)");
            return false;
        }
    }
    if (u.size() < 12 || u.find(' ') != std::string::npos) {
        error = tr("That is not a web address (it starts with http:// or https://)");
        return false;
    }
    Station s;
    s.uuid = "custom-" + util::fmt("%016llx", (unsigned long long)util::hash64(u));
    s.name = n.empty() ? u : n;
    s.url = u;
    s.country = tr("My station");
    s.tags = "mine";
    const bool hls = u.find(".m3u8") != std::string::npos;
    s.hls = hls;
    s.codec = hls ? "AAC" : "";
    out = std::move(s);
    return true;
}

}  // namespace radio
