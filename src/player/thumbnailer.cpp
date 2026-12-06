#include "player/thumbnailer.hpp"
#include "storage/volumes.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

#include <SDL2/SDL_image.h>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <sys/stat.h>
#include <unordered_set>

#include "core/thumb_pack.hpp"
#include "core/util.hpp"
#include "gfx/jpeg_tools.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"
#include "player/dvd.hpp"
#include "player/orientation.hpp"

namespace player {

namespace {

std::mutex g_fail_m;
std::unordered_set<uint64_t> g_failed_probes;  // this run's: key ^ stamp

// What changes when the file does: its size and time, so a replaced file gets a new still.
std::string cache_meta_key(const std::string& path) {
    if (dvd_is_disc_path(path)) return "disc|" + path;
    if (storage::is_volume_path(path)) {
        storage::Stat st{};
        if (storage::stat_path(path, st) == 0)
            return util::fmt("vol|%llu|%lld", (unsigned long long)st.size, (long long)st.mtime);
        return "vol";
    }
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) return util::fmt("fs|%lld|%lld", (long long)st.st_size, (long long)st.st_mtime);
    return "fs";
}

SDL_Surface* grab_frame(const std::string& path, int max_w) {
    AVFormatContext* fmt = nullptr;
    const bool disc = dvd_is_disc_path(path);  // a DVD: a picture of its film
    if ((disc ? dvd_open_input(&fmt, path, nullptr) : avformat_open_input(&fmt, storage::ffmpeg_name(path).c_str(), nullptr, nullptr)) < 0)
        return nullptr;
    SDL_Surface* out = nullptr;
    AVCodecContext* dec = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    SwsContext* sws = nullptr;
    do {
        fmt->probesize = 2 << 20;
        if (avformat_find_stream_info(fmt, nullptr) < 0) break;
        dvd_io_describe(fmt);  // a disc's length: where 10% in is
        int vi = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vi < 0) break;
        AVStream* st = fmt->streams[vi];
        // Software decoders only: the hardware one may be busy with playback.
        const AVCodec* codec = st->codecpar->codec_id == AV_CODEC_ID_H264 ? avcodec_find_decoder_by_name("h264")
                                                                          : avcodec_find_decoder(st->codecpar->codec_id);
        if (!codec) break;
        dec = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(dec, st->codecpar);
        dec->thread_count = 1;
        dec->skip_loop_filter = AVDISCARD_ALL;  // speed over quality for a still
        if (avcodec_open2(dec, codec, nullptr) < 0) break;

        // A frame ~10% in (capped at 3 minutes) avoids black intros.
        double dur = fmt->duration > 0 ? fmt->duration / (double)AV_TIME_BASE : 0;
        double t = std::min(dur * 0.1, 180.0);
        if (t > 1) avformat_seek_file(fmt, -1, INT64_MIN, (int64_t)(t * AV_TIME_BASE), INT64_MAX, AVSEEK_FLAG_BACKWARD);

        bool got = false;
        int packets = 0;
        while (!got && packets < 400 && av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == vi) {
                packets++;
                if (avcodec_send_packet(dec, pkt) >= 0 && avcodec_receive_frame(dec, frame) >= 0) got = true;
            }
            av_packet_unref(pkt);
        }
        if (!got) break;

        // Upright, with square pixels: the size it shows at, scaled down to max_w wide. Scaled in
        // the stored orientation (sw×sh), then turned.
        Orientation o = stream_orientation(st);
        int dw = 0, dh = 0;
        display_size(frame->width, frame->height, o, dw, dh);
        if (dw <= 0 || dh <= 0) break;
        int w = std::min(max_w, dw);
        int h = std::max(1, (int)((int64_t)dh * w / dw));
        int sw = o.turns & 1 ? h : w, sh = o.turns & 1 ? w : h;
        sws = sws_getContext(frame->width, frame->height, (AVPixelFormat)frame->format, sw, sh, AV_PIX_FMT_RGBA,
                             SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) break;
        SDL_Surface* scaled = SDL_CreateRGBSurfaceWithFormat(0, sw, sh, 32, SDL_PIXELFORMAT_RGBA32);
        if (!scaled) break;
        uint8_t* dst[4] = {(uint8_t*)scaled->pixels, nullptr, nullptr, nullptr};
        int lines[4] = {scaled->pitch, 0, 0, 0};
        sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, lines);
        if (o.turns == 0) {
            out = scaled;
            break;
        }
        out = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_RGBA32);
        if (out)
            rotate_pixels32((const uint8_t*)scaled->pixels, sw, sh, scaled->pitch, o.turns, (uint8_t*)out->pixels,
                            out->pitch);
        SDL_FreeSurface(scaled);
    } while (false);
    if (sws) sws_freeContext(sws);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    if (dec) avcodec_free_context(&dec);
    if (disc) dvd_close_input(&fmt);
    else avformat_close_input(&fmt);
    return out;
}

}  // namespace

SDL_Surface* video_thumbnail(const std::string& path, int max_w) {
    // The still is kept in the thumbnail pack (core/thumb_pack.hpp), not in a file of its own. "video-o1": made upright and
    // with square pixels (stills of an older kind never match); the stamp changes with the file or disc.
    // One picture for a video: a different width (rarely asked) writes over it.
    const uint64_t key = util::hash64(path + "|video-o1");
    const uint64_t stamp = util::hash64(cache_meta_key(path) + "|" + std::to_string(max_w));
    std::string jpg;
    if (thumb_pack::get(key, stamp, jpg)) {
        SDL_RWops* rw = SDL_RWFromConstMem(jpg.data(), (int)jpg.size());
        SDL_Surface* raw = rw ? IMG_Load_RW(rw, 1) : nullptr;
        SDL_Surface* rgba = raw ? SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_RGBA32, 0) : nullptr;
        if (raw) SDL_FreeSurface(raw);
        if (rgba) return rgba;
    }
    {
        std::lock_guard<std::mutex> lk(g_fail_m);
        if (g_failed_probes.count(key ^ stamp)) return nullptr;
    }
    if (thumb_pack::failed_recently(key, stamp)) {
        std::lock_guard<std::mutex> lk(g_fail_m);
        g_failed_probes.insert(key ^ stamp);
        return nullptr;
    }
    SDL_Surface* s = grab_frame(path, max_w);
    if (!s) {
        thumb_pack::put_failure(key, stamp);
        std::lock_guard<std::mutex> lk(g_fail_m);
        g_failed_probes.insert(key ^ stamp);
        return nullptr;
    }
    const std::string kept = jpeg_tools::encode(s, 82);
    if (!kept.empty()) thumb_pack::put(key, stamp, kept);
    return s;
}

void forget_thumbnail(const std::string& path) {
    thumb_pack::forget(util::hash64(path + "|video-o1"));
    std::lock_guard<std::mutex> lk(g_fail_m);
    g_failed_probes.clear();
}

}  // namespace player
