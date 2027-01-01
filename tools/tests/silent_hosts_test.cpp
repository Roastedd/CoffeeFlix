// The two picture workers and sites that take a connection and say nothing: the pictures of the other sites arrive all the same, one
// that was scrolled away doesn't hold a worker, a site that stays silent is left alone, and a picture that runs out of memory fails
// instead of loading for ever. The caller (tools/tests/silent_hosts.py) runs the servers and counts what they were asked.
//   silent-hosts-test <wanted|scrolled|quiet|connect> <silent base url> <good base url>
//   silent-hosts-test memory <a big file>
#include <SDL2/SDL.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "core/http.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "gfx/gfx.hpp"
#include "gfx/images.hpp"
#include "platform/platform.hpp"

static std::atomic<size_t> g_no_more_than{~(size_t)0};  // an allocation over this fails, as on a console short of memory

void* operator new(size_t n) {
    void* p = n > g_no_more_than.load() ? nullptr : std::malloc(n ? n : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

using Clock = std::chrono::steady_clock;
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

static void frame() {
    images::begin_frame();
    tasks::pump();
}
static void nap() { std::this_thread::sleep_for(std::chrono::milliseconds(16)); }

static int check(bool ok, const char* what, double seconds) {
    std::printf("%s %s (%.1f s)\n", ok ? "PASS" : "FAIL", what, seconds);
    std::fflush(stdout);
    std::_Exit(ok ? 0 : 1);  // (a worker may still be in a request)
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string mode = argv[1], silent = argv[2], good = argc > 3 ? argv[3] : "";
    platform::init();
    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window* w = SDL_CreateWindow("t", 0, 0, 640, 360, SDL_WINDOW_HIDDEN);
    SDL_Renderer* r = SDL_CreateRenderer(w, -1, SDL_RENDERER_SOFTWARE);
    if (!r) return 3;
    gfx::init(r);
    http::init("", nullptr);
    http::set_verify_tls(false);
    store::load(platform::data_dir() + "/silent-hosts.json");
    tasks::init();
    images::init(64u << 20);
    const auto began = Clock::now();

    if (mode == "memory") {
        g_no_more_than = 4u << 20;
        for (; since(began) < 10; nap()) {
            frame();
            const images::Image* img = images::get(silent, 200, 0);
            if (img->failed) check(true, "a picture that runs out of memory fails", since(began));
        }
        check(false, "a picture that runs out of memory fails", since(began));
    }

    // Both workers go into the silent site first (the newest request goes first, so the good one is asked for a moment later).
    const std::string held[2] = {silent + "/a.jpg", silent + "/b.jpg"};
    for (; since(began) < 0.5; nap()) {
        frame();
        for (const std::string& u : held) images::get(u, 200, 0);
    }
    if (mode == "wanted" || mode == "scrolled" || mode == "connect") {
        const bool looking = mode != "scrolled";
        const double limit = mode == "wanted" ? 7.5 : mode == "connect" ? 14 : 5;
        for (; since(began) < 25; nap()) {
            frame();
            if (looking)
                for (const std::string& u : held) images::get(u, 200, 0);
            if (images::get(good + "/p0.jpg", 200, 0)->ready) break;
        }
        const double took = since(began);
        if (mode == "scrolled") {  // looked at again: on its way, and not shown as failed
            frame();
            const bool failed = images::get(held[0], 200, 0)->failed;
            check(took < limit && !failed, "a card that was scrolled away doesn't hold a worker, nor counts as failed", took);
        }
        check(took < limit, mode == "wanted" ? "a silent site holds the others up for a few seconds" : "nor does one that never gets connected", took);
    }
    if (mode == "quiet") {
        // Twelve more cards of the silent site, among good ones: after the first two the rest fail at once.
        const auto t = Clock::now();
        int ready = 0, failed = 0;
        for (; since(t) < 40; nap()) {
            frame();
            for (const std::string& u : held) images::get(u, 200, 0);
            ready = failed = 0;
            for (int i = 0; i < 12; i++) {
                failed += images::get(silent + "/more" + std::to_string(i) + ".jpg", 200, 0)->failed;
                ready += images::get(good + "/p" + std::to_string(i) + ".jpg", 200, 0)->ready;
            }
            if (ready == 12 && failed == 12) break;
        }
        check(ready == 12 && failed == 12 && since(t) < 15, "a site that stays silent is left alone", since(t));
    }
    return 2;
}
