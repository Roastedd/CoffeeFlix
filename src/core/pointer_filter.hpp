#pragma once
// Steadies a Wiimote's pointer. The sensor bar's reading wobbles by a few pixels even when the hand is still, and pressing A shifts it
// again: a cursor that shakes, and clicks that land on the neighbouring row. The point only follows when the reading has moved further
// than a small radius from it (the Wii U menu's "play radius"), dragged along behind the reading at that distance, and the radius is
// wider while a button is held so a press does not move what it presses.
#include <cmath>

namespace pointer_filter {

constexpr float RADIUS = 5.0f;          // pixels of the 1280x720 layout the reading may wander without the cursor moving
constexpr float RADIUS_PRESSED = 14.0f;  // while A or B is down
constexpr float SMOOTH = 0.6f;           // share of the way to the dragged point covered each reading (1 = none)

struct State {
    bool has = false;
    float x = 0, y = 0;    // the steadied point
    float fx = 0, fy = 0;  // the point the radius drags (before smoothing)
};

// A reading arrives (px, py); returns the steadied point in place. `reading` false: the pointer is lost, the next one starts afresh.
inline void step(State& s, bool reading, bool pressed, float& px, float& py) {
    if (!reading) {
        s.has = false;
        return;
    }
    if (!s.has) {
        s = State{true, px, py, px, py};
        return;
    }
    const float r = pressed ? RADIUS_PRESSED : RADIUS;
    const float dx = px - s.fx, dy = py - s.fy;
    const float d = std::sqrt(dx * dx + dy * dy);
    if (d > r) {
        const float k = (d - r) / d;
        s.fx += dx * k;
        s.fy += dy * k;
    }
    s.x += (s.fx - s.x) * SMOOTH;
    s.y += (s.fy - s.y) * SMOOTH;
    px = s.x;
    py = s.y;
}

}  // namespace pointer_filter
