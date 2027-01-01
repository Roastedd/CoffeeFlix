// Background work with main-thread completion callbacks.
//
//   tasks::Scope scope;   // member of a screen
//   scope.run<Results>([]{ return api::search("cats"); },
//                      [this](Results r){ results = std::move(r); });
//
// The completion runs on the main thread during tasks::pump(), and is skipped
// if the Scope was destroyed (e.g. the user left the screen) in the meantime.
//
// Work that throws (no memory for a big answer, no thread to be had) still answers when its result can say that it failed:
// see Scope::run and Scope::run_or.
#pragma once

#include <atomic>
#include <concepts>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

namespace tasks {

// API: requests to the network, and anything that may take long. IMAGES: pictures. LOCAL: short work on the card (the store's
// saves, folder listings, kept answers), one job after the other in the order asked for, so that it never waits for a server
// that doesn't answer. Nothing that uses the network or takes more than a moment belongs there: the saves wait behind it.
enum Pool { API, IMAGES, LOCAL, POOLS };

void init();
// Ends the workers, once what they are doing is done. With a limit (milliseconds), false when one of them has not ended by then: ask again,
// and leave alone what they may still be using.
bool shutdown(int wait_ms = -1);
void pump();  // main thread, once per frame
// The slowest callback the last pump() ran, for the log: what it was and how long it took.
struct Slowest {
    const std::type_info* type = nullptr;
    double seconds = 0;
};
Slowest last_pump_slowest();

// Low-level: run `work` on a worker, then `done` on the main thread.
void submit(Pool pool, std::function<std::function<void()>()> work);
void on_main(std::function<void()> fn);  // thread-safe
// While held, a pool's workers start nothing new (jobs already running carry on).
void hold(Pool pool, bool held);

// Called while handling what a job threw: writes it to the log (`result` is what the job was to make) and returns the words
// for the screen.
std::string job_threw(const std::type_info& result);

template <typename T>
constexpr bool is_list = false;
template <typename E>
constexpr bool is_list<std::vector<E>> = true;

// What the screen gets when the work threw. Only a result that can say so is made up: one with a bool `ok` (false then) or a
// string `error` (with the reason), or a list (nothing in it). Any other would be taken for a real answer: an empty string is
// "no error" to the updater, a null pointer is followed. For those: null here, and Scope::run_or.
template <typename T>
std::shared_ptr<T> failed_result(const std::string& why) {
    if constexpr (std::is_default_constructible_v<T>) {
        constexpr bool has_ok = requires(T& t) { { t.ok } -> std::same_as<bool&>; };
        constexpr bool has_error = requires(T& t) { { t.error } -> std::same_as<std::string&>; };
        if constexpr (has_ok || has_error || is_list<T>) {
            auto result = std::make_shared<T>();
            if constexpr (has_ok) result->ok = false;
            if constexpr (has_error) result->error = why;
            return result;
        }
    }
    return nullptr;
}

class Scope {
public:
    Scope() : alive_(std::make_shared<std::atomic<bool>>(true)) {}
    ~Scope() { alive_->store(false); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    // `done` gets what `work` returned, or a failed T when it threw (failed_result). A T that can't say it failed gets no
    // answer then, only a line in the log: use run_or when the screen waits for it.
    template <typename T, typename Work, typename Done>
    void run(Work work, Done done, Pool pool = API) {
        start<T>(std::move(work), std::move(done), [](const std::string& why) { return failed_result<T>(why); }, pool);
    }

    // As run(), with the answer to give when the work threw.
    template <typename T, typename Work, typename Done>
    void run_or(T failed, Work work, Done done, Pool pool = API) {
        start<T>(std::move(work), std::move(done),
                 [failed = std::make_shared<T>(std::move(failed))](const std::string&) { return failed; }, pool);
    }

    // Invalidate all in-flight completions (e.g. a new search replaces the old).
    void reset() {
        alive_->store(false);
        alive_ = std::make_shared<std::atomic<bool>>(true);
    }

    std::shared_ptr<std::atomic<bool>> token() const { return alive_; }

private:
    template <typename T, typename Work, typename Done, typename Failed>
    void start(Work work, Done done, Failed failed, Pool pool) {
        std::weak_ptr<std::atomic<bool>> weak = alive_;
        submit(pool, [work = std::move(work), done = std::move(done), failed = std::move(failed), weak]() mutable -> std::function<void()> {
            {
                auto a = weak.lock();
                if (!a || !a->load()) return nullptr;  // cancelled before starting
            }
            std::shared_ptr<T> result;
            try {
                result = std::make_shared<T>(work());
            } catch (...) {
                result = failed(job_threw(typeid(T)));
                if (!result) return nullptr;
            }
            return [done = std::move(done), result, weak]() mutable {
                auto a = weak.lock();
                if (a && a->load()) done(std::move(*result));
            };
        });
    }

    std::shared_ptr<std::atomic<bool>> alive_;
};

}  // namespace tasks
