#pragma once
// What is held when the system keyboard goes away is still held a moment later, and the app, which saw nothing while the keyboard had the
// controllers, took it for a new press: OK chosen with A on the GamePad pressed the search box again, which was still highlighted, and the
// keyboard came straight back up. Whatever was down while somebody else had the controllers counts for nothing until it is let go of.
#include <cmath>
#include <cstdint>

#include "core/input.hpp"

namespace held_guard {

constexpr float STICK = 0.3f;

struct State {
    uint32_t buttons = 0;
    bool touch = false, left = false, right = false;
};

// Once a frame with what is held. `away`: somebody else has the controllers (`raw` is only noted).
inline void step(State& s, bool away, RawInput& raw) {
    const bool left = std::fabs(raw.lx) > STICK || std::fabs(raw.ly) > STICK, right = std::fabs(raw.rx) > STICK || std::fabs(raw.ry) > STICK;
    if (away) {
        s = State{raw.held, raw.touch, left, right};
        return;
    }
    s.buttons &= raw.held;
    s.touch = s.touch && raw.touch;
    s.left = s.left && left;
    s.right = s.right && right;
    raw.held &= ~s.buttons;
    raw.tapped &= ~s.buttons;
    if (s.touch) raw.touch = false;
    if (s.left) raw.lx = raw.ly = 0;
    if (s.right) raw.rx = raw.ry = 0;
}

// B closes the keyboard when there is nothing (left) for it to delete: the line has been empty for a moment, so that whoever deletes
// letter by letter and presses once too often keeps the keyboard.
struct EmptyLine {
    double since = -1;
    bool b_down = false;
};
inline bool closes(EmptyLine& s, bool empty, bool b, double now) {
    const bool pressed = b && !s.b_down, long_empty = s.since >= 0 && now - s.since >= 0.6;
    s.b_down = b;
    if (!empty) s.since = -1;
    else if (s.since < 0) s.since = now;
    return pressed && empty && long_empty;
}

}  // namespace held_guard
