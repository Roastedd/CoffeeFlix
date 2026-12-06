// Which threads are inside a call to the card (or any slow file call) right now, and for how long. The black box prints them in each
// record, so when the console stops all at once the last record says whether a thread was in the middle of a read, a directory listing
// or a write, and of which file. Nothing here allocates or waits (the black box reads it while the rest of the app may be stuck).
#pragma once

#include <cstddef>

namespace iomark {

class Scope {
public:
    Scope(const char* what, const char* path);   // `what`: "read", "list", "write" ...; both are copied (cut short)
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    int slot_;
};

// "io: read /vol/external01/photo.jpg 1.4 s" for each call that is open, into `out`; returns the length (0: none open).
size_t describe(char* out, size_t size);

}  // namespace iomark
