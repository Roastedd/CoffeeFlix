// The popular shelf of the YouTube page against a pretend YouTube (tools/tests/yt_load.py): how long it takes when some
// searches are slow, and what the next call gets. Prints "first <seconds> <items>" and "second <seconds> <items>".
// With "shared": several pages asking at once, one that is left, and answers that fail. Prints "<what> <seconds> <items>".
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "core/http.hpp"
#include "core/store.hpp"
#include "platform/platform.hpp"
#include "services/youtube.hpp"
#include "services/yt_feeds.hpp"
#include "services/yt_recs.hpp"

using Clock = std::chrono::steady_clock;
static double seconds(Clock::time_point from) { return std::chrono::duration<double>(Clock::now() - from).count(); }

static void timed(const char* what, const std::function<youtube::Results()>& ask) {
    const auto t0 = Clock::now();
    const youtube::Results r = ask();
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    std::printf("%s %.2f %zu %s\n", what, seconds(t0), r.items.size(), r.ok ? "ok" : "failed");
    std::fflush(stdout);
}
static void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static void shared() {
    const auto topic = [](const char* name, const char* query) { return [=] { return yt_recs::topic_feed(name, query); }; };
    // One topic's search hangs. Another topic's page doesn't wait for it, nor do two who want the same ask twice.
    const youtube::Alive page = std::make_shared<std::atomic<bool>>(true);
    std::thread hung([&] { timed("left", [&] { return yt_recs::topic_feed("Hung", "hang", page); }); });
    nap(300);
    timed("other", topic("Fine", "quick topic"));
    std::thread one([&] { timed("both", topic("Twice", "slow topic")); });
    nap(200);
    timed("both", topic("Twice", "slow topic"));
    one.join();
    // The page is left: its request ends, and so does the wait.
    const auto t0 = Clock::now();
    page->store(false);
    hung.join();
    std::printf("ended %.2f 0 ok\n", seconds(t0));
    // Taken over by whoever asks next (the search for it hangs once only).
    timed("again", topic("Hung", "hang"));
    // A failure that took its time is remembered: the next page isn't kept waiting for the same.
    timed("failure", topic("Broken", "broken"));
    timed("remembered", topic("Broken", "broken"));

    // The popular shelf: hangs whole, wanted by one page, then left, the workers and the gate are free at once.
    const youtube::Alive home = std::make_shared<std::atomic<bool>>(true);
    std::thread popular([&] { timed("popular-left", [&] { return youtube::trending(home); }); });
    nap(600);
    home->store(false);
    popular.join();
    nap(1300);  // (curl looks at the flag about once a second)
    timed("after", [] { return youtube::search("quick one"); });
    // Two pages want it at once: six searches, not twelve.
    std::thread first([] { timed("popular", [] { return youtube::trending(); }); });
    nap(100);
    timed("popular", [] { return youtube::trending(); });
    first.join();
}

int main(int argc, char** argv) {
    platform::init();
    store::load(platform::data_dir() + "/yt-load-test.json");
    http::init("", nullptr);
    if (argc > 1 && std::string(argv[1]) == "shared") {
        shared();
        std::fflush(stdout);
        std::_Exit(0);  // as the app ends: some searches are still on their way, on threads of their own
    }
    auto t0 = std::chrono::steady_clock::now();
    auto since = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    youtube::Results r = youtube::trending();
    std::printf("first %.2f %zu\n", since(), r.items.size());
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(14));  // the slow searches finish meanwhile
    t0 = std::chrono::steady_clock::now();
    r = youtube::trending();
    std::printf("second %.2f %zu\n", since(), r.items.size());
    return 0;
}
