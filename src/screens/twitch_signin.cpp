// Optional Twitch account access. Password entry stays on Twitch on the user's
// phone/computer; this screen only displays the provider's device authorization.
#include <algorithm>

#include "core/i18n.hpp"
#include "core/qr.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "screens/screens.hpp"
#include "screens/widgets.hpp"
#include "services/twitch_account.hpp"
#include "ui/ui.hpp"

namespace screens {
namespace {
using namespace ui;

class TwitchSignInScreen : public app::Screen {
public:
    explicit TwitchSignInScreen(bool enable_chat) : enable_chat_(enable_chat) {
        if (twitch_account::configured()) request();
    }
    ~TwitchSignInScreen() override {
        if (!done_) twitch_account::cancel_sign_in();
    }
    app::Section section() const override { return app::SEC_TWITCH; }

    void frame() override {
        const Theme& t = theme();
        const float x = content_x(), w = W - x - 60;
        const Id g = id("twitch_signin");
        text::draw(font::display, x, 60, done_ ? tr("You're signed in") : tr("Sign in to Twitch"), t.text);
        text::draw_wrapped(font::body, Rect(x + 2, 123, w, 50), enable_chat_
                           ? tr("Allow CoffeeFlix to read and send chat messages and show the emotes you can use.")
                           : tr("See the channels you follow on Twitch. Your favorites stay on this console."), t.text2, 2);
        const Rect panel(x, 190, w, 370);
        gfx::fill_rrect(panel, 24, Color(255, 255, 255, 12));
        gfx::stroke_rrect(panel, 24, 1, Color(255, 255, 255, 18));

        if (!twitch_account::configured()) {
            empty_state(panel, ic::ACCOUNT_CIRCLE, tr("Twitch sign-in isn't available in this build"),
                        tr("You can still watch streams and save favorites."));
            back_button(g, panel);
            return;
        }
        if (done_) {
            text::icon(ic::CHECK_CIRCLE, 64, panel.cx(), panel.y + 74, t.good);
            text::draw_fit(font::headline, panel.cx(), panel.y + 128, panel.w - 60, twitch_account::name(), t.text,
                           text::CENTER);
            text::draw_wrapped(font::body, Rect(panel.x + 40, panel.y + 190, panel.w - 80, 70),
                               enable_chat_ ? tr("Chat is ready. Return to the stream to join the conversation.")
                                            : tr("Your followed channels are ready. You can sign out from Twitch or Settings."),
                               t.text2, 3, text::CENTER);
            const float bw = measure_button(tr("Continue"), ic::ARROW_FORWARD);
            if (button(id(g, "done"), Rect(panel.cx() - bw / 2, panel.b() - 76, bw, 48), tr("Continue"),
                       ic::ARROW_FORWARD, BTN_PRIMARY, g, F_DEFAULT)) app::pop();
            hint_bar({{"A", tr("Continue")}, {"B", tr("Back")}});
            return;
        }
        if (code_.user_code.empty()) {
            if (error_.empty()) loading_indicator(panel.cx(), panel.cy(), tr("Getting a code\xE2\x80\xA6"));
            else if (empty_state_action(id(g, "retry"), panel, ic::WIFI_OFF, tr("Couldn't start signing in"), error_.c_str()))
                request();
            back_button(g, panel);
            return;
        }

        if (qr_text_ != code_.url) {
            qr_text_ = code_.url;
            qr_ = qr::encode(qr_text_);
        }
        const float side = 220, qx = panel.x + 42, qy = panel.y + 38;
        qr_code(qr_, qx, qy, side);
        text::draw(font::small_bold, qx + side / 2, qy + side + 16, tr("Scan with your phone"), t.text2, text::CENTER);
        const float tx = panel.x + 320, tw = panel.r() - tx - 30;
        text::draw_wrapped(font::body, Rect(tx, panel.y + 35, tw, 62), tr("Or open this address on a phone or computer"),
                           t.text2, 2);
        std::string site = code_.url.substr(0, code_.url.find('?'));
        if (util::starts_with(site, "https://")) site.erase(0, 8);
        if (util::starts_with(site, "www.")) site.erase(0, 4);
        text::draw_fit(font::title, tx, panel.y + 104, tw, site, t.text);
        text::draw(font::body, tx, panel.y + 157, tr("Enter this code"), t.text2);
        text::draw_fit(font::headline, tx, panel.y + 194, tw, code_.user_code, t.accent);
        text::draw_wrapped(font::small, Rect(tx, panel.y + 258, tw, 54),
                           tr("Check that Twitch names CoffeeFlix before you allow access."), t.text3, 2);
        if (error_.empty()) {
            const int left = std::max(0, (int)(expires_ - ui::time()));
            text::draw(font::small, panel.x + 28, panel.b() - 34,
                       util::fmt(tr("Code works for %d:%02d"), left / 60, left % 60), t.text3);
        } else {
            text::draw_fit(font::small_bold, panel.x + 28, panel.b() - 34, panel.w - 56, error_, t.bad);
        }
        const float cw = measure_button(tr("Cancel"), ic::CLOSE), nw = measure_button(tr("New code"), ic::REFRESH);
        if (button(id(g, "cancel"), Rect(panel.r() - cw, panel.b() + 24, cw, 48), tr("Cancel"), ic::CLOSE,
                   BTN_NORMAL, g, error_.empty() ? F_DEFAULT : 0)) { app::pop(); return; }
        if (button(id(g, "new"), Rect(panel.r() - cw - nw - 16, panel.b() + 24, nw, 48), tr("New code"),
                   ic::REFRESH, BTN_PRIMARY, g, error_.empty() ? 0 : F_DEFAULT)) request();
        hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
        if (error_.empty()) poll();
    }

private:
    void back_button(Id g, const Rect& panel) {
        const float bw = measure_button(tr("Back"), ic::ARROW_BACK);
        if (button(id(g, "back"), Rect(panel.r() - bw, panel.b() + 24, bw, 48), tr("Back"), ic::ARROW_BACK,
                   BTN_NORMAL, g, F_DEFAULT)) app::pop();
        hint_bar({{"A", tr("Select")}, {"B", tr("Back")}});
    }

