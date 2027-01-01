// The exit watchdog while everything it could wait for is stuck: cutting the network ends in a line on a card that doesn't answer, and
// the log does too. The process has to end at the deadline all the same. Built by tools/tests/exit.mk, run by tools/tests/exit.py.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "app/dev_log.hpp"
#include "app/exit_watchdog.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"

static const auto g_began = std::chrono::steady_clock::now();
static double since() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_began).count(); }
static void for_ever() {
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(60));
}

namespace platform {
void set_thread_name(const char*) {}
void raise_thread_priority() {}
void pin_to_core2() {}
void cut_network() {
    std::printf("the network is cut at %.1f s\n", since());
    std::fflush(stdout);
    for_ever();
}
void terminate_now(int) {
    const bool ok = since() > 4.9 && since() < 7;
    std::printf("%s a stuck card doesn't stop the watchdog: ended at %.1f s\n", ok ? "PASS" : "FAIL", since());
    std::fflush(stdout);
    std::_Exit(ok ? 0 : 1);
}
}  // namespace platform
namespace dev_log {
void flush_now() {}
}  // namespace dev_log
void log_message(LogLevel, const char*, const char*, ...) { for_ever(); }

int main() {
    exit_watchdog::arm(5);
    exit_watchdog::closing();
    std::this_thread::sleep_for(std::chrono::seconds(20));
    std::printf("FAIL the watchdog did not end the process\n");
    return 1;
}
