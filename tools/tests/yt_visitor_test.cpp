// Starting a YouTube video against a pretend YouTube (tools/tests/yt_visitor.py) that cuts some visitors' files short.
// Arguments: how many videos, and "refused" to say the last address was refused. Prints one line per video.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/http.hpp"
#include "core/store.hpp"
#include "platform/platform.hpp"
#include "player/player.hpp"
#include "services/youtube.hpp"

int main(int argc, char** argv) {
    platform::init();
    store::load(platform::data_dir() + "/yt-visitor-test.json");
    store::set_str("yt_visitor", getenv("VISITOR") ? getenv("VISITOR") : "page-bad");  // what a console that met the experiment has kept
    store::set_bool("yt_sponsorblock", false);
    http::init("", nullptr);
    for (int i = 0; i < atoi(argv[1]); i++) {
        player::Source src;
        std::string error;
        src.link_refused = argc > 2 && !strcmp(argv[2], "refused");
        const bool ok = youtube::resolve(getenv("VIDEO") ? getenv("VIDEO") : "abcdefghijk",  // VIDEO, VISITOR: by hand, against the real one
                                          720, src, error);
        std::printf("%d %s %s\n", ok, src.url.c_str(), error.c_str());
    }
    return 0;
}