    void request() {
        twitch_account::cancel_sign_in();
        request_.reset();
        poll_.reset();
        code_ = {};
        error_.clear();
        polling_ = false;
        const bool chat = enable_chat_;
        request_.run<twitch_account::Code>([chat] { return twitch_account::request_code(chat); }, [this](twitch_account::Code c) {
            if (!c.ok) { error_ = c.error; return; }
            code_ = std::move(c);
            interval_ = std::max(1, code_.interval);
            expires_ = ui::time() + code_.expires_in;
            next_poll_ = ui::time() + interval_;
            reset_focus();
        });
    }

    void poll() {
        if (polling_ || ui::time() < next_poll_) return;
        if (ui::time() >= expires_) {
            error_ = tr("This code has expired. Choose New code to try again.");
            twitch_account::cancel_sign_in();
            return;
        }
        polling_ = true;
        struct Answer { twitch_account::Poll result; int interval; std::string error; };
        const auto code = code_;
        const int interval = interval_;
        poll_.run<Answer>([code, interval] {
            Answer a{twitch_account::WAITING, interval, ""};
            a.result = twitch_account::poll(code, a.interval, a.error);
            return a;
        }, [this](Answer a) {
            polling_ = false;
            interval_ = std::max(1, a.interval);
            next_poll_ = ui::time() + interval_;
            if (a.result == twitch_account::SIGNED_IN) { done_ = true; reset_focus(); }
            else if (a.result == twitch_account::FAILED) error_ = a.error;
        });
    }

    twitch_account::Code code_;
    qr::Code qr_;
    std::string qr_text_, error_;
    int interval_ = 5;
    double expires_ = 0, next_poll_ = 0;
    bool polling_ = false, done_ = false;
    bool enable_chat_ = false;
    tasks::Scope request_, poll_;
};
}  // namespace

std::unique_ptr<app::Screen> make_twitch_signin(bool enable_chat) { return std::make_unique<TwitchSignInScreen>(enable_chat); }
}  // namespace screens
