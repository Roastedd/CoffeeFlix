#include "gfx/images.hpp"

#include <SDL2/SDL_image.h>

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/http.hpp"
#include "core/tasks.hpp"
#include "core/thumb_pack.hpp"
#include "core/util.hpp"
#include "gfx/focus.hpp"
#include "gfx/gfx.hpp"
#include "gfx/jpeg_tools.hpp"
#include "gfx/thumb_cache.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"
#include "player/thumbnailer.hpp"
#include "services/smb.hpp"

namespace images {

namespace {

enum State { QUEUED, LOADING, DECODED, READY, FAILED };

struct Entry {
    std::string url;
    int max_w = 0, max_h = 0, flags = 0;
    State state = QUEUED;
    SDL_Surface* pending = nullptr;  // decoded, waiting for upload (guarded by g_m)
    bool final = true;               // false: the camera's tiny preview, shown until the real one is decoded
    bool in_upload_list = false;
    bool released = false;           // let go of while it was still loading: dropped as soon as it is ready
    Image img;
    uint64_t last_used = 0;
    std::atomic<uint32_t> seen{0};   // last_used once more, for the transfer's callback, which must not wait for g_m
    size_t bytes = 0;
    double failed_at = 0;
};

std::mutex g_m;

// Logos from sites (radio stations: dozens at once, from as many servers, each a handshake and a download on this Wi-Fi) are
// kept on the card: the next time they are there at once. Only small ones (a 700 KB logo is not worth the minute), the oldest
// dropped past 400.
constexpr size_t LOGO_MAX_BYTES = 300u << 10;
constexpr size_t LOGO_FILES = 400;
std::mutex g_logo_m;
int g_logo_stores = -1;

std::string logo_dir() { return util::join_path(platform::data_dir(), "logos"); }

std::string logo_file(const std::string& url) {
    const uint64_t h = util::hash64(url);
    std::string name;
    for (int i = 60; i >= 0; i -= 4) name += "0123456789abcdef"[(h >> i) & 15];
    return util::join_path(logo_dir(), name + ".img");
}

void logo_prune() {
    struct Item { std::string path; long long mtime; };
    std::vector<Item> items;
    if (DIR* d = opendir(logo_dir().c_str())) {
        while (dirent* de = readdir(d)) {
            const std::string name = de->d_name;
            if (name.size() < 5 || name.compare(name.size() - 4, 4, ".img") != 0) continue;
            struct stat st;
            const std::string path = util::join_path(logo_dir(), name);
            if (stat(path.c_str(), &st) == 0) items.push_back({path, (long long)st.st_mtime});
        }
        closedir(d);
    }
    if (items.size() <= LOGO_FILES) return;
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.mtime < b.mtime; });
    const size_t drop = items.size() - LOGO_FILES * 9 / 10;
    for (size_t i = 0; i < drop; i++) remove(items[i].path.c_str());
}

void logo_store(const std::string& url, const std::string& bytes) {
    if (bytes.size() < 100 || bytes.size() > LOGO_MAX_BYTES) return;
    std::lock_guard<std::mutex> lk(g_logo_m);
    util::make_dirs(logo_dir());
    util::write_file_atomic(logo_file(url), bytes);
    if (g_logo_stores < 0 || ++g_logo_stores >= 50) {
        g_logo_stores = 0;
        logo_prune();
    }
}
std::mutex g_card_m;   // one picture at a time is read from the card and decoded
std::unordered_map<std::string, std::shared_ptr<Entry>> g_entries;
std::vector<std::shared_ptr<Entry>> g_ready_to_upload;
std::unordered_map<std::string, focus::Focus> g_focus;   // where the people are in the photos asked for with FOCUS
uint64_t g_frame = 0;
std::atomic<uint32_t> g_frame_now{0};  // g_frame once more, readable without g_m
size_t g_budget = 96u << 20;
size_t g_used = 0;
bool g_released = false;   // something was let go of while loading: look for it when it is ready

// A texture the app lets go of is destroyed a few frames later, not at once: the GPU may still be reading it for a frame
// that was drawn a moment ago, and freeing memory the GPU is reading can fault it, which on the console stops everything (the
// Movies / TV page, with a thousand pictures coming and going, froze the whole console twice with the app itself healthy).
constexpr uint64_t GRAVE_FRAMES = 12;
struct Dead {
    SDL_Texture* tex;
    uint64_t frame;
    uint64_t grave = GRAVE_FRAMES;
};
std::vector<Dead> g_dead;

void retire(SDL_Texture* t, uint64_t grave = GRAVE_FRAMES) {
    if (t) g_dead.push_back({t, g_frame, grave});
}

