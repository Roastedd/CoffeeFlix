// The thumbnail pack (core/thumb_pack.cpp): pictures found again, a changed source written over, forgotten ones gone, the
// file surviving a restart and a half-written end, tidying when it grows, failures remembered, and the old folder cleared.
//   make -f desktop.mk -f tools/tests/thumb_pack.mk thumb-pack-tests && COFFEEFLIX_DATA=$(mktemp -d) build-desktop/thumb-pack-test
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>
#include <thread>

#include "core/thumb_pack.hpp"
#include "core/util.hpp"
#include "platform/platform.hpp"

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failed++;
}
std::string picture(char fill, size_t n) { return std::string(n, fill); }
// A record written by hand, with the time it was "made" (the pack's own format: see core/thumb_pack.cpp).
void write_record(const std::string& path, uint64_t key, uint64_t stamp, uint32_t time, const std::string& bytes) {
    uint8_t h[28];
    auto u32 = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; i++) h[at + i] = (uint8_t)(v >> (8 * i)); };
    auto u64 = [&](size_t at, uint64_t v) { for (int i = 0; i < 8; i++) h[at + i] = (uint8_t)(v >> (8 * i)); };
    u32(0, 0x31505443);
    u64(4, key);
    u64(12, stamp);
    u32(20, time);
    u32(24, (uint32_t)bytes.size());
    std::ofstream f(path, std::ios::binary | std::ios::app);
    f.write((const char*)h, 28);
    f.write(bytes.data(), (std::streamsize)bytes.size());
}
long file_size(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 ? (long)st.st_size : -1;
}
}  // namespace

