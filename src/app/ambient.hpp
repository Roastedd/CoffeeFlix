// The startup animation and the idle screensaver: full-screen layers drawn
// over the app that swallow input while they are up.
#pragma once

namespace ambient {

// Call at the start of the frame (after ui::begin_frame): eats input while the
// intro or screensaver is showing. `video_foreground` is true while a video
// plays full screen, which never starts the screensaver.
void begin(bool video_foreground);
// Call at the end of the frame to draw whichever layer is up.
void draw();

bool intro_running();
// A screen that must not be covered (the stability lab) calls this every frame: no screensaver for the next second.
void hold_off();
// The screensaver is fully up: it is opaque over everything, so nothing under it needs drawing, and (photo frame) the picture can move at
// 30 frames a second.
bool covering();
// How long the screensaver wants between two drawn frames, in milliseconds (0: every frame).
int frame_gap_ms();
// Brings the screensaver up now (the photo frame), whatever the time idle; any button puts it away.
void show_now();

}  // namespace ambient