void bury() {
    size_t keep = 0;
    for (size_t i = 0; i < g_dead.size(); i++) {
        if (g_frame - g_dead[i].frame > g_dead[i].grave) SDL_DestroyTexture(g_dead[i].tex);
        else g_dead[keep++] = g_dead[i];
    }
    g_dead.resize(keep);
}

// Hands a decoded surface to the main thread. Under g_m. A preview not yet uploaded when the picture itself arrives is dropped.
void publish(const std::shared_ptr<Entry>& e, SDL_Surface* s, bool final) {
    if (e->pending) SDL_FreeSurface(e->pending);
    e->pending = s;
    e->final = final;
    if (final) e->state = DECODED;
    if (!e->in_upload_list) {
        e->in_upload_list = true;
        g_ready_to_upload.push_back(e);
    }
}

SDL_Surface* to_rgba(SDL_Surface* s) {
    if (!s) return nullptr;
    if (s->format->format == SDL_PIXELFORMAT_RGBA32) return s;
    SDL_Surface* c = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(s);
    return c;
}

SDL_Surface* scale_to(SDL_Surface* s, int w, int h) {
    if (!s || w <= 0 || h <= 0 || (w == s->w && h == s->h)) return s;
    SDL_Surface* d = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_RGBA32);
    if (!d) return s;
    // Large reductions in several halving steps look much better than one
    // bilinear stretch (which only samples 4 texels per output pixel).
    SDL_Surface* cur = s;
    while (cur->w / 2 >= w * 2 && cur->h / 2 >= h * 2) {
        SDL_Surface* half = SDL_CreateRGBSurfaceWithFormat(0, cur->w / 2, cur->h / 2, 32, SDL_PIXELFORMAT_RGBA32);
        if (!half || SDL_SoftStretchLinear(cur, nullptr, half, nullptr) != 0) {
            if (half) SDL_FreeSurface(half);
            break;
        }
        if (cur != s) SDL_FreeSurface(cur);
        cur = half;
    }
    if (SDL_SoftStretchLinear(cur, nullptr, d, nullptr) != 0) {
        SDL_FreeSurface(d);
        d = nullptr;
    }
    if (cur != s) SDL_FreeSurface(cur);
    if (!d) return s;
    SDL_FreeSurface(s);
    return d;
}

void box_blur(SDL_Surface* s, int radius, int passes) {
    int w = s->w, h = s->h;
    std::vector<uint8_t> tmp((size_t)w * h * 4);
    uint8_t* px = (uint8_t*)s->pixels;
    for (int p = 0; p < passes; p++) {
        // horizontal
        for (int y = 0; y < h; y++) {
            uint8_t* row = px + (size_t)y * s->pitch;
            for (int x = 0; x < w; x++) {
                int acc[4] = {0, 0, 0, 0}, n = 0;
                for (int k = -radius; k <= radius; k++) {
                    int xx = std::clamp(x + k, 0, w - 1);
                    for (int c = 0; c < 4; c++) acc[c] += row[xx * 4 + c];
                    n++;
                }
                for (int c = 0; c < 4; c++) tmp[((size_t)y * w + x) * 4 + c] = (uint8_t)(acc[c] / n);
            }
        }
        // vertical
        for (int y = 0; y < h; y++) {
            uint8_t* row = px + (size_t)y * s->pitch;
            for (int x = 0; x < w; x++) {
                int acc[4] = {0, 0, 0, 0}, n = 0;
                for (int k = -radius; k <= radius; k++) {
                    int yy = std::clamp(y + k, 0, h - 1);
                    for (int c = 0; c < 4; c++) acc[c] += tmp[((size_t)yy * w + x) * 4 + c];
                    n++;
                }
                for (int c = 0; c < 4; c++) row[x * 4 + c] = (uint8_t)(acc[c] / n);
            }
        }
    }
}

constexpr int64_t MAX_PIXELS = 16 << 20;  // 4096 x 4096

uint32_t be16(const std::string& d, size_t at) { return ((uint32_t)(uint8_t)d[at] << 8) | (uint8_t)d[at + 1]; }
uint32_t be32(const std::string& d, size_t at) { return (be16(d, at) << 16) | be16(d, at + 2); }
uint32_t le16(const std::string& d, size_t at) { return (uint8_t)d[at] | ((uint32_t)(uint8_t)d[at + 1] << 8); }
uint32_t le24(const std::string& d, size_t at) { return le16(d, at) | ((uint32_t)(uint8_t)d[at + 2] << 16); }
uint32_t le32(const std::string& d, size_t at) { return le16(d, at) | (le16(d, at + 2) << 16); }

// (a header can state 4 billion either way: the product is only made of sizes that can't overflow it)
bool over_limit(int64_t w, int64_t h) { return w > MAX_PIXELS || h > MAX_PIXELS || w * h > MAX_PIXELS; }

}  // namespace

