#include "gfx/thumb_cache.hpp"

#include "core/io_marker.hpp"

#include <sys/stat.h>

#include <cstdio>

#include "core/thumb_pack.hpp"
#include "core/util.hpp"
#include "gfx/jpeg_tools.hpp"

namespace thumb_cache {

namespace {

// What the picture is of (the file and the size shown), and what the file looked like when it was made (so a changed photo
// is written over, not kept beside).
bool keys(const std::string& path, int max_w, int max_h, uint64_t& key, uint64_t& stamp) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return false;
    key = util::hash64(path + "|" + std::to_string(max_w) + "x" + std::to_string(max_h) + "|photo");
    stamp = util::hash64(std::to_string((long long)st.st_size) + "|" + std::to_string((long long)st.st_mtime));
    return true;
}

}  // namespace

std::string lookup(const std::string& path, int max_w, int max_h) {
    uint64_t key, stamp;
    std::string data;
    if (!keys(path, max_w, max_h, key, stamp) || !thumb_pack::get(key, stamp, data) || !jpeg_tools::is_jpeg(data)) return "";
    return data;
}

void store(const std::string& path, int max_w, int max_h, SDL_Surface* s) {
    if (!s || s->w * s->h < 64 * 64) return;  // a picture that small is as quick to decode as to read
    uint64_t key, stamp;
    if (!keys(path, max_w, max_h, key, stamp)) return;
    const std::string jpg = jpeg_tools::encode(s, 82);
    if (!jpg.empty()) thumb_pack::put(key, stamp, jpg);
}

std::string read_prefix(const std::string& path, size_t bytes) {
    iomark::Scope io("prefix", path.c_str());
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    std::string out(bytes, '\0');
    out.resize(fread(&out[0], 1, bytes, f));
    fclose(f);
    return out;
}

void set_limit(size_t files) { thumb_pack::configure("", 40ull << 20, files); }

}  // namespace thumb_cache
