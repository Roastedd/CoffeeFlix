#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

#include "storage/blockdev.hpp"

namespace storage {

namespace {

constexpr size_t CHUNK = 32 * 1024;       // cached piece: a few FAT sectors, a small directory
constexpr size_t MAX_CHUNKS = 24;         // 768 KB of recent metadata
constexpr size_t DIRECT_FROM = 16 * 1024; // a read at least this long skips the cache (file data)
constexpr int GIVE_UP_AFTER = 3;          // failed reads in a row (each after its retries) before the disk counts as gone
constexpr int SPIN_UP_SECONDS = 30;       // how long a disk that says "not ready" is waited for (a sleeping hard disk takes 5-10 s)
constexpr int ERROR_RETRIES = 3;          // another error: tried again after 100, 200 and 400 ms, then it counts

}  // namespace

Disk::Disk(std::shared_ptr<BlockDevice> device) : dev_(std::move(device)) {
    sector_ = dev_->sector_size();
    size_ = dev_->sector_count() * sector_;
}

static int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool Disk::read_recently(int ms) const {
    const uint32_t at = last_ok_ms_.load();
    return at != 0 && (uint32_t)now_ms() - at < (uint32_t)ms;
}

Disk::Stats Disk::stats() const {
    std::lock_guard<std::mutex> lk(io_);
    return stats_;
}

int Disk::device_read(uint64_t lba, uint32_t count, void* out) {
    if (dead()) return -ENODEV;
    stats_.requests++;
    int r = dev_->read(lba, count, out);
    // Best practice for disks on a bus that can hiccup: a drive that is spinning up is waited for (not a failure), and a
    // read that failed once is tried again a few times before it counts. A disk that is gone (ENODEV) fails at once, and
    // so does anything once the disk was killed (the app closing, the drive pulled).
    const auto started = std::chrono::steady_clock::now();
    int error_tries = 0;
    while (r != 0 && r != -ENODEV && !dead()) {
        if (r == -EAGAIN) {
            if (std::chrono::steady_clock::now() - started > std::chrono::seconds(SPIN_UP_SECONDS)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        } else {
            if (++error_tries > ERROR_RETRIES) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50 << error_tries));  // 100, 200, 400
        }
        stats_.retries++;
        r = dev_->read(lba, count, out);
    }
    if (r == 0) {
        consecutive_failures_ = 0;
        last_ok_ms_ = (uint32_t)now_ms() | 1u;  // never 0, which means "never"
        stats_.bytes += (uint64_t)count * sector_;
        return 0;
    }
    stats_.failures++;
    last_ok_ms_ = 0;  // a failed read ends "it just answered": the next look pings the device instead of trusting an old read
    if (r == -EAGAIN) return -EIO;  // never ready in 30 s: this read fails, but the disk is not called gone for it
    if (r == -ENODEV || ++consecutive_failures_ >= GIVE_UP_AFTER) dead_ = true;
    return r;
}

int Disk::ping(void* first_sector) {
    std::lock_guard<std::mutex> lk(io_);
    if (killed_) return -ENODEV;
    std::vector<uint8_t> buf(sector_);
    const int r = dev_->read(0, 1, buf.data());  // the device itself, even when the disk went dead from failures
    if (r != 0) {
        if (r != -EAGAIN) stats_.failures++;  // not ready is a disk spinning up, not a failure
        return r;
    }
    if (dead_) {
        dead_ = false;
        consecutive_failures_ = 0;
        chunks_.clear();  // what was cached may be from before
    }
    std::memcpy(first_sector, buf.data(), std::min<size_t>(sector_, 512));
    return 0;
}

int Disk::load_chunk(Chunk& c, uint64_t index) {
    const uint64_t start = index * CHUNK;
    size_t bytes = CHUNK;
    if (size_) {
        if (start >= size_) return -ERANGE;
        bytes = (size_t)std::min<uint64_t>(CHUNK, size_ - start);
    }
    c.data.resize(bytes);
    const uint32_t per = std::max<uint32_t>(1, dev_->max_sectors());
    for (size_t done = 0; done < bytes;) {
        const uint32_t n = (uint32_t)std::min<size_t>(per, (bytes - done + sector_ - 1) / sector_);
        if (done + (size_t)n * sector_ > c.data.size()) c.data.resize(done + (size_t)n * sector_);
        const int r = device_read((start + done) / sector_, n, c.data.data() + done);
        if (r != 0) {
            c.index = ~0ull;
            return r;
        }
        done += (size_t)n * sector_;
    }
    c.index = index;
    return 0;
}

