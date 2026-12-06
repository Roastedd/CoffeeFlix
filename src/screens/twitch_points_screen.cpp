#include "screens/twitch_points_screen.hpp"

#include <utility>

#include "app/updater.hpp"
#include "core/i18n.hpp"
#include "core/qr.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "logger/logger.hpp"
#include "screens/widgets.hpp"
#include "services/twitch_account.hpp"
#include "services/twitch_api.hpp"

namespace screens {
namespace {
using namespace ui;

class TwitchPointsScreen : public app::Screen {
public:
    explicit TwitchPointsScreen(const std::string& login) : url_(twitch_api::channel_url(login)) {
        if (!url_.empty()) {
            login_ = url_.substr(std::string("https://www.twitch.tv/").size());
            code_ = qr::encode(url_);
        }
    }
    app::Section section() const override { return app::SEC_TWITCH; }

    void frame() override {
        const auto& t = theme();
        const float x = content_x(), w = W - x - 60, left = w - 330;
        const auto g = id("twitch_points");
        text::draw_fit(font::display, x, 55, w, tr("Channel points"), t.text);
        if (url_.empty()) {
            empty_state(Rect(x, 160, w, 380), ic::ERROR, tr("Invalid Twitch channel name."), "");
            back_button(g, x, 610);
            return;
        }
        text::draw(font::body, x + 2, 119, "@" + login_, t.text2);
        text::draw_wrapped(font::title, Rect(x, 180, left, 76), tr("Use Channel Points on Twitch"), t.text, 2);
        text::draw_wrapped(font::body, Rect(x, 274, left, 132),
            tr("Open this channel on Twitch to view your balance, claim bonuses and redeem rewards."), t.text2, 4);
        text::draw_wrapped(font::body, Rect(x, 397, left, 100),
            tr("CoffeeFlix does not currently support earning or spending Channel Points. Signing in or joining chat here does not enable them."),
            t.text2, 4);
        text::draw_wrapped(font::small, Rect(x, 507, left, 55),
            tr("Live watch points are for live broadcasts, not saved videos."), t.text2, 2);

        const Rect panel(x + w - 290, 174, 290, 430);
        gfx::fill_rrect(panel, 20, Color(255, 255, 255, 10));
        text::draw_fit(font::title, panel.cx(), panel.y + 18, panel.w - 28, tr("Open on Twitch"), t.text, text::CENTER);
        qr_code(code_, panel.cx() - 106, panel.y + 68, 212);
        text::draw_fit(font::small, panel.cx(), panel.y + 294, panel.w - 24, "twitch.tv/" + login_, t.text, text::CENTER);
        text::draw_wrapped(font::small, Rect(panel.x + 18, panel.y + 331, panel.w - 36, 78),
            tr("Scan with your phone and use the same Twitch account."), t.text2, 3, text::CENTER);

        back_button(g, x, 636);
    }
private:
    void back_button(Id group, float x, float y) {
        if (button(id(group, "back"), Rect(x, y, measure_button(tr("Back"), ic::ARROW_BACK), 46),
                   tr("Back"), ic::ARROW_BACK, BTN_NORMAL, group, F_DEFAULT)) app::pop();
        hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
    }
    std::string login_, url_;
    qr::Code code_;
};
}  // namespace

std::unique_ptr<app::Screen> make_twitch_points(const std::string& login) {
    return std::make_unique<TwitchPointsScreen>(login);
}
}  // namespace screens
