#pragma once

namespace platform {
// Once, early in the start (see cond_wait_wiiu.cpp).
void check_timed_waits();
void log_timed_waits();  // what it found, once there is a log file
}  // namespace platform
