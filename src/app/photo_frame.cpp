#include "app/photo_frame.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "app/personal.hpp"
#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "gfx/anim.hpp"
#include "gfx/gfx.hpp"
#include "gfx/images.hpp"
#include "gfx/photo_motion.hpp"
#include "gfx/text.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"
#include "player/player.hpp"
#include "screens/surprise.hpp"
#include "ui/ui.hpp"

namespace photo_frame {

namespace {

using gfx::Color;
using ui::Rect;
using namespace screens::media;

constexpr float CROSSFADE = 1.8f;

struct Slide {
    std::string path;
    float age = 0;  // seconds on screen
    photo_motion::Plan plan;
    bool planned = false;
    float last_scale = 1, last_dx = 0, last_dy = 0;
};

// What the frame has to do with the card: nothing, once it is under way. A set of RING pictures is picked (the card walked once) and
// loaded one at a time, each while the one before it is on the screen and never at the moment of a change; after that the same
// pictures go round for as long as the screensaver is up, all in memory, with no card, no decoding and no new textures at all: only
// the drawing of ones that are there. One of them is swapped for a new one every REFRESH seconds so it does not stay the same for
// ever. (Three times the whole console stopped within seconds of a change of picture, in the second or so when the next one was being
// read from the card and drawn for the first time; the card read, the decoding and the creation of textures were all done at that
// moment, each time.)
constexpr size_t RING = 12;
constexpr double LOAD_AFTER = 4.0;     // seconds into a picture before the next is asked for
constexpr double REFRESH = 420.0;      // seconds between swapping one picture of the ring for a new one
constexpr double LIST_SECONDS = 12.0;  // the most the walking takes

struct State {
    bool on = false;
    Slide cur, prev;
    std::vector<std::string> ring;     // the pictures that go round
    size_t at = 0;                     // the one on the screen
    size_t prev_slot = 0;              // where the one that left was
    bool asking = false;               // a pick is on its way
    bool none = false;                 // looked, found nothing
    double retry_at = 0;               // when to look again after finding nothing
    double next_refresh = 0;
    float clock_t = 0;
    uint64_t epoch = 1;
    int shown = 0;
};
State st;

std::string photos_folder() { return util::join_path(platform::media_root(), "Photos"); }

// Walks the card for `count` pictures not in `avoid`; the answer comes back to `done` on the main thread (empty: nothing found).
void pick_pictures(size_t count, std::vector<std::string> avoid, std::function<void(std::vector<std::string>)> done) {
    SurpriseOptions o;
    const bool card = source() == FROM_CARD;
    o.roots.push_back(photos_folder());
    if (card || true) o.roots.push_back(platform::media_root());  // a folder without Photos: what is in the CoffeeFlix folder
    if (card) {
        platform::Volume vols[8];
        const int n = platform::volumes(vols, 8);
        for (int i = 0; i < n; i++)
            if (vols[i].path != platform::media_root()) o.roots.push_back(vols[i].path);
    }
    o.skip_top = default_skip_top();
    o.scope = SURPRISE_PHOTOS;
    o.seconds = 2.5;
    o.seed = (uint64_t)(util::now_seconds() * 1e6) ^ (st.epoch * 0x9E3779B97F4A7C15ull);
    o.avoid = std::move(avoid);
    const uint64_t epoch = st.epoch;
    tasks::submit(tasks::API, [o, epoch, count, done]() mutable {
        std::vector<std::string> found;
        const double began = util::now_seconds();
        int repeats = 0;
        while (found.size() < count && util::now_seconds() - began < LIST_SECONDS && repeats < 3) {
            const Surprise p = pick_surprise(o);
            if (!p.ok) break;   // nothing (more) to be found
            if (std::find(found.begin(), found.end(), p.path) != found.end()) {   // all there is, with few pictures
                repeats++;
                continue;
            }
            found.push_back(p.path);
            o.avoid.push_back(p.path);
            o.seed = o.seed * 6364136223846793005ull + 1442695040888963407ull;
        }
        return [found, epoch, done] {
            if (epoch != st.epoch) return;  // from before the frame was last stopped
            done(found);
        };
    });
}

void ask_ring() {
    if (st.asking) return;
    st.asking = true;
    pick_pictures(RING, {}, [](std::vector<std::string> found) {
        st.asking = false;
        if (found.empty()) {
            st.none = true;
            st.retry_at = util::now_seconds() + 60;
            return;
        }
        st.none = false;
        st.ring = std::move(found);
        st.at = 0;
        st.next_refresh = util::now_seconds() + REFRESH;
    });
}

// One picture of the ring swapped for another (the one that has just gone off the screen).
void refresh_slot(size_t slot) {
    if (st.asking || slot >= st.ring.size()) return;
    st.asking = true;
    const std::string old = st.ring[slot];
    pick_pictures(1, st.ring, [slot, old](std::vector<std::string> found) {
        st.asking = false;
        st.next_refresh = util::now_seconds() + REFRESH;
        if (found.empty() || slot >= st.ring.size() || st.ring[slot] != old || old == st.cur.path || old == st.prev.path) return;
        images::release(old);
        st.ring[slot] = found[0];
    });
}

// The size a picture is decoded to: the UI's own (a 1080p TV is shown the 720p layout enlarged). The software renderer the
// screenshot tests use draws no full-screen picture of this size, so they ask for a smaller one.
int max_width() {
    static const int w = getenv("COFFEEFLIX_PHOTO_MAX") ? atoi(getenv("COFFEEFLIX_PHOTO_MAX")) : 1280;
    return w;
}
const images::Image* load(const std::string& path) { return images::get(path, max_width(), max_width() * 9 / 16, images::FOCUS); }

// A picture, laid in the blur of itself, at `alpha`. Its move is planned once, from where the people in it are, and goes on
// along the same line while it fades out.
void draw_photo(Slide& slide, float duration, float alpha, bool still) {
    const std::string& path = slide.path;
    const images::Image* blur = images::get(path, 0, 0, images::BLUR);
    const images::Image* img = load(path);
    if (!img || !img->ready) return;
    const float aspect = (float)img->w / img->h;
    if (!slide.planned) {
        focus::Focus f;
        images::focus_of(path, f);
        slide.plan = photo_motion::soften(photo_motion::plan(f, aspect, ui::W / ui::H, util::hash64(path), still), 0.6f);
        slide.planned = true;
    }
    const float dw = aspect >= ui::W / ui::H ? ui::W : ui::H * aspect, dh = aspect >= ui::W / ui::H ? ui::W / aspect : ui::H;
    photo_motion::View v = photo_motion::at(slide.plan, slide.age / std::max(1.0f, duration + CROSSFADE));
    v = photo_motion::clamp(v, aspect, ui::W / ui::H);
    const photo_motion::Transform t = photo_motion::transform(v, dw, dh);
    if (blur && blur->ready) {
        // The blur shows only where the picture does not (the bars at its sides or top and bottom): it is drawn there alone, not under the
        // whole picture too (a full screen of pixels written for nothing, sixty times a second for hours).
        const float z = 1.3f;
        const Rect all(-ui::W * (z - 1) * 0.5f, -ui::H * (z - 1) * 0.5f, ui::W * z, ui::H * z);
        const Color tint(255, 255, 255, (uint8_t)(150 * alpha));
        const float pw = dw * t.scale, ph = dh * t.scale;
        const float px = (ui::W - pw) * 0.5f + t.dx, py = (ui::H - ph) * 0.5f + t.dy;
        const float over = 2;   // under the picture's edge, so no hairline shows between
        Rect bars[4];
        int n = 0;
        if (px + over > 0) bars[n++] = Rect(0, 0, px + over, ui::H);
        if (px + pw - over < ui::W) bars[n++] = Rect(px + pw - over, 0, ui::W - (px + pw - over), ui::H);
        const float x0 = std::max(0.0f, px + over), x1 = std::min((float)ui::W, px + pw - over);
        if (x1 > x0) {
            if (py + over > 0) bars[n++] = Rect(x0, 0, x1 - x0, py + over);
            if (py + ph - over < ui::H) bars[n++] = Rect(x0, py + ph - over, x1 - x0, ui::H - (py + ph - over));
        }
        for (int i = 0; i < n; i++) {
            gfx::push_clip(bars[i]);
            gfx::image_cover(blur->tex, blur->w, blur->h, all, 0, tint);
            gfx::pop_clip();
        }
    }
    gfx::push_alpha(alpha);
    gfx::push_transform(t.scale, ui::W * 0.5f, ui::H * 0.5f, t.dx, t.dy);
    gfx::image_contain(img->tex, img->w, img->h, Rect(0, 0, ui::W, ui::H), Color(255, 255, 255, 255), 0);
    gfx::pop_transform();
    gfx::pop_alpha();
}

}  // namespace

bool wanted() { return store::get_int("screensaver_style", 0) == 1; }
void set_wanted(bool on) { store::set_int("screensaver_style", on ? 1 : 0); }
Source source() { return store::get_int("frame_source", 0) == 1 ? FROM_CARD : FROM_PHOTOS_FOLDER; }
void set_source(Source s) { store::set_int("frame_source", s == FROM_CARD ? 1 : 0); }
int seconds_per_photo() { return (int)std::clamp<int64_t>(store::get_int("frame_seconds", 12), 5, 60); }
void set_seconds_per_photo(int s) { store::set_int("frame_seconds", std::clamp(s, 5, 60)); }
bool show_clock() { return store::get_bool("frame_clock", true); }
void set_show_clock(bool on) { store::set_bool("frame_clock", on); }

Drift drift_for(const std::string& path, float t, float duration, bool still) {
    // A picture with nothing known about it: a slow drift of its own, in or out a little with a little shift.
    const float sa = 16.0f / 9;
    const photo_motion::Plan plan = photo_motion::plan(focus::Focus(), sa, sa, util::hash64(path), still);
    const photo_motion::View v = photo_motion::at(plan, t / std::max(1.0f, duration + CROSSFADE));
    const photo_motion::Transform tr_ = photo_motion::transform(v, 1.0f, 1.0f);
    return {tr_.scale, tr_.dx, tr_.dy};
}

void begin() {
    st.on = true;
    st.epoch++;
    st.cur = Slide();
    st.prev = Slide();
    st.ring.clear();
    st.at = 0;
    st.asking = false;
    st.none = false;
    st.retry_at = 0;
    st.clock_t = 0;
    st.shown = 0;
}

void end() {
    for (const std::string& p : st.ring) images::release(p);
    st.ring.clear();
    st.on = false;
    st.epoch++;
    st.asking = false;
    st.cur = Slide();
    st.prev = Slide();
}

bool needs_fast_frames() { return st.on && (st.ring.empty() || st.cur.path.empty() || !st.prev.path.empty()); }

bool draw(float seconds, float dt) {
    (void)seconds;
    if (!st.on) return false;
    const bool still = personal::reduce_motion();
    const float duration = (float)seconds_per_photo();
    const double now = util::now_seconds();

    if (st.ring.empty()) {
        if (!st.asking && (!st.none || now >= st.retry_at)) ask_ring();
        return !st.none;  // still looking (the dark shows); nothing found: the clock instead
    }
    if (st.at >= st.ring.size()) st.at = 0;
    if (st.cur.path.empty()) {  // the first picture: shown when it has loaded
        const std::string& first = st.ring[st.at];
        const images::Image* img = load(first);
        images::get(first, 0, 0, images::BLUR);
        if (img && img->failed) {
            st.ring.erase(st.ring.begin() + st.at);
            return true;
        }
        if (!img || !img->ready) return true;
        st.cur.path = first;
        st.cur.age = 0;
        st.shown++;
        log_message(LOG_DEBUG, "PhotoFrame", "Picture %d: %s (%dx%d shown); pictures held %zu KB", st.shown, util::file_name(first).c_str(),
                    img->w, img->h, images::bytes_used() / 1024);
    }

    st.cur.age += dt;
    if (!st.prev.path.empty()) {
        st.prev.age += dt;
        if (st.prev.age > CROSSFADE + 0.1f) st.prev = Slide();   // its pictures stay in the ring
    }
    // The next of the ring: asked for a few seconds into this one (never at the change), shown when the time is up and it is there.
    if (st.ring.size() > 1) {
        const size_t n = (st.at + 1) % st.ring.size();
        const std::string next = st.ring[n];
        if (st.cur.age >= LOAD_AFTER || (st.cur.age >= duration)) {
            const images::Image* img = load(next);
            images::get(next, 0, 0, images::BLUR);
            if (img && img->failed) {  // a picture that would not load: out of the ring
                st.ring.erase(st.ring.begin() + n);
                if (n < st.at) st.at--;
            } else if (st.cur.age >= duration && img && img->ready) {
                st.prev = st.cur;
                st.prev_slot = st.at;
                st.cur.path = next;
                st.cur.age = 0;
                st.at = n;
                st.shown++;
                // The first round of the ring and then now and then: a line each time would be a write to the card at the very moment of the change.
                if (st.shown <= (int)RING || st.shown % 25 == 0)
                    log_message(LOG_DEBUG, "PhotoFrame", "Picture %d: %s (%dx%d shown); pictures held %zu KB", st.shown,
                                util::file_name(next).c_str(), img->w, img->h, images::bytes_used() / 1024);
            }
        }
        // Every so often one of the ring is swapped for a new one, a while after a change.
        if (now >= st.next_refresh && st.cur.age > 6.0f && st.prev.path.empty() && st.ring.size() >= RING) refresh_slot(st.prev_slot);
    }

    const float fade_in = std::min(1.0f, st.cur.age / CROSSFADE);
    const float in = fade_in * fade_in * (3 - 2 * fade_in);
    if (!st.prev.path.empty()) draw_photo(st.prev, duration, 1.0f, still);
    draw_photo(st.cur, duration, st.prev.path.empty() ? 1.0f : in, still);
    // A veil at the bottom so the time reads over any picture.
    gfx::fill_rect_vgrad(Rect(0, ui::H - 220, ui::W, 220), Color(0, 0, 0, 0), Color(0, 0, 0, 150));
    st.clock_t += dt;

    const ui::Theme& t = ui::theme();
    if (show_clock()) {
        // Moved a few pixels now and then (slowly), so nothing sits in one place.
        const float ox = std::sin(st.clock_t * 0.05f) * 14, oy = std::sin(st.clock_t * 0.037f + 1.0f) * 8;
        const std::string clock = util::clock_hhmm();
        text::Font big = text::font(text::BOLD, 84);
        text::draw(big, 72 + ox, ui::H - 150 + oy, clock, Color(255, 255, 255, 235));
        std::tm lt;
        util::local_tm(&lt);
        static const char* WEEKDAYS[] = {N_("Sunday"), N_("Monday"), N_("Tuesday"), N_("Wednesday"), N_("Thursday"), N_("Friday"), N_("Saturday")};
        std::string date = tr("{weekday}, {month} {day}");
        date = util::replace_all(date, "{weekday}", tr(WEEKDAYS[lt.tm_wday]));
        date = util::replace_all(date, "{month}", i18n::month_name(lt.tm_mon));
        date = util::replace_all(date, "{day}", std::to_string(lt.tm_mday));
        text::draw(ui::font::title, 76 + ox, ui::H - 150 + oy + text::line_height(big) + 2, date, Color(255, 255, 255, 190));
    }
    // What is playing, small, at the other corner.
    if (player::active() && !player::has_video()) {
        std::string line = player::source().title;
        std::string sub = player::stream_title();
        if (sub.empty()) sub = player::source().subtitle;
        if (!sub.empty()) line += "  \xC2\xB7  " + sub;
        text::icon(ic::MUSIC, 26, ui::W - 92, ui::H - 60, Color(255, 255, 255, 200));
        text::draw_fit(ui::font::body, ui::W - 130, ui::H - 74, 520, line, Color(255, 255, 255, 210), text::RIGHT);
    }
    (void)t;
    return true;
}

}  // namespace photo_frame
