// A page with more different characters than the glyph atlas holds: the atlas is emptied once a frame at most, the line is as long as
// it should be, and the characters that were left out are drawn again as soon as there is room.
//   SDL_VIDEODRIVER=dummy build-desktop/glyph-atlas-test     (from the root: it reads content/)
#include <SDL2/SDL.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "gfx/gfx.hpp"
#include "gfx/text.hpp"
#include "platform/platform.hpp"

static int g_failed = 0;
static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failed++;
}

static std::string letters() {
    std::string s;
    for (char c = '!'; c <= '~'; c++) s += c;
    return s;
}

// Pixels of a line of text that are not the background, drawn alone at the top left.
static int ink(SDL_Renderer* r, text::Font font, const std::string& s) {
    SDL_RenderFlush(r);
    gfx::fill_rect(gfx::Rect(0, 0, 1280, 60), gfx::BLACK);
    text::draw(font, 0, 0, s, gfx::WHITE);
    gfx::flush();
    std::vector<uint32_t> px(1280 * 60);
    const SDL_Rect area{0, 0, 1280, 60};
    SDL_RenderReadPixels(r, &area, SDL_PIXELFORMAT_RGBA32, px.data(), 1280 * 4);
    int n = 0;
    for (uint32_t p : px) n += (p & 0xff) > 128;  // red
    return n;
}

int main() {
    platform::init();
    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window* w = SDL_CreateWindow("t", 0, 0, 1280, 720, SDL_WINDOW_HIDDEN);
    SDL_Renderer* r = SDL_CreateRenderer(w, -1, SDL_RENDERER_SOFTWARE | SDL_RENDERER_TARGETTEXTURE);
    if (!r) return 3;
    gfx::init(r);
    if (!text::init("content")) return 3;
    const std::string all = letters();

    const text::Font plain{text::REGULAR, 20};
    gfx::begin_frame(gfx::BLACK);
    const int full_ink = ink(r, plain, all);
    const float full_width = text::measure(plain, all);
    gfx::end_frame();
    text::take_work();
    check(full_ink > 500, "a line is drawn");

    // 94 characters in twenty sizes and two weights: several atlases full.
    int most = 0, made = 0;
    double slowest = 0;
    for (int f = 0; f < 8; f++) {
        const auto t = std::chrono::steady_clock::now();
        const int before = gfx::atlas_generation();
        gfx::begin_frame(gfx::BLACK);
        for (int size = 30; size < 70; size += 2)
            for (text::Weight weight : {text::REGULAR, text::BOLD}) text::draw(text::Font{weight, (float)size}, 0, 100, all, gfx::WHITE);
        if (f == 7) check(text::measure(plain, all) == full_width, "a line's length doesn't depend on there being room for its characters");
        gfx::end_frame();
        most = std::max(most, gfx::atlas_generation() - before);
        made = text::take_work().glyphs;
        slowest = std::max(slowest, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
    }
    std::printf("emptied %d times a frame at most, %d characters made in the last one, slowest frame %.1f ms\n", most, made, slowest);
    check(most == 1, "the atlas is emptied once a frame at most");

    // The page is left: within a frame everything is there again.
    int now_ink = 0;
    for (int f = 0; f < 2; f++) {
        gfx::begin_frame(gfx::BLACK);
        now_ink = ink(r, plain, all);
        gfx::end_frame();
        text::take_work();
    }
    check(now_ink == full_ink, "what had no room is drawn in the next frames");
    return g_failed ? 1 : 0;
}
