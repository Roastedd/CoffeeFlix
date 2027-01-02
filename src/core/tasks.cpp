#include "core/tasks.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#include "core/cpu.hpp"
#include "core/i18n.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"

namespace tasks {

namespace {

struct WorkerPool {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<std::function<void()>()>> queue;
    std::vector<std::thread> threads;
    bool lifo = false;  // image loads: newest requests first (what's on screen now)
    bool held = false;
};
std::atomic<int> g_workers{0};  // threads of all pools that have not ended

// How many threads each pool has, and what they are called (cpu::report). One for LOCAL keeps its jobs in order.
constexpr int THREADS[POOLS] = {3, 2, 1};
constexpr const char* NAMES[POOLS] = {"tasks", "images", "local"};

WorkerPool g_pools[POOLS];
std::mutex g_main_m;
std::vector<std::function<void()>> g_main;
std::atomic<bool> g_running{false};
Slowest g_slowest;  // main thread

void worker_loop(WorkerPool* pool) {
    cpu::ThreadTag tag(NAMES[pool - g_pools]);
    platform::lower_thread_priority();  // decoding and parsing wait while the main thread draws
    for (;;) {
        std::function<std::function<void()>()> job;
        {
            std::unique_lock<std::mutex> lk(pool->m);
            pool->cv.wait(lk, [&] { return !g_running || (!pool->held && !pool->queue.empty()); });
            if (!g_running) {
                g_workers--;
                return;
            }
            if (pool->lifo) {
                job = std::move(pool->queue.back());
                pool->queue.pop_back();
            } else {
                job = std::move(pool->queue.front());
                pool->queue.pop_front();
            }
        }
        std::function<void()> done;
        try {
            done = job();
        } catch (...) {  // (Scope::run's jobs answer for themselves)
            job_threw(typeid(void));
            done = nullptr;
        }
        if (done) on_main(std::move(done));
    }
}

}  // namespace

void init() {
    g_running = true;
    g_pools[IMAGES].lifo = true;
    for (int p = 0; p < POOLS; p++)
        for (int i = 0; i < THREADS[p]; i++) {
            g_workers++;
            g_pools[p].threads.emplace_back(worker_loop, &g_pools[p]);
        }
}

bool shutdown(int wait_ms) {
    g_running = false;
    for (auto& p : g_pools) {
        {
            std::lock_guard<std::mutex> lk(p.m);
            p.queue.clear();
        }
        p.cv.notify_all();
    }
    if (wait_ms >= 0) {
        for (int waited = 0; g_workers > 0; waited += 10) {
            if (waited >= wait_ms) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    for (auto& p : g_pools)
        for (auto& t : p.threads)
            if (t.joinable()) t.join();
    std::lock_guard<std::mutex> lk(g_main_m);
    g_main.clear();
    return true;
}

void submit(Pool pool, std::function<std::function<void()>()> work) {
    WorkerPool& p = g_pools[pool];
    {
        std::lock_guard<std::mutex> lk(p.m);
        p.queue.push_back(std::move(work));
    }
    p.cv.notify_one();
}

std::string job_threw(const std::type_info& result) {
    try {
        throw;  // what the caller is handling
    } catch (const std::bad_alloc& e) {
        log_message(LOG_ERROR, "Tasks", "A job ran out of memory (%s, for %s)", e.what(), result.name());
        return tr("Out of memory");
    } catch (const std::exception& e) {
        log_message(LOG_ERROR, "Tasks", "A job failed: %s (for %s)", e.what(), result.name());
    } catch (...) {
        log_message(LOG_ERROR, "Tasks", "A job failed (for %s)", result.name());
    }
    return tr("Couldn't load this");
}

void hold(Pool pool, bool held) {
    WorkerPool& p = g_pools[pool];
    {
        std::lock_guard<std::mutex> lk(p.m);
        p.held = held;
    }
    if (!held) p.cv.notify_all();
}

void on_main(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(g_main_m);
    g_main.push_back(std::move(fn));
}

void pump() {
    std::vector<std::function<void()>> todo;
    {
        std::lock_guard<std::mutex> lk(g_main_m);
        todo.swap(g_main);
    }
    g_slowest = {};
    for (auto& fn : todo) {
        auto start = std::chrono::steady_clock::now();
        fn();
        double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (took > g_slowest.seconds) g_slowest = {&fn.target_type(), took};
    }
}

Slowest last_pump_slowest() { return g_slowest; }

}  // namespace tasks
