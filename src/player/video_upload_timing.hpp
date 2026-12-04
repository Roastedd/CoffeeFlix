#pragma once

namespace player {

// Main-thread wall times. The native bind still includes SDL's empty internal
// flush, GPU completion wait and texture bookkeeping; it is not a GPU timer.
struct FrameUploadTiming {
    double flush_seconds = 0, bind_seconds = 0;
    unsigned native_binds = 0;
};

}  // namespace player