bool stated_size(const std::string& d, int64_t& w, int64_t& h) {
    const size_t n = d.size();
    if (n >= 24 && d.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0 && d.compare(12, 4, "IHDR") == 0) {
        w = be32(d, 16);
        h = be32(d, 20);
        return true;
    }
    if (n >= 10 && (d.compare(0, 6, "GIF87a") == 0 || d.compare(0, 6, "GIF89a") == 0)) {
        w = le16(d, 6);
        h = le16(d, 8);
        return true;
    }
    if (n >= 25 && d.compare(0, 4, "RIFF") == 0 && d.compare(8, 4, "WEBP") == 0) {
        if (n >= 30 && d.compare(12, 4, "VP8X") == 0) {  // extended: the canvas
            w = 1 + le24(d, 24);
            h = 1 + le24(d, 27);
            return true;
        }
        if (n >= 30 && d.compare(12, 4, "VP8 ") == 0 && d.compare(23, 3, "\x9d\x01\x2a", 3) == 0) {  // lossy: 14 bits each
            w = le16(d, 26) & 0x3fff;
            h = le16(d, 28) & 0x3fff;
            return true;
        }
        if (d.compare(12, 4, "VP8L") == 0 && (uint8_t)d[20] == 0x2f) {  // lossless: 14 bits each, less one
            const uint32_t bits = le32(d, 21);
            w = 1 + (bits & 0x3fff);
            h = 1 + ((bits >> 14) & 0x3fff);
            return true;
        }
        return false;
    }
    if (n >= 4 && (uint8_t)d[0] == 0xff && (uint8_t)d[1] == 0xd8) {
        // The segments up to the frame header. Those of the camera's own thumbnail are skipped by
        // their length, not read.
        size_t at = 2;
        while (at + 4 <= n) {
            if ((uint8_t)d[at] != 0xff) return false;
            const uint8_t marker = (uint8_t)d[at + 1];
            if (marker == 0xff) {  // padding
                at++;
            } else if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) {  // no length
                at += 2;
            } else if (marker == 0xd9 || marker == 0xda) {  // the end, or picture data without a frame header
                return false;
            } else if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
                if (at + 9 > n) return false;
                h = be16(d, at + 5);
                w = be16(d, at + 7);
                return true;
            } else {
                const size_t length = be16(d, at + 2);
                if (length < 2) return false;
                at += 2 + length;
            }
        }
    }
    return false;
}

namespace {
// How much smaller (1, 2, 4, 8) a picture of this size has to be decoded to stay under the limit; 0 when even an eighth is over.
// A JPEG can be decoded straight to a half, a quarter or an eighth (a 24-megapixel camera's photos: a quarter is 1428 x 1071),
// anything else only whole.
int least_reduction(const std::string& data, int64_t w, int64_t h) {
    const bool jpeg = jpeg_tools::is_jpeg(data);
    for (int d : {1, 2, 4, 8}) {
        if (!over_limit((w + d - 1) / d, (h + d - 1) / d)) return d;
        if (!jpeg) return 0;
    }
    return 0;
}
}  // namespace

// Over the limit, whether or not it can be decoded smaller.
static bool oversized(const std::string& data) {
    int64_t w = 0, h = 0;
    return stated_size(data, w, h) && over_limit(w, h);
}

bool too_big(const std::string& data) {
    int64_t w = 0, h = 0;
    return stated_size(data, w, h) && least_reduction(data, w, h) == 0;
}

