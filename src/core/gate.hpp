// A gate that lets at most `limit` callers through at once, the others wait their turn (first come, first served).
// For the requests of one service: a page that starts thirty of them at the same moment (each on its own thread, each with
// its own TLS handshake, which costs the Wii U a second of processor) took the console's network core and its three
// processors with it, and every request, the ones that mattered too, timed out.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace core {

class Gate {
public:
    explicit Gate(int limit) : limit_(limit) {}

    class Pass {
    public:
        explicit Pass(Gate& g) : g_(&g) { g_->enter(); }
        ~Pass() { if (g_) g_->leave(); }
        Pass(const Pass&) = delete;
        Pass& operator=(const Pass&) = delete;
    private:
        Gate* g_;
    };

    // How many are through now, and how many wait (for the log and the tests).
    int running() { std::lock_guard<std::mutex> lk(m_); return running_; }
    int waiting() { std::lock_guard<std::mutex> lk(m_); return (int)(next_ticket_ - serving_); }
    int peak() { std::lock_guard<std::mutex> lk(m_); return peak_; }
    void set_limit(int limit) {
        { std::lock_guard<std::mutex> lk(m_); limit_ = limit < 1 ? 1 : limit; }
        cv_.notify_all();
    }

private:
    void enter() {
        std::unique_lock<std::mutex> lk(m_);
        const uint64_t ticket = next_ticket_++;
        cv_.wait(lk, [&] { return ticket == serving_ && running_ < limit_; });
        serving_++;
        running_++;
        if (running_ > peak_) peak_ = running_;
        cv_.notify_all();  // the next in line may fit too
    }
    void leave() {
        { std::lock_guard<std::mutex> lk(m_); running_--; }
        cv_.notify_all();
    }

    std::mutex m_;
    std::condition_variable cv_;
    int limit_;
    int running_ = 0, peak_ = 0;
    uint64_t next_ticket_ = 0, serving_ = 0;
};

}  // namespace core
