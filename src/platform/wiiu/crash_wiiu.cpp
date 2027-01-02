// A crash on the Wii U (a bad memory access, a jump to nowhere, an illegal instruction) ends the app
// with the last picture on the screen and no word of why. The system calls a function of ours first,
// on the thread that crashed: it copies down what it can see (where, which thread, the call stack,
// the registers) into memory, and holds the crashing thread for a few seconds while another thread
// writes that to the card, puts the details into the log and sends them. Then the system carries on
// as it would have. In that function nothing may wait, lock, allocate or use the card: the core it
// runs on takes no interrupts, so the card's answer never comes, and writing the note from there
// turned an ordinary crash into a console that stands still without a word.
// A stall of the main loop that isn't a crash gets a line in the log too, from a thread of its own.
#include "core/cpu.hpp"
#include "core/io_marker.hpp"
#include <algorithm>
#include "crash_wiiu.hpp"

#include <coreinit/context.h>
#include <coreinit/core.h>
#include <coreinit/debug.h>
#include <coreinit/exception.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "app/crash_report.hpp"
#include "app/dev_log.hpp"
#include "app/exit_watchdog.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"

extern "C" {
void __wrap___malloc_lock(struct _reent* r);  // at the end of this file
void __wrap___malloc_unlock(struct _reent* r);
void __syscall_malloc_lock(struct _reent* r);  // the runtime's
void __syscall_malloc_unlock(struct _reent* r);
}