SDL_Surface* decode(const std::string& data, int max_w, int max_h, int flags, bool tga) {
    int64_t stated_w = 0, stated_h = 0;
    int min_denom = 1;
    if (stated_size(data, stated_w, stated_h) && over_limit(stated_w, stated_h)) {
        min_denom = least_reduction(data, stated_w, stated_h);
        if (min_denom == 0) {
            log_message(LOG_WARNING, "Images", "A picture of %lld x %lld pixels is too big to load", (long long)stated_w,
                        (long long)stated_h);
            return nullptr;
        }
    }
    SDL_Surface* s = nullptr;
    if (jpeg_tools::is_jpeg(data)) {
        // A photo is decoded at a fraction of its size straight from the file (a 12-megapixel picture shown in a
        // thumbnail is a few milliseconds, not a second), and stood upright as its camera says.
        jpeg_tools::Info info;
        jpeg_tools::read_info(data, info);
        const bool turned = info.orientation >= 5 && info.orientation <= 8;
        int want_w = 0, want_h = 0;
        if (info.width > 0 && info.height > 0) {
            const int ow = turned ? info.height : info.width, oh = turned ? info.width : info.height;  // as it will be seen
            double k = 1e9;
            if (flags & BLUR) k = 64.0 / ow;
            else {
                if (max_w > 0) k = std::min(k, (double)max_w / ow);
                if (max_h > 0) k = std::min(k, (double)max_h / oh);
            }
            if (k < 1.0) {
                want_w = (int)std::ceil(ow * k);
                want_h = (int)std::ceil(oh * k);
                if (turned) std::swap(want_w, want_h);
            }
        }
        s = jpeg_tools::decode_scaled(data, want_w, want_h, min_denom);
        if (s) s = jpeg_tools::orient(s, info.orientation);
    }
    if (!s && min_denom > 1) {  // too big to decode whole, and libjpeg couldn't do it reduced (CMYK, damaged)
        log_message(LOG_WARNING, "Images", "A picture of %lld x %lld pixels couldn't be decoded smaller", (long long)stated_w, (long long)stated_h);
        return nullptr;
    }
    if (!s) {
        SDL_RWops* rw = SDL_RWFromConstMem(data.data(), (int)data.size());
        s = to_rgba(tga ? IMG_LoadTyped_RW(rw, 1, "TGA") : IMG_Load_RW(rw, 1));
    }
    if (!s) return nullptr;
    if (flags & BLUR) {
        int w = 64, h = std::max(1, (int)std::lround(64.0 * s->h / s->w));
        s = scale_to(s, w, h);
        if (s && s->format->format == SDL_PIXELFORMAT_RGBA32) box_blur(s, 3, 2);
        return s;
    }
    if (max_w > 0 || max_h > 0) {
        float sx = max_w > 0 ? (float)max_w / s->w : 1e9f;
        float sy = max_h > 0 ? (float)max_h / s->h : 1e9f;
        float k = std::min(sx, sy);
        if (k < 1.0f) s = scale_to(s, std::max(1, (int)(s->w * k)), std::max(1, (int)(s->h * k)));
    }
    return s;
}

