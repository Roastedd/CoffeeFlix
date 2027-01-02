#include "logger/logger.hpp"

#include "core/io_marker.hpp"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

#include "core/cpu.hpp"
#include "platform/platform.hpp"

namespace {

struct Style {
    const char* label;
    const char* color;  // ANSI
};

const Style STYLES[] = {
    {"OK", "\x1b[32m"},
    {"WARNING", "\x1b[33m"},
    {"ERROR", "\x1b[31m"},
    {"DEBUG", "\x1b[34m"},
};

constexpr long FILE_LIMIT = 1 << 20;  // the file's size; a longer run starts it over, with the lines before
constexpr size_t FILE_CARRY = 300;    // of them
constexpr size_t RECENT_LINES = 4000;
constexpr size_t MAX_PENDING = 3000;  // lines waiting for the writer: a card that stalls must not make them grow for hours

struct Line {
    std::string console, file;
};

std::atomic<uint32_t> g_called{0}, g_queued{0}, g_written{0};  // 32-bit: the Wii U has no 64-bit atomics

std::mutex g_mutex;  // the lists below
std::condition_variable g_cv;
std::deque<Line> g_pending;       // for the writer thread
uint32_t g_dropped = 0;            // lines not queued because it was full (debug ones first)
std::deque<std::string> g_recent;  // the last lines, for log_lines_since
uint64_t g_count = 0;              // lines logged so far
std::thread* g_writer = nullptr;   // never deleted: log_shutdown joins it
bool g_stop = false;
std::atomic<bool> g_writer_done{false};
std::atomic<bool> g_abandoned{false};  // the writer didn't come back from the card (log_shutdown): nothing is written after that

std::mutex g_io;  // the console and the file
FILE* g_file = nullptr;
std::string g_file_path;
long g_file_bytes = 0;
std::deque<std::string> g_file_tail;  // the last lines written to it
const auto g_start = std::chrono::steady_clock::now();

// The file holds the end of a long run rather than its start: how it ended is what matters (and
// what tells the next start whether it ended at all). With g_io held.
void start_file_over() {
    g_file = std::freopen(g_file_path.c_str(), "w", g_file);
    g_file_bytes = 0;
    if (!g_file) return;
    std::fputs("(the start of this run's log was left out to keep the file short)\n", g_file);
    for (const std::string& line : g_file_tail) {
        std::fputs(line.c_str(), g_file);
        g_file_bytes += (long)line.size();
    }
}

void write_out(const Line& l, bool last = true) {  // last: of the lines that go to the card together
    std::lock_guard<std::mutex> lock(g_io);
    std::fputs(l.console.c_str(), stdout);
    std::fflush(stdout);
    if (!g_file) return;
    if (g_file_bytes >= FILE_LIMIT) {
        start_file_over();
        if (!g_file) return;
    }
    iomark::Scope io("log", g_file_path.c_str());  // (from here: a full buffer goes to the card in fputs already)
    if (std::fputs(l.file.c_str(), g_file) >= 0) g_file_bytes += (long)l.file.size();
    g_file_tail.push_back(l.file);
    if (g_file_tail.size() > FILE_CARRY) g_file_tail.pop_front();
    static uint32_t since = 0;  // under g_io: lines not yet written through
    since++;
    if (!last) return;
    // Written through to the card: the last lines matter most when the console froze.
    std::fflush(g_file);
    fsync(fileno(g_file));
    g_written.fetch_add(since);
    since = 0;
}

void writer_loop() {
    cpu::ThreadTag tag("log");
    platform::lower_thread_priority();
    std::unique_lock<std::mutex> lock(g_mutex);
    for (;;) {
        g_cv.wait(lock, [] { return g_stop || !g_pending.empty(); });
        if (g_pending.empty()) break;  // stopping, and all written
        // All that wait, and then one trip to the card for the lot (a start has 200 lines, at 7 to 30 ms each).
        std::deque<Line> batch;
        batch.swap(g_pending);
        lock.unlock();
        for (size_t i = 0; i < batch.size(); i++) {
            write_out(batch[i], i + 1 == batch.size());
            if (g_abandoned) return;  // the process is ending: the lists may be gone
        }
        lock.lock();
    }
    lock.unlock();
    g_writer_done = true;
}

}  // namespace