int Disk::cached(uint64_t offset, uint8_t* out, size_t length) {
    while (length) {
        const uint64_t index = offset / CHUNK;
        Chunk* hit = nullptr;
        for (Chunk& c : chunks_)
            if (c.index == index) hit = &c;
        if (hit) {
            stats_.cache_hits++;
        } else {
            if (chunks_.size() < MAX_CHUNKS) {
                chunks_.emplace_back();
                hit = &chunks_.back();
            } else {
                hit = &*std::min_element(chunks_.begin(), chunks_.end(),
                                         [](const Chunk& a, const Chunk& b) { return a.stamp < b.stamp; });
            }
            const int r = load_chunk(*hit, index);
            if (r != 0) return r;
        }
        hit->stamp = ++clock_;
        const size_t within = (size_t)(offset - index * CHUNK);
        if (within >= hit->data.size()) return -ERANGE;
        const size_t n = std::min(length, hit->data.size() - within);
        std::memcpy(out, hit->data.data() + within, n);
        out += n;
        offset += n;
        length -= n;
    }
    return 0;
}

int Disk::read_data(uint64_t offset, void* out, size_t length) {
    if (length == 0) return 0;
    if (dead()) return -ENODEV;
    if (size_ && (offset > size_ || length > size_ - offset)) return -ERANGE;
    std::lock_guard<std::mutex> lk(io_);
    const uint64_t ss = sector_;
    uint8_t* p = (uint8_t*)out;
    std::vector<uint8_t> edge;  // a sector at an unaligned start or end
    if (offset % ss) {
        edge.resize(ss);
        const uint64_t first = offset / ss;
        const size_t skip = (size_t)(offset % ss), n = (size_t)std::min<uint64_t>(length, ss - skip);
        const int r = device_read(first, 1, edge.data());
        if (r != 0) return r;
        std::memcpy(p, edge.data() + skip, n);
        offset += n;
        p += n;
        length -= n;
    }
    const size_t body = length - length % ss;
    const size_t step = (size_t)std::max<uint32_t>(1, dev_->max_sectors()) * ss;
    for (size_t done = 0; done < body;) {
        const size_t n = std::min(body - done, step);
        const int r = device_read((offset + done) / ss, (uint32_t)(n / ss), p + done);
        if (r != 0) return r;
        done += n;
    }
    offset += body;
    p += body;
    length -= body;
    if (length) {
        edge.resize(ss);
        const int r = device_read(offset / ss, 1, edge.data());
        if (r != 0) return r;
        std::memcpy(p, edge.data(), length);
    }
    return 0;
}

int Disk::read(uint64_t offset, void* out, size_t length) {
    if (length == 0) return 0;
    if (dead()) return -ENODEV;
    if (size_ && (offset > size_ || length > size_ - offset)) return -ERANGE;
    std::lock_guard<std::mutex> lk(io_);
    uint8_t* p = (uint8_t*)out;
    if (length < DIRECT_FROM) return cached(offset, p, length);
    // Long read: the unaligned head and tail through the cache, the sectors between straight to the device.
    const uint64_t ss = sector_;
    const size_t head = (size_t)((ss - offset % ss) % ss);
    if (head) {
        const int r = cached(offset, p, head);
        if (r != 0) return r;
        offset += head;
        p += head;
        length -= head;
    }
    size_t body = length - length % ss;
    const size_t step = (size_t)std::max<uint32_t>(1, dev_->max_sectors()) * ss;
    while (body) {
        const size_t n = std::min(body, step);
        const int r = device_read(offset / ss, (uint32_t)(n / ss), p);
        if (r != 0) return r;
        offset += n;
        p += n;
        length -= n;
        body -= n;
    }
    if (length) return cached(offset, p, length);
    return 0;
}

}  // namespace storage
