// "Up next" beside a playing video, like the watch page's list of suggestions: what YouTube shows next to this video, to pick
// with the D-pad and play at once. Shares the panel's place with the comments (a chip switches between the two).
#include <algorithm>

#include "audio/mixer.hpp"
#include "core/i18n.hpp"
#include "core/util.hpp"
#include "gfx/images.hpp"
#include "screens/youtube_common.hpp"
#include "ui/ui.hpp"

namespace screens {
namespace yt {

using namespace ui;

namespace {
constexpr float PAD = 16, ROW_H = 106, GAP = 8, THUMB_W = 150, THUMB_H = 84;
}

struct RelatedPanel::Impl {
    std::string video_id;
    youtube::Results res;
    bool loading = false, loaded = false, want_focus = false;
    tasks::Scope scope;

    void load() {
        loading = true;
        loaded = false;
        res = youtube::Results();
        scope.reset();
        const std::string id = video_id;
        scope.run<youtube::Results>([id] { return youtube::related(id); }, [this, id](youtube::Results r) {
            if (id != video_id) return;
            loading = false;
            loaded = true;
            res = std::move(r);
        });
    }

    void row(const youtube::Video& v, const Rect& box, Id iid, Id group, bool first, const std::function<void(const youtube::Video&)>& play,
             bool& clicked, bool& more) {
        const Theme& t = theme();
        const Item it = focusable(iid, box, group, first ? F_DEFAULT : 0);
        if (it.f > 0.01f) {
            gfx::fill_rrect(box, 14, Color(255, 255, 255, (uint8_t)(22 * it.f)));
            gfx::stroke_rrect(box, 14, 2.5f, Color(255, 255, 255, (uint8_t)(200 * it.f)));
        }
        const Rect th(box.x + 10, box.y + 11, THUMB_W, THUMB_H);
        const std::string image = youtube::thumbnail(v);
        const images::Image* img = image.empty() ? nullptr : images::get(image, 300, 0);
        if (img && img->ready) {
            gfx::fill_rrect(th, 10, Color(20, 18, 24, 255));
            gfx::image_cover(img->tex, img->w, img->h, th, 10, Color(255, 255, 255, (uint8_t)(255 * images::fade(img))));
        } else {
            gfx::fill_rrect(th, 10, Color(255, 255, 255, 18));
        }
        if (v.live) {
            gfx::fill_rrect(Rect(th.x + 6, th.y + 6, 44, 20), 5, t.bad);
            text::draw(font::caption, th.x + 28, th.y + 8, tr("LIVE"), gfx::WHITE, text::CENTER);
        } else {
            const std::string d = youtube::duration_label(v);
            if (!d.empty()) {
                const float w = text::measure(font::caption, d) + 12;
                gfx::fill_rrect(Rect(th.r() - w - 5, th.b() - 24, w, 20), 5, Color(0, 0, 0, 190));
                text::draw(font::caption, th.r() - 5 - w * 0.5f, th.b() - 22, d, gfx::WHITE, text::CENTER);
            }
        }
        const float tx = th.r() + 12, tw = box.r() - 10 - tx;
        auto lines = text::wrap(font::small_bold, v.title, tw, 3);
        float y = box.y + 11;
        const float lh = text::line_height(font::small_bold) * 1.08f;
        for (const std::string& l : lines) {
            text::draw(font::small_bold, tx, y, l, gfx::lerp(t.text2, t.text, 0.5f + 0.5f * it.f));
            y += lh;
        }
        std::string sub = v.channel;
        if (!v.views.empty()) sub += (sub.empty() ? "" : " \xC2\xB7 ") + v.views;
        if (!v.published.empty() && lines.size() < 3) sub += (sub.empty() ? "" : " \xC2\xB7 ") + v.published;
        text::draw_fit(font::caption, tx, y + 3, tw, sub, t.text3);
        clicked = it.clicked;
        more = it.focused && input().pressed_(BTN_X);
        if (more) input().eat(BTN_X);
        (void)play;
    }