namespace {

// Pictures from a site (the posters and video thumbnails of the pages) are kept in the thumbnail pack as they came, so the next
// visit to a page shows them at once instead of opening a connection (a TLS handshake is a second of processor on the Wii U)
// for each. Live previews change under the same address and are never kept; anything a site sends bigger than 300 KB is not.
constexpr uint64_t REMOTE_STAMP = 0x52454d4f54453031ull;  // "REMOTE01"
constexpr int64_t REMOTE_MAX_AGE = 14 * 86400;
constexpr size_t REMOTE_KEEP_MAX = 300 << 10;
constexpr double RETRY_SECONDS = 45;  // a picture that failed, while it is still being looked at
bool remote_kept(const std::string& url) {
    if (!util::starts_with(url, "http://") && !util::starts_with(url, "https://")) return false;
    return url.find("previews-ttv") == std::string::npos && url.find("live_user") == std::string::npos && url.find("/live") == std::string::npos &&
           url.find("thumb") != 0;
}
uint64_t remote_key(const std::string& url) { return util::hash64("remote|" + url); }

// The two picture workers must not sit in requests to a site that says nothing: every other picture of the page waits behind them.
constexpr long SILENT_SECONDS = 6;         // connected, and (nearly) nothing coming for this long
constexpr double CONNECT_SECONDS = 8;      // no connection yet (of 4,000 good ones on the console, handshake and all, 1 in 200 took over 6 s)
constexpr double UNWANTED_SECONDS = 3;     // one nobody looks at any more gets this long: most are nearly there by then, and kept for the next time
constexpr uint32_t UNWANTED_FRAMES = 30;   // not asked for in so many frames: scrolled away, or the page was left

// Sites that did not answer. After two failures with no answer in between (one can be a lost connection) its pictures are not
// asked for for a while, growing from 15 s to 2 minutes; any answer clears it, and so does the network coming back.
struct Quiet {
    int misses = 0;
    double until = 0;
};
std::mutex g_quiet_m;  // only the map, never held over a transfer
std::unordered_map<std::string, Quiet> g_quiet;

std::string host_of(const std::string& url) {
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return "";
    const size_t from = scheme + 3, end = url.find_first_of("/?#", from);
    const std::string host = url.substr(from, end == std::string::npos ? end : end - from);
    const size_t at = host.rfind('@');  // (a sign-in in the address is nobody's business, the log's least of all)
    return at == std::string::npos ? host : host.substr(at + 1);
}

// Seconds until the site's pictures are asked for again; 0: now.
double quiet_for(const std::string& host) {
    std::lock_guard<std::mutex> lk(g_quiet_m);
    auto it = g_quiet.find(host);
    return it == g_quiet.end() ? 0 : std::max(0.0, it->second.until - util::now_seconds());
}

void host_answered(const std::string& host) {
    std::lock_guard<std::mutex> lk(g_quiet_m);
    g_quiet.erase(host);
}

void host_silent(const std::string& host) {
    double wait = 0;
    {
        std::lock_guard<std::mutex> lk(g_quiet_m);
        Quiet& q = g_quiet[host];
        const double now = util::now_seconds();
        if (now < q.until) return;  // the other worker was in there at the same time: one silence, not two
        if (++q.misses < 2) return;
        wait = std::min(120.0, 15.0 * (1 << std::min(q.misses - 2, 3)));
        q.until = now + wait;
    }
    log_message(LOG_WARNING, "Images", "%s doesn't answer: its pictures are asked for again in %.0f s", host.c_str(), wait);
}

enum Fetched { GOT, FAILED_IT, NOT_WANTED, SITE_QUIET };

Fetched fetch(const std::shared_ptr<Entry>& e, std::string& data, double& retry_in) {
    const std::string host = host_of(e->url);
    retry_in = quiet_for(host);
    if (retry_in > 0) return SITE_QUIET;
    http::Request req;
    req.url = e->url;
    req.timeout = 20;
    req.stall_seconds = SILENT_SECONDS;
    req.max_bytes = (e->flags & CACHE) ? LOGO_MAX_BYTES : 12u << 20;
    const double began = util::now_seconds();
    bool unwanted = false, unreachable = false;
    req.keep_going = [&](double sent_at) {
        const double took = util::now_seconds() - began;
        unreachable = sent_at <= 0 && took > CONNECT_SECONDS;
        unwanted = took > UNWANTED_SECONDS && g_frame_now.load() - e->seen.load() > UNWANTED_FRAMES;
        return !unreachable && !unwanted;
    };
    http::Response r = http::perform(req);
    // (6, 7, 28, 35: no address, no connection, nothing for too long, no handshake. What the app ended itself says nothing about the site.)
    const bool silent = r.status == 0 && !unwanted && !http::offline() &&
                        (unreachable || r.curl_code == 6 || r.curl_code == 7 || r.curl_code == 28 || r.curl_code == 35);
    if (r.status > 0) host_answered(host);
    else if (silent) host_silent(host);
    if (r.ok()) {
        data = std::move(r.body);
        return GOT;
    }
    if (unwanted) return NOT_WANTED;
    return FAILED_IT;
}

// The picture could not be had. `retry_in`: seconds until it may be asked for again.
void give_up(const std::shared_ptr<Entry>& e, double retry_in) {
    std::lock_guard<std::mutex> lk(g_m);
    if (e->img.ready || e->pending) {
        e->state = READY;  // the preview stays
        return;
    }
    e->state = FAILED;
    e->failed_at = util::now_seconds() + retry_in - RETRY_SECONDS;
    e->img.failed = true;
}

void load_job(std::shared_ptr<Entry> e) {
    auto load = [e]() -> std::function<void()> {
        {
            std::lock_guard<std::mutex> lk(g_m);
            // Asked for twice while it waited in the queue (or done by the other request meanwhile): nothing more to do.
            if (e->state == READY) return nullptr;
            // Scrolled away before we got to it: put it back in the queue state.
            if (g_frame > e->last_used + 20) {
                e->state = QUEUED;
                return nullptr;
            }
            e->state = LOADING;
        }
        std::string data;
        bool ok;
        if (util::starts_with(e->url, "thumb://")) {
            // Still frame from a local video file.
            SDL_Surface* s = player::video_thumbnail(e->url.substr(8), e->max_w > 0 ? e->max_w : 320);
            s = to_rgba(s);
            std::lock_guard<std::mutex> lk(g_m);
            if (s) {
                publish(e, s, true);
            } else {
                e->state = FAILED;
                e->failed_at = util::now_seconds() + 1e9;  // don't retry
                e->img.failed = true;
            }
            return nullptr;
        }
        // One picture at a time is read from the card and decoded (the console's card is one device, and two 8 MB reads and two decodes
        // at once, paging through photos, were what the black box found under the console's last stops).
        std::unique_lock<std::mutex> card(g_card_m, std::defer_lock);
        std::string local_path;  // a file on the card: its small version is kept for the next time
        bool fetched = false;  // from a site just now (and not from the card)
        double quiet = 0;  // seconds until its site is asked again: it wasn't now
        bool from_pack = false;  // the copy kept from an earlier visit
        if (util::starts_with(e->url, "http://") || util::starts_with(e->url, "https://")) {
            if ((e->flags & CACHE) && util::read_file(logo_file(e->url), data) && !data.empty()) {
                ok = true;
            } else if (remote_kept(e->url) && thumb_pack::get(remote_key(e->url), REMOTE_STAMP, data, REMOTE_MAX_AGE) && !data.empty()) {
                ok = true;  // seen before, in the last two weeks: no connection, no handshake, no waiting for the site
                from_pack = true;
            } else {
                const Fetched result = fetch(e, data, quiet);
                if (result == NOT_WANTED) {  // scrolled away meanwhile: not failed, and asked for again when it is looked at again
                    std::lock_guard<std::mutex> lk(g_m);
                    e->state = QUEUED;
                    return nullptr;
                }
                ok = result == GOT;
                fetched = true;
            }
        } else if (smb::is_url(e->url)) {
            ok = smb::read_file(e->url, data);
        } else {
            local_path = util::starts_with(e->url, "file://") ? e->url.substr(7) : e->url;
            card.lock();
            // Photos in a grid: the kept small version, else the camera's own preview at once (from the first bytes of the
            // file) while the picture itself is read and decoded.
            const std::string ext = util::file_extension(local_path);
            const bool grid = !(e->flags & BLUR) && e->max_w > 0 && e->max_w <= 640 && (ext == "jpg" || ext == "jpeg");
            if (grid) {
                const std::string kept = thumb_cache::lookup(local_path, e->max_w, e->max_h);
                if (!kept.empty()) {
                    if (SDL_Surface* k = decode(kept, 0, 0, 0)) {
                        std::lock_guard<std::mutex> lk(g_m);
                        publish(e, k, true);
                        return nullptr;
                    }
                }
                const std::string head = thumb_cache::read_prefix(local_path, 70000);
                jpeg_tools::Info info;
                if (jpeg_tools::is_jpeg(head) && jpeg_tools::read_info(head, info) && info.thumb_length >= 600) {
                    if (SDL_Surface* t = jpeg_tools::decode_thumbnail(head, info)) {
                        t = jpeg_tools::orient(t, info.orientation);
                        std::lock_guard<std::mutex> lk(g_m);
                        publish(e, t, false);
                    }
                }
            }
            ok = util::read_file(local_path, data);
        }
        SDL_Surface* s = ok ? decode(data, e->max_w, e->max_h, e->flags, util::ends_with(e->url, ".tga")) : nullptr;
        if (card.owns_lock()) card.unlock();
        if (!s && from_pack) thumb_pack::forget(remote_key(e->url));  // a damaged copy is not kept
        if (s && (e->flags & FOCUS)) {
            const focus::Focus f = focus::analyze(s);
            std::lock_guard<std::mutex> lk(g_m);
            if (g_focus.size() > 4000) g_focus.clear();
            g_focus[e->url] = f;
        }
        const bool hopeless = ok && !s && oversized(data);  // asking again gets the same picture
        if (s && fetched && (e->flags & CACHE)) logo_store(e->url, data);
        else if (s && fetched && remote_kept(e->url) && data.size() <= REMOTE_KEEP_MAX) thumb_pack::put(remote_key(e->url), REMOTE_STAMP, data);
        std::string().swap(data);   // the file's bytes (8 MB for a phone photo) are not needed any more
        if (s && !local_path.empty() && !(e->flags & BLUR) && e->max_w > 0 && e->max_w <= 640 &&
            (util::file_extension(local_path) == "jpg" || util::file_extension(local_path) == "jpeg"))
            thumb_cache::store(local_path, e->max_w, e->max_h, s);
        if (s) {
            std::lock_guard<std::mutex> lk(g_m);
            publish(e, s, true);
        } else {
            // 1e9: never asked for again. A logo that did not come (a site that is down, one too big) is asked for again in 10 minutes
            // and not in 45 s: its station card is on screen all the while.
            give_up(e, hopeless ? 1e9 : quiet > 0 ? quiet : (e->flags & CACHE) ? 600 : RETRY_SECONDS);
        }
        return nullptr;
    };
    tasks::submit(tasks::IMAGES, [e, load]() -> std::function<void()> {
        // Out of memory in a decode, or a picture made to break one: that picture fails. Left to the worker's own catch the entry
        // would stay "loading" for the rest of the run, never shown, never asked for again and never dropped.
        try {
            return load();
        } catch (const std::exception& error) {
            give_up(e, RETRY_SECONDS);
            log_message(LOG_WARNING, "Images", "A picture couldn't be loaded: %s", error.what());
        }
        return nullptr;
    });
}

// `s` was taken from the entry under the lock (a worker may hand over the picture itself while a preview is uploading).
void upload(Entry& e, SDL_Surface* s, bool final) {
    if (!s) return;
    SDL_Texture* t = SDL_CreateTexture(gfx::renderer(), SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, s->w, s->h);
    if (t) {
        SDL_UpdateTexture(t, nullptr, s->pixels, s->pitch);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear);
        if (e.img.tex) {  // the picture itself replacing its preview: it has been on screen, so no new fade
            retire(e.img.tex);
            g_used -= e.bytes;
        } else {
            e.img.ready_time = util::now_seconds();
        }
        e.img.tex = t;
        e.img.w = s->w;
        e.img.h = s->h;
        e.img.ready = true;
        e.img.preview = !final;
        e.bytes = (size_t)s->w * s->h * 4;
        g_used += e.bytes;
        if (final) e.state = READY;
    } else if (final && e.img.tex) {
        e.state = READY;  // no memory for it: the preview stays
    } else if (final) {
        e.state = FAILED;
        e.img.failed = true;
        e.failed_at = util::now_seconds();
    }
    SDL_FreeSurface(s);
}

