#include "player/vob_io.hpp"

extern "C" {
#include <libavformat/avformat.h>
}

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <memory>
#include <vector>

#include "core/i18n.hpp"

namespace player {

namespace {

constexpr int BUFFER_SIZE = 128 << 10;  // large reads suit the SD card and USB sticks

struct Part {
    std::string path;
    int64_t size = 0;
};

struct VobStream {
    std::vector<Part> parts;
    int64_t total = 0, pos = 0;
    int fd = -1;
    size_t open_part = 0;
    const std::atomic<bool>* abort = nullptr;

    ~VobStream() {
        if (fd >= 0) close(fd);
    }
};

// Where the file name starts, and the position of its part digit when it reads VTS_nn_k.VOB (k = 1..9), else npos.
size_t part_digit(const std::string& path, size_t& name_at) {
    name_at = path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/') + 1;
    const std::string n = path.substr(name_at);
    if (n.size() != 12) return std::string::npos;
    std::string up;
    for (char c : n) up += (char)std::toupper((unsigned char)c);
    if (up.compare(0, 4, "VTS_") != 0 || !std::isdigit((unsigned char)up[4]) || !std::isdigit((unsigned char)up[5]) ||
        up[6] != '_' || up[7] < '1' || up[7] > '9' || up.compare(8, 4, ".VOB") != 0)
        return std::string::npos;
    return name_at + 7;
}

bool file_size(const std::string& path, int64_t& size) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    size = (int64_t)st.st_size;
    return true;
}

// The picked part and the ones after it, as far as they are there.
std::vector<Part> parts_of(const std::string& path) {
    std::vector<Part> out;
    size_t name_at;
    const size_t digit = part_digit(path, name_at);
    if (digit == std::string::npos) return out;
    for (char k = path[digit]; k <= '9'; k++) {
        Part p;
        p.path = path;
        p.path[digit] = k;
        if (!file_size(p.path, p.size)) break;
        out.push_back(std::move(p));
    }
    return out;
}

int read_packet(void* opaque, uint8_t* buf, int size) {
    auto* s = (VobStream*)opaque;
    if (s->abort && s->abort->load()) return AVERROR_EXIT;
    if (s->pos >= s->total) return AVERROR_EOF;
    int64_t start = 0;
    size_t i = 0;
    while (i + 1 < s->parts.size() && s->pos >= start + s->parts[i].size) start += s->parts[i++].size;
    if (s->fd < 0 || s->open_part != i) {
        if (s->fd >= 0) close(s->fd);
        s->fd = open(s->parts[i].path.c_str(), O_RDONLY);
        s->open_part = i;
        if (s->fd < 0) return AVERROR(EIO);
    }
    int64_t left = start + s->parts[i].size - s->pos;
    if (left < size) size = (int)left;
    if (lseek(s->fd, (off_t)(s->pos - start), SEEK_SET) < 0) return AVERROR(EIO);
    ssize_t n = read(s->fd, buf, (size_t)size);
    if (n < 0) return AVERROR(EIO);
    if (n == 0) return AVERROR_EOF;  // a file shorter than the disc said
    s->pos += n;
    return (int)n;
}

int64_t seek(void* opaque, int64_t offset, int whence) {
    auto* s = (VobStream*)opaque;
    if (whence & AVSEEK_SIZE) return s->total;
    int64_t to;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: to = offset; break;
        case SEEK_CUR: to = s->pos + offset; break;
        case SEEK_END: to = s->total + offset; break;
        default: return AVERROR(EINVAL);
    }
    if (to < 0) return AVERROR(EINVAL);
    s->pos = to > s->total ? s->total : to;
    return s->pos;
}

}  // namespace

bool vob_has_more_parts(const std::string& path) { return parts_of(path).size() > 1; }

AVIOContext* vob_io_open(const std::string& path, const std::atomic<bool>* abort, std::string& error) {
    auto s = std::make_unique<VobStream>();
    s->abort = abort;
    s->parts = parts_of(path);
    if (s->parts.size() < 2) return nullptr;
    for (const Part& p : s->parts) s->total += p.size;
    uint8_t* buf = (uint8_t*)av_malloc(BUFFER_SIZE);
    AVIOContext* pb = buf ? avio_alloc_context(buf, BUFFER_SIZE, 0, s.get(), read_packet, nullptr, seek) : nullptr;
    if (!pb) {
        av_free(buf);
        error = tr("Out of memory");
        return nullptr;
    }
    s.release();  // owned by pb until vob_io_free()
    return pb;
}

bool vob_io_free(AVIOContext* pb) {
    if (!pb || pb->read_packet != read_packet) return false;
    delete (VobStream*)pb->opaque;
    av_freep(&pb->buffer);  // FFmpeg may have replaced the original buffer
    avio_context_free(&pb);
    return true;
}

}  // namespace player
