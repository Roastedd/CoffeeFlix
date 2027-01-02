#include "app/exit_watchdog.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "app/dev_log.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"

namespace exit_watchdog {

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto CUT_BEFORE = std::chrono::milliseconds(4000);

// Never destroyed: the watching thread may still be waiting on these while the process exits.
struct State {
    std::mutex m;
    std::condition_variable cv;
    Clock::time_point deadline, closing_at;
    bool armed = false, started = false;
    bool closing = false, cut = false;  // the app is closing for good; the network has been cut for it
};

State& state() {
    static State* s = new State;
    return *s;
}

// platform::cut_network() with a limit. It leaves a line on the card as it ends, which a card that doesn't answer (or the main thread,
// stuck in one of those lines with their lock) would hold for ever, and this thread with it, short of ending the process.
void cut_network() {
    static std::atomic<bool> done{false};  // (static: that thread may outlive this call)
    try {
        std::thread([] {
            platform::set_thread_name("exit network cut");
            platform::cut_network();
            done = true;
        }).detach();
    } catch (...) {  // no memory for a thread: the process still ends at the deadline
        return;
    }
    for (int waited = 0; waited < 600 && !done; waited += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// Until `at`, or until something changes. Never for less than a few milliseconds: a wait that is over before the thread sleeps can
// be missed on the Wii U, and then lasts until somebody else wakes it.
void wait_until(State& s, std::unique_lock<std::mutex>& lock, Clock::time_point at) {
    s.cv.wait_for(lock, std::max<Clock::duration>(at - Clock::now(), std::chrono::milliseconds(20)));
}

// Nothing in here touches the card or takes a lock that is held over a card or network call: it is what is left when those hang.
void watch() {
    platform::set_thread_name("exit watchdog");
    platform::raise_thread_priority();  // it has to run while something else spins or waits
    platform::pin_to_core2();           // and while the others are suspended
    State& s = state();
    std::unique_lock<std::mutex> lock(s.m);
    for (;;) {
        if (!s.armed) {
            s.cv.wait(lock);
        } else if (s.closing && !s.cut && Clock::now() >= s.deadline - CUT_BEFORE) {
            // Something holds the closing up. Most likely a call into the network that does not come back: ended this way it does, and
            // the main thread closes the app itself. Ending the process from here instead left the console on its loading screen (#80).
            s.cut = true;
            lock.unlock();
            cut_network();
            lock.lock();
        } else if (s.closing && !s.cut) {
            wait_until(s, lock, s.deadline - CUT_BEFORE);
        } else if (Clock::now() >= s.deadline) {
            break;
        } else {
            wait_until(s, lock, s.deadline);
        }
    }
    lock.unlock();
    // The log may be what's stuck (a thread that hangs holding its lock), so the last words go out
    // from a thread of their own, and the process ends whether they got out or not.
    try {
        std::thread([] {
            log_message(LOG_ERROR, "App", "Closing took too long: ending the app");
            dev_log::flush_now();
        }).detach();
    } catch (...) {
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    platform::terminate_now(0);
}

}  // namespace

void arm(double seconds) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.m);
    Clock::time_point at = Clock::now() + std::chrono::milliseconds((long long)(seconds * 1000));
    if (!s.armed || at < s.deadline) s.deadline = at;
    s.armed = true;
    if (!s.started) {
        s.started = true;
        std::thread(watch).detach();
    }
    s.cv.notify_all();
}

void closing() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.m);
    if (!s.closing) s.closing_at = Clock::now();
    s.closing = true;
    s.cv.notify_all();
}

void still_closing(double seconds) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.m);
    if (!s.closing || !s.armed) return;
    const Clock::time_point want = Clock::now() + std::chrono::milliseconds((long long)(seconds * 1000));
    const Clock::time_point most = s.closing_at + std::chrono::seconds(25);
    s.deadline = std::max(s.deadline, std::min(want, most));
    s.cv.notify_all();
}

bool is_closing() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.m);
    return s.closing;
}

bool armed() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.m);
    return s.armed;
}

void disarm() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.m);
    s.armed = false;
    s.cv.notify_all();
}

}  // namespace exit_watchdog
