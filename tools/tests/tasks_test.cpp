// Background jobs: one that throws still answers its page (when its result can say that it failed), the card's own worker is not
// held up by the network's, keeps its jobs in order, and the settings are saved while every other worker waits for a server.
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"

static int g_failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

static bool pump_until(const std::function<bool()>& done, int ms) {
    for (int waited = 0; waited < ms && !done(); waited += 5) {
        tasks::pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

struct Page { bool ok = true; std::string error; std::vector<int> items{1}; };  // (`ok` true from the start: must not read as an answer)
struct Plain { bool ok = false; int n = 0; };
struct Silent { int n = 7; };
struct Reason { std::string error; int n = 7; };
struct Method { bool ok() const { return true; } };


static void throwing() {
    CHECK(!tasks::failed_result<std::string>("x"));             // "" is "no error" to the updater
    CHECK(!tasks::failed_result<std::shared_ptr<Page>>("x"));   // followed at once by the IPTV page
    CHECK(!tasks::failed_result<int>("x"));
    CHECK(!tasks::failed_result<Method>("x"));
    CHECK(tasks::failed_result<Reason>("x")->error == "x");

    tasks::Scope scope;
    int pages = 0, plains = 0, lists = 0, silent = 0, given = 0, text = 0;
    scope.run<Page>([]() -> Page { throw std::bad_alloc(); }, [&](Page p) { pages += !p.ok && !p.error.empty(); });
    scope.run<Page>([]() -> Page { throw 5; }, [&](Page p) { pages += !p.ok && !p.error.empty(); });
    scope.run<Plain>([]() -> Plain { throw std::runtime_error("no thread"); }, [&](Plain p) { plains += !p.ok; });
    scope.run<std::vector<int>>([]() -> std::vector<int> { throw std::bad_alloc(); }, [&](std::vector<int> v) { lists += v.empty(); });
    scope.run<Silent>([]() -> Silent { throw std::bad_alloc(); }, [&](Silent) { silent++; });
    scope.run<std::string>([]() -> std::string { throw std::bad_alloc(); }, [&](std::string) { text++; });
    scope.run_or<std::string>("it failed", []() -> std::string { throw std::bad_alloc(); }, [&](std::string s) { given += s == "it failed"; });
    scope.run_or<std::string>("it failed", [] { return std::string("fine"); }, [&](std::string s) { given += s == "fine"; });
    tasks::submit(tasks::API, []() -> std::function<void()> { throw std::runtime_error("a bare job"); });
    CHECK(pump_until([&] { return pages == 2 && plains == 1 && lists == 1 && given == 2; }, 3000));
    pump_until([] { return false; }, 100);
    CHECK(silent == 0 && text == 0);  // no answer made up

    // A page that is gone gets none either.
    int gone = 0;
    {
        tasks::Scope left;
        left.run<Page>([]() -> Page {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            throw std::bad_alloc();
        }, [&](Page) { gone++; });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    pump_until([] { return false; }, 200);
    CHECK(gone == 0);
    std::printf("PASS a job that throws answers its page, or logs when it can't\n");
}

static void lanes(const std::string& dir) {
    std::atomic<bool> let_go{false};
    std::atomic<int> stuck{0};
    for (int i = 0; i < 6; i++)  // more than there are workers
        tasks::submit(tasks::API, [&]() -> std::function<void()> {
            stuck++;
            while (!let_go) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return nullptr;
        });
    CHECK(pump_until([&] { return stuck == 3; }, 2000));
    tasks::hold(tasks::API, true);  // a video is starting

    tasks::Scope scope;
    std::vector<int> order;
    for (int i = 0; i < 20; i++)
        scope.run<int>([i] {
            std::this_thread::sleep_for(std::chrono::milliseconds(i % 3 ? 0 : 4));
            return i;
        }, [&](int n) { order.push_back(n); }, tasks::LOCAL);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(pump_until([&] { return order.size() == 20; }, 2000));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    for (int i = 0; i < (int)order.size(); i++) CHECK(order[i] == i);
    CHECK(stuck == 3);
    std::printf("PASS the card's jobs run in order while every network worker waits (%.0f ms)\n", ms);

    // The settings, by the frame loop's own way of saving.
    const std::string path = dir + "/tasks-test.json";
    store::load(path);
    store::set_str("tasks_test", "saved");
    const auto saved = [&] {
        store::tick();
        std::string text;
        return util::read_file(path, text) && text.find("\"saved\"") != std::string::npos;
    };
    CHECK(pump_until(saved, 6000));
    // A save that couldn't be written (the folder is gone) is tried again, and the next change is saved.
    store::load(dir + "/file/state.json");
    CHECK(util::write_file_atomic(dir + "/file", "in the way"));
    store::set_str("tasks_test", "later");
    pump_until([] { store::tick(); return false; }, 4500);
    std::remove((dir + "/file").c_str());
    std::string text;
    CHECK(pump_until([&] {
        store::tick();
        return util::read_file(dir + "/file/state.json", text) && text.find("\"later\"") != std::string::npos;
    }, 9000));
    std::printf("PASS settings are saved meanwhile, and again after a save that failed\n");

    tasks::hold(tasks::API, false);
    let_go = true;
    CHECK(pump_until([&] { return stuck == 6; }, 2000));
}

int main() {
    std::string dir = "/tmp/coffee-tasks-test-XXXXXX";
    if (!mkdtemp(dir.data())) return 2;
    tasks::init();
    throwing();
    lanes(dir);
    CHECK(tasks::shutdown(2000));
    if (g_failures) return 1;
    std::printf("tasks: all good\n");
    return 0;
}
