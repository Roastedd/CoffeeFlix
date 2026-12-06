#include "core/io_marker.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace iomark {

namespace {

constexpr int SLOTS = 12;

struct Slot {
    std::atomic<int> taken{0};
    std::atomic<uint32_t> since_ms{0};
    char what[12] = "";
    char path[80] = "";
};

Slot* slots() {
    static Slot* s = new Slot[SLOTS];   // never freed: the black box may read it as the process ends
    return s;
}

uint32_t now_ms() {
    return (uint32_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

Scope::Scope(const char* what, const char* path) : slot_(-1) {
    Slot* s = slots();
    for (int i = 0; i < SLOTS; i++) {
        if (s[i].taken.exchange(1) != 0) continue;
        std::snprintf(s[i].what, sizeof(s[i].what), "%s", what ? what : "");
        // the end of a long path says more than its start
        const size_t n = path ? std::strlen(path) : 0;
        std::snprintf(s[i].path, sizeof(s[i].path), "%s", path ? path + (n > sizeof(s[i].path) - 1 ? n - (sizeof(s[i].path) - 1) : 0) : "");
        s[i].since_ms.store(now_ms());
        slot_ = i;
        return;
    }
}

Scope::~Scope() {
    if (slot_ >= 0) slots()[slot_].taken.store(0);
}

size_t describe(char* out, size_t size) {
    size_t used = 0;
    Slot* s = slots();
    const uint32_t now = now_ms();
    for (int i = 0; i < SLOTS && used + 1 < size; i++) {
        if (!s[i].taken.load()) continue;
        const uint32_t ms = now - s[i].since_ms.load();
        const int n = std::snprintf(out + used, size - used, "  io: %s %s %u.%03u s\n", s[i].what, s[i].path, (unsigned)(ms / 1000),
                                    (unsigned)(ms % 1000));
        if (n > 0) used = used + (size_t)n < size ? used + (size_t)n : size - 1;
    }
    return used;
}

}  // namespace iomark