void log_message(LogLevel level, const char* system, const char* format, ...) {
    g_called.fetch_add(1);
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);

    const Style& s = STYLES[level >= LOG_OK && level <= LOG_DEBUG ? level : LOG_DEBUG];
    if (!system) system = "App";
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    char buf[1200];
    Line l;
    std::snprintf(buf, sizeof(buf), "%s[%s] [%s] %s\x1b[0m\n", s.color, system, s.label, text);
    l.console = buf;
    std::snprintf(buf, sizeof(buf), "%9.3f [%s] [%s] %s\n", t, system, s.label, text);
    l.file = buf;

    std::unique_lock<std::mutex> lock(g_mutex);
    g_recent.push_back(l.file);
    if (g_recent.size() > RECENT_LINES) g_recent.pop_front();
    g_count++;
    g_queued.fetch_add(1);
    if (g_writer && !g_stop) {
        if (g_pending.size() >= MAX_PENDING && level == LOG_DEBUG) {
            g_dropped++;   // the writer is far behind: debug lines are the first to go
            return;
        }
        if (g_pending.size() >= MAX_PENDING * 2) {
            g_pending.pop_front();
            g_dropped++;
        }
        if (g_dropped > 0 && g_pending.size() < MAX_PENDING / 2) {   // caught up: say what was lost
            Line note;
            char nb[200];
            std::snprintf(nb, sizeof(nb), "%9.3f [Log] [WARNING] %u log lines were dropped while the writer was behind\n", t, g_dropped);
            note.file = nb;
            note.console = nb;
            g_dropped = 0;
            g_pending.push_back(std::move(note));
        }
        g_pending.push_back(std::move(l));
        lock.unlock();
        g_cv.notify_one();
    } else {
        lock.unlock();
        if (!g_abandoned) write_out(l);
    }
}

size_t log_pending() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pending.size();
}

double log_seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count(); }

LogCounts log_counts() { return {g_called.load(), g_queued.load(), g_written.load()}; }

void log_to_file(const std::string& dir) {
    std::string path = dir + "/coffeeflix.log", previous = dir + "/coffeeflix-previous.log";
    {
        std::lock_guard<std::mutex> lock(g_io);
        if (g_file) std::fclose(g_file);
        std::remove(previous.c_str());
        std::rename(path.c_str(), previous.c_str());
        g_file = std::fopen(path.c_str(), "w");
        g_file_path = path;
        g_file_bytes = 0;
        g_file_tail.clear();
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_writer || g_stop) return;
    g_writer = new std::thread(writer_loop);
    std::atexit(log_shutdown);  // when the app ends some other way than through app::run
}

void log_shutdown() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_writer || g_stop) return;
        g_stop = true;
    }
    g_cv.notify_one();
    // A healthy card takes a moment for what is left. One that doesn't answer must not hold the closing up: without this limit the main
    // thread waited here until the exit watchdog ended the process under it.
    for (int waited = 0; waited < 3000 && !g_writer_done; waited += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (g_writer_done) {
        g_writer->join();
    } else {
        g_abandoned = true;
        g_writer->detach();
    }
}

uint64_t log_lines_since(uint64_t from, std::string& out, size_t max_bytes) {
    std::lock_guard<std::mutex> lock(g_mutex);
    uint64_t first = g_count - g_recent.size();  // the oldest line still kept
    if (from < first) {
        out += "(" + std::to_string(first - from) + " earlier lines weren't kept)\n";
        from = first;
    }
    for (uint64_t i = from; i < g_count; i++) {
        const std::string& line = g_recent[(size_t)(i - first)];
        if (!out.empty() && out.size() + line.size() > max_bytes) return i;
        out += line;
    }
    return g_count;
}