void evict_if_needed() {
    if (g_used <= g_budget) return;
    std::vector<std::shared_ptr<Entry>> ready;
    for (auto& [k, e] : g_entries)
        if (e->state == READY && !(e->flags & NO_EVICT) && !e->pending && !e->in_upload_list && e->last_used + 2 < g_frame)
            ready.push_back(e);
    std::sort(ready.begin(), ready.end(), [](auto& a, auto& b) { return a->last_used < b->last_used; });
    for (auto& e : ready) {
        if (g_used <= g_budget * 85 / 100) break;
        retire(e->img.tex);
        g_used -= e->bytes;
        g_entries.erase(e->url + "|" + std::to_string(e->max_w) + "x" + std::to_string(e->max_h) + "|" +
                        std::to_string(e->flags));
    }
}

// Entries that hold no picture and will not get one soon: asked for and scrolled past before they were loaded, failed for good,
// or let go of (release) while they were still loading and are ready now. They cost a few hundred bytes each, which a thousand-poster
// page scrolled for hours adds up to. Under g_m.
bool sweep_entries() {  // true while released entries are still on their way
    const bool full = g_frame % 600 == 0;
    bool waiting = false;
    for (auto it = g_entries.begin(); it != g_entries.end();) {
        const std::shared_ptr<Entry>& e = it->second;
        bool drop = false;
        if (e->released && e->state == READY && !e->pending && !e->in_upload_list) {
            retire(e->img.tex, 180);
            g_used -= e->bytes;
            drop = true;
        } else if (e->released && e->state == FAILED) {
            drop = true;
        } else if (full && e->state == QUEUED && g_frame > e->last_used + 600) {
            drop = true;
        } else if (full && e->state == FAILED && g_frame > e->last_used + 3600) {
            drop = true;
        }
        if (drop) {
            it = g_entries.erase(it);
        } else {
            waiting = waiting || e->released;
            ++it;
        }
    }
    return waiting;
}

