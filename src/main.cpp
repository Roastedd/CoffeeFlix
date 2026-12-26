#ifdef __ANDROID__
#include <SDL2/SDL.h>  // renames main to SDL_main, which SDLActivity starts
#endif

#include "app/app.hpp"
#include "platform/platform.hpp"

int main(int argc, char** argv) {
    const int code = app::run(argc, argv);
#ifndef __ANDROID__  // there the activity ends it
    platform::end_process(code);
#endif
    return code;
}