namespace platform::crash {

namespace {

constexpr int TRACE = 20;

// What the crash left, filled in by the exception handler (no allocating, no locks there).
struct Dump {
    uint32_t type, core, pc, lr, sp, dar, dsisr;
    uint32_t gpr[32];
    uint32_t trace[TRACE];
    int traces;
    char thread[40];
    uint32_t heap_from;  // the crash was inside malloc or free, called from here: the heap is locked for good (0: it wasn't)
};
Dump g_dump;
char g_raw[1400];
size_t g_raw_length = 0;
enum { NOTHING, READY, LOGGED, FILLING, WRITING };
std::atomic<int> g_state{NOTHING};

// The thread inside the C library's heap functions (see __wrap___malloc_lock at the end). Only written with that lock held; read any time.
struct Heap {
    OSThread* volatile owner;
    volatile uint32_t depth, from, taken;
};
Heap g_heap;

std::atomic<uint32_t> g_frames{0};
std::atomic<const char*> g_phase{"starting"};
std::atomic<bool> g_background{false};

OSExceptionCallbackFn g_previous[16];

const char* type_name(uint32_t type) {
    switch (type) {
    case OS_EXCEPTION_TYPE_MACHINE_CHECK: return "machine check";
    case OS_EXCEPTION_TYPE_DSI: return "DSI (a memory address that can't be read or written)";
    case OS_EXCEPTION_TYPE_ISI: return "ISI (a jump to an address that can't be run)";
    case OS_EXCEPTION_TYPE_ALIGNMENT: return "alignment (a float or double at an address it can't be at)";
    case OS_EXCEPTION_TYPE_PROGRAM: return "program (an instruction that can't be run)";
    default: return "exception";
    }
}

char* put(char* p, const char* s) {
    while (*s) *p++ = *s++;
    return p;
}

char* hex(char* p, uint32_t v) {
    for (int shift = 28; shift >= 0; shift -= 4) *p++ = "0123456789ABCDEF"[(v >> shift) & 15];
    return p;
}

// Somewhere a stack can be: the heap's part of the address space, word aligned.
bool stack_address(uint32_t a) { return a >= 0x10000000 && a < 0x50000000 && !(a & 3); }

void copy_name(OSThread* thread, char* out, size_t size) {
    const char* name = thread ? OSGetThreadName(thread) : nullptr;
    size_t n = 0;
    if (name && (uint32_t)name >= 0x02000000 && (uint32_t)name < 0x50000000) {  // a name in memory of ours
        while (n < size - 1 && name[n]) {
            out[n] = name[n];
            n++;
        }
    }
    if (n == 0) out[n++] = '?';
    out[n] = 0;
}

// From the exception handler.
void fill(OSContext* c, uint32_t type) {
    Dump& d = g_dump;
    d.type = type;
    d.core = OSGetCoreId();
    d.pc = c->srr0;
    d.lr = c->lr;
    d.sp = c->gpr[1];
    d.dar = c->dar;
    d.dsisr = c->dsisr;
    for (int i = 0; i < 32; i++) d.gpr[i] = c->gpr[i];
    d.traces = 0;
    d.trace[d.traces++] = d.lr;
    // Only within the thread's own stack: a crash in here, on a stack pointer that went wrong, would lose the whole report.
    OSThread* thread = OSGetCurrentThread();
    const uint32_t low = thread ? (uint32_t)thread->stackEnd : 0, high = thread ? (uint32_t)thread->stackStart : 0;
    auto on_stack = [&](uint32_t a) { return stack_address(a) && a >= low && a < high && high - a >= 8; };
    uint32_t frame = d.sp;
    while (d.traces < TRACE && on_stack(frame)) {
        uint32_t next = *(const uint32_t*)frame;  // the caller's frame; its return address is 4 into it
        if (next <= frame || !on_stack(next)) break;
        d.trace[d.traces++] = *(const uint32_t*)(next + 4);
        frame = next;
    }
    copy_name(thread, d.thread, sizeof(d.thread));
    d.heap_from = thread && g_heap.owner == thread ? g_heap.from : 0;
}

// The same in a line or three for the card, formatted by hand.
size_t raw_text() {
    const Dump& d = g_dump;
    char* p = g_raw;
    p = put(p, "CRASH type ");
    p = hex(p, d.type);
    p = put(p, " core ");
    p = hex(p, d.core);
    p = put(p, " thread ");
    p = put(p, d.thread);
    p = put(p, " pc ");
    p = hex(p, d.pc);
    p = put(p, " lr ");
    p = hex(p, d.lr);
    p = put(p, " sp ");
    p = hex(p, d.sp);
    p = put(p, " dar ");
    p = hex(p, d.dar);
    p = put(p, " dsisr ");
    p = hex(p, d.dsisr);
    p = put(p, "\nstack");
    for (int i = 0; i < d.traces; i++) {
        *p++ = ' ';
        p = hex(p, d.trace[i]);
    }
    p = put(p, "\nregisters");
    for (int i = 0; i < 32; i++) {
        *p++ = ' ';
        p = hex(p, d.gpr[i]);
    }
    if (d.heap_from) {
        p = put(p, "\ninside malloc or free, from ");
        p = hex(p, d.heap_from);
        p = put(p, ": the heap is damaged");
    }
    *p++ = '\n';
    return (size_t)(p - g_raw);
}

// Memory and registers only, all through (see the top).
template <int Type>
BOOL on_exception(OSContext* context) {
    if (g_previous[Type] && g_previous[Type](context)) return TRUE;  // someone else dealt with it
    int idle = NOTHING;
    if (!g_state.compare_exchange_strong(idle, FILLING)) return FALSE;  // one report is enough
    fill(context, Type);
    g_raw_length = raw_text();
    g_state = READY;
    // The thread that crashed waits here, so the note and the details get out before the system ends the app.
    const OSTime until = OSGetTime() + OSSecondsToTicks(4);
    while (g_state.load() != LOGGED && OSGetTime() < until) {
    }
    return FALSE;
}

void hook(OSExceptionType type, OSExceptionCallbackFn callback) {
    g_previous[type] = OSSetExceptionCallbackEx(OS_EXCEPTION_MODE_GLOBAL_ALL_CORES, type, callback);
}

// An address and, for the system's own libraries, the name of the function it is in.
std::string where(uint32_t address) {
    char symbol[80] = "";
    OSGetSymbolName(address, symbol, sizeof(symbol));
    char text[140];
    if (symbol[0])
        std::snprintf(text, sizeof(text), "%08X (%s)", address, symbol);
    else
        std::snprintf(text, sizeof(text), "%08X", address);
    return text;
}

void report() {
    const Dump& d = g_dump;
    const bool write = d.dsisr & 0x02000000;
    if (d.type == OS_EXCEPTION_TYPE_DSI)
        log_message(LOG_ERROR, "Crash", "%s on core %u, thread \"%s\": at %s, address %08X (%s), LR %08X, SP %08X",
                    type_name(d.type), d.core, d.thread, where(d.pc).c_str(), d.dar, write ? "written" : "read", d.lr, d.sp);
    else
        log_message(LOG_ERROR, "Crash", "%s on core %u, thread \"%s\": at %s, LR %08X, SP %08X, address %08X", type_name(d.type),
                    d.core, d.thread, where(d.pc).c_str(), d.lr, d.sp, d.dar);
    for (int i = 0; i < d.traces; i += 3) {
        std::string line;
        for (int j = i; j < i + 3 && j < d.traces; j++) line += (j > i ? "  " : "") + where(d.trace[j]);
        log_message(LOG_ERROR, "Crash", "Call stack %d: %s", i, line.c_str());
    }
    for (int i = 0; i < 32; i += 8)
        log_message(LOG_ERROR, "Crash", "r%d-r%d: %08X %08X %08X %08X %08X %08X %08X %08X", i, i + 7, d.gpr[i], d.gpr[i + 1], d.gpr[i + 2],
                    d.gpr[i + 3], d.gpr[i + 4], d.gpr[i + 5], d.gpr[i + 6], d.gpr[i + 7]);
    log_message(LOG_ERROR, "Crash", "Memory: %s; the main thread was: %s", memory_summary().c_str(), g_phase.load());
}

// Waits for a crash and writes it down. There are two of these, each kept on its own core: a thread that sleeps is woken by an alarm
// of the core it is on, and the core that crashed has stopped taking those. Whichever comes first does it.
void write_crash(uint32_t core) {
    set_thread_name(core == OS_THREAD_ATTRIB_AFFINITY_CPU0 ? "crash writer 0" : "crash writer 2");
    raise_thread_priority();
    OSSetThreadAffinity(OSGetCurrentThread(), core);
    errno = 0;  // the C library allocates its things for a thread at their first use: now, and not when the heap may be locked
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        int ready = READY;
        if (!g_state.compare_exchange_strong(ready, WRITING)) continue;
        crash_report::note_raw(g_raw, g_raw_length);  // first, and without the heap: the rest allocates
        if (!g_dump.heap_from) {  // (this thread would hang in the log with the heap locked, and the crashed one wait for nothing)
            report();
            dev_log::flush_now();
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));  // for the sender
        }
        g_state = LOGGED;
    }
}

