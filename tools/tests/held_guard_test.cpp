// What is held as the system keyboard closes is not a press for the app, and B closes it on an empty line (core/held_guard.hpp).
#include <cstdio>

#include "core/held_guard.hpp"
#include "platform/platform.hpp"

namespace platform { bool is_phone() { return false; } }

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failed++;
}
}  // namespace

int main() {
    Input in;
    held_guard::State guard;
    // One frame, as in poll(): while the keyboard has the controllers the app is given nothing.
    auto frame = [&](bool keyboard, uint32_t held, bool touch = false, float ly = 0) {
        RawInput raw;
        raw.held = held; raw.touch = touch; raw.tx = 640; raw.ty = 360; raw.ly = ly;
        held_guard::step(guard, keyboard, raw);
        if (keyboard) raw = RawInput();
        input_update(in, raw, 1 / 60.0f);
    };
    // A press shorter than a frame (a slow moment): it went down and up between two reads.
    {
        Input slow;
        RawInput raw;
        raw.tapped = bit(BTN_A);
        input_update(slow, raw, 0.3f);
        check(slow.pressed_(BTN_A) && slow.rep(BTN_A) && !slow.down(BTN_A) && (slow.released & bit(BTN_A)), "a press between two frames counts, and is over");
        input_update(slow, RawInput(), 0.3f);
        check(!slow.pressed_(BTN_A), "once");
        raw.held = raw.tapped = bit(BTN_B);
        input_update(slow, raw, 0.3f);
        check(slow.pressed_(BTN_B) && slow.down(BTN_B) && !slow.released, "a press that is still down is one press");
        raw.tapped = 0;
        input_update(slow, raw, 0.3f);
        check(!slow.pressed_(BTN_B), "and not another one in the next frame");
    }
    frame(false, bit(BTN_A));
    check(in.pressed_(BTN_A), "A opens the keyboard");
    for (int i = 0; i < 5; i++) frame(true, 0);
    frame(true, bit(BTN_A));  // OK chosen with A
    bool again = false;
    for (int i = 0; i < 8; i++) { frame(false, bit(BTN_A)); again |= in.pressed_(BTN_A); }
    check(!again, "the A that chose OK doesn't press what is under it when the keyboard is gone");
    frame(false, bit(BTN_A) | bit(BTN_DOWN));
    check(in.pressed_(BTN_DOWN) && !in.down(BTN_A), "another button does work meanwhile");
    frame(false, 0);
    frame(false, bit(BTN_A));
    check(in.pressed_(BTN_A), "let go of and pressed again, it counts");
    frame(false, 0);

    frame(true, 0, true);
    bool tapped = false;
    for (int i = 0; i < 4; i++) { frame(false, 0, true); tapped |= in.touching || in.tap; }
    frame(false, 0, false);
    tapped |= in.tap;
    check(!tapped, "nor does the finger on the keyboard's OK");
    frame(false, 0, true); frame(false, 0, false);
    check(in.tap, "the next touch does");

    frame(true, 0, false, -1);
    frame(false, 0, false, -1);
    check(!in.pressed_(BTN_DOWN), "a stick still pushed doesn't move the highlight");
    frame(false, 0); frame(false, 0, false, -1);
    check(in.pressed_(BTN_DOWN), "until it was let go of");

    held_guard::EmptyLine line;
    auto b = [&](bool empty, bool held, double now) { return held_guard::closes(line, empty, held, now); };
    check(!b(false, false, 0) && !b(false, true, 0.1) && !b(true, true, 0.2) && !b(true, true, 1.5), "B held until the last letter is gone doesn't close it");
    check(!b(true, false, 1.6) && b(true, true, 1.7), "pressed on a line that has been empty, it does");
    line = {};
    b(false, false, 0);
    check(!b(true, false, 1.0) && !b(true, true, 1.2), "one press too many while deleting doesn't");
    b(true, false, 1.3);
    check(b(true, true, 1.7), "the next, a moment later, does");
    std::printf("%s\n", g_failed ? "FAILED" : "ALL PASSED");
    return g_failed ? 1 : 0;
}