std::string make_key(const std::string& url, int w, int h, int flags) {
    return url + "|" + std::to_string(w) + "x" + std::to_string(h) + "|" + std::to_string(flags);
}

}  // namespace

void init(size_t budget_bytes) { g_budget = budget_bytes; }

void shutdown() { clear(); }

void begin_frame() {
    {
        static bool was_offline = false;
        const bool offline = http::offline();
        if (was_offline && !offline) {  // back: a site that seemed silent may only have been out of reach
            std::lock_guard<std::mutex> lk(g_quiet_m);
            g_quiet.clear();
        }
        was_offline = offline;
    }
#if defined(__WIIU__) && defined(SDL_WIIU_UPLOAD_FAILURES)
    {   // (tools/patches/sdl2/0009: whether this ever happens on a console is not known yet)
        static bool told = false;
        if (!told && SDL_WiiUGetUploadFailures() > 0) {
            told = true;
            log_message(LOG_WARNING, "Images", "The copy engine didn't finish a texture: the processor copies them from here on");
        }
    }
#endif
    struct Todo { std::shared_ptr<Entry> e; SDL_Surface* s; bool final; };   // final: the picture itself, not a preview
    std::vector<Todo> todo;
    {
        std::lock_guard<std::mutex> lk(g_m);
        g_frame++;
        g_frame_now.store((uint32_t)g_frame);
        bury();
        // Upload budget: a few textures per frame keeps frame times flat.
        size_t budget_px = 700 * 1000;
        size_t used_px = 0;
        auto it = g_ready_to_upload.begin();
        while (it != g_ready_to_upload.end() && (todo.empty() || used_px < budget_px)) {
            SDL_Surface* s = (*it)->pending;
            used_px += s ? (size_t)s->w * s->h : 0;
            (*it)->in_upload_list = false;
            todo.push_back({*it, s, (*it)->final});
            (*it)->pending = nullptr;
            it = g_ready_to_upload.erase(it);
        }
    }
    for (auto& t : todo) upload(*t.e, t.s, t.final);
    std::lock_guard<std::mutex> lk(g_m);
    evict_if_needed();
    if (g_released || g_frame % 600 == 0) {
        g_released = sweep_entries();
    }
}

