// Crashes and stalls on the Wii U: see platform::install_crash_reporter.
#pragma once

#include <cstddef>

namespace platform::crash {

// Installs the exception handlers and the thread that watches the main loop.
void install();
// The main loop went round once (main thread).
void frame();
// Where the main thread is, for the line logged when it stops. A string literal.
void phase(const char* what);
// HOME took the app out of the foreground, or gave it back.
void background(bool in_background);
// Who is inside malloc or free, for the black box: "  heap: ..." and a newline, or nothing. The C library's one lock for the heap makes every
// other thread that allocates spin, so one that stays in there (the same count in the next record) is what silences all the others.
// Doesn't allocate or wait. Returns the length.
size_t describe_heap(char* out, size_t size);

}  // namespace platform::crash