OSThread* g_main = nullptr;

// What holds the main thread up, into the log: what it waits for and who has it, where in the program it is, which file calls are open,
// how far the GPU is, and what the other threads do. (Reading a waiting thread's saved registers and stack changes nothing for it.)
void report_stall(bool all_threads) {
    char text[2048];
    if (g_main) {
        size_t n = thread_where(g_main, text, sizeof(text) - 1);
        text[n] = 0;
        log_message(LOG_WARNING, "Crash", "Main thread: %s", text);
        std::string line = where(g_main->context.srr0) + "  " + where(g_main->context.lr);
        uint32_t frame = g_main->context.gpr[1];
        for (int i = 0; i < 14 && stack_address(frame); i++) {
            const uint32_t next = *(const uint32_t*)frame;
            if (next <= frame || next - frame > 0x200000 || !stack_address(next)) break;
            line += "  " + where(*(const uint32_t*)(next + 4));
            frame = next;
        }
        log_message(LOG_WARNING, "Crash", "Its call stack: %s", line.c_str());
    }
    size_t n = iomark::describe(text, sizeof(text));
    if (n < sizeof(text) - 1) n += describe_gpu(text + n, sizeof(text) - n);
    if (all_threads && n < sizeof(text) - 1) n += cpu::where(text + n, sizeof(text) - n);
    text[std::min(n, sizeof(text) - 1)] = 0;
    for (char* line = std::strtok(text, "\n"); line; line = std::strtok(nullptr, "\n")) log_message(LOG_WARNING, "Crash", "%s", line);
}