    void frame(const Rect& r, float alpha, const std::function<void(const youtube::Video&)>& play, const char* switch_label,
               const std::function<void()>& switch_to) {
        const Theme& t = theme();
        if (alpha <= 0.01f) return;
        gfx::push_alpha(alpha);
        gfx::fill_rect_hgrad(Rect(r.x - 60, r.y, 60, r.h), Color(10, 8, 14, 0), Color(10, 8, 14, 200));
        gfx::fill_rect(r, Color(16, 13, 21, 246));
        const Id g = id("yt_related");
        float y = r.y + 32;
        text::draw(font::title, r.x + PAD + 6, y, tr("Up next"), t.text);
        if (switch_label && switch_to) {
            const float w = text::measure(font::small_bold, switch_label) + 56;
            if (chip(id(g, "switch"), Rect(r.r() - PAD - w, y - 6, w, 40), switch_label, false, id(g, "head"), ic::COMMENT)) switch_to();
        }
        y += 56;
        const float top = y, view_h = r.b() - top;
        const Id group = id(g, "list"), sid = id(g, "scroll");
        const size_t n = res.items.size();
        const float content = n * (ROW_H + GAP) + 60;
        float fa = 0, fb = 0;
        bool has_focus = false;
        const Id fid = focused();
        for (size_t i = 0; i < n; i++)
            if (id(group, (int64_t)i) == fid) {
                fa = i * (ROW_H + GAP);
                fb = fa + ROW_H;
                has_focus = true;
            }
        scroll_drag(sid, Rect(r.x, top, r.w, view_h), true, content, view_h);
        const float scroll = scroll_follow(sid, fa, fb, view_h, content, 40, has_focus);
        gfx::push_clip(Rect(r.x, top - 6, r.w, view_h + 6));
        for (size_t i = 0; i < n; i++) {
            const float iy = top + i * (ROW_H + GAP) - scroll;
            const Rect box(r.x + 8, iy, r.w - 16, ROW_H);
            const Id iid = id(group, (int64_t)i);
            if (iy < r.b() + 20 && iy + ROW_H > top - 20) {
                bool clicked = false, more = false;
                row(res.items[i], box, iid, group, i == 0, play, clicked, more);
                if (clicked) {
                    play(res.items[i]);
                    break;
                }
                if (more) {
                    video_menu(res.items[i]);
                    break;
                }
            } else {
                focusable(iid, box, group);
            }
        }
        if (loading) {
            spinner(r.cx(), n == 0 ? top + 80 : top + n * (ROW_H + GAP) - scroll + 30, 18, t.accent, 3);
        } else if (loaded && n == 0) {
            const bool failed = !res.error.empty();
            text::icon(failed ? ic::WIFI_OFF : ic::SMART_DISPLAY, 40, r.cx(), top + 70, t.text3);
            text::draw_wrapped(font::body, Rect(r.x + PAD, top + 104, r.w - PAD * 2, 80), failed ? res.error : std::string(tr("Nothing to suggest for this video")),
                               failed ? t.bad : t.text2, 3, text::CENTER);
            if (failed && button(id(g, "retry"), Rect(r.cx() - 75, top + 190, 150, 44), tr("Retry"), ic::REFRESH, BTN_NORMAL, group, F_DEFAULT)) load();
        }
        gfx::pop_clip();
        if (want_focus && n > 0) {
            want_focus = false;
            set_focus(id(group, (int64_t)0));
        } else if (want_focus && loaded) {
            want_focus = false;
        }
        gfx::pop_alpha();
    }
};

RelatedPanel::RelatedPanel() : p_(new Impl) {}
RelatedPanel::~RelatedPanel() = default;

void RelatedPanel::show(const std::string& video_id) {
    Impl& p = *p_;
    if (video_id != p.video_id || (p.loaded && p.res.items.empty())) {
        p.video_id = video_id;
        p.load();
    }
    p.want_focus = true;
}

void RelatedPanel::frame(const Rect& r, float alpha, const std::function<void(const youtube::Video&)>& play, const char* switch_label,
                         const std::function<void()>& switch_to) {
    p_->frame(r, alpha, play, switch_label, switch_to);
}

void RelatedPanel::warm(const std::string& video_id) {
    tasks::submit(tasks::API, [video_id] {
        youtube::related(video_id);  // into the kept answers
        return std::function<void()>();
    });
}

}  // namespace yt
}  // namespace screens
