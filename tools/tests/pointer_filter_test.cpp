// The Wiimote pointer filter: a still hand with a wobbling reading keeps the cursor still, a real move is followed (a few pixels behind,
// then caught up), a press is not moved by the shift it causes, and a lost pointer starts afresh.
//
//   make -f desktop.mk -f tools/tests/pointer_filter.mk pointer-filter-tests
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "core/pointer_filter.hpp"

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL line %d: %s\n", __LINE__, #cond); g_failures++; } } while (0)

static float wobble(int i) { return (float)(((i * 7919) % 11) - 5) * 0.8f; }  // -4 .. +4, never settling

int main() {
    pointer_filter::State s;
    float x = 640, y = 360;
    pointer_filter::step(s, true, false, x, y);
    CHECK(x == 640 && y == 360);  // the first reading is taken as it is

    // A still hand: the reading wobbles by up to 4 px, the cursor never moves.
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 600; i++) {
        float px = 640 + wobble(i), py = 360 + wobble(i + 3);
        pointer_filter::step(s, true, false, px, py);
        lo = std::fmin(lo, px);
        hi = std::fmax(hi, px);
    }
    CHECK(hi - lo < 0.01f);

    // A real move of 300 px to the right in 30 readings: followed, and caught up within the radius when it stops.
    float px = 0, py = 0;
    for (int i = 1; i <= 30; i++) {
        px = 640 + 10.0f * i;
        py = 360;
        pointer_filter::step(s, true, false, px, py);
    }
    CHECK(px > 940 - 14.0f && px < 940.5f);  // about a frame behind a 600 px/s sweep
    for (int i = 0; i < 20; i++) { px = 940; py = 360; pointer_filter::step(s, true, false, px, py); }
    CHECK(std::fabs(px - (940 - pointer_filter::RADIUS)) < 0.5f);  // it rests the radius short: dragged, not jumped

    // Pressing A shifts the reading by 10 px: the cursor stays on what is pressed.
    float before = px;
    float qx = 950, qy = 365;
    pointer_filter::step(s, true, true, qx, qy);
    CHECK(std::fabs(qx - before) < 3.0f);

    // Lost, then found somewhere else: no glide across the screen.
    pointer_filter::step(s, false, false, qx, qy);
    float rx = 100, ry = 100;
    pointer_filter::step(s, true, false, rx, ry);
    CHECK(rx == 100 && ry == 100);

    std::printf(g_failures ? "%d failures\n" : "pointer filter: all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
