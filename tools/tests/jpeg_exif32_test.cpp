// EXIF blocks made to break the reader, read as the Wii U reads them: with a size_t of 32 bits, where an offset near 4 GB plus a
// length wraps round to a small number. jpeg_tools.cpp is compiled in here with that size_t, and each block is read from the end of a
// page with nothing mapped after it, nor before its first one: a step outside ends the test with a signal.
//   make -f desktop.mk -f tools/tests/jpeg_exif32.mk jpeg-exif32-tests && build-desktop/jpeg-exif32-test
#include <SDL2/SDL.h>
#include <jpeglib.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <utility>
#include <vector>

#define size_t uint32_t
#include "../../src/gfx/jpeg_tools.cpp"
#undef size_t

static std::string le16(uint32_t v) { return std::string{(char)v, (char)(v >> 8)}; }
static std::string le32(uint32_t v) { return le16(v & 0xffff) + le16(v >> 16); }
static std::string entry(uint32_t tag, uint32_t type, uint32_t count, uint32_t value) { return le16(tag) + le16(type) + le32(count) + le32(value); }

static std::string tiff(uint32_t ifd0, const std::string& rest) { return std::string("II*\0", 4) + le32(ifd0) + rest; }

int main() {
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
        failed += !ok;
    };
    const long page = sysconf(_SC_PAGESIZE);
    unsigned char* const room = (unsigned char*)mmap(nullptr, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (room == MAP_FAILED || mprotect(room + page, page, PROT_READ | PROT_WRITE) != 0) return 2;
    auto read = [&](const std::string& tiff) {
        const std::string seg = std::string("Exif\0\0", 6) + tiff;
        unsigned char* const at = room + 2 * page - seg.size();
        std::memcpy(at, seg.data(), seg.size());
        jpeg_tools::Info info;
        jpeg_tools::parse_exif(at, (uint32_t)seg.size(), 0, info);
        if (info.thumb_length && info.thumb_offset + (uint64_t)info.thumb_length > seg.size()) std::abort();
        return info;
    };
    const std::string pad(64, 'x');

    jpeg_tools::Info info = read(tiff(8, le16(1) + entry(0x0110, 2, 8, 26) + le32(0) + "Pixel 8" + std::string(1, '\0') + pad));
    check(info.camera == "Pixel 8", "an honest one is read");
    info = read(tiff(8, le16(1) + entry(0x0110, 2, 0x10000010, 0xF0000000) + le32(0) + pad));
    check(info.camera.empty(), "a text far outside whose offset and length add up to a small number is not");
    info = read(tiff(8, le16(1) + entry(0x0110, 2, 0xFFFFFFFF, 2) + le32(0) + pad));
    check(info.camera.empty(), "nor one of 4 GB");
    for (uint32_t at : {0xFFFFFFFFu, 0xFFFFFFFEu, 0xFFFFFFF0u, 0x80000000u, 70u, 71u, 72u}) read(tiff(at, pad));
    check(true, "a directory outside the block is left alone");
    info = read(tiff(8, le16(0) + le32(14) + le16(2) + entry(0x0201, 4, 1, 0xFFFFFF00) + entry(0x0202, 4, 1, 0x00000140) + le32(0) + pad));
    check(info.thumb_length == 0, "nor is a preview outside it taken");

    std::mt19937 rng(11);
    for (int i = 0; i < 200000; i++) {  // the same blocks with random numbers in them
        std::string t = tiff(8, le16(3) + entry(0x0110, 2, rng(), rng()) + entry(0x8769, 4, 1, rng() % 90) + entry(0x0132, 2, rng() % 80, rng() % 90) + le32(rng() % 90) + pad);
        for (int k = 0; k < 4; k++) t[8 + rng() % (t.size() - 8)] = (char)(rng() % 3 ? 0xff : rng());
        read(t);
    }
    check(true, "200000 damaged ones are read without a step outside");
    return failed ? 1 : 0;
}