// Tells when the main loop stops for seconds. Runs on a thread of its own with nothing shared with the rest, so that whatever
// stopped the others doesn't stop it.
void watch() {
    set_thread_name("crash watch");
    raise_thread_priority();
    using Clock = std::chrono::steady_clock;
    uint32_t seen = 0;
    Clock::time_point moved = Clock::now();
    int told = 0;
    bool was_closing = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const uint32_t frames = g_frames.load();
        const Clock::time_point now = Clock::now();
        const bool closing = exit_watchdog::is_closing();
        if (frames != seen || frames == 0 || closing != was_closing) {  // closing is timed from its own start, not from HOME
            was_closing = closing;
            seen = frames;
            moved = now;
            told = 0;
            continue;
        }
        const double stalled = std::chrono::duration<double>(now - moved).count();
        if (told < 12 && stalled >= 3.0 + 5.0 * told) {
            told++;
            const bool away = g_background.load() && !closing;
            log_message(away ? LOG_OK : LOG_WARNING, "Crash", "%s %.0f s%s; the main thread is: %s",
                        closing ? "Closing has taken" : "The main loop hasn't gone round for", stalled,
                        away ? " (the app is in the background)" : "", g_phase.load());
            if (!away && (told == 1 || told == 3)) report_stall(told == 3);
            if (!away) dev_log::flush_now();
        }
    }
}

}  // namespace

void install() {
    g_main = OSGetCurrentThread();  // called by it
    // Before the handlers: they are what a crash is written down by.
    std::thread(write_crash, OS_THREAD_ATTRIB_AFFINITY_CPU0).detach();
    std::thread(write_crash, OS_THREAD_ATTRIB_AFFINITY_CPU2).detach();
    hook(OS_EXCEPTION_TYPE_MACHINE_CHECK, on_exception<OS_EXCEPTION_TYPE_MACHINE_CHECK>);
    hook(OS_EXCEPTION_TYPE_DSI, on_exception<OS_EXCEPTION_TYPE_DSI>);
    hook(OS_EXCEPTION_TYPE_ISI, on_exception<OS_EXCEPTION_TYPE_ISI>);
    hook(OS_EXCEPTION_TYPE_ALIGNMENT, on_exception<OS_EXCEPTION_TYPE_ALIGNMENT>);
    hook(OS_EXCEPTION_TYPE_PROGRAM, on_exception<OS_EXCEPTION_TYPE_PROGRAM>);
    std::thread(watch).detach();
}

size_t describe_heap(char* out, size_t size) {
    OSThread* const owner = g_heap.owner;
    if (!owner || !size) return 0;
    char name[40];
    copy_name(owner, name, sizeof(name));
    const int n = std::snprintf(out, size, "  heap: locked by %s, from %08X, time no. %u\n", name, (unsigned)g_heap.from, (unsigned)g_heap.taken);
    return n > 0 ? std::min((size_t)n, size - 1) : 0;
}

void frame() {
    g_frames.fetch_add(1);
}
void phase(const char* what) { g_phase.store(what); }
void background(bool in_background) { g_background.store(in_background); }

}  // namespace platform::crash

// In place of the C library's two functions around every malloc and free (the Makefile's --wrap; without it these are just not used, and
// nobody is ever noted). They do what its own do (one lock for the whole heap; whoever waits for it spins, with interrupts off) and note
// who is inside, so that a crash or a hang in there can be told.
void __wrap___malloc_lock(struct _reent* r) {
    using platform::crash::g_heap;
    // After a crash in here the lock is never given back. Whoever spins for it takes his core along, and with all three gone nobody is
    // left to write the crash down: from then on they sleep instead.
    while (platform::crash::g_state.load(std::memory_order_relaxed) != platform::crash::NOTHING && g_heap.owner && g_heap.owner != OSGetCurrentThread())
        OSSleepTicks(OSMillisecondsToTicks(20));
    __syscall_malloc_lock(r);
    if (g_heap.depth == 0) {
        g_heap.from = (uint32_t)__builtin_return_address(0);
        g_heap.taken = g_heap.taken + 1;
        g_heap.owner = OSGetCurrentThread();
    }
    g_heap.depth = g_heap.depth + 1;
}

void __wrap___malloc_unlock(struct _reent* r) {
    using platform::crash::g_heap;
    g_heap.depth = g_heap.depth - 1;
    if (g_heap.depth == 0) g_heap.owner = nullptr;
    __syscall_malloc_unlock(r);
}
