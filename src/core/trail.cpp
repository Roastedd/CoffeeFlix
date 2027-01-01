#include "core/trail.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "logger/logger.hpp"

namespace trail {

namespace {

std::mutex g_m;
std::string g_path, g_previous;
std::chrono::steady_clock::time_point g_start;
int g_lines = 0;
constexpr int MAX_LINES = 400;  // a run that goes on for days must not grow the file for ever

}  // namespace

void begin(const char* dir) {
    std::lock_guard<std::mutex> lk(g_m);
    const std::string path = std::string(dir) + "/trail.txt";
    if (path == g_path) return;  // once for a folder
    if (g_path.empty()) g_start = std::chrono::steady_clock::now();
    g_path = path;
    g_previous.clear();
    if (FILE* f = fopen(g_path.c_str(), "rb")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && g_previous.size() < (64 << 10)) g_previous.append(buf, n);
        fclose(f);
    }
    if (FILE* f = fopen(g_path.c_str(), "wb")) fclose(f);  // a new trail
    g_lines = 0;
}

void step(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_m);
    if (g_path.empty() || g_lines >= MAX_LINES) return;
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    char line[300];
    const int n = snprintf(line, sizeof(line), "%9.3f %s\n", t, text);
    const int fd = open(g_path.c_str(), O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd < 0) return;
    if (write(fd, line, (size_t)(n > 0 ? n : 0)) < 0) {
        // the card is gone or full: nothing to be done
    }
    fsync(fd);
    close(fd);
    g_lines++;
}

void finish() { step("ended cleanly"); }

void report_last_run() {
    std::string prev;
    {
        std::lock_guard<std::mutex> lk(g_m);
        prev = g_previous;
    }
    if (prev.empty()) return;
    // The last lines: where the run before stopped.
    std::vector<std::string> lines;
    size_t at = 0;
    while (at < prev.size()) {
        size_t end = prev.find('\n', at);
        if (end == std::string::npos) end = prev.size();
        if (end > at) lines.push_back(prev.substr(at, end - at));
        at = end + 1;
    }
    if (lines.empty()) return;
    if (prev.find("ended cleanly") != std::string::npos) {
        // Said too: a console that hangs after this line hangs in its own end of the app, not in one of our steps.
        log_message(LOG_OK, "Trail", "The run before went through all of its closing; its last step: %s", lines.back().c_str());
        return;
    }
    {   // Kept until the next one that goes wrong: whoever was stuck has often started the app a few times before sending the logs.
        std::lock_guard<std::mutex> lk(g_m);
        const size_t slash = g_path.rfind('/');
        const std::string bad = (slash == std::string::npos ? std::string() : g_path.substr(0, slash + 1)) + BAD_FILE;
        if (FILE* f = fopen(bad.c_str(), "wb")) {
            for (size_t i = lines.size() > 40 ? lines.size() - 40 : 0; i < lines.size(); i++) fprintf(f, "%s\n", lines[i].c_str());
            fclose(f);
        }
    }
    log_message(LOG_WARNING, "Trail", "The run before did not end the way it should; its last steps:");
    for (size_t i = lines.size() > 12 ? lines.size() - 12 : 0; i < lines.size(); i++) log_message(LOG_WARNING, "Trail", "  %s", lines[i].c_str());
}

}  // namespace trail
