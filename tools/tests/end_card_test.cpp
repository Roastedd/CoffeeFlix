// The countdown to the next video, in the real app against a pretend YouTube (tools/tests/end_card.py): with a menu or the
// keyboard open over the end card the next video doesn't start, since what is open may belong to the player it would replace;
// once it is closed the countdown runs from its beginning.
#include <SDL.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#include "app/app.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "player/player.hpp"
#include "screens/widgets.hpp"
#include "screens/youtube_common.hpp"

namespace {

enum Step { START, FIRST, MENU, KEYBOARD, COUNTDOWN };
Step g_step = START;
double g_since = 0;
bool g_picked = false;

void next(Step s) {
    g_step = s;
    g_since = util::now_seconds();
}
[[noreturn]] void finish(bool good, const char* what) {
    std::printf("%s %s\n", good ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    std::_Exit(good ? 0 : 1);
}

// Once a frame, before the screen draws.
void step() {
    const double in = util::now_seconds() - g_since;
    const std::string playing = player::source().id;
    switch (g_step) {
        case START: {
            youtube::Video v;
            v.id = "firstvideo1";
            v.title = "The first";
            screens::yt::play(v);
            next(FIRST);
            break;
        }
        case FIRST:
            if (player::state() == player::FAILED) finish(false, player::error().c_str());
            if (in > 25) finish(false, "the first video never ended");
            if (player::state() != player::ENDED) break;
            screens::show_menu("Playback controls", "", {{"An entry", 0, [] { g_picked = true; }}});
            next(MENU);
            break;
        case MENU:
            if (playing != "firstvideo1") finish(false, "the next video started behind the menu");
            if (!screens::menu_active()) finish(false, "the menu went");
            if (in < 11.5) break;
            screens::close_menu();
            screens::prompt_text("Search", "", "What to watch next", [](std::string) {});
            next(KEYBOARD);
            break;
        case KEYBOARD:
            if (playing != "firstvideo1") finish(false, "the next video started behind the keyboard");
            if (!screens::prompt_active()) finish(false, "the keyboard went");
            if (in < 11.5) break;
            {
                SDL_Event esc{};
                esc.type = SDL_KEYDOWN;
                esc.key.keysym.sym = SDLK_ESCAPE;
                esc.key.keysym.scancode = SDL_SCANCODE_ESCAPE;
                SDL_PushEvent(&esc);
            }
            next(COUNTDOWN);
            break;
        case COUNTDOWN:
            if (playing == "secondvideo") finish(in > 8.5 && !g_picked, in > 8.5 ? "the next video waits for the menu and the keyboard, then counts down" : "it didn't count from the beginning");
            if (in > 20) finish(false, "the next video never started");
            break;
    }
    tasks::on_main(step);
}

}  // namespace

int main() {
    tasks::on_main(step);
    return app::run(0, nullptr);
}
