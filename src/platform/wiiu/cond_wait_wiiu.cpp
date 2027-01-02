// Condition variables, in place of wut's (linked over them with the Makefile's --wrap; OLD_COND_WAITS=1 leaves wut's in).
//
// Every std::condition_variable of the app, and FFmpeg's and curl's, ends in these few functions. wut's own time a wait with an alarm that
// lies on the waiting thread's stack, and cancel it when the wait is over. Its callback runs later, on another thread: a wake-up and the
// timeout that come together leave it writing to a stack that is something else by then, and signalling whatever it finds there. And an alarm
// that is due at once goes off before the thread sleeps: its wake-up is lost, and the thread sleeps until somebody else wakes it, perhaps
// for ever. (development/FREEZE-AUDIT-20261227.md, "Timed waits".)
//
// Here each waiter has an event of its own, in a list that starts in the condition variable. An event remembers that it was signalled before
// anybody waited for it, and coreinit times the wait itself. Whoever signals takes the waiter off the list and is done with its event before
// it lets go of the list's lock, and a waiter leaves (its event is on its stack) only after it has had that lock.
#include <coreinit/event.h>
#include <coreinit/time.h>
#include <atomic>
#include <errno.h>
#include <stdint.h>
#include <sys/lock.h>

#include "logger/logger.hpp"
#include "platform/wiiu/cond_wait_wiiu.hpp"

extern "C" {
void __syscall_lock_acquire(_LOCK_T* lock);
void __syscall_lock_release(_LOCK_T* lock);
int __wrap___syscall_cond_wait(_COND_T* cond, _LOCK_T* lock, uint64_t timeout_ns);
int __wrap___syscall_cond_wait_recursive(_COND_T* cond, _LOCK_RECURSIVE_T* lock, uint64_t timeout_ns);
int __wrap___syscall_cond_signal(_COND_T* cond);
int __wrap___syscall_cond_broadcast(_COND_T* cond);
void __wrap___syscall_cond_close(_COND_T* cond);
}

namespace {

struct Waiter {
    OSEvent event;
    Waiter* next;
    bool signalled;  // taken off the list by a signal
};

static_assert(sizeof(_COND_T) == sizeof(Waiter*), "the list starts in the condition variable itself");
Waiter*& first(_COND_T* cond) { return *reinterpret_cast<Waiter**>(cond); }

_LOCK_T g_lists = __LOCK_INITIALIZER;  // for the lists of all condition variables; never held while anybody sleeps

constexpr uint64_t FOR_EVER = UINT64_MAX;
// Longer ones come back early, as if woken for nothing (which every wait has to expect): coreinit multiplies the time, and a far off end
// would not fit.
constexpr uint64_t LONGEST = 3600ull * 1000000000ull;

std::atomic<bool> g_in_ticks{false};  // what OSWaitEventWithTimeout counts in: see check_timed_waits()

BOOL timed_event_wait(OSEvent* event, uint64_t ns) {
    return OSWaitEventWithTimeout(event, g_in_ticks ? (OSTime)OSNanosecondsToTicks((OSTime)ns) : (OSTime)ns);
}

}  // namespace

int __wrap___syscall_cond_wait(_COND_T* cond, _LOCK_T* lock, uint64_t timeout_ns) {
    Waiter w;
    OSInitEvent(&w.event, FALSE, OS_EVENT_MODE_AUTO);
    w.next = nullptr;
    w.signalled = false;

    __syscall_lock_acquire(&g_lists);
    Waiter** at = &first(cond);
    while (*at) at = &(*at)->next;
    *at = &w;
    __syscall_lock_release(&g_lists);

    __syscall_lock_release(lock);
    bool cut_short = false;
    if (timeout_ns == FOR_EVER) {
        OSWaitEvent(&w.event);
    } else if (timeout_ns > 0) {
        cut_short = timeout_ns > LONGEST;
        // A little over: one that ends a tick before the caller's clock says so is taken for woken early, and waits again.
        timed_event_wait(&w.event, cut_short ? LONGEST : timeout_ns + 50000);
    }

    // With the lock, a signaller that chose this waiter is done with it. The condition variable itself is only looked at when none did: once
    // everybody waiting has been signalled its owner may have destroyed it.
    __syscall_lock_acquire(&g_lists);
    const bool signalled = w.signalled;
    if (!signalled)
        for (at = &first(cond); *at; at = &(*at)->next)
            if (*at == &w) {
                *at = w.next;
                break;
            }
    __syscall_lock_release(&g_lists);
    __syscall_lock_acquire(lock);
    return signalled || cut_short ? 0 : ETIMEDOUT;
}

int __wrap___syscall_cond_wait_recursive(_COND_T* cond, _LOCK_RECURSIVE_T* lock, uint64_t timeout_ns) {
    return __wrap___syscall_cond_wait(cond, &lock->lock, timeout_ns);  // the same kind of lock underneath, as in wut's own
}

// All of them wake for a signal too, as with wut's, whose signal wakes everybody. It is always allowed (a wait may end for no reason), and
// code that has only ever run that way keeps working.
int __wrap___syscall_cond_broadcast(_COND_T* cond) {
    __syscall_lock_acquire(&g_lists);
    while (Waiter* w = first(cond)) {
        first(cond) = w->next;
        w->signalled = true;
        OSSignalEvent(&w->event);
    }
    __syscall_lock_release(&g_lists);
    return 0;
}

int __wrap___syscall_cond_signal(_COND_T* cond) { return __wrap___syscall_cond_broadcast(cond); }

void __wrap___syscall_cond_close(_COND_T* cond) { *cond = __COND_INITIALIZER; }

namespace platform {

int g_took = 0;  // us

// The time OSWaitEventWithTimeout takes is in nanoseconds, by what is known of it; were it the clock's
// ticks, every timed wait would last sixteen times as long. So one is timed: 4 ms, or 64.
void check_timed_waits() {
    OSEvent never;
    OSInitEvent(&never, FALSE, OS_EVENT_MODE_AUTO);
    const OSTime start = OSGetSystemTime();
    OSWaitEventWithTimeout(&never, 4000000);
    g_took = (int)OSTicksToMicroseconds(OSGetSystemTime() - start);
    g_in_ticks = g_took > 40000;
}

void log_timed_waits() {
    log_message(g_took >= 3000 && g_took < 12000 ? LOG_OK : LOG_WARNING, "Platform", "Timed waits: 4 ms took %.1f ms%s", g_took / 1000.0,
                g_in_ticks ? " (counted in ticks)" : "");
}

}  // namespace platform