const Image* get(const std::string& url, int max_w, int max_h, int flags) {
    if (url.empty()) return nullptr;
    std::string key = make_key(url, max_w, max_h, flags);
    std::lock_guard<std::mutex> lk(g_m);
    auto it = g_entries.find(key);
    if (it == g_entries.end() && (max_w || max_h)) {
        // Images inserted with put() (e.g. embedded cover art) have no size key.
        auto put_it = g_entries.find(make_key(url, 0, 0, flags));
        if (put_it != g_entries.end() && put_it->second->state == READY) it = put_it;
    }
    std::shared_ptr<Entry> e;
    if (it == g_entries.end()) {
        e = std::make_shared<Entry>();
        e->url = url;
        e->max_w = max_w;
        e->max_h = max_h;
        e->flags = flags;
        e->last_used = g_frame;
        e->seen.store((uint32_t)g_frame);
        e->state = LOADING;   // queued below: the next frame's get() must not queue it again (every picture was fetched twice)
        g_entries[key] = e;
        load_job(e);
        return &e->img;
    }
    e = it->second;
    e->last_used = g_frame;
    e->seen.store((uint32_t)g_frame);
    e->released = false;   // wanted again
    if (e->state == QUEUED) {
        e->state = LOADING;  // re-queue after being skipped
        load_job(e);
    } else if (e->state == FAILED && util::now_seconds() - e->failed_at > RETRY_SECONDS) {
        e->state = LOADING;
        e->img.failed = false;
        load_job(e);
    }
    return &e->img;
}

bool focus_of(const std::string& url, focus::Focus& out) {
    std::lock_guard<std::mutex> lk(g_m);
    auto it = g_focus.find(url);
    if (it == g_focus.end()) return false;
    out = it->second;
    return true;
}

const Image* best_loaded(const std::string& url) {
    if (url.empty()) return nullptr;
    const std::string prefix = url + "|";
    std::lock_guard<std::mutex> lk(g_m);
    const Image* best = nullptr;
    for (auto& [k, e] : g_entries) {
        if (k.compare(0, prefix.size(), prefix) != 0 || (e->flags & BLUR) || !e->img.ready || !e->img.tex) continue;
        e->last_used = g_frame;
        if (!best || (long long)e->img.w * e->img.h > (long long)best->w * best->h) best = &e->img;
    }
    return best;
}

float fade(const Image* img, float duration) {
    if (!img || !img->ready) return 0;
    return std::clamp((float)((util::now_seconds() - img->ready_time) / duration), 0.0f, 1.0f);
}

void put(const std::string& key, SDL_Surface* surface, int flags) {
    surface = to_rgba(surface);
    if (!surface) return;
    if (flags & BLUR) {
        int w = 64, h = std::max(1, (int)std::lround(64.0 * surface->h / surface->w));
        surface = scale_to(surface, w, h);
        box_blur(surface, 3, 2);
    }
    auto e = std::make_shared<Entry>();
    e->url = key;
    e->flags = flags;
    e->last_used = g_frame;
    e->pending = surface;
    std::lock_guard<std::mutex> lk(g_m);
    std::string k = make_key(key, 0, 0, flags);
    auto it = g_entries.find(k);
    if (it != g_entries.end() && it->second->img.tex) {
        retire(it->second->img.tex);
        g_used -= it->second->bytes;
    }
    g_entries[k] = e;
    e->pending = nullptr;
    upload(*e, surface, true);
}

void clear() {
    std::lock_guard<std::mutex> lk(g_m);
    for (const Dead& d : g_dead) SDL_DestroyTexture(d.tex);
    g_dead.clear();
    for (auto& [k, e] : g_entries) {
        if (e->img.tex) SDL_DestroyTexture(e->img.tex);
        if (e->pending) SDL_FreeSurface(e->pending);
        e->pending = nullptr;
        e->img.tex = nullptr;
    }
    g_entries.clear();
    g_focus.clear();
    g_ready_to_upload.clear();
    g_used = 0;
}

size_t bytes_used() { return g_used; }

bool has(const std::string& key, int flags) {
    std::lock_guard<std::mutex> lk(g_m);
    auto it = g_entries.find(make_key(key, 0, 0, flags));
    return it != g_entries.end() && it->second->state == READY && it->second->img.tex;
}

void release(const std::string& url, int min_width) {
    std::lock_guard<std::mutex> lk(g_m);
    for (auto it = g_entries.begin(); it != g_entries.end();) {
        const std::shared_ptr<Entry>& e = it->second;
        if (e->url != url || (e->flags & NO_EVICT) || (e->max_w > 0 && e->max_w < min_width)) {
            ++it;
        } else if (e->state == READY && !e->pending && !e->in_upload_list) {
            retire(e->img.tex, 180);  // a few seconds: nothing is waiting on it
            g_used -= e->bytes;
            it = g_entries.erase(it);
        } else {
            e->released = true;  // still on its way: dropped by sweep_entries() when it arrives
            g_released = true;
            ++it;
        }
    }
    if (min_width <= 0) g_focus.erase(url);
}

}  // namespace images
