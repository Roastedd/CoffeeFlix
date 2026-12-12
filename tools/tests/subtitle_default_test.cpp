// A subtitle track the file marks as "default" is on when the video opens and nothing was chosen before; with no such flag, or with a
// choice of "off" made earlier, it stays off. Fixtures: short MKV files made with the ffmpeg command ($FFMPEG, or "ffmpeg").
//
//   make -f desktop.mk -f tools/tests/subtitle_default.mk subtitle-default-tests
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>

#include "audio/mixer.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "gfx/gfx.hpp"
#include "player/player.hpp"

static void tick() {
    SDL_PumpEvents();
    player::update();
    SDL_Delay(5);
}
static void until(const std::function<bool()>& done, int timeout = 10000) {
    const auto start = SDL_GetTicks();
    while (!done() && SDL_GetTicks() - start < (unsigned)timeout) tick();
    assert(done());
}
static int g_failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c << std::endl; g_failures++; } } while (0)

static std::string make(const std::string& dir, const std::string& name, const std::string& flag) {
    const char* e = std::getenv("FFMPEG");
    const std::string ff = e ? e : "ffmpeg";
    {
        std::ofstream srt(dir + "/s.srt");
        srt << "1\n00:00:00,000 --> 00:00:02,000\nHello\n\n";
    }
    const std::string out = dir + "/" + name;
    const std::string cmd = "'" + ff + "' -nostdin -v error -y -f lavfi -i testsrc=size=320x180:rate=15:duration=3 -f lavfi -i sine=duration=3 -i '" +
                            dir + "/s.srt' -map 0 -map 1 -map 2 -c:v libx264 -pix_fmt yuv420p -c:a aac -c:s srt -disposition:s:0 " + flag + " '" + out + "'";
    assert(std::system(cmd.c_str()) == 0);
    return out;
}

static int open_and_read(const std::string& path, int subtitle_mode) {
    player::Source src;
    src.url = path;
    src.title = "t";
    src.service = "default-test";
    src.id = path;
    src.subtitle_mode = subtitle_mode;
    player::open(src);
    until([] { return player::state() == player::PLAYING; });
    const int track = player::subtitle_track();
    player::close();
    return track;
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const std::string dir = argv[1];
    assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) == 0);
    auto window = SDL_CreateWindow("Default subtitle", 0, 0, 640, 360, SDL_WINDOW_HIDDEN);
    auto renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    gfx::init(renderer);
    store::load(dir + "/store.json");
    tasks::init();
    assert(audio::init());
    player::init();

    const std::string flagged = make(dir, "flagged.mkv", "default");
    const std::string plain = make(dir, "plain.mkv", "0");
    CHECK(open_and_read(flagged, -1) >= 0);   // nothing chosen before: the file's default is on
    CHECK(open_and_read(plain, -1) < 0);      // no flag: off, as before
    CHECK(open_and_read(flagged, 0) < 0);     // "off" chosen earlier wins over the flag
    store::set_bool("subs_default_on", false);
    CHECK(open_and_read(flagged, -1) < 0);    // Settings > "Subtitles on by default" off: not even the flagged one
    store::set_bool("subs_default_on", true);

    std::cout << (g_failures ? "failures\n" : "default subtitle: all passed\n");
    player::shutdown();
    tasks::shutdown();
    audio::shutdown();
    gfx::shutdown();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return g_failures ? 1 : 0;
}