int main() {
    platform::init();
    const std::string dir = platform::data_dir();
    const std::string pack = dir + "/test.pack";
    std::remove(pack.c_str());
    thumb_pack::configure(pack, 1 << 20, 1000);

    std::string got;
    check(!thumb_pack::get(1, 100, got), "nothing there at first");
    thumb_pack::put(1, 100, picture('a', 5000));
    thumb_pack::put(2, 200, picture('b', 7000));
    check(thumb_pack::get(1, 100, got) && got == picture('a', 5000), "a picture comes back as it was put");
    check(thumb_pack::get(2, 200, got) && got == picture('b', 7000), "and another");
    check(!thumb_pack::get(1, 101, got), "a changed source (another stamp) is a miss");
    thumb_pack::put(1, 101, picture('c', 3000));
    check(thumb_pack::get(1, 101, got) && got == picture('c', 3000) && !thumb_pack::get(1, 100, got), "and is written over, not kept beside");
    check(thumb_pack::count() == 2, "two pictures");

    thumb_pack::forget(2);
    check(!thumb_pack::get(2, 200, got) && thumb_pack::count() == 1, "a forgotten one is gone");

    // a restart: the index is read from the file again
    const uint64_t size = thumb_pack::bytes();
    thumb_pack::configure(pack, 1 << 20, 1000);
    check(thumb_pack::get(1, 101, got) && got == picture('c', 3000), "the pictures survive a restart");
    check(!thumb_pack::get(2, 200, got), "and so does the forgetting");
    check(thumb_pack::bytes() == size && file_size(pack) == (long)size, "the file is as big as it says");

    // failures
    check(!thumb_pack::failed_recently(7, 70), "no failure noted yet");
    thumb_pack::put_failure(7, 70);
    check(thumb_pack::failed_recently(7, 70) && !thumb_pack::failed_recently(7, 71), "a failure is remembered for that stamp");
    thumb_pack::configure(pack, 1 << 20, 1000);
    check(thumb_pack::failed_recently(7, 70), "also after a restart");
    thumb_pack::put(7, 70, picture('d', 2000));
    check(!thumb_pack::failed_recently(7, 70) && thumb_pack::get(7, 70, got), "a picture made later replaces the failure");

    // a half-written end (the console switched off in a write)
    {
        std::ofstream f(pack, std::ios::binary | std::ios::app);
        f << "CTP1garbage that is not a whole record";
    }
    thumb_pack::configure(pack, 1 << 20, 1000);
    check(thumb_pack::get(1, 101, got) && thumb_pack::get(7, 70, got), "a damaged end doesn't hide what came before");
    thumb_pack::put(8, 80, picture('e', 1000));
    thumb_pack::configure(pack, 1 << 20, 1000);
    check(thumb_pack::get(8, 80, got) && thumb_pack::get(1, 101, got), "and the next picture is written where the good part ends");

    // too big: tidied, the newest kept, and what stays still reads right
    thumb_pack::configure(pack, 200 * 1024, 1000);
    for (uint64_t k = 100; k < 140; k++) thumb_pack::put(k, k, picture((char)('a' + k % 26), 10000));
    check(file_size(pack) >= 0 && (uint64_t)file_size(pack) <= 200 * 1024, "the file stays under its limit");
    bool newest = thumb_pack::get(139, 139, got) && got == picture((char)('a' + 139 % 26), 10000);
    check(newest, "the newest picture is kept");
    int kept = 0;
    for (uint64_t k = 100; k < 140; k++) kept += thumb_pack::get(k, k, got) && got == picture((char)('a' + k % 26), 10000);
    check(kept > 5 && kept < 40, "some of the oldest are dropped, the rest read back correctly");

    // too many entries
    thumb_pack::configure(pack, 40 << 20, 10);
    for (uint64_t k = 200; k < 230; k++) thumb_pack::put(k, k, picture('z', 100));
    check(thumb_pack::count() <= 10, "the number of pictures is limited too");

    // too large to be a small picture, and empty ones
    thumb_pack::configure(pack, 40 << 20, 1000);
    thumb_pack::put(500, 5, picture('x', 3 << 20));
    thumb_pack::put(501, 5, "");
    check(!thumb_pack::get(500, 5, got) && !thumb_pack::get(501, 5, got), "nothing silly is kept");

    // Age: old pictures are dropped by tidy(), fresh ones stay; one still being looked at is kept fresh by get().
    {
        thumb_pack::configure(pack, 40 << 20, 1000);
        thumb_pack::clear();
        thumb_pack::configure(pack, 40 << 20, 1000);
        const uint32_t now = (uint32_t)std::time(nullptr);
        write_record(pack, 1, 10, now - 40 * 86400, picture('o', 800));  // made 40 days ago
        write_record(pack, 2, 20, now - 10 * 86400, picture('m', 800));  // 10 days ago
        write_record(pack, 3, 30, now - 100, picture('n', 800));         // just now
        thumb_pack::configure(pack, 40 << 20, 1000);
        check(thumb_pack::count() == 3, "three pictures of different ages");
        check(thumb_pack::get(2, 20, got), "the ten days old one is read (and written afresh, being over a week old)");
        thumb_pack::tidy(30);
        check(!thumb_pack::get(1, 10, got) && thumb_pack::get(2, 20, got) && thumb_pack::get(3, 30, got), "tidy(30) drops the 40 days old one only");
        thumb_pack::configure(pack, 40 << 20, 1000);
        check(thumb_pack::count() == 2 && thumb_pack::get(2, 20, got) && got == picture('m', 800), "and that holds after a restart");
        thumb_pack::tidy(1);
        check(thumb_pack::count() == 2 || thumb_pack::count() == 1, "a one day limit keeps what was read this run");
    }

    // Dropping old ones means copying the rest: only when they are a fifth of the file.
    {
        thumb_pack::configure(pack, 40 << 20, 1000);
        thumb_pack::clear();
        const uint32_t now = (uint32_t)std::time(nullptr);
        for (uint64_t k = 1; k <= 20; k++) write_record(pack, k, k, k <= 2 ? now - 40 * 86400 : now, picture('p', 1000));
        thumb_pack::configure(pack, 40 << 20, 1000);
        thumb_pack::tidy(30);
        check(thumb_pack::count() == 20, "two old pictures of twenty aren't worth copying the rest for");
        for (uint64_t k = 21; k <= 25; k++) write_record(pack, k, k, now - 40 * 86400, picture('p', 1000));
        thumb_pack::configure(pack, 40 << 20, 1000);
        thumb_pack::tidy(30);
        check(thumb_pack::count() == 18 && file_size(pack) == 18 * 1028, "seven of twenty-five are");
    }

    // The size for the main thread: known once the file has been read, and never waited for.
    {
        const uint64_t size_was = thumb_pack::bytes();
        thumb_pack::configure(pack, 40 << 20, 1000);
        check(!thumb_pack::size_known() && thumb_pack::bytes() == 0, "the size isn't known before the file is read, and asking doesn't read it");
        thumb_pack::tidy(30);
        check(thumb_pack::size_known() && thumb_pack::bytes() == size_was, "tidying at the start reads it");
        std::atomic<bool> stop{false};
        std::thread busy([&] {  // the lock held nearly all the time, as by a pack being copied
            for (uint64_t k = 1000; !stop; k++) thumb_pack::put(k, k, picture('q', 1 << 20));
        });
        double slowest = 0;
        for (int i = 0; i < 200; i++) {
            const auto t = std::chrono::steady_clock::now();
            thumb_pack::bytes();
            slowest = std::max(slowest, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        stop = true;
        busy.join();
        std::printf("slowest answer %.3f ms\n", slowest);
        check(slowest < 5, "asking for the size doesn't wait for the file");
        thumb_pack::configure(pack, 40 << 20, 1000);
    }

    // The index file: used at the next start, never believed when it isn't of this pack.
    {
        const std::string idx = pack + ".idx";
        const std::string kept_idx = dir + "/kept.idx";
        auto restart = [&] { thumb_pack::configure(pack, 40 << 20, 100000); };
        auto all_right = [&](uint64_t from, uint64_t to) {
            for (uint64_t k = from; k < to; k++)
                if (!thumb_pack::get(k, k, got) || got != picture((char)('a' + k % 26), 500 + k)) return false;
            return true;
        };
        auto add = [&](uint64_t from, uint64_t to) { for (uint64_t k = from; k < to; k++) thumb_pack::put(k, k, picture((char)('a' + k % 26), 500 + k)); };
        auto spoil = [](const std::string& path, long at) {
            std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
            f.seekg(at); const char c = (char)f.get(); f.seekp(at); f.put((char)(c ^ 0x5A));
        };
        restart();
        thumb_pack::clear();
        restart();
        add(1, 11);
        check(file_size(idx) < 0, "ten pictures aren't worth an index file");
        add(11, 301);
        check(file_size(idx) > 0, "three hundred are");
        restart();
        check(thumb_pack::count() == 300 && all_right(1, 301), "after a restart the index and the records since give every picture");

        // Proof that it is used: a header in the part it covers is spoiled, which stops a reading of the pack itself right there.
        restart();
        spoil(pack, 0);
        check(thumb_pack::count() == 300 && all_right(2, 301), "the records it covers aren't read again at the start");
        check(!thumb_pack::get(1, 1, got) && all_right(2, 301), "a picture whose record is damaged isn't shown, and costs no other");
        thumb_pack::put(1, 1, picture('b', 501));
        restart();
        check(thumb_pack::count() == 300 && all_right(1, 301), "and it is kept again once it was made again");

        thumb_pack::clear();
        check(file_size(idx) < 0, "clearing removes the index file");
        restart();
        add(1, 301);
        thumb_pack::forget(5);
        thumb_pack::put(6, 66, picture('x', 900));
        restart();
        check(!thumb_pack::get(5, 5, got) && thumb_pack::get(6, 66, got) && got == picture('x', 900) && thumb_pack::count() == 299,
              "forgotten and changed since the index was written: as in the pack");

        spoil(idx, 1000);
        restart();
        check(thumb_pack::count() == 299 && all_right(7, 301), "a damaged index file is ignored");
        check(file_size(idx) > 0, "and written again");
        { std::ofstream f(idx, std::ios::binary | std::ios::trunc); f << "CTI1"; }
        restart();
        check(thumb_pack::count() == 299 && all_right(7, 301), "a cut one too");

        // Of another pack: an older version of the app cleared or tidied it and knew nothing of the index.
        std::rename(idx.c_str(), kept_idx.c_str());
        thumb_pack::clear();
        restart();
        for (uint64_t k = 1; k <= 400; k++) thumb_pack::put(k, k, picture('n', 700));
        restart();
        std::remove(idx.c_str());
        std::rename(kept_idx.c_str(), idx.c_str());
        check(thumb_pack::count() == 400 && thumb_pack::get(9, 9, got) && got == picture('n', 700), "an index of an earlier pack is ignored");

        // The pack lost its end (power cut): shorter than the index says.
        thumb_pack::clear();
        restart();
        add(1, 301);
        restart();
        check(truncate(pack.c_str(), 20000) == 0 && thumb_pack::count() > 10 && thumb_pack::count() < 100 && all_right(1, 11), "a pack that lost its end: what is left of it");
        add(400, 420);
        restart();
        check(all_right(1, 11) && all_right(400, 420), "and it goes on from there");
    }

    // A pack being copied: the pictures come meanwhile, and what is added or forgotten then is right afterwards.
    {
        thumb_pack::configure(pack, 60 << 20, 100000);
        thumb_pack::clear();
        const uint32_t now = (uint32_t)std::time(nullptr);
        for (uint64_t k = 1; k <= 3000; k++) write_record(pack, k, k, k <= 1000 ? now - 40 * 86400 : now, picture((char)('a' + k % 26), 10000));
        thumb_pack::configure(pack, 60 << 20, 100000);
        thumb_pack::count();
        std::atomic<bool> done{false};
        std::thread tidying([&] { thumb_pack::tidy(30); done = true; });
        double slowest = 0;
        int asked = 0, wrong = 0;
        uint64_t added = 5000;
        for (uint64_t k = 1001; !done; k++) {
            const uint64_t want = 1001 + (k * 37) % 1900;
            const auto t = std::chrono::steady_clock::now();
            const bool found = thumb_pack::get(want, want, got);
            slowest = std::max(slowest, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
            if (!found || got != picture((char)('a' + want % 26), 10000)) wrong++;
            asked++;
            if (asked % 20 == 0) { thumb_pack::put(added, added, picture('w', 3000)); added++; }
            if (asked == 30) { thumb_pack::forget(2950); thumb_pack::forget(3000); thumb_pack::put(2951, 7, picture('v', 100)); }
        }
        tidying.join();
        std::printf("%d pictures read during the copy (%d wrong), %d added, slowest %.1f ms\n", asked, wrong, (int)(added - 5000), slowest);
        check(asked > 30 && wrong == 0, "pictures are given while the pack is copied");
        auto right = [&] {
            if (thumb_pack::get(1, 1, got) || thumb_pack::get(2950, 2950, got) || thumb_pack::get(3000, 3000, got)) return false;
            if (!thumb_pack::get(2951, 7, got) || got != picture('v', 100)) return false;
            for (uint64_t k = 5000; k < added; k++) if (!thumb_pack::get(k, k, got) || got != picture('w', 3000)) return false;
            for (uint64_t k = 1001; k < 2950; k++) if (!thumb_pack::get(k, k, got) || got != picture((char)('a' + k % 26), 10000)) return false;
            return thumb_pack::count() == 1998 + (size_t)(added - 5000);
        };
        check(right(), "added, changed and forgotten during the copy: right afterwards");
        thumb_pack::configure(pack, 60 << 20, 100000);
        check(right(), "and after a restart");
        std::remove((pack + ".idx").c_str());
        thumb_pack::configure(pack, 60 << 20, 100000);
        check(right(), "and read from the pack itself");

        // Cleared in the middle of it.
        thumb_pack::clear();
        for (uint64_t k = 1; k <= 3000; k++) write_record(pack, k, k, k <= 1000 ? now - 40 * 86400 : now, picture('c', 10000));
        thumb_pack::configure(pack, 60 << 20, 100000);
        thumb_pack::count();
        done = false;
        std::thread again([&] { thumb_pack::tidy(30); done = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        const bool during = !done;
        thumb_pack::clear();
        again.join();
        std::printf("cleared during the copy: %s\n", during ? "yes" : "no (it was over already)");
        check(thumb_pack::count() == 0 && file_size(pack + ".new") < 0 && file_size(pack) <= 0, "clearing during a copy: nothing comes back");
        thumb_pack::put(1, 1, picture('k', 100));
        check(thumb_pack::get(1, 1, got) && thumb_pack::count() == 1, "and it goes on as an empty one");
    }

    thumb_pack::clear();
    check(thumb_pack::size_known() && thumb_pack::bytes() == 0, "a cleared pack is known to be empty");
    check(file_size(pack) < 0 && thumb_pack::count() == 0, "clearing removes the file");

    // the old folder: its files go, other things stay, and an empty folder goes too
    thumb_pack::configure("", 40 << 20, 1000);
    const std::string old_dir = dir + "/thumbs";
    util::make_dirs(old_dir);
    for (const char* n : {"da00e1af7d05f275-320-o1.jpg", "da00e1af7d05f275-320-o1.meta", "da00e1af7d05f275-320-o1-fail", "0123456789abcdef.jpg"})
        std::ofstream(old_dir + "/" + n) << "x";
    std::ofstream(old_dir + "/readme.txt") << "mine";
    thumb_pack::remove_old_folder();
    check(!util::file_exists(old_dir + "/0123456789abcdef.jpg") && !util::file_exists(old_dir + "/da00e1af7d05f275-320-o1.meta"), "the old thumbnail files are removed");
    check(util::file_exists(old_dir + "/readme.txt"), "a file that is not ours stays (and so does its folder)");
    std::remove((old_dir + "/readme.txt").c_str());
    thumb_pack::remove_old_folder();
    check(!util::file_exists(old_dir), "an empty old folder is removed");

    std::printf("%s\n", g_failed ? "FAILED" : "ALL PASSED");
    return g_failed ? 1 : 0;
}
