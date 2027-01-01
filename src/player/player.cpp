#include "player/player.hpp"
#include "platform/usb_storage.hpp"
#include "storage/volumes.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
}

#include <SDL2/SDL_image.h>

#include <algorithm>
#include <atomic>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "audio/mixer.hpp"
#include "audio/tempo.hpp"
#include "core/cpu.hpp"
#include "core/http.hpp"
#include "core/i18n.hpp"
#include "core/screentime.hpp"
#include "core/sleep_timer.hpp"
#include "core/stats.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "gfx/gfx.hpp"
#include "gfx/images.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"
#include "player/convert.hpp"
#include "player/yuv_matrix.hpp"
#include "player/video_upload_timing.hpp"
#include "player/http_io.hpp"
#include "player/h264_packet.hpp"
#include "player/orientation.hpp"
#include "player/dvd.hpp"
#include "player/smb_io.hpp"
#include "player/vob_io.hpp"
#include "player/subtitles.hpp"
#include "services/smb.hpp"

// The Wii U build uses FFmpeg-wiiu (FFmpeg 4.3). The desktop preview uses the system FFmpeg, which
// describes audio channels with AVChannelLayout from 5.1 on and dropped the old fields in 7.0.
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 24, 100)
#define HAVE_CH_LAYOUT 1
#endif
#ifndef AV_PROFILE_H264_HIGH_10  // FFmpeg < 6.1 only has the FF_ names, 8.0 only the AV_ ones
#define AV_PROFILE_H264_HIGH_10 FF_PROFILE_H264_HIGH_10
#define AV_PROFILE_H264_HIGH_422 FF_PROFILE_H264_HIGH_422
#define AV_PROFILE_H264_HIGH_444_PREDICTIVE FF_PROFILE_H264_HIGH_444_PREDICTIVE
#endif

namespace player {

std::string language_code(const std::string& value) {
    std::string code = util::lower(util::trim(value));
    code = code.substr(0, code.find_first_of("-_( "));
    if (code.empty() || code == "und" || code == "unknown") return "";
    static const char* const names[][4] = {
        {"en","eng","english","eng"}, {"ja","jpn","japanese","jpn"}, {"hi","hin","hindi","hin"},
        {"es","spa","spanish","spa"}, {"fr","fra","french","fre"}, {"de","deu","german","ger"},
        {"it","ita","italian","ita"}, {"pt","por","portuguese","por"}, {"nl","nld","dutch","dut"},
        {"ko","kor","korean","kor"}, {"zh","zho","chinese","chi"}, {"tl","tgl","tagalog","fil"},
        {"ar","ara","arabic","ara"}, {"ru","rus","russian","rus"}, {"tr","tur","turkish","tur"},
        {"th","tha","thai","tha"}, {"vi","vie","vietnamese","vie"}, {"id","ind","indonesian","ind"},
        {"ta","tam","tamil","tam"}, {"te","tel","telugu","tel"}, {"ml","mal","malayalam","mal"},
        {"bn","ben","bengali","ben"}, {"sv","swe","swedish","swe"}, {"no","nor","norwegian","nor"},
        {"da","dan","danish","dan"}, {"fi","fin","finnish","fin"}, {"pl","pol","polish","pol"},
        {"cs","ces","czech","cze"}, {"el","ell","greek","gre"}, {"he","heb","hebrew","heb"},
    };
    for (const auto& row : names) for (const char* name : row) if (code == name) return row[1];
    if (code.size() == 3 && std::all_of(code.begin(), code.end(), [](unsigned char c) { return c >= 'a' && c <= 'z'; })) return code;
    return "";
}

namespace {

constexpr size_t VIDEO_QUEUE_BYTES_WIIU = 14u << 20;
constexpr size_t VIDEO_QUEUE_BYTES_DESKTOP = 48u << 20;
constexpr size_t AUDIO_QUEUE_BYTES = 3u << 20;
// Demuxed video kept ahead (unless the bytes above run out first): 8 s at 60 fps. The downloads
// keep more ahead of that (video_ready()); without them, more is demuxed (video_packet_limit()).
constexpr size_t VIDEO_QUEUE_PACKETS = 480;
constexpr double VIDEO_CUSHION = 3.0;  // seconds, more each time it ran dry (refill_target())
// Seconds of video from the network to have before a start or a seek plays: with just the first
// picture it ran out again a second later, and with 1.5 s it still did now and then on the Wii U
// (googlevideo's first burst is soon over), then waited for a whole cushion.
constexpr double START_CUSHION = 2.5;
// About the longest refill_target() waits (seconds on the clock) the first time the downloads
// can't keep up with the stream; twice that the second time, three times from then on.
constexpr double PLAY_THROUGH_WAIT = 20.0;
// A wait for refill_target() that took this long (real seconds) plays on from PATIENCE_CUSHION seconds
// of video instead: a source slower than the stream would otherwise show a spinner for a minute.
constexpr double REFILL_PATIENCE = 20.0;
constexpr double PATIENCE_CUSHION = 4.0;
// The downloads keep what a wait is for and this much more (keep_ahead()): a stretch of the file
// can take more bytes a second than its average.
constexpr double KEEP_AHEAD_MARGIN = 1.25;
// Seconds of a file the downloads keep ahead of the demuxer while it plays (up to what the byte
// limit allows: http_io_max_ahead()): room to ride out a slow spell, as a browser's player does.
// Nothing waits for it, it only lets the downloads go on instead of stopping at 20 s.
constexpr double KEEP_AHEAD_SECONDS = 60.0;

size_t video_queue_bytes() { return platform::is_wiiu() ? VIDEO_QUEUE_BYTES_WIIU : VIDEO_QUEUE_BYTES_DESKTOP; }

double now() { return util::now_seconds(); }

// --- packet queue --------------------------------------------------------------

struct QPacket {
    AVPacket* pkt;
    uint32_t gen;
    unsigned damage = 0;
};

struct PacketQueue {
    std::mutex m;
    std::condition_variable cv;
    std::deque<QPacket> q;
    size_t bytes = 0;
    bool eof = false;
    double last_pts = -1;  // media time of the newest queued packet

    void push(AVPacket* p, uint32_t gen, double pts, unsigned damage = 0) {
        std::lock_guard<std::mutex> lk(m);
        q.push_back(QPacket{p, gen, damage});
        bytes += p->size;
        eof = false;
        if (pts >= 0) last_pts = pts;
        cv.notify_one();
    }
    bool pop(QPacket& out, const std::atomic<bool>& abort, int timeout_ms) {
        std::unique_lock<std::mutex> lk(m);
        if (!cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return abort.load() || !q.empty(); }))
            return false;
        if (abort || q.empty()) return false;
        out = q.front();
        q.pop_front();
        bytes -= out.pkt->size;
        return true;
    }
    void flush() {
        std::lock_guard<std::mutex> lk(m);
        for (auto& p : q) av_packet_free(&p.pkt);
        q.clear();
        bytes = 0;
        eof = false;
        last_pts = -1;
    }
    void set_eof() {
        std::lock_guard<std::mutex> lk(m);
        eof = true;
        cv.notify_all();
    }
    size_t count() {
        std::lock_guard<std::mutex> lk(m);
        return q.size();
    }
    bool drained() {
        std::lock_guard<std::mutex> lk(m);
        return eof && q.empty();
    }
    // The first keyframe waiting of generation `gen`: false when there's none yet, else its pts and
    // whether `check` accepts it (under the lock: a seek frees the packets).
    template <class F>
    bool next_key(uint32_t gen, int64_t& pts, bool& ok, F check) {
        std::lock_guard<std::mutex> lk(m);
        for (auto& p : q) {
            if (p.gen != gen) return false;
            if (p.pkt->flags & AV_PKT_FLAG_KEY) {
                pts = p.pkt->pts;
                ok = pts != AV_NOPTS_VALUE && check(p.pkt);
                return true;
            }
        }
        return false;
    }
    void wake() { cv.notify_all(); }
};

// Seconds stored as 32-bit milliseconds: 64-bit atomics aren't lock-free on
// the Wii U's 32-bit PowerPC (and there is no libatomic).
struct AtomicSeconds {
    std::atomic<int32_t> ms{0};
    AtomicSeconds& operator=(double s) {
        ms.store((int32_t)std::lround(s * 1000.0));
        return *this;
    }
    operator double() const { return ms.load() / 1000.0; }
};

struct VFrame {
    double pts = 0;
    int w = 0, h = 0;
    uint32_t gen = 0;
    // 4:2:0 pictures keep the decoded frame and the GPU converts them (NV12 or IYUV
    // textures); anything else is converted to RGBA on the CPU.
    Uint32 format = SDL_PIXELFORMAT_RGBA32;
    SDL_YUV_CONVERSION_MODE yuv_mode = SDL_YUV_CONVERSION_BT601;
    bool full709_matrix = false;  // explicit per-texture matrix, not SDL's full-range BT.601 mode
    AVFrame* yuv = av_frame_alloc();
    std::vector<uint8_t> rgba;

    VFrame() = default;
    VFrame(const VFrame&) = delete;
    VFrame& operator=(const VFrame&) = delete;
    ~VFrame() { av_frame_free(&yuv); }
};

// If custom texture setup fails, queued and later frames use the correct CPU
// conversion. The renderer must never silently substitute the JPEG/601 matrix.
std::atomic<bool> g_custom_yuv_ok{true};

// The texture format and conversion for a picture the renderer can take as it is.
// Standard SDL has no full-range BT.709. The app-linked Wii U renderer can set
// that matrix per texture; other renderers retain the existing CPU conversion.
bool yuv_texture_format(const AVFrame* f, Uint32& format, SDL_YUV_CONVERSION_MODE& mode, bool& full709_matrix) {
    bool full = yuv_full_range(f), bt709 = yuv_bt709(f);
    full709_matrix = full && bt709;
    if (full709_matrix && (!platform::has_video_yuv_matrix() || !g_custom_yuv_ok.load())) return false;
    switch (f->format) {
        case AV_PIX_FMT_NV12: format = SDL_PIXELFORMAT_NV12; break;
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUVJ420P: format = SDL_PIXELFORMAT_IYUV; break;
        default: return false;
    }
    mode = full ? SDL_YUV_CONVERSION_JPEG : bt709 ? SDL_YUV_CONVERSION_BT709 : SDL_YUV_CONVERSION_BT601;
    return true;
}

struct Input {
    AVFormatContext* fmt = nullptr;
    std::thread thread;
    std::atomic<bool> seek_req{false};
    std::atomic<bool> eof{false};
    // A read over the network failed (its downloads gave up): not the end of the file. The demuxer waits
    // until update() seeks back to the spot to ask again, or gives up (Session::net_retries).
    std::atomic<bool> lost{false};
    int video = -1, audio = -1;
    bool network = false;  // http(s)
    bool chunked = false;  // through http_io, which keeps downloads ahead; else FFmpeg reads it as it goes
    bool remote = false;   // over the network: http(s) or SMB
};

struct Session {
    uint32_t id = 0;
    Source src;
    Source original;  // as requested, for retry()
    std::atomic<bool> abort{false};
    std::atomic<uint32_t> gen{0};
    std::atomic<int> state{OPENING};
    std::mutex err_m;
    std::string error;

    Input in[2];
    int inputs = 0;
    int audio_input = 0;
    int pref_audio = -1;

    AVCodecContext* vdec = nullptr;
    AVCodecContext* adec = nullptr;
    AVCodecContext* sdec = nullptr;
    AVRational vtb{1, 1}, atb{1, 1};
    bool hw = false;         // the Wii U's hardware decoder (decoding levels, picture thinning)
    bool mediacodec = false; // Android's: through FFmpeg's *_mediacodec decoders, pictures back in memory
    std::atomic<bool> decoder_failed{false};  // MediaCodec reported an error: update() reopens in software
    PacketQueue vq, aq;
    std::thread opener, vthread, athread;
    std::atomic<bool> video_eof{false}, audio_eof{false};

    // decoded video frames
    std::mutex fm;
    std::condition_variable fcv;
    std::deque<std::unique_ptr<VFrame>> frames;
    std::vector<std::unique_ptr<VFrame>> spare;
    size_t max_frames = 4;

    AtomicSeconds seek_target;
    // Read this much before the next seek's spot (input 0, once), its pictures and sound left out as in any
    // exact seek: subtitles turned on find the line that is already showing.
    std::atomic<int> seek_lead_ms{0};
    std::atomic<bool> seeking{false};
    // The viewer's seeks play from the keyframe before the spot asked for (seek_asked; from
    // seek_from): input 0 finds it and moves seek_target there (while `snapping`) before the
    // other inputs seek.
    AtomicSeconds seek_asked, seek_from;
    std::atomic<bool> snapping{false};
    std::mutex seek_m;  // seek_at() against input 0 moving seek_target
    double duration = 0;
    bool seekable = true;
    bool live = false;
    std::atomic<bool> has_video{false}, has_audio{false};  // set by the opener while the main thread looks
    int vw = 0, vh = 0;
    Orientation orient;  // rotation and pixel shape of the video, set with vw/vh
    float fps = 0;
    std::string codec;  // for the log: "H.264 · 1920×1080 · 60 fps · HW · AAC · 44 kHz"
    // The same without the frame rate (codec_info() puts in the one it plays at), under meta_m.
    std::string codec_head, codec_tail;

    std::mutex meta_m;
    std::string icy, art_key;
    std::vector<Track> audio_tracks;
    std::vector<Track> sub_tracks;
    std::mutex sub_m;
    uint32_t sub_generation = 0;
    int sub_stream = -1;       // embedded stream index in input 0, or -1
    int sub_external = -1;     // index into src.external_subs
    int sub_disc_id = -1;      // a disc's subtitles, by stream id (dvd_io_subtitles()): their stream comes later
    Subtitles subs;
    // Subtitles that are pictures (DVD): the newest few, as RGBA pixels, under sub_m.
    struct ImageCue {
        double start = 0, end = 0;
        int x = 0, y = 0, w = 0, h = 0;  // in the video's picture
        std::vector<uint8_t> rgba;
        uint32_t serial = 0;
    };
    std::deque<ImageCue> image_cues;
    size_t image_bytes = 0;
    std::vector<double> chapters;  // where the chapters start (seconds), under meta_m
    std::vector<std::string> chapter_titles;  // one for each, "" when it has none

    // Playback clock as of the last update(), for the video thread.
    AtomicSeconds clock_now;
    std::atomic<bool> clock_running{false};

    // Loading diagnostics and watchdog.
    double created = now();
    std::atomic<int> step{0};                // what the opener is doing (STEP_TIMEOUTS)
    double opened_at = 0;                    // streams open, decoders ready
    std::atomic<int> packets_read{0};        // by the demuxers
    std::atomic<int> video_in{0}, video_out{0};  // packets given to the video decoder (from a keyframe on), pictures back
    int decoding = 0;                        // Wii U hardware decoding level used (video_decoding setting)
    double progress_at = 0, last_status = 0;
    int64_t progress_mark = -1;
    std::string startup;                     // how long each opening step took ("Started in")
    bool started = false;                    // playing (or ready, paused) since opening
    bool starved = false;                    // buffering because playback ran out
    bool video_starved = false;              // ...of pictures (or both, from one file over the network): refill_target()
    double video_dry_since = 0;              // no pictures or packets waiting since (with sound)
    double underrun = 0, underrun_since = 0; // seconds the sound missed, in the moment since
    double playing_since = 0;                // last time buffering ended

    // playback clock when there is no audio
    double wall_base_pts = 0, wall_base_time = 0;
    bool wall_running = false;
    double last_clock = 0;
    // Connection lost (Input::lost): when it was first noticed, the next try, tries so far, and the last.
    double net_lost_since = 0, net_retry_at = 0, net_last_retry = 0;
    int net_retries = 0, early_ends = 0;
    double offline_since = 0;  // the console itself has no network (platform::network_lost)
    double buffering_since = 0;
    double last_progress_report = 0;
    double live_played = 0;                       // seconds a live stream has played since it was opened (live_restart_allowed)
    double stats_played = 0, stats_last = 0;  // seconds played since the activity page was told, and the last step
    std::vector<char> skipped;  // per src.skip_segments: already jumped over
    std::string skip_notice;

    // Auto quality: what the downloads got during this session (measure_network).
    int64_t meter_bytes = -1;
    double meter_busy = 0, meter_at = 0;
    double net_rate = 0;        // bytes/s, smoothed
    tasks::Scope adaptation;
    bool adapting = false;
    double adapt_low_since = 0, adapt_requested_at = -1000;
    // Input 0 when FFmpeg reads it from the network itself (not through http_io): KB it read, and
    // milliseconds the reads took (the demuxer waiting on the network, or a live stream's next
    // piece). By its demuxer.
    std::atomic<int> read_kb{0}, read_ms{0};
    // MB more the demuxed packets may hold (keep_ahead()): all there is ahead of the playback for
    // an input without http_io's downloads.
    std::atomic<int> room_mb{0};
    std::atomic<unsigned> video_damage{0};
    std::atomic<int> damaged_packets{0};
    int stalls = 0;             // times the picture ran out while playing (after a refill or seconds of it)
    bool refilled = false;      // playing on after running out, rather than after a start or a seek
    double last_stall = 0;
    bool user_paused = false;
    std::atomic<float> speed{1};  // playback speed (always 1 for live streams)

    // Pictures faster than the decoder can go (1080p60 on the Wii U): the share of them it has
    // time for, the rest left out (video_loop). When that means a long freeze before each keyframe,
    // the video plays at 720p instead (decoder_step_down), `freeze` seconds (estimated or seen).
    std::atomic<float> keep_share{1}, unreferenced_share{0}, freeze{0}, gop{0};
    std::atomic<bool> decoder_too_slow{false};

    // Playback statistics, logged every 10 s of playing (playback_stats).
    std::atomic<int> decode_us{0}, decoded{0}, dropped{0}, left_out{0};  // by the video thread
    std::atomic<int> tail_out{0}, tails{0}, tail_ms_max{0};  // of left_out: before keyframes
    std::atomic<int> bytes_read{0};                           // by the demuxers
    HttpIoStats io_mark[2];  // the inputs' downloads as of stats.since (download_report)
    struct {
        double since = 0, last_update = 0;
        double show_time = 0, show_max = 0, gap_max = 0;
        double flush_time = 0, flush_max = 0, bind_time = 0, bind_max = 0;
        unsigned native_binds = 0;
        int shown = 0, bound = 0, late = 0, updates = 0, slow_updates = 0;
    } stats;

    // For the developer's stats panel (player::stats()), on the main thread.
    int64_t rate_bytes = -1;  // http_io_meter() (or read_kb) as of rate_at
    double rate_at = 0;
    float rate = 0;           // KB/s, smoothed
    int waits = 0;            // times it ran out while playing
    double waited = 0;        // seconds, till it played again
    struct {
        float fps = 0, decode_ms = 0;
        int left_out = 0, dropped = 0, late = 0;
    } last;                   // the last playback_stats() window
};

std::shared_ptr<Session> g_s;
uint32_t g_next_id = 1;
float g_speed = 1;  // the playback speed picked, kept for the next videos until the app closes
std::atomic<int> g_closers{0};
constexpr int PREVIOUS_CLOSE_WAIT_MS = 3000;

// Fixed stage names and a local session number only: never URLs, station names,
// account identifiers or server replies. A stuck native operation leaves its
// last begin stage available without logging on each poll/read.
void session_stage(const Session& s, const char* stage) {
    if (s.original.require_previous_close || s.original.service == "radio")
        log_message(LOG_DEBUG, "PlayerLife", "session %u: %s", s.id, stage);
}
// The Wii U has one hardware H.264 decoder: a new session waits until the previous one has
// closed it (sessions close in the background).
std::atomic<int> g_hw_busy{0};
// Safest decoding level the watchdog has needed for one video (g_decoding_floor_for), never gone
// back on for it so it can't retry the same level over and over. Not saved, and not kept for the
// next video: one stream the hardware decoder can't take says little about the next (it once left
// every video after it in software for the rest of the run: 1080p at 3 pictures a second).
std::atomic<int> g_decoding_floor{0};
std::atomic<size_t> g_decoding_floor_for{0};  // video_key() of the video it is for
// Which video a Source is: what start_session() compares to tell another video from a reopened one.
size_t video_key(const Source& s) { return std::hash<std::string>()(s.service + '\n' + s.id + '\n' + s.url); }
// 1080p60 was too much for the Wii U's decoder in this video, even leaving out pictures: its
// 720p60 until another video plays (see max_fps).
std::atomic<bool> g_hd60_too_slow{false};
// auto_cap(): what Auto stepped down to last (bits/s), and when (now(), in whole seconds: the Wii U
// has no 8-byte atomics).
constexpr int AUTO_CAP_SECONDS = 20 * 60;
std::atomic<int> g_auto_cap{0};
std::atomic<int> g_auto_cap_at{-AUTO_CAP_SECONDS};
std::string g_empty;
Source g_empty_src;

SDL_Texture* g_tex = nullptr;
int g_tex_w = 0, g_tex_h = 0;
// The texture picture subtitles are drawn from: one, as big as the largest shown, updated when the picture changes.
SDL_Texture* g_sub_tex = nullptr;
int g_sub_tex_w = 0, g_sub_tex_h = 0;
uint32_t g_sub_shown = 0;
Uint32 g_tex_format = 0;
SDL_YUV_CONVERSION_MODE g_tex_mode = SDL_YUV_CONVERSION_BT601;
bool g_tex_full709_matrix = false;
SDL_ScaleMode g_tex_scale = SDL_ScaleModeLinear;
uint32_t g_shown_gen = 0;
double g_shown_pts = -1;
// Frames the video texture draws from or drew from last (the GPU can still be reading those until
// the screen has been updated twice since), newest first.
AVFrame* g_bound[3] = {};

// >= 0: a radio station is opening, FFmpeg's connection messages are logged (up to 80 lines).
std::atomic<int> g_trace_lines{-1};

std::vector<Source> g_queue;
int g_queue_index = -1;

// What video downloads get (bytes/s), smoothed over the last minute or so of them, kept between
// runs as "net_rate" (KB/s): Auto quality's starting point.
double g_net_rate = -1;
// The same in KB/s for other threads (auto_budget, from a service's resolve); -1: not measured yet.
std::atomic<int> g_net_kbs{-1};
std::string g_quality_notice;  // Auto or the decoder stepped down: for a toast

void set_error(Session& s, const std::string& e) {
    {
        std::lock_guard<std::mutex> lk(s.err_m);
        s.error = e;
    }
    s.state = FAILED;
    log_message(LOG_ERROR, "Player", "%s", e.c_str());
}

// Why opening gave up, by step.
const char* const STEP_TIMEOUTS[] = {N_("Timed out while finding the stream"),
                                     N_("Timed out while connecting to the video"),
                                     N_("Timed out while connecting to the audio"),
                                     N_("Timed out while setting up decoding")};

int interrupt_cb(void* opaque) { return ((std::atomic<bool>*)opaque)->load() ? 1 : 0; }
// For what FFmpeg reads over the network itself: ended too when the console's connection is gone. FFmpeg would connect again on its own, and
// sit in a name lookup that nothing can end. The read fails (Input::lost) and update() asks again once the network is back.
int interrupt_network_cb(void* opaque) { return interrupt_cb(opaque) || platform::network_lost() ? 1 : 0; }

std::string av_err(int e) {
    char buf[128];
    av_strerror(e, buf, sizeof(buf));
    return buf;
}

double ts_to_sec(int64_t ts, AVRational tb) { return ts == AV_NOPTS_VALUE ? -1 : ts * av_q2d(tb); }

// Developer updates are on (updater::developer()): developer settings apply.
bool developer() { return store::get_bool("update_dev_unlocked", false) && store::get_bool("update_dev", false); }

// Opens the decoder of embedded subtitle stream `index` of `fmt` (sub_m held). A disc's subtitles get the disc's
// colours first.
bool open_subtitle_decoder(Session& s, AVFormatContext* fmt, int index) {
    if (s.sdec) avcodec_free_context(&s.sdec);
    AVStream* st = fmt->streams[index];
    dvd_io_prepare_subtitle(fmt, st);
    const AVCodec* c = avcodec_find_decoder(st->codecpar->codec_id);
    if (!c || !(s.sdec = avcodec_alloc_context3(c))) return false;
    avcodec_parameters_to_context(s.sdec, st->codecpar);
    s.sdec->pkt_timebase = st->time_base;
    if (avcodec_open2(s.sdec, c, nullptr) < 0) {
        avcodec_free_context(&s.sdec);
        return false;
    }
    st->discard = AVDISCARD_DEFAULT;
    s.sub_stream = index;
    return true;
}

// A subtitle that is a picture (sub_m held): kept as RGBA, the newest few (at most IMAGE_CUE_BYTES of them).
// A DVD subtitle shows until the next one, so a new one ends those before it.
constexpr size_t IMAGE_CUE_BYTES = 6 << 20;
std::atomic<uint32_t> g_image_serial{0};  // over all sessions: the texture shows the one with this number
void add_image_cue(Session& s, double start, double end, const AVSubtitleRect* rc) {
    if (rc->w <= 0 || rc->h <= 0 || rc->w > 4096 || rc->h > 4096 || !rc->data[0] || !rc->data[1]) return;
    for (Session::ImageCue& c : s.image_cues)
        if (c.start < start && c.end > start) c.end = start;
    Session::ImageCue cue;
    cue.start = start;
    cue.end = end;
    cue.x = rc->x;
    cue.y = rc->y;
    cue.w = rc->w;
    cue.h = rc->h;
    cue.serial = ++g_image_serial;
    cue.rgba.resize((size_t)rc->w * rc->h * 4);
    const uint32_t* pal = (const uint32_t*)rc->data[1];  // 0xAARRGGBB
    const int colours = rc->nb_colors > 0 ? std::min(rc->nb_colors, 256) : 256;
    uint8_t* out = cue.rgba.data();
    for (int y = 0; y < rc->h; y++) {
        const uint8_t* row = rc->data[0] + (size_t)y * rc->linesize[0];
        for (int x = 0; x < rc->w; x++, out += 4) {
            const uint32_t c = row[x] < colours ? pal[row[x]] : 0;
            out[0] = (uint8_t)(c >> 16);
            out[1] = (uint8_t)(c >> 8);
            out[2] = (uint8_t)c;
            out[3] = (uint8_t)(c >> 24);
        }
    }
    s.image_bytes += cue.rgba.size();
    s.image_cues.push_back(std::move(cue));
    while (s.image_bytes > IMAGE_CUE_BYTES && s.image_cues.size() > 1) {
        s.image_bytes -= s.image_cues.front().rgba.size();
        s.image_cues.pop_front();
    }
}

void clear_image_cues(Session& s) {
    s.image_cues.clear();
    s.image_bytes = 0;
}

// Frees custom I/O (smb://, chunked http, DVD title files) that avformat_close_input() leaves.
// Each says whether the context was one of its own. The first to say so has freed it: asking the others too read it after that (and could have
// freed the next video's, had its context been given the same address meanwhile).
void free_custom_io(AVIOContext* pb) {
    (void)(smb_io_free(pb) || http_io_free(pb) || vob_io_free(pb) || dvd_io_free(pb));
}

void close_input(AVFormatContext** fmt) {
    AVIOContext* pb = *fmt && ((*fmt)->flags & AVFMT_FLAG_CUSTOM_IO) ? (*fmt)->pb : nullptr;
    avformat_close_input(fmt);
    free_custom_io(pb);
}

AVFormatContext* open_input(Session& s, const std::string& url, Input& in) {
    struct Stage {
        Session& session;
        bool second;
        ~Stage() { session_stage(session, second ? "input 1: open returned" : "input 0: open returned"); }
    } stage{s, &in == &s.in[1]};
    session_stage(s, stage.second ? "input 1: open begin" : "input 0: open begin");
    AVFormatContext* fmt = avformat_alloc_context();
    fmt->interrupt_callback.callback = interrupt_cb;
    fmt->interrupt_callback.opaque = &s.abort;
    const bool network = util::starts_with(url, "http://") || util::starts_with(url, "https://");
    const bool rtmp = util::starts_with(url, "rtmp://") || util::starts_with(url, "rtmps://");  // playlist streams
    if (network || rtmp) fmt->interrupt_callback.callback = interrupt_network_cb;
    in.network = network;
    in.remote = network || rtmp || smb::is_url(url);
    if (smb::is_url(url)) {  // FFmpeg has no SMB protocol: custom I/O
        std::string err;
        if (!(fmt->pb = smb_io_open(url, &s.abort, err))) {
            avformat_free_context(fmt);
            if (!s.abort) set_error(s, err);
            return nullptr;
        }
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    } else if (std::string inner; !network && !rtmp && disc_file_path(url, inner)) {
        // A file on a data disc in the USB drive (a video or a song among the files of a CD or DVD)
        std::string err;
        if (!(fmt->pb = disc_file_open(DVD_DRIVE_PATH, inner, &s.abort, err))) {
            avformat_free_context(fmt);
            if (!s.abort) set_error(s, err);
            return nullptr;
        }
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    } else if (!network && !rtmp && dvd_is_disc_path(util::starts_with(url, "file://") ? url.substr(7) : url)) {
        // A disc image or a VIDEO_TS folder: the film of the disc as one stream
        std::string err;
        if (!(fmt->pb = dvd_io_open(util::starts_with(url, "file://") ? url.substr(7) : url, s.src.disc_title, &s.abort, err))) {
            avformat_free_context(fmt);
            if (!s.abort) set_error(s, err);
            return nullptr;
        }
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    } else if (!network && !rtmp && vob_has_more_parts(util::starts_with(url, "file://") ? url.substr(7) : url)) {
        // A DVD title in parts (VTS_01_1.VOB, VTS_01_2.VOB ...): one stream from the picked part on
        std::string err;
        if (!(fmt->pb = vob_io_open(util::starts_with(url, "file://") ? url.substr(7) : url, &s.abort, err))) {
            avformat_free_context(fmt);
            if (!s.abort) set_error(s, err.empty() ? util::fmt(tr("Couldn't open stream (%s)"), "VOB") : err);
            return nullptr;
        }
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    } else if (network && s.src.chunked_http) {  // through libcurl: see http_io.hpp
        std::vector<std::pair<std::string, std::string>> headers = s.src.headers;
        headers.emplace_back("User-Agent", s.src.user_agent.empty() ? http::user_agent() : s.src.user_agent);
        std::string err;
        bool audio_track = !s.src.audio_url.empty() && url == s.src.audio_url;
        // Developers can try another number of downloads at once (Settings > Playback).
        http_io_set_connections(developer() ? (int)store::get_int("dev_connections", 0) : 0);
        bool no_ranges = false;
        if ((fmt->pb = http_io_open(url, headers, &s.abort, audio_track, err, &no_ranges,
                                      url == s.src.url ? s.src.direct_url : std::string()))) {
            fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
            in.chunked = true;
        } else if (no_ranges && !s.abort) {  // a media server that sends whole files: FFmpeg's client below
            log_message(LOG_WARNING, "Player", "The server sends only whole files: reading it as it plays");
        } else {
            avformat_free_context(fmt);
            if (!s.abort) set_error(s, err);
            return nullptr;
        }
    }
    AVIOContext* custom_pb = fmt->pb;  // not freed by avformat_open_input() on failure

    AVDictionary* opts = nullptr;
    if (s.src.http_only) av_dict_set(&opts, "protocol_whitelist", "http,https,tcp,tls,crypto", 0);
    // A live stream (radio, Twitch, YouTube live) starts sooner with a short look: what it is shows in its first
    // fraction of a second, and on the Wii U's Wi-Fi 1 MB is seconds of downloading before anything plays.
    const bool short_look = s.src.live && (network || rtmp);
    if (network && custom_pb) {
        fmt->probesize = short_look ? 512 << 10 : 1 << 20;
        fmt->max_analyze_duration = short_look ? AV_TIME_BASE : 2 * AV_TIME_BASE;
    } else if (network) {
        std::string hdrs;
        for (auto& [k, v] : s.src.headers) hdrs += k + ": " + v + "\r\n";
        if (!hdrs.empty()) av_dict_set(&opts, "headers", hdrs.c_str(), 0);
        av_dict_set(&opts, "user_agent", s.src.user_agent.empty() ? http::user_agent() : s.src.user_agent.c_str(), 0);
        av_dict_set(&opts, "reconnect", "1", 0);
        av_dict_set(&opts, "reconnect_streamed", "1", 0);
        av_dict_set(&opts, "reconnect_delay_max", "4", 0);
        av_dict_set(&opts, "timeout", "15000000", 0);  // socket I/O, microseconds
        av_dict_set(&opts, "icy", "1", 0);
        av_dict_set(&opts, "tls_verify", http::verify_tls() ? "1" : "0", 0);
        if (http::verify_tls() && util::file_exists(http::ca_bundle()))
            av_dict_set(&opts, "ca_file", http::ca_bundle().c_str(), 0);
        av_dict_set(&opts, "http_persistent", "1", 0);
        fmt->probesize = short_look ? 512 << 10 : 1 << 20;
        fmt->max_analyze_duration = short_look ? AV_TIME_BASE : 2 * AV_TIME_BASE;
    } else if (rtmp) {
        av_dict_set(&opts, "rw_timeout", "15000000", 0);  // not "timeout": for RTMP that means listening
        fmt->probesize = 1 << 20;
        fmt->max_analyze_duration = 2 * AV_TIME_BASE;
    } else if (dvd_io_is(fmt)) {
        // IFO already supplies the movie duration. Avoid seeking the optical
        // drive to the tail merely to estimate it, and bound initial analysis.
        fmt->probesize = 1 << 20;
        fmt->max_analyze_duration = 2 * AV_TIME_BASE;
        fmt->skip_estimate_duration_from_pts = 1;
    } else {
        fmt->probesize = 4 << 20;
    }

    std::string path = util::starts_with(url, "file://") ? url.substr(7) : url;
    if (storage::is_volume_path(path)) usbstorage::ensure(path);  // a file on a USB drive plugged in since the app started
    // A radio station that does not answer is found out from what FFmpeg says while it connects.
    struct Trace {
        bool on;
        explicit Trace(bool b) : on(b) {
            if (on) {
                g_trace_lines = 0;
                av_log_set_level(AV_LOG_DEBUG);
            }
        }
        ~Trace() {
            if (on) {
                av_log_set_level(AV_LOG_INFO);
                g_trace_lines = -1;
            }
        }
    } trace(s.src.live && s.src.service == "radio" && network);
    int r = avformat_open_input(&fmt, storage::ffmpeg_name(path).c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (r < 0) {
        free_custom_io(custom_pb);
        if (!s.abort) {
            if (storage::is_volume_path(path) && !usbstorage::present(path)) set_error(s, tr("The USB drive isn't connected. Plug it in and try again."));
            else set_error(s, util::fmt(tr("Couldn't open stream (%s)"), av_err(r).c_str()));
        }
        return nullptr;
    }
    dvd_io_describe(fmt);  // Preserve the IFO duration before stream analysis.
    if (trace.on) log_message(LOG_OK, "FFmpeg", "radio: connected, looking at the stream");
    r = avformat_find_stream_info(fmt, nullptr);
    if (r < 0 && !s.abort) log_message(LOG_WARNING, "Player", "find_stream_info: %s", av_err(r).c_str());
    dvd_io_describe(fmt);
    return fmt;
}

bool reserve_hw_decoder(Session& s) {
    for (int i = 0; i < 300 && !s.abort; i++) {
        int free_ = 0;
        if (g_hw_busy.compare_exchange_strong(free_, 1)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!s.abort) log_message(LOG_WARNING, "Player", "Hardware decoder still in use: decoding in software");
    return false;
}

#ifdef __ANDROID__
// The MediaCodec decoder for a stream, when it is one they all take: 8-bit 4:2:0 (10-bit comes back in
// formats the player doesn't convert yet), in the profiles every device has. Null: decode in software.
const AVCodec* mediacodec_decoder(const AVCodecParameters* p) {
    if (p->codec_type != AVMEDIA_TYPE_VIDEO) return nullptr;
    if (p->format != AV_PIX_FMT_NONE && p->format != AV_PIX_FMT_YUV420P && p->format != AV_PIX_FMT_YUVJ420P &&
        p->format != AV_PIX_FMT_NV12)
        return nullptr;
    const char* name = nullptr;
    switch (p->codec_id) {
        case AV_CODEC_ID_H264:
            if (p->profile == AV_PROFILE_H264_HIGH_10 || p->profile == AV_PROFILE_H264_HIGH_422 ||
                p->profile == AV_PROFILE_H264_HIGH_444_PREDICTIVE)
                return nullptr;
            name = "h264_mediacodec";
            break;
        case AV_CODEC_ID_HEVC:
            if (p->profile != AV_PROFILE_UNKNOWN && p->profile != AV_PROFILE_HEVC_MAIN) return nullptr;
            name = "hevc_mediacodec";
            break;
        case AV_CODEC_ID_VP9:
            if (p->profile > 0) return nullptr;
            name = "vp9_mediacodec";
            break;
        case AV_CODEC_ID_VP8: name = "vp8_mediacodec"; break;
        case AV_CODEC_ID_MPEG4: name = "mpeg4_mediacodec"; break;
        default: return nullptr;
    }
    return avcodec_find_decoder_by_name(name);
}
#endif

// Whether a hardware decoder could take this stream (what reserve_hw_decoder() is for).
bool hardware_decoding_possible(const AVCodecParameters* p) {
    if (platform::is_wiiu()) return p->codec_id == AV_CODEC_ID_H264;
#ifdef __ANDROID__
    return mediacodec_decoder(p) != nullptr;
#else
    return false;
#endif
}

AVCodecContext* open_decoder(AVStream* st, bool allow_hw, bool* used_hw) {
    const AVCodec* codec = nullptr;
    if (used_hw) *used_hw = false;
    AVCodecParameters* p = st->codecpar;
#ifdef __ANDROID__
    if (allow_hw) {
        codec = mediacodec_decoder(p);
        if (codec && used_hw) *used_hw = true;
    }
#endif
    if (allow_hw && !codec && p->codec_id == AV_CODEC_ID_H264 && p->width <= 1920 && p->height <= 1088 &&
        p->format != AV_PIX_FMT_YUV420P10LE && p->profile != AV_PROFILE_H264_HIGH_10 &&
        p->profile != AV_PROFILE_H264_HIGH_422 && p->profile != AV_PROFILE_H264_HIGH_444_PREDICTIVE) {
        codec = avcodec_find_decoder_by_name("h264_wiiu");
        if (codec && used_hw) *used_hw = true;
    }
    // By name for H.264 so a software fallback never picks h264_wiiu (or h264_mediacodec) again.
    if (!codec) codec = p->codec_id == AV_CODEC_ID_H264 ? avcodec_find_decoder_by_name("h264") : avcodec_find_decoder(p->codec_id);
    if (!codec) return nullptr;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(ctx, p);
    ctx->pkt_timebase = st->time_base;
    if (!(used_hw && *used_hw) && p->codec_type == AVMEDIA_TYPE_VIDEO) {
        ctx->thread_count = platform::is_wiiu() ? 3 : 0;
        ctx->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
        if (platform::is_wiiu() && p->codec_id == AV_CODEC_ID_H264) {
            // The Wii U's processor has no SIMD for this: the cheapest ways to a software picture. The loop filter
            // is skipped on pictures nothing refers to (hardly visible), and the decoder may take shortcuts.
            ctx->skip_loop_filter = AVDISCARD_NONREF;
            ctx->flags2 |= AV_CODEC_FLAG2_FAST;
        }
    }
    if (used_hw && *used_hw) platform::attach_video_frames(ctx);  // decoded where the GPU draws them
    AVDictionary* opts = nullptr;
#ifdef __ANDROID__
    // For trying the system's other decoders: adb shell setprop debug.coffeeflix.codec c2.android.avc.decoder
    // (the names are in `adb shell dumpsys media.player`); without it the system's first choice.
    if (used_hw && *used_hw) {
        char name[PROP_VALUE_MAX] = "";
        if (__system_property_get("debug.coffeeflix.codec", name) > 0) {
            av_dict_set(&opts, "codec_name", name, 0);
            log_message(LOG_OK, "Player", "Asking MediaCodec for the decoder %s", name);
        }
    }
#endif
    const int opened = avcodec_open2(ctx, codec, &opts);
    av_dict_free(&opts);
    if (opened < 0) {
        platform::detach_video_frames(ctx);
        avcodec_free_context(&ctx);
        if (used_hw && *used_hw) {
            // Hardware refused it (unsupported profile/level): software fallback.
            *used_hw = false;
            return open_decoder(st, false, nullptr);
        }
        return nullptr;
    }
    return ctx;
}

int stream_channels(const AVCodecParameters* p) {
#ifdef HAVE_CH_LAYOUT
    return p->ch_layout.nb_channels;
#else
    return p->channels;
#endif
}

// Channel layout of a decoded audio frame as a mask, falling back to the default for its channel count.
int64_t frame_layout(const AVFrame* f) {
#ifdef HAVE_CH_LAYOUT
    if (f->ch_layout.order == AV_CHANNEL_ORDER_NATIVE) return (int64_t)f->ch_layout.u.mask;
    AVChannelLayout def = {};
    av_channel_layout_default(&def, f->ch_layout.nb_channels);
    return def.order == AV_CHANNEL_ORDER_NATIVE ? (int64_t)def.u.mask : 0;
#else
    return f->channel_layout ? (int64_t)f->channel_layout : av_get_default_channel_layout(f->channels);
#endif
}

// Resampler from the given input to interleaved S16 stereo at the mixer rate.
SwrContext* alloc_resampler(int64_t in_layout, AVSampleFormat in_fmt, int in_rate) {
#ifdef HAVE_CH_LAYOUT
    AVChannelLayout in = {}, out = AV_CHANNEL_LAYOUT_STEREO;
    if (av_channel_layout_from_mask(&in, (uint64_t)in_layout) < 0) return nullptr;
    SwrContext* swr = nullptr;
    if (swr_alloc_set_opts2(&swr, &out, AV_SAMPLE_FMT_S16, audio::RATE, &in, in_fmt, in_rate, 0, nullptr) < 0)
        return nullptr;
    return swr;
#else
    return swr_alloc_set_opts(nullptr, AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S16, audio::RATE, in_layout, in_fmt, in_rate,
                              0, nullptr);
#endif
}

std::string stream_language(AVStream* st) {
    const auto* language = av_dict_get(st->metadata, "language", nullptr, 0);
    return language ? language_code(language->value) : "";
}
std::string stream_label(AVStream* st, int n) {
    std::string lang, title;
    if (AVDictionaryEntry* e = av_dict_get(st->metadata, "language", nullptr, 0)) lang = e->value;
    if (AVDictionaryEntry* e = av_dict_get(st->metadata, "title", nullptr, 0)) title = e->value;
    std::string label = !title.empty() ? title : !lang.empty() ? util::lower(lang) : util::fmt(tr("Track %d"), n);
    if (!title.empty() && !lang.empty() && title.find(lang) == std::string::npos) label += " (" + lang + ")";
    const char* cname = avcodec_get_name(st->codecpar->codec_id);
    if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        int ch = stream_channels(st->codecpar);
        label += util::fmt(" \xC2\xB7 %s %s", util::lower(cname).c_str(),
                           ch >= 6 ? "5.1" : ch == 2 ? tr("stereo") : ch == 1 ? tr("mono") : "");
    }
    return label;
}

const char* codec_display_name(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264: return "H.264";
        case AV_CODEC_ID_HEVC: return "HEVC";
        case AV_CODEC_ID_VP8: return "VP8";
        case AV_CODEC_ID_VP9: return "VP9";
        case AV_CODEC_ID_MPEG4: return "MPEG-4";
        case AV_CODEC_ID_MPEG2VIDEO: return "MPEG-2";
        case AV_CODEC_ID_AAC: return "AAC";
        case AV_CODEC_ID_MP3: return "MP3";
        case AV_CODEC_ID_AC3: return "AC-3";
        case AV_CODEC_ID_EAC3: return "E-AC-3";
        case AV_CODEC_ID_FLAC: return "FLAC";
        case AV_CODEC_ID_OPUS: return "Opus";
        case AV_CODEC_ID_VORBIS: return "Vorbis";
        case AV_CODEC_ID_ALAC: return "ALAC";
        case AV_CODEC_ID_PCM_DVD: return "LPCM";
        case AV_CODEC_ID_DTS: return "DTS";
        default: return avcodec_get_name(id);
    }
}

// A picture no larger than `max_dim` either way (cover art can be 3000 pixels square: 36 MB of texture for a card 250 pixels wide).
SDL_Surface* shrunk(SDL_Surface* rgba, int max_dim) {
    const int big = std::max(rgba->w, rgba->h);
    if (big <= max_dim) return rgba;
    const float k = (float)max_dim / big;
    SDL_Surface* out = SDL_CreateRGBSurfaceWithFormat(0, std::max(1, (int)(rgba->w * k)), std::max(1, (int)(rgba->h * k)), 32,
                                                      SDL_PIXELFORMAT_RGBA32);
    if (!out) return rgba;
    SDL_SetSurfaceBlendMode(rgba, SDL_BLENDMODE_NONE);
    if (SDL_BlitScaled(rgba, nullptr, out, nullptr) != 0) {
        SDL_FreeSurface(out);
        return rgba;
    }
    SDL_FreeSurface(rgba);
    return out;
}

void extract_artwork(Session& s, AVFormatContext* fmt) {
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVStream* st = fmt->streams[i];
        if (!(st->disposition & AV_DISPOSITION_ATTACHED_PIC) || st->attached_pic.size <= 0) continue;
        // Keyed by the picture itself, so the tracks of one album (the same cover in each) share one texture, not one each.
        const std::string key = util::fmt("player-art-%016llx", (unsigned long long)util::hash64(
                                    std::string_view((const char*)st->attached_pic.data, std::min<size_t>(st->attached_pic.size, 1 << 20))));
        if (images::has(key)) {
            std::lock_guard<std::mutex> lk(s.meta_m);
            s.art_key = key;
            return;
        }
        SDL_RWops* rw = SDL_RWFromConstMem(st->attached_pic.data, st->attached_pic.size);
        SDL_Surface* surf = IMG_Load_RW(rw, 1);
        if (!surf) return;
        if ((long long)surf->w * surf->h > 16000000LL) {   // not a cover: refused, as every other picture of this size is
            SDL_FreeSurface(surf);
            return;
        }
        SDL_Surface* copy = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_RGBA32, 0);
        SDL_FreeSurface(surf);
        if (!copy) return;
        copy = shrunk(copy, 1024);
        SDL_Surface* blur = SDL_ConvertSurfaceFormat(copy, SDL_PIXELFORMAT_RGBA32, 0);   // of the shrunk one
        // Texture upload must happen on the main thread.
        tasks::on_main([key, copy, blur]() {
            images::put(key, copy);
            if (blur) images::put(key, blur, images::BLUR);
        });
        std::lock_guard<std::mutex> lk(s.meta_m);
        s.art_key = key;
        return;
    }
}

void fill_metadata(Session& s, AVFormatContext* fmt) {
    std::lock_guard<std::mutex> lk(s.meta_m);
    auto get = [&](const char* k) -> std::string {
        AVDictionaryEntry* e = av_dict_get(fmt->metadata, k, nullptr, 0);
        return e ? e->value : "";
    };
    if (s.src.title.empty()) s.src.title = get("title");
    if (s.src.subtitle.empty()) {
        std::string artist = get("artist"), album = get("album");
        s.src.subtitle = artist.empty() ? album : album.empty() ? artist : artist + " \xC2\xB7 " + album;
    }
    if (s.src.title.empty() && (s.src.service == "local" || s.src.service == "smb"))
        s.src.title = util::file_name(s.src.url);
}

void poll_icy(Session& s, AVFormatContext* fmt) {
    if (!fmt->pb || (fmt->flags & AVFMT_FLAG_CUSTOM_IO)) return;  // ICY comes from FFmpeg's HTTP client
    uint8_t* meta = nullptr;
    if (av_opt_get(fmt->pb, "icy_metadata_packet", AV_OPT_SEARCH_CHILDREN, &meta) < 0 || !meta) return;
    std::string m = (const char*)meta;
    av_free(meta);
    size_t p = m.find("StreamTitle='");
    if (p == std::string::npos) return;
    p += 13;
    size_t e = m.find("';", p);
    std::string title = m.substr(p, e == std::string::npos ? std::string::npos : e - p);
    // iHeart stations append key="value" tags: Artist - text="Song" song_spot="M" amgArtworkURL="..."
    size_t t = title.find(" text=\"");
    if (t != std::string::npos) {
        size_t v = t + 7, ve = title.find('"', v);
        std::string song = title.substr(v, ve == std::string::npos ? std::string::npos : ve - v);
        std::string artist = title.substr(0, t);
        if (artist.size() >= 2 && artist.compare(artist.size() - 2, 2, " -") == 0) artist.resize(artist.size() - 2);
        title = artist.empty() ? song : song.empty() ? artist : artist + " - " + song;
    }
    std::lock_guard<std::mutex> lk(s.meta_m);
    if (title != s.icy) {
        s.icy = title;
        log_message(LOG_OK, "Player", "Now playing: %s", title.c_str());
    }
}

// Seconds of the first video packet from where input 0 stands (after a seek: the keyframe it
// landed on), or -1. What it reads is dropped.
double first_video_time(Session& s) {
    Input& in = s.in[0];
    AVStream* st = in.fmt->streams[in.video];
    AVPacket* pkt = av_packet_alloc();
    double t = -1;
    for (int i = 0; pkt && i < 200 && !s.abort && av_read_frame(in.fmt, pkt) >= 0; i++) {
        bool video = pkt->stream_index == in.video;
        if (video) {
            t = ts_to_sec(pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts, st->time_base);
            if (t >= 0 && in.fmt->start_time != AV_NOPTS_VALUE) t -= in.fmt->start_time / (double)AV_TIME_BASE;
        }
        av_packet_unref(pkt);
        if (video) break;
    }
    av_packet_free(&pkt);
    return t;
}

// How much the demuxed packets may hold ahead of the playback. When FFmpeg reads the video itself
// (no http_io downloads ahead of it), they are all there is ahead: four times the packets, so
// that the bytes set the limit (8 s of 60 fps and 20 s of 24 fps weren't much for a slow
// connection), twice the sound (AC-3 is 40 s of 3 MB), and more of all once a long wait needs
// room (room_mb, keep_ahead()).
double room_scale(const Session& s) { return 1 + ((size_t)s.room_mb << 20) / (double)video_queue_bytes(); }
size_t video_queue_limit(const Session& s) { return video_queue_bytes() + ((size_t)s.room_mb << 20); }
size_t video_packet_limit(const Session& s) {
    return (size_t)(VIDEO_QUEUE_PACKETS * (s.in[0].chunked ? 1 : 4) * room_scale(s));
}
size_t audio_queue_limit(const Session& s) {
    return (size_t)(AUDIO_QUEUE_BYTES * (s.in[0].chunked ? 1 : 2) * room_scale(s));
}

void demux_loop(std::shared_ptr<Session> sp, int idx) {
    cpu::ThreadTag tag("demux");
    Session& s = *sp;
    Input& in = s.in[idx];
    AVPacket* pkt = av_packet_alloc();
    double last_icy = 0;
    // Input 0 read by FFmpeg from the network: what its reads got, and how long they took
    // (read_kb, read_ms), handed on in whole KB and ms.
    const bool meter = idx == 0 && in.remote && !in.chunked;
    AVStream* video = in.video >= 0 ? in.fmt->streams[in.video] : nullptr;
    const bool h264 = video && video->codecpar->codec_id == AV_CODEC_ID_H264;
    const auto* extra = video ? video->codecpar->extradata : nullptr;
    const int nal_length = h264 && video->codecpar->extradata_size >= 7 && extra && extra[0] == 1 ? (extra[4] & 3) + 1 : 0;
    int64_t unmetered_bytes = 0;
    double unmetered_busy = 0;

    while (!s.abort) {
        if (in.seek_req) {
            std::unique_lock<std::mutex> lk(s.seek_m);
            if (idx > 0 && s.snapping) {  // input 0 is finding where the video plays from
                lk.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            in.seek_req = false;
            const uint32_t gen = s.gen;
            const double t = s.seek_target;
            const bool snap = idx == 0 && s.snapping;
            const double lead = idx == 0 ? s.seek_lead_ms.exchange(0) / 1000.0 : 0;
            lk.unlock();
            // An earlier failed read stays in the I/O context, and would turn the file's real end into "I/O error".
            if (in.fmt->pb) in.fmt->pb->error = 0;
            auto seek_to = [&](double to) {
                int64_t ts = (int64_t)(to * AV_TIME_BASE);
                if (in.fmt->start_time != AV_NOPTS_VALUE) ts += in.fmt->start_time;
                int r = avformat_seek_file(in.fmt, -1, INT64_MIN, ts, ts, 0);
                if (r < 0) r = avformat_seek_file(in.fmt, -1, INT64_MIN, ts, INT64_MAX, AVSEEK_FLAG_BACKWARD);
                if (r < 0) log_message(LOG_WARNING, "Player", "Seek failed: %s", av_err(r).c_str());
            };
            seek_to(std::max(0.0, t - lead));
            if (snap) {
                // From the keyframe the video landed on, as at a start (open_session): the pictures
                // up to the spot would be downloaded and decoded only to be dropped, and the
                // downloads alone take longer than the video in them on a Wii U's Wi-Fi. Going
                // forward, only while that keeps at least half the jump (it could be back where it
                // was, or before); then from the spot exactly. (FFmpeg can't go to the keyframe
                // after a spot in YouTube's fragmented files: it looks only in fragments read.)
                const double kf = in.video >= 0 ? first_video_time(s) : -1;
                seek_to(t);
                const double from = s.seek_from;
                std::lock_guard<std::mutex> lk(s.seek_m);
                if (gen == s.gen) {
                    if (kf >= 0 && kf < t && kf > t - 15 && (t < from || kf >= (from + t) / 2)) s.seek_target = kf;
                    s.snapping = false;
                }
            }
            if (in.video >= 0) s.vq.flush();
            if (in.audio >= 0) s.aq.flush();
            in.eof = false;
            in.lost = false;
        }
        if (in.lost) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        // Back-pressure: stop reading when enough is buffered.
        bool v_full = in.video >= 0 && s.vq.bytes > video_queue_limit(s);
        bool a_full = in.audio >= 0 && s.aq.bytes > audio_queue_limit(s);
        bool v_enough = in.video < 0 || s.vq.count() >= video_packet_limit(s) || v_full;
        bool a_enough = in.audio < 0 || s.aq.count() > 160 || a_full;
        if (v_full || a_full || (v_enough && a_enough) || in.eof) {
            std::this_thread::sleep_for(std::chrono::milliseconds(in.eof ? 30 : 8));
            if (in.network && now() - last_icy > 1.5) {
                poll_icy(s, in.fmt);
                last_icy = now();
            }
            continue;
        }

        const uint32_t gen = s.gen;
        const double read_at = meter ? now() : 0;
        int r = av_read_frame(in.fmt, pkt);
        if (meter && r >= 0) {
            unmetered_busy += now() - read_at;
            unmetered_bytes += pkt->size;
            if (unmetered_bytes >= 64 << 10) {
                const int kb = (int)(unmetered_bytes >> 10), ms = (int)(unmetered_busy * 1000);
                s.read_kb += kb;
                s.read_ms += ms;
                unmetered_bytes -= (int64_t)kb << 10;
                unmetered_busy -= ms / 1000.0;
            }
        }
        if (gen != s.gen || in.seek_req || s.abort) {
            // A seek came while this waited for the network: what it read is from before it
            // (a picture without the ones it refers to, decoded after the decoder was reset).
            // Closing, it's cut short.
            av_packet_unref(pkt);
            continue;
        }
        if (r == AVERROR(EAGAIN)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (r < 0) {
            if (s.abort) break;
            if (r != AVERROR_EOF) log_message(LOG_WARNING, "Player", "read_frame: %s", av_err(r).c_str());
            if (r != AVERROR_EOF && in.remote) {
                // The connection broke: what was buffered plays on, and update() asks again from the spot.
                // Not the file's end (the picture would freeze, then "Finished" and a lost place).
                in.lost = true;
                continue;
            }
            in.eof = true;
            if (in.video >= 0) s.vq.set_eof();
            if (in.audio >= 0) s.aq.set_eof();
            continue;
        }

        // FFmpeg can return a partial packet before reporting the read failure.
        // Never feed that packet to hardware: some malformed inputs can wedge
        // the console decoder rather than returning an ordinary codec error.
        const bool bad_video = pkt->stream_index == in.video && h264 &&
            !complete_h264_packet(pkt->data, (size_t)std::max(pkt->size,0), nal_length);
        if ((pkt->flags & AV_PKT_FLAG_CORRUPT) || bad_video) {
            log_message(LOG_WARNING, "Player", "Rejected damaged %s packet (%d bytes); %s",
                        pkt->stream_index == in.video ? "video" : "media", pkt->size,
                        in.remote ? "recovering the connection" : "skipping to a clean keyframe");
            ++s.damaged_packets;
            if (in.remote) {
                if (in.fmt->pb) { http_io_discard(in.fmt->pb); avio_flush(in.fmt->pb); }
                in.lost = true;
            } else if (pkt->stream_index == in.video) ++s.video_damage;
            av_packet_unref(pkt);
            continue;
        }
        s.packets_read++;
        s.bytes_read += pkt->size;
        AVStream* st = in.fmt->streams[pkt->stream_index];
        // On the playback clock's scale (from the file's start time, as the decoders do).
        const int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        const double at = pts == AV_NOPTS_VALUE ? -1
                          : ts_to_sec(pts, st->time_base) -
                                (in.fmt->start_time != AV_NOPTS_VALUE ? in.fmt->start_time / (double)AV_TIME_BASE : 0);
        if (pkt->stream_index == in.video || pkt->stream_index == in.audio) {
            AVPacket* copy = av_packet_clone(pkt);
            if (!copy) {   // out of memory: that packet is lost, not the app
                static uint32_t said = 0;
                if (said++ % 100 == 0) log_message(LOG_WARNING, "Player", "No memory for a packet (%u so far): dropped", said);
                av_packet_unref(pkt);
                continue;
            }
            if (pkt->stream_index == in.video) s.vq.push(copy, gen, at, s.video_damage);
            else s.aq.push(copy, gen, at);
        } else if (idx == 0) {
            std::lock_guard<std::mutex> lk(s.sub_m);
            // A disc's chosen subtitles: their stream appears with their first picture.
            if (s.sub_disc_id >= 0 && s.sub_stream < 0 && st->id == s.sub_disc_id &&
                st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
                open_subtitle_decoder(s, in.fmt, pkt->stream_index);
            if (pkt->stream_index == s.sub_stream && s.sdec) {
            AVSubtitle sub;
            int got = 0;
            if (avcodec_decode_subtitle2(s.sdec, &sub, &got, pkt) >= 0 && got) {
                double start = ts_to_sec(pkt->pts, st->time_base) + sub.start_display_time / 1000.0;
                double end = sub.end_display_time ? ts_to_sec(pkt->pts, st->time_base) + sub.end_display_time / 1000.0
                                                  : start + ts_to_sec(pkt->duration, st->time_base);
                if (end <= start) end = start + 4;
                // Pictures go by the playback clock, which starts at the file's start time.
                const double base = in.fmt->start_time != AV_NOPTS_VALUE ? in.fmt->start_time / (double)AV_TIME_BASE : 0;
                if (sub.num_rects == 0)  // "nothing now": ends the picture showing
                    for (Session::ImageCue& c : s.image_cues)
                        if (c.start < start - base && c.end > start - base) c.end = start - base;
                for (unsigned i = 0; i < sub.num_rects; i++) {
                    AVSubtitleRect* rc = sub.rects[i];
                    if (rc->type == SUBTITLE_BITMAP) {
                        add_image_cue(s, start - base, end - base, rc);
                        continue;
                    }
                    bool sign = false;
                    std::string txt = rc->ass ? Subtitles::strip_ass(rc->ass, &sign) : rc->text ? rc->text : "";
                    if (!txt.empty()) s.subs.add(start, end, txt, sign);
                }
                avsubtitle_free(&sub);
            }
            }
        }
        av_packet_unref(pkt);

        if (in.network && now() - last_icy > 1.5) {
            poll_icy(s, in.fmt);
            last_icy = now();
        }
    }
    av_packet_free(&pkt);
}

// Calls `f` with the header byte of each NAL unit of an H.264 packet, while it returns true.
// `length_size`: bytes of each NAL unit's length (MP4), 0 for start codes (MPEG-TS). False when
// `f` stopped or the packet is malformed.
template <class F>
bool each_nal(const AVPacket* p, int length_size, F f) {
    const uint8_t* d = p->data;
    const uint8_t* end = d + p->size;
    if (length_size > 0) {
        while (end - d > length_size) {
            uint32_t n = 0;
            for (int i = 0; i < length_size; i++) n = n << 8 | d[i];
            d += length_size;
            if (n == 0 || n > (uint32_t)(end - d) || !f(d[0])) return false;
            d += n;
        }
    } else {
        for (; end - d > 3; d++)
            if (d[0] == 0 && d[1] == 0 && d[2] == 1) {
                if (!f(d[3])) return false;
                d += 2;
            }
    }
    return true;
}

// Whether an H.264 packet is a picture no other picture refers to (nal_ref_idc 0 in its slices:
// the B-frames of YouTube's streams, over half of them), so leaving it out harms no other.
bool unreferenced_picture(const AVPacket* p, int length_size) {
    bool slice = false;
    return each_nal(p, length_size, [&](uint8_t header) {  // false: a reference picture, or not a picture at all
        const int type = header & 0x1f;
        if (type == 1 || type == 5) slice = true;
        return !(type == 5 || type == 7 || type == 8 || (type == 1 && header >> 5));
    }) && slice;
}

// Whether an H.264 packet is an IDR picture: nothing after it refers to a picture before it.
bool idr_picture(const AVPacket* p, int length_size) {
    bool idr = false;
    each_nal(p, length_size, [&](uint8_t header) { return !(idr = (header & 0x1f) == 5); });
    return idr;
}

void video_loop(std::shared_ptr<Session> sp) {
    cpu::ThreadTag tag("video");
    Session& s = *sp;
    FrameConverter conv;
    bool color_path_reported = false;
    AVFrame* frame = av_frame_alloc();
    uint32_t dec_gen = s.gen;
    bool drained = false;
    uint32_t drain_gen = 0;  // s.gen when it began draining: a seek since, and it isn't the end
    int64_t frame_count = 0;
    double fps = 0;
    int dropped_in_row = 0;
    double catch_up_until = 0;  // leaving out unreferenced pictures until then (at least)
    const AVDiscard base_skip = s.vdec->skip_frame;
    unsigned damage = 0;
    bool keyframe_seen = false;  // packets before the first keyframe can't give a picture
    AVStream* st = s.in[0].fmt->streams[s.in[0].video];
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) fps = av_q2d(st->avg_frame_rate);
    // The Wii U's decoder does its work as a packet goes in, about 20 ms for a 1080p picture: 50 a
    // second at most, short of 1080p60's 60. Rather than fall behind and then lose pictures in
    // bursts, it leaves out unreferenced ones evenly, as many as keep it busy for BUSY of the
    // time: about 45 pictures a second. Lighter streams (720p60: 8 ms) keep all of theirs.
    constexpr double BUSY = 0.9;
    const bool thin = s.hw;
    const AVCodecParameters* par = st->codecpar;
    const int length_size = par->extradata_size >= 7 && par->extradata[0] == 1 ? (par->extradata[4] & 3) + 1 : 0;
    double cost = 0;          // seconds a picture takes the decoder, smoothed
    double cost_slow = 0;     // ...over a few seconds (the mean of the first ones)
    int cost_n = 0;
    double credit = 0;        // pictures it has time for (decimation)
    double unref_share = -1;  // of the packets, smoothed
    int thin_packets = 0;
    double decode_took = 0;  // by the last packet: going in, and its pictures coming out
    bool timed = false;      // ...and it counts toward `cost`
    // A quality shown at 30 fps (quality_fps()) of a 60 fps stream: every other picture, the ones
    // on the 30 fps grid counted from the last keyframe, so the motion stays even. Unreferenced
    // pictures off it aren't decoded; the others are (later ones need them) but not shown.
    const int every = quality_fps(s.src.quality) == 30 && fps > 45 ? (int)std::lround(fps / 30) : 1;
    int64_t grid_from = AV_NOPTS_VALUE;  // pts of the last keyframe packet
    std::deque<int64_t> hidden;          // pts of pictures decoded only for the ones after them
    if (every > 1) s.keep_share = 1.0f / every;
    // When leaving out unreferenced pictures isn't enough (few B-frames, a busy scene), the decoder
    // falls behind. It catches up before a keyframe that starts afresh (an IDR: nothing after it
    // refers to a picture before it): the pictures up to it are left out, the last one shown stays
    // up a moment, and the decoder gets ahead again. It does so when that keyframe is due within
    // `lead`, so each run of pictures from one keyframe to the next starts about that far ahead
    // (Session::max_frames holds them), room for the busier parts of it.
    const bool tails_on = thin && fps > 31 && par->height > 720;
    const double lead = fps > 0 ? (s.max_frames - 1) / fps : 0;
    const double start_time = s.in[0].fmt->start_time != AV_NOPTS_VALUE ? s.in[0].fmt->start_time / (double)AV_TIME_BASE : 0;
    auto due_in = [&](int64_t pts) { return ts_to_sec(pts, s.vtb) - start_time - s.clock_now; };
    bool tail_skip = false;             // leaving out the pictures up to the next keyframe
    int tail = 0;                       // pictures left out before it
    int next_key = 0;                   // the next keyframe waiting: 0 not seen yet, 1 an IDR, 2 not
    int64_t next_key_pts = AV_NOPTS_VALUE;
    int64_t last_key = AV_NOPTS_VALUE;  // pts of the last IDR keyframe decoded
    double gop = 0;                     // seconds from IDR to IDR, smoothed
    double freeze = 0;                  // seconds left out before each IDR, smoothed (from the third)
    int gops = 0, idr_keys = 0;
    bool idr_rare = false;              // more than 10 s from one to the next
    double unref_slow = 0;              // unref_share over a few seconds (the mean of the first ones)
    int unref_n = 0;

    while (!s.abort) {
        if (timed && decode_took > 0) {
            cost = cost > 0 ? 0.95 * cost + 0.05 * decode_took : decode_took;
            cost_slow += (decode_took - cost_slow) / std::min(++cost_n, 200);
        }
        decode_took = 0;
        timed = false;
        QPacket qp{nullptr, 0};
        if (!s.vq.pop(qp, s.abort, 50)) {
            if (s.vq.drained() && !drained && !s.abort) {
                drain_gen = s.gen;
                avcodec_send_packet(s.vdec, nullptr);  // flush remaining frames
                drained = true;
            } else if (!drained) {
                continue;
            }
            qp.pkt = nullptr;
        } else {
            drained = false;
        }

        if (qp.pkt) {
            if (qp.gen != s.gen) {  // from before a seek
                av_packet_free(&qp.pkt);
                continue;
            }
            if (qp.gen != dec_gen) {
                avcodec_flush_buffers(s.vdec);
                dec_gen = qp.gen;
                hidden.clear();
                tail_skip = false;
                tail = next_key = gops = 0;
                last_key = AV_NOPTS_VALUE;
            }
            if (damage != qp.damage) {
                damage = qp.damage; keyframe_seen = false;
                avcodec_flush_buffers(s.vdec);
            }
            const bool key = qp.pkt->flags & AV_PKT_FLAG_KEY;
            if (key) keyframe_seen = true;
            // Of the decoder's time, all pictures but the unreferenced ones take.
            const double need = cost > 0 ? (1 - std::max(unref_share, 0.0)) * fps * cost : 0;
            if (key && tails_on) {
                // Some streams' keyframes are only sometimes IDRs (YouTube's): it catches up
                // before those, so runs are counted from one to the next.
                next_key = 0;
                const bool idr = idr_picture(qp.pkt, length_size);
                if (idr) idr_keys++;
                if (qp.pkt->pts != AV_NOPTS_VALUE && last_key != AV_NOPTS_VALUE && qp.pkt->pts > last_key &&
                    (qp.pkt->pts - last_key) * av_q2d(s.vtb) > 10)
                    idr_rare = true;
                if (idr && qp.pkt->pts != AV_NOPTS_VALUE) {
                    if (last_key != AV_NOPTS_VALUE && qp.pkt->pts > last_key && s.clock_running) {
                        const double g = (qp.pkt->pts - last_key) * av_q2d(s.vtb), f = tail / fps;
                        gop = gop > 0 ? 0.7 * gop + 0.3 * g : g;
                        if (++gops > 2) freeze = gops == 3 ? f : 0.7 * freeze + 0.3 * f;  // after the start's
                        if (tail) s.tail_ms_max = std::max(s.tail_ms_max.load(), (int)std::lround(f * 1e3));
                    }
                    last_key = qp.pkt->pts;
                }
                tail_skip = false;
                tail = 0;
            } else if (!key && !tail_skip && tails_on && need > 0.9 && s.clock_running && qp.pkt->pts != AV_NOPTS_VALUE &&
                       due_in(qp.pkt->pts) < lead) {
                if (!next_key) {
                    bool idr = false;
                    if (s.vq.next_key(dec_gen, next_key_pts, idr, [&](const AVPacket* k) { return idr_picture(k, length_size); }))
                        next_key = idr ? 1 : 2;
                }
                if (next_key == 1 && due_in(next_key_pts) < lead) {
                    tail_skip = true;
                    s.tails++;
                }
            }
            if (tail_skip) {
                tail++;
                s.left_out++;
                s.tail_out++;
                av_packet_free(&qp.pkt);
                continue;
            }
            const bool unref = (thin || every > 1) && unreferenced_picture(qp.pkt, length_size);
            if (thin) {
                unref_share = unref_share < 0 ? unref : 0.98 * unref_share + 0.02 * unref;
                unref_slow += (unref - unref_slow) / std::min(++unref_n, 200);
                s.unreferenced_share = (float)unref_share;
                // More than the decoder has time for even with every unreferenced picture left out
                // (a stream with few B-frames, a slower decoder): it catches up before keyframes
                // (above). Frozen much of the time (estimated from the start, then as seen) or for
                // long each time, and 720p60 (lighter) plays better, so only above 720p30. Streams
                // with few IDR keyframes can't catch up so.
                if (++thin_packets > 300 && cost > 0 && fps > 31 && par->height > 720 && !s.decoder_too_slow) {
                    const double steady = (1 - unref_slow) * fps * cost_slow;
                    const double share = steady > 1 ? 1 - 1 / steady : 0;  // of the time, frozen
                    const bool slow = idr_keys == 0 || idr_rare
                                          ? steady > 1
                                          : share > 0.1 || (gops >= 6 && (freeze > 0.3 || freeze > 0.08 * gop));
                    if (slow) {
                        s.freeze = (float)(gops >= 6 ? freeze : share * gop);
                        s.gop = (float)gop;
                        s.decoder_too_slow = true;
                    }
                }
            }
            if (every > 1 && qp.pkt->pts != AV_NOPTS_VALUE) {
                if ((qp.pkt->flags & AV_PKT_FLAG_KEY) || grid_from == AV_NOPTS_VALUE) grid_from = qp.pkt->pts;
                if (std::llround((qp.pkt->pts - grid_from) * av_q2d(s.vtb) * fps) % every != 0) {
                    if (unref) {
                        s.left_out++;
                        av_packet_free(&qp.pkt);
                        continue;
                    }
                    hidden.push_back(qp.pkt->pts);
                    if (hidden.size() > 64) hidden.pop_front();
                }
            }
            if (thin && cost > 0 && fps > 0) {
                // Of the packets that get here: shown at 30 fps, the unreferenced half off the
                // grid is gone already.
                const double rate = fps * (1 - std::max(unref_share, 0.0) * (every - 1) / every);
                const double keep = std::min(1.0, BUSY / (rate * cost));
                s.keep_share = (float)(std::max(0.0, 1.0 / every - rate / fps * (1 - keep)) *  // shown of all
                                       (1 - (gop > 0 ? std::min(1.0, freeze / gop) : 0.0)));
                credit += keep;
                if (credit < 1 && unref) {
                    s.left_out++;
                    av_packet_free(&qp.pkt);
                    continue;
                }
                credit = std::max(credit - 1, -1.0);
            }
            // Timed when the decoder decodes it (catching up, it leaves out unreferenced ones).
            timed = thin && !(unref && s.vdec->skip_frame >= AVDISCARD_NONREF);
            double start = now();
            int r = avcodec_send_packet(s.vdec, qp.pkt);
            decode_took = now() - start;
            s.decode_us += (int)(decode_took * 1e6);
            s.decoded++;
            av_packet_free(&qp.pkt);
            if (keyframe_seen) s.video_in++;
            if (r == AVERROR_EXTERNAL && s.mediacodec) {
                s.decoder_failed = true;
                continue;
            }
            if (r < 0 && r != AVERROR(EAGAIN)) continue;
        }

        for (;;) {
            double start = now();
            int r = avcodec_receive_frame(s.vdec, frame);
            decode_took += now() - start;
            s.decode_us += (int)((now() - start) * 1e6);
            if (r == AVERROR_EOF) {
                if (drain_gen == s.gen) s.video_eof = true;
                avcodec_flush_buffers(s.vdec);
                break;
            }
            if (r == AVERROR_EXTERNAL && s.mediacodec) s.decoder_failed = true;
            if (r < 0) break;
            s.video_out++;
            int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
            if (!hidden.empty()) {  // off the 30 fps grid
                auto h = std::find(hidden.begin(), hidden.end(), frame->pts != AV_NOPTS_VALUE ? frame->pts : ts);
                if (h != hidden.end()) {
                    hidden.erase(h);
                    av_frame_unref(frame);
                    continue;
                }
            }
            double pts = ts_to_sec(ts, s.vtb);
            if (pts < 0) pts = fps > 0 ? frame_count / fps : 0;
            frame_count++;
            if (s.in[0].fmt->start_time != AV_NOPTS_VALUE) pts -= s.in[0].fmt->start_time / (double)AV_TIME_BASE;
            s.video_eof = false;

            // Accurate seek: decode past frames silently.
            if (pts < s.seek_target - 0.02 && dec_gen == s.gen) {
                av_frame_unref(frame);
                continue;
            }

            {
                std::unique_lock<std::mutex> lk(s.fm);
                s.fcv.wait(lk, [&] { return s.abort || s.frames.size() < s.max_frames || dec_gen != s.gen; });
            }
            if (s.abort) break;
            if (dec_gen != s.gen) {
                av_frame_unref(frame);
                continue;
            }

            // Behind the clock (decoding or converting is too slow for this stream): skip the
            // conversion of late pictures, keeping one in four so the picture still moves, and
            // have the decoder leave out pictures nothing refers to (most B-frames) until it
            // is comfortably ahead again.
            if (s.clock_running) {
                double lag = s.clock_now - pts;
                double t = now();
                if (lag > 0.3 && s.vdec->skip_frame < AVDISCARD_NONREF) {
                    s.vdec->skip_frame = AVDISCARD_NONREF;
                    catch_up_until = t + 5;
                    log_message(LOG_WARNING, "Player", "Video %.2f s behind: skipping pictures to catch up", lag);
                } else if (lag < -0.05 && t > catch_up_until && s.vdec->skip_frame > base_skip) {
                    s.vdec->skip_frame = base_skip;
                    log_message(LOG_OK, "Player", "Video caught up");
                }
                // (Pictures of the Wii U's decoder cost nothing to show: those late while it catches
                // up before a keyframe show late rather than one in four.)
                if (lag > (tails_on ? 0.2 : 0.1) && dropped_in_row < 3) {
                    dropped_in_row++;
                    s.dropped++;
                    av_frame_unref(frame);
                    continue;
                }
            }
            dropped_in_row = 0;

            std::unique_ptr<VFrame> vf;
            {
                std::lock_guard<std::mutex> lk(s.fm);
                if (!s.spare.empty()) {
                    vf = std::move(s.spare.back());
                    s.spare.pop_back();
                }
            }
            if (!vf) vf = std::make_unique<VFrame>();
            vf->w = frame->width;
            vf->h = frame->height;
            vf->pts = pts;
            vf->gen = dec_gen;
            bool ok = true;
            // Interlaced MPEG-2 pictures (DVD video shot on video) are smoothed on the CPU path: the renderer's own YUV path
            // would show the combing of the two fields.
            const bool interlaced = s.vdec->codec_id == AV_CODEC_ID_MPEG2VIDEO && frame_interlaced(frame);  // not the hardware H.264 path
            vf->full709_matrix = false;
            // The Wii U's decoder does not say the range or the matrix of its pictures: what the stream says of itself
            // (a full-range "yuvj420p" stream, BT.709) is used then, and not the limited-range default.
            if (frame->color_range == AVCOL_RANGE_UNSPECIFIED && s.vdec->color_range != AVCOL_RANGE_UNSPECIFIED)
                frame->color_range = s.vdec->color_range;
            if (frame->colorspace == AVCOL_SPC_UNSPECIFIED && s.vdec->colorspace != AVCOL_SPC_UNSPECIFIED)
                frame->colorspace = s.vdec->colorspace;
            const bool gpu_yuv = !interlaced && yuv_texture_format(frame, vf->format, vf->yuv_mode, vf->full709_matrix);
            if (!color_path_reported) {
                color_path_reported = true;
                const char* pixel = av_get_pix_fmt_name((AVPixelFormat)frame->format);
                const char* range = av_color_range_name(frame->color_range);
                const char* space = av_color_space_name(frame->colorspace);
                log_message(LOG_OK, "Player", "Decoded color: %s, range %s (%d), space %s (%d); full %d, BT.709 %d; %s",
                            pixel ? pixel : "unknown", range ? range : "unknown", (int)frame->color_range,
                            space ? space : "unknown", (int)frame->colorspace, yuv_full_range(frame), yuv_bt709(frame),
                            gpu_yuv ? (vf->full709_matrix ? "GPU YUV with full-range BT.709 matrix" : "GPU YUV with standard matrix")
                                    : (interlaced ? "CPU RGBA with deinterlacing" : "CPU RGBA"));
            }
            if (gpu_yuv) {
                av_frame_move_ref(vf->yuv, frame);
            } else {
                vf->format = SDL_PIXELFORMAT_RGBA32;
                vf->yuv_mode = SDL_YUV_CONVERSION_BT601;
                vf->full709_matrix = false;
                vf->rgba.resize((size_t)vf->w * vf->h * 4);
                platform::video_frame_cpu_read(frame);
                ok = conv.convert(frame, vf->rgba.data(), vf->w * 4, interlaced);
            }
            av_frame_unref(frame);
            if (!ok) continue;
            std::lock_guard<std::mutex> lk(s.fm);
            s.frames.push_back(std::move(vf));
        }
    }
    av_frame_free(&frame);
}

// The audio thread's way to the mixer, at the playback speed. What it sends is kept for a few
// seconds, so that when the speed changes, the part the mixer hasn't played yet can be taken
// back and sent again at the new speed (right away, not seconds later).
class AudioOut {
public:
    explicit AudioOut(Session& s) : s_(s) {}

    // Sends `n` decoded frames starting at media time `pts`, of decoder generation `gen`.
    void put(const int16_t* p, size_t n, double pts, uint32_t gen) {
        if (gen != gen_) {  // seeked: none of what was kept belongs anymore
            gen_ = gen;
            history_.clear();
            kept_ = 0;
            tempo_.reset();
        }
        Chunk c;
        while (kept_ > KEEP_FRAMES && !history_.empty()) {
            c = std::move(history_.front());  // reuse its memory
            kept_ -= c.frames.size() / 2;
            history_.pop_front();
        }
        c.pts = pts;
        c.frames.assign(p, p + n * 2);
        history_.push_back(std::move(c));
        kept_ += n;
        if (speed_ != s_.speed) resend();
        else if (!send(p, n, pts)) resend();
    }

    // Between packets (or while none arrive): picks up a new speed for what's queued.
    void check() {
        if (speed_ == s_.speed) return;
        if (gen_ != s_.gen) {  // nothing current was sent yet
            speed_ = s_.speed;
            tempo_.reset();
            tempo_.set_speed(speed_);
            return;
        }
        resend();
    }

private:
    static constexpr size_t KEEP_FRAMES = audio::RATE * 5;  // the mixer holds up to 2 s, 4 s of media at 2x
    static constexpr int FADE_FRAMES = audio::RATE / 400;   // 2.5 ms fade-in after a resend

    struct Chunk {
        double pts = 0;
        std::vector<int16_t> frames;
    };

    uint32_t tag() const { return (s_.id << 16) | (gen_ & 0xFFFF); }
    bool current() const { return !s_.abort && gen_ == s_.gen; }

    // To the mixer at speed_, waiting while it's full. False if the speed changed meanwhile.
    bool send(const int16_t* p, size_t n, double pts) {
        if (speed_ != 1) {
            stretched_.clear();
            pts = tempo_.process(p, n, pts, stretched_);
            if (pts < 0) return true;  // the stretcher is still filling up
            p = stretched_.data();
            n = stretched_.size() / 2;
        }
        if (fade_ < FADE_FRAMES) {
            if (p != stretched_.data()) {
                stretched_.assign(p, p + n * 2);
                p = stretched_.data();
            }
            for (size_t i = 0; i < n && fade_ < FADE_FRAMES; i++, fade_++) {
                float g = (fade_ + 1.0f) / (FADE_FRAMES + 1);
                stretched_[i * 2] = (int16_t)(stretched_[i * 2] * g);
                stretched_[i * 2 + 1] = (int16_t)(stretched_[i * 2 + 1] * g);
            }
        }
        size_t written = 0;
        while (written < n && current()) {
            if (speed_ != s_.speed) return false;
            size_t w = audio::stream_write(p + written * 2, n - written, pts + (double)written * speed_ / audio::RATE,
                                           tag(), speed_);
            written += w;
            if (w == 0) std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
        return true;
    }

    // Takes back what the mixer hasn't played yet (all but a moment) and sends it again, from
    // what was kept, at the speed now asked for.
    void resend() {
        for (;;) {
            speed_ = s_.speed;
            tempo_.reset();
            tempo_.set_speed(speed_);
            double from = audio::stream_cut(tag(), 0.1);
            fade_ = from >= 0 ? 0 : FADE_FRAMES;
            bool changed = false;
            for (const Chunk& c : history_) {
                size_t n = c.frames.size() / 2, skip = 0;
                if (from > c.pts) skip = std::min(n, (size_t)std::lround((from - c.pts) * audio::RATE));
                if (skip >= n) continue;
                if (!send(c.frames.data() + skip * 2, n - skip, c.pts + (double)skip / audio::RATE)) {
                    changed = true;
                    break;
                }
                if (!current()) return;
            }
            if (!changed) return;
        }
    }

    Session& s_;
    uint32_t gen_ = 0;
    float speed_ = 1;
    audio::Tempo tempo_;
    std::vector<int16_t> stretched_;
    std::deque<Chunk> history_;
    size_t kept_ = 0;  // frames in history_
    int fade_ = FADE_FRAMES;
};

void audio_loop(std::shared_ptr<Session> sp) {
    cpu::ThreadTag tag("audio");
    Session& s = *sp;
    AVFrame* frame = av_frame_alloc();
    SwrContext* swr = nullptr;
    int64_t swr_layout = 0;
    int swr_rate = 0, swr_fmt = -1;
    std::vector<int16_t> buf;
    uint32_t dec_gen = s.gen;
    bool drained = false;
    uint32_t drain_gen = 0;  // as in video_loop
    double next_pts = 0;
    Input& in = s.in[s.audio_input];
    double start_offset = in.fmt->start_time != AV_NOPTS_VALUE ? in.fmt->start_time / (double)AV_TIME_BASE : 0;
    AudioOut sink(s);

    while (!s.abort) {
        sink.check();
        QPacket qp{nullptr, 0};
        if (!s.aq.pop(qp, s.abort, 50)) {
            if (s.aq.drained() && !drained && !s.abort) {
                drain_gen = s.gen;
                avcodec_send_packet(s.adec, nullptr);
                drained = true;
            } else if (!drained) {
                continue;
            }
        } else {
            drained = false;
        }
        if (qp.pkt) {
            if (qp.gen != s.gen) {
                av_packet_free(&qp.pkt);
                continue;
            }
            if (qp.gen != dec_gen) {
                avcodec_flush_buffers(s.adec);
                dec_gen = qp.gen;
            }
            int r = avcodec_send_packet(s.adec, qp.pkt);
            av_packet_free(&qp.pkt);
            if (r < 0 && r != AVERROR(EAGAIN)) continue;
        }
        for (;;) {
            int r = avcodec_receive_frame(s.adec, frame);
            if (r == AVERROR_EOF) {
                if (drain_gen == s.gen) s.audio_eof = true;
                avcodec_flush_buffers(s.adec);
                break;
            }
            if (r < 0) break;
            s.audio_eof = false;
            int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
            double pts = ts != AV_NOPTS_VALUE ? ts_to_sec(ts, s.atb) - start_offset : next_pts;
            next_pts = pts + (double)frame->nb_samples / frame->sample_rate;

            int64_t layout = frame_layout(frame);
            if (!swr || layout != swr_layout || frame->sample_rate != swr_rate || frame->format != swr_fmt) {
                swr_free(&swr);
                swr = alloc_resampler(layout, (AVSampleFormat)frame->format, frame->sample_rate);
                if (!swr || swr_init(swr) < 0) {
                    swr_free(&swr);
                    av_frame_unref(frame);
                    continue;
                }
                swr_layout = layout;
                swr_rate = frame->sample_rate;
                swr_fmt = frame->format;
            }
            int max_out = (int)av_rescale_rnd(swr_get_delay(swr, swr_rate) + frame->nb_samples, audio::RATE, swr_rate,
                                              AV_ROUND_UP);
            buf.resize((size_t)max_out * 2);
            uint8_t* out = (uint8_t*)buf.data();
            int n = swr_convert(swr, &out, max_out, (const uint8_t**)frame->extended_data, frame->nb_samples);
            av_frame_unref(frame);
            if (n <= 0) continue;

            const int16_t* p = buf.data();
            // Accurate seek: trim samples before the target.
            double target = s.seek_target;
            if (pts < target - 0.005) {
                int skip = (int)((target - pts) * audio::RATE);
                if (skip >= n) continue;
                p += skip * 2;
                n -= skip;
                pts = target;
            }
            sink.put(p, n, pts, dec_gen);
        }
    }
    swr_free(&swr);
    av_frame_free(&frame);
}

// Loads an external subtitle file on a thread of its own: a slow answer (YouTube's captions took 8 s
// once) must not hold up the picture, and the cues turn up when they arrive. The viewer choosing
// another track in the meantime (a new generation) drops it.
void load_subtitles_async(std::shared_ptr<Session> sp, std::string u, uint32_t generation) {
    std::thread([sp, u, generation]() {
        cpu::ThreadTag tag("subtitles");
        std::string data;
        bool ok = util::starts_with(u, "http") ? [&] {
            http::Request req;
            req.url = u; req.timeout = 15; req.cancel = &sp->abort; req.private_url = true;
            req.require_tls = sp->src.http_only && util::starts_with(u, "https://");
            http::Response r = http::perform(req);
            data = std::move(r.body);
            return r.ok();
        }() : smb::is_url(u) ? smb::read_file(u, data) : util::read_file(u, data);
        if (!ok || sp->abort) return;
        Subtitles parsed;  // outside the lock: the UI thread asks for the cue on every frame
        parsed.load(data);
        std::lock_guard<std::mutex> lk(sp->sub_m);
        if (sp->sub_generation == generation) sp->subs.swap(parsed);
    }).detach();
}

void open_session(std::shared_ptr<Session> sp) {
    cpu::ThreadTag tag("opening");
    Session& s = *sp;
    session_stage(s, "opener: begin");
    struct EndStage {
        Session& session;
        ~EndStage() { session_stage(session, session.abort ? "opener: cancelled" : "opener: returned"); }
    } end_stage{s};
    double t = now();
    auto lap = [&](const std::string& step) {
        double t2 = now();
        if (t2 - t >= 0.05) s.startup += util::fmt("%s %.1f s, ", step.c_str(), t2 - t);
        t = t2;
    };
    if (s.src.require_previous_close) {
        session_stage(s, "opener: waiting for previous cleanup");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(PREVIOUS_CLOSE_WAIT_MS);
        while (g_closers.load() > 0) {
            if (s.abort) return;
            if (std::chrono::steady_clock::now() >= deadline) {
                if (s.abort) return;
                session_stage(s, "opener: previous cleanup timed out");
                set_error(s, tr("Previous playback is still closing. Try again in a moment."));
                return;  // no resolver, connection or decoder may start yet
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (s.abort) return;
        session_stage(s, "opener: previous cleanup complete");
    }
    // Existing best-effort account limit: its legacy timeout still proceeds.
    for (int i = 0; s.src.one_connection && g_closers > 0 && i < 300 && !s.abort; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (s.src.resolve) {
        session_stage(s, "opener: resolve begin");
        s.step = 0;
        std::string err;
        Source resolved = s.src;
        resolved.resolve_cancel = &s.abort;
        bool ok = resolved.resolve(resolved, err);
        session_stage(s, "opener: resolve returned");
        resolved.resolve_cancel = nullptr;
        if (s.abort) return;
        if (!ok) {
            set_error(s, err.empty() ? tr("Couldn't load this stream") : err);
            return;
        }
        resolved.resolve = nullptr;
        resolved.link_refused = false;
        {
            std::lock_guard<std::mutex> lk(s.meta_m);
            s.src = std::move(resolved);
        }
        lap("finding the stream");
    }
    s.step = 1;
    // A separate audio track opens alongside the video: each takes a connection, a few round
    // trips and a first range, and one after the other added seconds to starting.
    AVFormatContext* audio_fmt = nullptr;
    std::thread audio_opener;
    if (!s.src.audio_url.empty()) {
        audio_opener = std::thread([&s, &audio_fmt] {
            cpu::ThreadTag tag("opening");
            audio_fmt = open_input(s, s.src.audio_url, s.in[1]);
        });
    }
    s.in[0].fmt = open_input(s, s.src.url, s.in[0]);
    lap(s.in[0].network ? "connecting" : "opening");
    if (audio_opener.joinable()) {
        if (!s.in[0].fmt) s.abort = true;  // failed: the audio isn't needed now (its error isn't either)
        s.step = 2;
        audio_opener.join();
        lap("waiting for the audio");
        if (audio_fmt && !s.in[0].fmt) close_input(&audio_fmt);
    }
    if (!s.in[0].fmt) return;
    s.inputs = 1;
    if (!s.src.audio_url.empty()) {
        if (!audio_fmt) return;
        s.in[1].fmt = audio_fmt;
        s.inputs = 2;
    }
    if (s.abort) return;
    s.step = 3;
    session_stage(s, "opener: decoder setup begin");

    AVFormatContext* f0 = s.in[0].fmt;
    int v = av_find_best_stream(f0, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (v >= 0 && (f0->streams[v]->disposition & AV_DISPOSITION_ATTACHED_PIC)) v = -1;
    s.in[0].video = v;

    // Audio and subtitle tracks of the primary input (published at once: the screen reads them).
    std::vector<Track> audio_tracks, sub_tracks;
    int n_audio = 0;
    for (unsigned i = 0; i < f0->nb_streams; i++) {
        AVStream* st = f0->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) audio_tracks.push_back(Track{(int)i, stream_label(st, ++n_audio), stream_language(st)});
        if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && !dvd_io_is(f0)) {  // a disc's: below
            AVCodecID id = st->codecpar->codec_id;
            if (id == AV_CODEC_ID_SUBRIP || id == AV_CODEC_ID_TEXT || id == AV_CODEC_ID_ASS || id == AV_CODEC_ID_SSA ||
                id == AV_CODEC_ID_MOV_TEXT || id == AV_CODEC_ID_WEBVTT || id == AV_CODEC_ID_DVD_SUBTITLE)
                sub_tracks.push_back(Track{(int)i, stream_label(st, (int)sub_tracks.size() + 1), stream_language(st),
                                           (st->disposition & AV_DISPOSITION_DEFAULT) != 0});
        }
    }
    // A disc's subtitles, as its tables list them (2000 + their number).
    for (const DiscSubtitle& d : dvd_io_subtitles(f0)) {
        const int k = (int)sub_tracks.size() + 1;
        sub_tracks.push_back(Track{2000 + d.stream_id - 0x20, d.language.empty() ? util::fmt(tr("Track %d"), k) : d.language,
                                   language_code(d.language)});
    }
    for (size_t i = 0; i < s.src.external_subs.size(); i++)
        sub_tracks.push_back(Track{1000 + (int)i, s.src.external_subs[i].first, language_code(s.src.external_subs[i].first)});
    // Chapters: the file's, or a disc's.
    std::vector<double> chapters;
    std::vector<std::string> chapter_titles;
    for (unsigned i = 0; i < f0->nb_chapters; i++) {
        chapters.push_back(f0->chapters[i]->start * av_q2d(f0->chapters[i]->time_base) -
                           (f0->start_time != AV_NOPTS_VALUE ? f0->start_time / (double)AV_TIME_BASE : 0));
        const auto* name = av_dict_get(f0->chapters[i]->metadata, "title", nullptr, 0);
        chapter_titles.push_back(name ? util::trim(name->value) : std::string());
    }
    if (chapters.empty()) chapters = dvd_io_chapters(f0);
    if (chapters.empty())  // the service's own list (YouTube: from the description)
        for (const auto& c : s.src.chapters) {
            chapters.push_back(c.first);
            chapter_titles.push_back(c.second);
        }
    chapter_titles.resize(chapters.size());
    if (chapters.size() > 1 || !dvd_io_subtitles(f0).empty())
        log_message(LOG_DEBUG, "Player", "%zu chapters, %zu subtitle tracks", chapters.size(), sub_tracks.size());
    {
        std::lock_guard<std::mutex> lk(s.meta_m);
        s.audio_tracks = std::move(audio_tracks);
        s.sub_tracks = std::move(sub_tracks);
        s.chapters = std::move(chapters);
        s.chapter_titles = std::move(chapter_titles);
    }

    if (s.inputs == 2) {
        s.in[1].audio = av_find_best_stream(s.in[1].fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        s.audio_input = 1;
    } else {
        int a = s.pref_audio >= 0 ? s.pref_audio : av_find_best_stream(f0, AVMEDIA_TYPE_AUDIO, -1, v, nullptr, 0);
        s.in[0].audio = a;
        s.audio_input = 0;
    }

    Input& ain = s.in[s.audio_input];
    if (v < 0 && ain.audio < 0) {
        set_error(s, tr("No playable audio or video found"));
        return;
    }

    std::string vinfo, ainfo;
    if (v >= 0) {
        AVStream* st = f0->streams[v];
        const AVCodecParameters* p = st->codecpar;
        // What the hardware decoder is asked to take: a stream it rejects is told by these.
        {
            const char* profile = avcodec_profile_name(p->codec_id, p->profile);
            const char* format = av_get_pix_fmt_name((AVPixelFormat)p->format);
            log_message(LOG_DEBUG, "Player", "Video stream: %s, level %s, %s, %s, %d pictures of delay",
                        profile ? profile : "unknown profile",
                        p->level > 0 ? util::fmt("%d.%d", p->level / 10, p->level % 10).c_str() : "unknown",
                        format ? format : "unknown format",
                        p->field_order == AV_FIELD_PROGRESSIVE ? "progressive" : p->field_order == AV_FIELD_UNKNOWN ? "field order unknown" : "interlaced",
                        p->video_delay);
        }
        // The video_decoding setting, or the safer level the player fell back to for this video when
        // the hardware gave no pictures.
        // Android has two levels: hardware (0) and software (2, also what a video falls back to).
        s.decoding = platform::is_wiiu() || platform::is_android()
                         ? std::clamp(std::max((int)store::get_int("video_decoding", 0), decoding_floor(s.original)), 0, 2)
                         : 2;
        bool hw_reserved = s.decoding < 2 && hardware_decoding_possible(st->codecpar) && reserve_hw_decoder(s);
        bool used_hw = false;
        s.vdec = open_decoder(st, hw_reserved, &used_hw);
        s.hw = used_hw && platform::is_wiiu();
        s.mediacodec = used_hw && !platform::is_wiiu();
        if (hw_reserved && !used_hw) g_hw_busy = 0;
        if (s.vdec && s.hw && s.decoding == 1) s.vdec->skip_frame = AVDISCARD_NONREF;
        if (s.vdec)
            log_message(LOG_OK, "Player", "Video decoder: %s%s", s.vdec->codec->name,
                        s.hw && s.decoding == 1 ? " (without unreferenced pictures)" : "");
        if (!s.vdec) {
            if (ain.audio < 0) {
                set_error(s, util::fmt(tr("Unsupported video codec (%s)"), avcodec_get_name(st->codecpar->codec_id)));
                return;
            }
            s.in[0].video = -1;  // play the audio at least
        } else {
            s.vtb = st->time_base;
            s.has_video = true;
            s.vw = st->codecpar->width;
            s.vh = st->codecpar->height;
            s.orient = stream_orientation(st);
            if (s.orient.turns || s.orient.sar_num != s.orient.sar_den)
                log_message(LOG_OK, "Player", "Video shown turned %d\xC2\xB0, pixels %d:%d", s.orient.turns * 90,
                            s.orient.sar_num, s.orient.sar_den);
            AVRational fr = st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0 ? st->avg_frame_rate : st->r_frame_rate;
            s.fps = fr.num > 0 && fr.den > 0 && av_q2d(fr) < 400 ? (float)av_q2d(fr) : 0;
            // Pictures decoded ahead. The Wii U's decoder gets further ahead at 1080p60, for the
            // busier parts between keyframes (video_loop): 12 of its pictures are 37 MB.
            s.max_frames = (size_t)s.vw * s.vh <= 1280 * 720 ? 5 : s.hw && s.fps > 31 ? 12 : 3;
            vinfo = util::fmt("%s \xC2\xB7 %d\xC3\x97%d", codec_display_name(st->codecpar->codec_id), s.vw, s.vh);
        }
    }
    if (ain.audio >= 0) {
        AVStream* st = ain.fmt->streams[ain.audio];
        s.adec = open_decoder(st, false, nullptr);
        if (s.adec) {
            s.atb = st->time_base;
            s.has_audio = true;
            ainfo = util::fmt("%s \xC2\xB7 %d kHz", codec_display_name(st->codecpar->codec_id),
                              st->codecpar->sample_rate / 1000);
        } else {
            ain.audio = -1;
        }
    }
    if (!s.has_video && !s.has_audio) {
        set_error(s, tr("Unsupported codecs"));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(s.meta_m);
        s.codec_head = vinfo;
        s.codec_tail = s.hw || s.mediacodec ? " \xC2\xB7 HW" : "";
        if (!ainfo.empty()) s.codec_tail += vinfo.empty() ? ainfo : " \xC2\xB7 " + ainfo;
        s.codec = s.codec_head + (s.fps > 0 ? util::fmt(" \xC2\xB7 %ld fps", std::lround(s.fps)) : "") + s.codec_tail;
    }
    lap("setting up decoding");

    if (f0->duration > 0) s.duration = f0->duration / (double)AV_TIME_BASE;
    else if (s.src.live) s.duration = 0;
    bool pb_seekable = f0->pb ? (f0->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 : true;
    s.live = s.src.live || (s.duration <= 0 && !pb_seekable) || (s.duration <= 0 && s.in[0].network);
    s.seekable = !s.live && s.duration > 0;
    if (s.live) s.speed = 1;
    // What the stream takes when the service didn't say: FFmpeg's reckoning (a file's size over
    // its length), for refill_target(). Nothing lighter is known: Auto doesn't step down for it.
    if (s.src.bitrate <= 0 && !s.live && s.duration > 0 && f0->bit_rate > 0) {
        std::lock_guard<std::mutex> lk(s.meta_m);
        s.src.bitrate = (int)std::min<int64_t>(f0->bit_rate, INT_MAX);
        s.src.min_bitrate = s.src.bitrate;
    }

    if (s.src.sustainable_bitrate > 0 && s.src.bitrate > s.src.sustainable_bitrate) {
        log_message(LOG_WARNING, "Player", "File needs %d kbps, measured safe host budget is %d kbps: trying a lighter source",
                    s.src.bitrate / 1000, s.src.sustainable_bitrate / 1000);
        set_error(s, tr("This file needs a faster connection. Choose a lighter source."));
        return;
    }
    fill_metadata(s, f0);
    extract_artwork(s, f0);

    // Resolve saved subtitle preferences by language, never by a previous file's index.
    int subtitle = -1;
    if (s.src.subtitle_mode == 1) {
        const auto wanted = language_code(s.src.subtitle_language);
        for (const auto& track : s.sub_tracks) if (wanted.empty() || track.language == wanted) { subtitle = track.index; break; }
    } else if (s.src.subtitle_mode < 0 && !s.src.external_subs.empty() && s.src.subs_auto && store::get_bool("subs_default_on", true)) subtitle = 1000;
    else if (s.src.subtitle_mode < 0 && s.src.subs_auto && store::get_bool("subs_default_on", true)) {
        // Nothing chosen before and no subtitle file beside the video: a track the file itself marks as the default is on (a track
        // that was ignored here had to be switched on by hand every time). A choice made earlier, even "off", still wins.
        for (const auto& track : s.sub_tracks) if (track.is_default && track.index < 1000) { subtitle = track.index; break; }
    }
    if (subtitle >= 2000) {  // a disc's: opened when its stream turns up (or now, when it is there)
        std::lock_guard<std::mutex> lk(s.sub_m);
        s.sub_disc_id = 0x20 + subtitle - 2000;
        for (unsigned i = 0; i < f0->nb_streams; i++)
            if (f0->streams[i]->id == s.sub_disc_id && f0->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                open_subtitle_decoder(s, f0, (int)i);
                break;
            }
    } else if (subtitle >= 1000) {
        const std::string u = s.src.external_subs[subtitle - 1000].second;
        if (util::starts_with(u, "http")) {
            // Not waited for: the video starts, and the captions show up when they have arrived.
            std::lock_guard<std::mutex> lk(s.sub_m);
            s.sub_external = subtitle - 1000;
            load_subtitles_async(sp, u, s.sub_generation);
        } else {
            std::string data;
            bool ok = smb::is_url(u) ? smb::read_file(u, data) : util::read_file(u, data);
            if (ok) {
                Subtitles parsed;  // outside the lock: the UI thread asks for the cue on every frame
                parsed.load(data);
                std::lock_guard<std::mutex> lk(s.sub_m);
                s.subs.swap(parsed);
                s.sub_external = subtitle - 1000;
            }
            lap("loading subtitles");
        }
    } else if (subtitle >= 0) {
        std::lock_guard<std::mutex> lk(s.sub_m);
        open_subtitle_decoder(s, f0, subtitle);
    }

    if (s.src.start > 1 && s.seekable) {
        auto seek_input = [&](int i, double to) {
            int64_t ts = (int64_t)(to * AV_TIME_BASE);
            if (s.in[i].fmt->start_time != AV_NOPTS_VALUE) ts += s.in[i].fmt->start_time;
            avformat_seek_file(s.in[i].fmt, -1, INT64_MIN, ts, ts, 0);
        };
        double start = s.src.start;
        seek_input(0, start);
        // Played from the keyframe the video landed on rather than the exact spot: the pictures
        // in between would be downloaded and decoded only to be dropped, seconds on the Wii U.
        // Finding it reads a packet, so the video goes back to it after.
        if (s.in[0].video >= 0) {
            double kf = first_video_time(s);
            if (kf >= 0 && kf > start - 15 && kf < start) start = kf;
            // The same seek again lands on the same keyframe. Seeking to the keyframe's own time
            // can look in the fragment before (the file's times are a little off from FFmpeg's),
            // downloading a piece of it for nothing.
            seek_input(0, s.src.start);
        }
        for (int i = 1; i < s.inputs; i++) seek_input(i, start);
        s.seek_target = start;
        lap("jumping to " + util::format_duration(s.src.start) +
            (start < s.src.start ? util::fmt(" (its keyframe %.1f s before)", s.src.start - start) : ""));
    } else {
        s.seek_target = 0;
    }

    session_stage(s, "opener: decoder setup complete");
    log_message(LOG_OK, "Player", "Opened: %s (%s)%s", s.src.title.c_str(), s.codec.c_str(), s.live ? " [live]" : "");
    if (s.abort) return;
    s.opened_at = now();
    s.state = BUFFERING;
    s.buffering_since = now();
    session_stage(s, "opener: start playback threads");
    for (int i = 0; i < s.inputs; i++) s.in[i].thread = std::thread(demux_loop, sp, i);
    if (s.has_video) s.vthread = std::thread(video_loop, sp);
    if (s.has_audio) s.athread = std::thread(audio_loop, sp);
}

void teardown(std::shared_ptr<Session> sp) {
    Session& s = *sp;
    session_stage(s, "cleanup: begin");
    s.abort = true;
    s.vq.wake();
    s.aq.wake();
    {
        // The video thread checks abort holding this and lets go of it as it starts to wait: taking
        // it first means the wake-up below can't fall in between and be missed.
        std::lock_guard<std::mutex> lk(s.fm);
    }
    s.fcv.notify_all();
    if (s.opener.joinable()) {
        session_stage(s, "cleanup: join opener begin"); s.opener.join();
        session_stage(s, "cleanup: join opener complete");
    }
    for (int i = 0; i < 2; ++i) if (s.in[i].thread.joinable()) {
        session_stage(s, i ? "cleanup: join input 1 begin" : "cleanup: join input 0 begin");
        s.in[i].thread.join();
        session_stage(s, i ? "cleanup: join input 1 complete" : "cleanup: join input 0 complete");
    }
    if (s.vthread.joinable()) {
        session_stage(s, "cleanup: join video begin"); s.vthread.join();
        session_stage(s, "cleanup: join video complete");
    }
    if (s.athread.joinable()) {
        session_stage(s, "cleanup: join audio begin"); s.athread.join();
        session_stage(s, "cleanup: join audio complete");
    }
    s.vq.flush();
    s.aq.flush();
    {
        // Decoded pictures nobody will show: up to 15 of them (50 MB at 1080p60) held until the session's destructor, which can
        // run after the next video has taken its decoder's memory.
        std::lock_guard<std::mutex> lk(s.fm);
        s.frames.clear();
        s.spare.clear();
    }
    if (s.vdec) {
        platform::detach_video_frames(s.vdec);
        avcodec_free_context(&s.vdec);
    }
    if (s.hw || s.mediacodec) {
        s.hw = s.mediacodec = false;
        g_hw_busy = 0;
    }
    if (s.adec) avcodec_free_context(&s.adec);
    if (s.sdec) avcodec_free_context(&s.sdec);
    for (int i = 0; i < 2; ++i) if (s.in[i].fmt) {
        session_stage(s, i ? "cleanup: close input 1 begin" : "cleanup: close input 0 begin");
        close_input(&s.in[i].fmt);  // also frees custom (smb://, chunked http) I/O
        session_stage(s, i ? "cleanup: close input 1 complete" : "cleanup: close input 0 complete");
    }
    session_stage(s, "cleanup: complete");
}

double master_clock(Session& s) {
    if (s.state == PAUSED || s.state == ENDED) return s.last_clock;
    if (s.has_audio && !(s.audio_eof && audio::stream_buffered_seconds() < 0.05)) {
        double c = audio::stream_clock();
        if (c >= 0) {
            s.last_clock = c;
            s.wall_base_pts = c;
            s.wall_base_time = now();
            return c;
        }
        return s.last_clock;
    }
    if (s.wall_running) {
        s.last_clock = s.wall_base_pts + (now() - s.wall_base_time) * s.speed;
        return s.last_clock;
    }
    return s.last_clock;
}

void start_wall(Session& s, double pts) {
    s.wall_base_pts = pts;
    s.wall_base_time = now();
    s.wall_running = true;
}

// Tells the activity page how long it has played since last time.
void note_played(Session& s) {
    if (s.stats_played <= 0) return;
    stats::Played p;
    p.service = s.src.service;
    p.id = s.src.id;
    p.title = s.src.title;
    p.duration = s.live ? 0 : s.duration;
    p.video = s.has_video;
    p.live = s.live;
    stats::playing(p, s.stats_played);
    if (store::kids_profile()) screentime::playing(s.stats_played);  // counted for a kids profile's screen time, whether or not activity is kept
    s.stats_played = 0;
}

void report_progress(Session& s, bool force) {
    note_played(s);
    if (force) stats::flush();  // paused, stopped
    if (s.live) return;
    double t = now();
    if (!force && t - s.last_progress_report < 10) return;
    s.last_progress_report = t;
    double pos = s.last_clock;
    if (s.src.remember_position && !s.src.service.empty() && !s.src.id.empty()) {
        store::Resume r;
        r.service = s.src.service;
        r.id = s.src.id;
        r.title = s.src.title;
        r.subtitle = s.src.subtitle;
        r.image = s.src.artwork;
        r.extra = s.src.extra;
        r.position = pos;
        r.duration = s.duration;
        r.video = s.has_video;
        store::resume_save(r);
    }
    if (s.src.on_progress) s.src.on_progress(pos, s.state == PAUSED);
}

// Texture replacement/destruction waits for GPU reads before these references
// can return to the decoder's pool.
void release_bound() {
    for (AVFrame* f : g_bound)
        if (f) av_frame_unref(f);
}

void destroy_texture() {
    if (g_tex) SDL_DestroyTexture(g_tex);
    g_tex = nullptr;
    release_bound();
}

// Puts the picture into the video texture: points the texture at it where the GPU can read the
// decoder's frame as it is (the frame is kept, f.yuv left empty), else uploads it. True for the
// former.
bool upload_frame(VFrame& f, FrameUploadTiming* timing = nullptr) {
    if (timing) *timing = {};
    SDL_Renderer* r = gfx::renderer();
    auto cpu_fallback = [&]() {
        platform::video_frame_cpu_read(f.yuv);
        FrameConverter converter;
        f.rgba.resize((size_t)f.w * f.h * 4);
        if (!converter.convert(f.yuv, f.rgba.data(), f.w * 4)) {
            log_message(LOG_ERROR, "Player", "Could not convert a custom-color frame on the CPU");
            return false;
        }
        f.format = SDL_PIXELFORMAT_RGBA32;
        f.yuv_mode = SDL_YUV_CONVERSION_BT601;
        f.full709_matrix = false;
        return upload_frame(f, timing);
    };
    if (f.full709_matrix && !g_custom_yuv_ok.load()) return cpu_fallback();
    if (!g_tex || g_tex_w != f.w || g_tex_h != f.h || g_tex_format != f.format || g_tex_mode != f.yuv_mode ||
        g_tex_full709_matrix != f.full709_matrix) {
        platform::main_phase("video: creating the display texture");
        destroy_texture();
        SDL_SetYUVConversionMode(f.yuv_mode);  // renderers read it when they make the texture or draw it
        g_tex = SDL_CreateTexture(r, f.format, SDL_TEXTUREACCESS_STREAMING, f.w, f.h);
        if (!g_tex) return false;
        if (f.full709_matrix && !platform::set_video_yuv_matrix(g_tex, yuv_matrix(true, true).data())) {
            log_message(LOG_WARNING, "Player", "Custom YUV matrix unavailable; retaining correct CPU colors: %s", SDL_GetError());
            g_custom_yuv_ok = false;
            destroy_texture();
            return cpu_fallback();
        }
        SDL_SetTextureBlendMode(g_tex, SDL_BLENDMODE_NONE);
        SDL_SetTextureScaleMode(g_tex, SDL_ScaleModeLinear);
        g_tex_scale = SDL_ScaleModeLinear;
        g_tex_w = f.w;
        g_tex_h = f.h;
        g_tex_format = f.format;
        g_tex_mode = f.yuv_mode;
        g_tex_full709_matrix = f.full709_matrix;
    }
    g_shown_pts = f.pts;
    g_shown_gen = f.gen;
    const AVFrame* y = f.yuv;
    bool bound = false;
    if (f.format == SDL_PIXELFORMAT_NV12) {
        const bool native = platform::is_wiiu();
        if (native) {
            // The native setter already flushes at this exact boundary before
            // waiting on the previous binding. Hoist that flush so the two wall
            // costs can be distinguished; its subsequent empty flush is safe.
            // Decoder references and the mandatory GPU wait remain unchanged.
            platform::main_phase("video: flushing queued renderer work");
            const double started = now();
            SDL_RenderFlush(r);
            if (timing) timing->flush_seconds = now() - started;
        }
        platform::main_phase("video: binding a decoded hardware picture");
        const double started = native ? now() : 0;
        bound = platform::show_video_frame(g_tex, y);
        if (timing && native) {
            timing->bind_seconds = now() - started;
            timing->native_binds = 1;
        }
    }
    if (bound) {
        AVFrame* keep = g_bound[2] ? g_bound[2] : av_frame_alloc();
        av_frame_unref(keep); // SDL has completed reads of all prior bindings
        g_bound[2] = g_bound[1];
        g_bound[1] = g_bound[0];
        g_bound[0] = keep;
        av_frame_move_ref(keep, f.yuv);
        return true;
    }
    platform::main_phase("video: uploading a copied picture");
    platform::video_frame_cpu_read(y);
    if (f.format == SDL_PIXELFORMAT_NV12)
        SDL_UpdateNVTexture(g_tex, nullptr, y->data[0], y->linesize[0], y->data[1], y->linesize[1]);
    else if (f.format == SDL_PIXELFORMAT_IYUV)
        SDL_UpdateYUVTexture(g_tex, nullptr, y->data[0], y->linesize[0], y->data[1], y->linesize[1], y->data[2],
                             y->linesize[2]);
    else
        SDL_UpdateTexture(g_tex, nullptr, f.rgba.data(), f.w * 4);
    platform::main_phase("video: releasing copied picture buffers");
    release_bound();
    return false;
}

void recycle(Session& s, std::unique_ptr<VFrame> f) {
    av_frame_unref(f->yuv);  // hand the picture buffer back to the decoder
    if (s.spare.size() < 3) s.spare.push_back(std::move(f));
}

// Seconds of demuxed video waiting ahead of the playback clock.
double video_ahead(Session& s) {
    // From where it plays on: the clock, or where a start or a seek goes (a resume's keyframe).
    double from = !s.started || s.seeking ? (double)s.seek_target : s.last_clock;
    std::lock_guard<std::mutex> lk(s.vq.m);
    return s.vq.q.empty() || s.vq.last_pts < 0 ? 0 : std::max(0.0, s.vq.last_pts - from);
}

// Seconds of input `i`'s file the downloads have ahead of the demuxer (at the file's average rate).
// A file with both (a movie's) has the same seconds of video and of sound in it.
double download_credit(Session& s, int i) {
    const Input& in = s.in[i];
    HttpIoStats io;
    if (in.fmt && s.duration > 0 && http_io_stats(in.fmt->pb, io) && io.size > 0) return io.ready * s.duration / io.size;
    return 0;
}

// Seconds of video in ahead of the playback clock: demuxed, and what the downloads have ahead of
// the demuxer.
double video_ready(Session& s) { return video_ahead(s) + (s.in[0].video >= 0 ? download_credit(s, 0) : 0); }

// The same for the sound: a separate audio file's downloads, or the video's file (it has both: the
// sound's packets are demuxed together with the video's, so without those bytes the sound showed
// only the 20 s or so the demuxer had taken out of them).
double audio_ready(Session& s) {
    double from = !s.started || s.seeking ? (double)s.seek_target : s.last_clock, t;
    {
        std::lock_guard<std::mutex> lk(s.aq.m);
        t = s.aq.q.empty() || s.aq.last_pts < 0 ? 0 : std::max(0.0, s.aq.last_pts - from);
    }
    return t + download_credit(s, s.audio_input);
}

// Seconds of the video the downloads can keep ahead of it (http_io_max_ahead()): what a wait can
// fill. For a file FFmpeg reads itself, what the demuxed packets can grow to (keep_ahead()).
double room_ahead(const Session& s) {
    const Input& in = s.in[0];
    HttpIoStats io;
    if (s.duration <= 0 || !in.fmt) return 1e9;
    if (http_io_stats(in.fmt->pb, io)) return io.size > 0 ? http_io_max_ahead() / KEEP_AHEAD_MARGIN * s.duration / io.size : 1e9;
    if (s.src.bitrate <= 0) return 1e9;
    return (video_queue_bytes() + http_io_max_ahead()) / KEEP_AHEAD_MARGIN * 8 / s.src.bitrate;
}

// Seconds of video to wait for after the pictures ran out: 3, 6, 9, 12, then 15. A connection
// slower than the stream runs dry again soon after a short wait; fewer, longer waits are less
// of a bother than a stop every few seconds. When the downloads get less than the stream takes
// (a little less than measured, to be safe), it waits for what the rest of the video lacks (a
// browser's "can play through"), as much as comes in within PLAY_THROUGH_WAIT (longer each time)
// and fits in room_ahead(): one longer wait instead of a stop every half minute.
double refill_target(const Session& s) {
    const int n = std::max(s.stalls, 1);
    double target = VIDEO_CUSHION * std::min(n, 5);
    const double got = s.net_rate * 8 * 0.9, takes = s.src.bitrate * (double)s.speed;  // bits/s
    if (got > 0 && got < takes && s.duration > 0) {
        const double left = std::max(0.0, s.duration - s.last_clock);
        target = std::max(target, std::min({left * (1 - got / takes), PLAY_THROUGH_WAIT * std::min(n, 3) * got / takes,
                                            room_ahead(s)}));
    }
    // Bound the refill goal: a marginal file should offer a lighter source instead
    // of turning repeated interruptions into 35+ seconds of preloading. This is
    // a media-duration target, not a promise about wall-clock wait time.
    return std::min(target, 15.0);
}

// Lets the downloads keep `seconds` of the video ahead, and of a separate sound file: room for
// what a long wait waits for. A file FFmpeg reads itself: the demuxed packets (room_mb), as far as
// http_io would go.
void keep_ahead(Session& s, double seconds) {
    if (s.duration <= 0) return;
    auto keep = [&](const Input& in) {
        HttpIoStats io;
        if (in.fmt && http_io_stats(in.fmt->pb, io) && io.size > 0)
            http_io_keep_ahead(in.fmt->pb, (int64_t)(seconds * KEEP_AHEAD_MARGIN * io.size / s.duration));
    };
    keep(s.in[0]);
    if (s.audio_input > 0) keep(s.in[s.audio_input]);
    if (!s.in[0].chunked && s.src.bitrate > 0) {
        const double more = seconds * KEEP_AHEAD_MARGIN * s.src.bitrate / 8 - (double)video_queue_bytes();
        const int mb = (int)std::clamp(std::ceil(more / (1 << 20)), 0.0, (double)(http_io_max_ahead() >> 20));
        if (mb > s.room_mb) {
            log_message(LOG_OK, "Player", "The video read ahead may take %d MB now (was %d MB)",
                        (int)(video_queue_limit(s) >> 20) + mb - s.room_mb, (int)(video_queue_limit(s) >> 20));
            s.room_mb = mb;
        }
    }
}

// Enough video came in to play on for a while (`seconds`), or all there is, or all that is kept
// (the demuxed packets and the downloads ahead of them: nothing more comes in until it plays).
bool video_refilled(Session& s, double seconds) {
    if (s.video_eof || s.vq.drained() || s.in[0].eof) return true;
    if (video_ready(s) >= seconds) return true;
    {
        std::lock_guard<std::mutex> lk(s.vq.m);
        if (s.vq.q.size() < video_packet_limit(s) && s.vq.bytes <= video_queue_limit(s)) return false;
    }
    HttpIoStats io;
    return !s.in[0].fmt || !http_io_stats(s.in[0].fmt->pb, io) || io.full;
}

// The Wii U hardware decoder taking packets without giving pictures, or not taking them at all:
// reopen with the next safer decoding level (without unreferenced pictures, then software).
// Returns true when it replaced the session.
bool decoder_watchdog(Session& s, double t) {
    if (s.mediacodec && s.decoder_failed) {
        note_decoding_floor(s.original, 2);
        log_message(LOG_WARNING, "Player", "The hardware decoder failed after %d pictures: trying software decoding",
                    s.video_out.load());
        retry();
        return true;
    }
    if (!(s.hw || s.mediacodec) || s.video_out > 0 || s.opened_at <= 0) return false;
    int vin = s.video_in;
    double since_open = t - s.opened_at;
    if (vin < 45 && !(since_open > 15 && s.vq.count() > 0)) return false;
    int next = s.mediacodec ? 2 : std::min(s.decoding + 1, 2);  // MediaCodec has no middle level
    note_decoding_floor(s.original, next);
    log_message(LOG_WARNING, "Player", "No pictures from the hardware decoder (%d packets in %.0f s): trying %s", vin,
                since_open, next == 1 ? "it without unreferenced pictures" : "software decoding");
    retry();
    return true;
}

// Bytes the downloads of the inputs received so far (0 for inputs that aren't http_io's).
int64_t downloaded(Session& s) {
    int64_t n = 0;
    for (int i = 0; i < s.inputs; i++) {
        HttpIoStats io;
        if (s.in[i].fmt && http_io_stats(s.in[i].fmt->pb, io)) n += io.downloaded;
    }
    return n;
}

// While loading: logs what is (not) happening every 5 s, and gives up when nothing has arrived
// for 30 s: no packets, no pictures and no bytes (with the demuxed packets all kept, a wait for
// refill_target() goes on in the downloads only). Returns true when it ended the session.
// Whether any input's reads failed over the network (Input::lost).
bool connection_lost(const Session& s) {
    for (int i = 0; i < s.inputs; i++)
        if (s.in[i].lost) return true;
    return false;
}

// Whether a server refused one of the downloads for good (an expired or locked link): the same address would only be refused again.
bool link_refused(const Session& s) {
    for (int i = 0; i < s.inputs; i++) {
        HttpIoStats io;
        if (s.in[i].fmt && http_io_stats(s.in[i].fmt->pb, io) && io.refused) return true;
    }
    return false;
}

constexpr double OFFLINE_LIMIT = 15 * 60;  // a video waits this long for the console's network to come back

bool buffering_watchdog(Session& s, double t) {
    // All of these only grow, so their sum changes whenever one does.
    int64_t mark = (int64_t)s.packets_read + s.video_out + downloaded(s);
    if (mark != s.progress_mark) {
        s.progress_mark = mark;
        s.progress_at = t;
    }
    int vin = s.video_in, vout = s.video_out;
    double loading = t - s.buffering_since;
    if (loading >= 5 && t - s.last_status >= 5) {
        s.last_status = t;
        log_message(LOG_WARNING, "Player",
                    "Loading for %.0f s: %.1f s of audio ready, %zu video packets waiting (%.1f s of video in), %d "
                    "decoded into %d pictures (%s)",
                    loading, audio::stream_buffered_seconds(), s.vq.count(), s.has_video ? video_ready(s) : 0.0, vin, vout,
                    s.vdec ? s.vdec->codec->name : "no video");
    }
    if (s.progress_at > 0 && t - s.progress_at > 30) {
        s.abort = true;
        set_error(s, connection_lost(s) || s.net_retries > 0 ? tr("Connection lost") : tr("Stopped loading: nothing arrived for 30 seconds"));
        return true;
    }
    return false;
}

// What was chosen for subtitles in a video, kept for the next time it is opened (the shared services: YouTube, Jellyfin, My Media; Movies / TV
// keeps its own, per show). One store value, newest first, `key=choice;` with the choice "off", "on" or a language code; at most 200 videos.
std::mutex g_sub_choice_m;
constexpr size_t SUB_CHOICES = 200;

std::string sub_choice_key(const Source& src) {
    return util::fmt("%016llx", (unsigned long long)util::hash64(src.service + "\n" + src.id));
}

std::string read_sub_choice(const std::string& key) {
    std::lock_guard<std::mutex> lk(g_sub_choice_m);
    const std::string all = store::get_str("sub_choices", "");
    size_t at = 0;
    while (at < all.size()) {
        size_t end = all.find(';', at);
        if (end == std::string::npos) end = all.size();
        if (end - at > key.size() + 1 && all.compare(at, key.size(), key) == 0 && all[at + key.size()] == '=')
            return all.substr(at + key.size() + 1, end - at - key.size() - 1);
        at = end + 1;
    }
    return "";
}

void write_sub_choice(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lk(g_sub_choice_m);
    const std::string all = store::get_str("sub_choices", "");
    std::string out = key + "=" + value + ";";
    size_t at = 0, kept = 1;
    while (at < all.size() && kept < SUB_CHOICES) {
        size_t end = all.find(';', at);
        if (end == std::string::npos) end = all.size();
        const std::string entry = all.substr(at, end - at);
        if (!entry.empty() && entry.compare(0, key.size() + 1, key + "=") != 0) {
            out += entry + ";";
            kept++;
        }
        at = end + 1;
    }
    store::set_str("sub_choices", out);
}

void start_session(const Source& src, int pref_audio, const Source* prepared = nullptr) {
    const Source* was = g_s ? &g_s->original : nullptr;
    if (!was || was->service != src.service || was->id != src.id || was->url != src.url) g_hd60_too_slow = false;
    close();
    auto s = std::make_shared<Session>();
    s->id = g_next_id++ & 0xFFFF;
    Source remembered = src;
    if (remembered.subtitle_mode < 0 && !remembered.on_track_choice && !remembered.live && !remembered.service.empty() &&
        !remembered.id.empty()) {
        // The subtitles chosen for this video last time (or none): back as they were. Only an explicit choice is kept.
        const std::string key = sub_choice_key(remembered);
        const std::string choice = read_sub_choice(key);
        if (choice == "off") remembered.subtitle_mode = 0;
        else if (!choice.empty()) {
            remembered.subtitle_mode = 1;
            remembered.subtitle_language = choice == "on" ? "" : choice;
        }
        remembered.on_track_choice = [key](bool subtitles, const std::string& language, bool enabled) {
            if (subtitles) write_sub_choice(key, !enabled ? "off" : language.empty() ? "on" : language);
        };
    }
    s->src = prepared ? *prepared : remembered;
    if (prepared) {
        s->src.resolve = nullptr;
        if (s->src.subtitle_mode < 0) {   // a prepared source is made from the plain one: it gets the same memory
            s->src.subtitle_mode = remembered.subtitle_mode;
            s->src.subtitle_language = remembered.subtitle_language;
            s->src.on_track_choice = remembered.on_track_choice;
        }
    }
    s->original = remembered;
    s->pref_audio = pref_audio;
    s->gen = 1;
    s->user_paused = false;
    s->speed = src.live ? 1 : g_speed;
    s->last_clock = src.start;
    audio::stream_reset((s->id << 16) | 1);
    audio::stream_pause(true);
    g_shown_pts = -1;
    g_shown_gen = 0;
    g_s = s;
    s->opener = std::thread(open_session, s);
}

// FFmpeg's warnings and errors go to our log (and its file), each distinct message once: some
// streams repeat a harmless one ("Late SEI is not implemented") for every frame. Its chatter
// below warnings is left out.
void ffmpeg_log(void* avcl, int level, const char* fmt, va_list vl) {
    if (g_trace_lines.load() >= 0 && level <= AV_LOG_DEBUG) {
        if (g_trace_lines.fetch_add(1) < 80) {
            char text[600];
            int pre = 0;
            av_log_format_line(nullptr, level, fmt, vl, text, sizeof(text), &pre);
            size_t n = std::strlen(text);
            while (n && (text[n - 1] == '\n' || text[n - 1] == '\r' || text[n - 1] == ' ')) text[--n] = 0;
            if (n) log_message(LOG_OK, "FFmpeg", "radio: %s", text);
        }
        return;
    }
    if (level > AV_LOG_WARNING) return;
    char line[1024];
    int prefix = 0;  // no "[h264 @ 0x...]": the address would make every message distinct
    av_log_format_line(nullptr, level, fmt, vl, line, sizeof(line), &prefix);
    size_t len = std::strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
    if (!len) return;

    static std::mutex m;
    static std::vector<uint32_t> seen;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) h = (h ^ (uint8_t)line[i]) * 16777619u;
    {
        std::lock_guard<std::mutex> lk(m);
        if (std::find(seen.begin(), seen.end(), h) != seen.end()) return;
        if (seen.size() >= 256) seen.erase(seen.begin());
        seen.push_back(h);
    }
    const AVClass* cls = avcl ? *(const AVClass**)avcl : nullptr;
    std::string who = cls ? cls->item_name(avcl) : "FFmpeg";
    const char* text = line;
    if (util::starts_with(text, who + ": ")) text += who.size() + 2;  // already named
    // FFmpeg can include complete signed video/playlist URLs in errors. Keep credentials out
    // of local logs too, before the developer log stream or bug report sees them.
    auto redact = [](std::string value) {
        for (const char* scheme : {"https://", "http://"}) {
            size_t start = 0;
            while ((start = value.find(scheme, start)) != std::string::npos) {
                size_t end = value.find_first_of(" \t\r\n\"'", start);
                value.replace(start, end == std::string::npos ? value.size() - start : end - start, "[video URL]");
                start += 11;
            }
        }
        return value;
    };
    log_message(level <= AV_LOG_ERROR ? LOG_ERROR : LOG_WARNING, "FFmpeg", "%s: %s", redact(who).c_str(), redact(text).c_str());
}

// The language picked for this video (kept when reopening it), "" for the original.
std::string chosen_language(Session& s) {
    std::lock_guard<std::mutex> lk(s.meta_m);
    return s.src.audio_language;
}

// Same position and settings, another audio language (the service resolves it again).
void reopen_with_language(const std::string& language) {
    Source src = g_s->original;
    src.audio_language = language;
    src.quality = g_s->src.quality > 0 ? g_s->src.quality : src.quality;
    if (!src.live) src.start = std::max(src.start, g_s->last_clock);
    auto queue = std::move(g_queue);
    int qi = g_queue_index;
    if (qi >= 0 && qi < (int)queue.size()) queue[qi].audio_language = language;
    start_session(src, -1);
    g_queue = std::move(queue);
    g_queue_index = qi;
}

double net_rate() {
    if (g_net_rate < 0) g_net_rate = store::get_int("net_rate", 0) * 1024.0;
    return g_net_rate;
}

void save_net_rate() {
    if (g_net_rate > 0 && store::get_int("net_rate", 0) != (int64_t)(g_net_rate / 1024))
        store::set_int("net_rate", (int64_t)(g_net_rate / 1024));
}

// Every couple of seconds of a stream from the network: what the downloads got since goes into
// the estimates, once they ran long enough for it to mean something (a first burst is quicker
// than what follows). A file FFmpeg reads itself counts for this session only (it may be the
// server that's slow, over one connection), and a live stream not at all (its reads wait for
// the next piece of it more than for the network).
void measure_network(Session& s, double t) {
    const Input& in = s.in[0];
    const bool own = !in.chunked && in.remote && !s.live;
    if ((!in.chunked && !own) || t - s.meter_at < 2) return;
    s.meter_at = t;
    int64_t bytes;
    double busy;
    if (own) {
        bytes = (int64_t)s.read_kb << 10;
        busy = s.read_ms / 1000.0;
    } else {
        http_io_meter(bytes, busy);
    }
    if (s.meter_bytes < 0) {
        s.meter_bytes = bytes;
        s.meter_busy = busy;
        return;
    }
    double got = (double)(bytes - s.meter_bytes), took = busy - s.meter_busy;
    if (took < 8 || got < (1 << 20)) return;
    s.meter_bytes = bytes;
    s.meter_busy = busy;
    double r = got / took;
    s.net_rate = s.net_rate > 0 ? 0.7 * s.net_rate + 0.3 * r : r;
    if (own) return;
    double g = net_rate();
    g_net_rate = g > 0 ? 0.8 * g + 0.2 * r : r;
    g_net_kbs = (int)(g_net_rate / 1024);
}

// What all downloads got over the last second or so, for the stats panel.
void sample_download_rate(Session& s, double t) {
    if (t - s.rate_at < 1) return;
    int64_t bytes = (int64_t)s.read_kb << 10;
    double busy;
    if (s.in[0].chunked) http_io_meter(bytes, busy);
    if (s.rate_bytes >= 0) {
        const float r = (float)((bytes - s.rate_bytes) / 1024.0 / (t - s.rate_at));
        s.rate = s.rate > 0 ? 0.5f * s.rate + 0.5f * r : r;
    }
    s.rate_bytes = bytes;
    s.rate_at = t;
}

// Resolve a lower rendition while existing decoded/buffered media can still play.
// The decoder handoff still reopens: this is not seamless segmented ABR.
bool prepare_auto_lower(Session& s, double t) {
    const Source& original = s.original;  // copied below, once it is going to be used
    if (!original.auto_quality || original.quality != 0 || !original.resolve || s.adapting ||
        s.user_paused || s.seeking || t - s.adapt_requested_at < 25 || s.src.bitrate <= s.src.min_bitrate || s.src.bitrate <= 0) return false;
    const double rate = s.net_rate > 0 ? s.net_rate : net_rate();
    const bool again = s.last_stall > 0 && t - s.last_stall < 90;
    const bool behind = rate > 0 && rate * 8 < s.src.bitrate * 1.1;
    if (!behind && !again) return false;
    const int cap = behind ? std::min(s.src.bitrate - 1, (int)(rate * 8 * .8)) : s.src.bitrate - 1;
    s.adapting = true; s.adapt_requested_at = t;
    const int generation = s.gen, previous_bitrate = s.src.bitrate;
    auto session = g_s;
    Source requested = original; requested.bitrate_cap = cap; requested.audio_language = chosen_language(s);
    struct Prepared { Source source; bool ok = false; };
    s.adaptation.run<Prepared>([requested, session]() mutable {
        Prepared result; result.source = requested; result.source.resolve_cancel = &session->abort;
        std::string error; result.ok = result.source.resolve(result.source, error);
        result.source.resolve_cancel = nullptr;
        return result;
    }, [session, requested, cap, generation, previous_bitrate](Prepared result) mutable {
        if (g_s != session || session->abort) return;
        session->adapting = false;
        if (!result.ok || session->gen != generation || session->user_paused || session->seeking ||
            (session->state != PLAYING && session->state != BUFFERING) ||
            result.source.bitrate <= 0 || result.source.bitrate >= previous_bitrate) return;
        requested.start = result.source.start = std::max(requested.start, session->last_clock);
        g_auto_cap = cap; g_auto_cap_at = (int)now();
        log_message(LOG_OK, "Player", "Auto quality prepared in background: %d to %d kbps at %.1f s",
                    previous_bitrate / 1000, result.source.bitrate / 1000, requested.start);
        auto queue = std::move(g_queue); const int qi = g_queue_index;
        start_session(requested, session->pref_audio, &result.source);
        g_queue = std::move(queue); g_queue_index = qi;
    });
    return false; // nothing replaced synchronously
}

bool auto_step_down(Session& s, double t) {
    prepare_auto_lower(s, t);
    s.last_stall = t;
    return false;
}

void anticipate_slow_connection(Session& s, double t) {
    if (s.state != PLAYING || s.user_paused || s.seeking || !s.started || s.live ||
        s.net_rate <= 0 || s.src.bitrate <= 0 || (s.duration > 0 && s.duration - s.last_clock < 20)) {
        s.adapt_low_since = 0; return;
    }
    const double ready = video_ready(s) / std::max(.5f, s.speed.load());
    if (ready < 10 && s.net_rate * 8 < s.src.bitrate * s.speed * 1.1) {
        if (!s.adapt_low_since) s.adapt_low_since = t;
        if (t - s.adapt_low_since >= 4) prepare_auto_lower(s, t);
    } else s.adapt_low_since = 0;
}

// 1080p60 on the Wii U that leaving out pictures only keeps up with by long freezes (video_loop):
// reopens at the same place, where the service picks 720p60 (max_fps). Returns true when it
// replaced the session.
// Live streams and radio that were lost are started again up to LIVE_RESTARTS times; the count starts over when it is another
// stream or when three minutes went by without one.
constexpr int LIVE_RESTARTS = 4;
int g_live_restarts = 0;
double g_live_restart_at = -1e9;
size_t g_live_restart_key = 0;

// A link that stops working half way (YouTube's addresses expire, or belong to the connection that asked) is asked for again from the
// service, twice at most for a video: a new address, from where it stopped. Asking the same one again, as a retry does, gets the same refusal.
int g_resolve_again = 0;
size_t g_resolve_again_key = 0;
bool resolve_again_allowed(const Session& s) {
    const size_t key = std::hash<std::string>()(s.original.service + '\n' + s.original.id);
    if (key != g_resolve_again_key) {
        g_resolve_again_key = key;
        g_resolve_again = 0;
    }
    if (g_resolve_again >= 2) return false;
    ++g_resolve_again;
    return true;
}

bool live_restart_allowed(const Session& s) {
    const size_t key = video_key(s.original);
    const double t = now();
    if (key != g_live_restart_key || t - g_live_restart_at > 180 || s.live_played > 10) {
        g_live_restart_key = key;
        g_live_restarts = 0;
    }
    if (g_live_restarts >= LIVE_RESTARTS) return false;
    ++g_live_restarts;
    g_live_restart_at = t;
    return true;
}

bool decoder_step_down(Session& s) {
    if (!s.decoder_too_slow || g_hd60_too_slow || s.original.qualities.empty() || !s.original.resolve) return false;
    // A 1080p quality chosen with its frame rate (Settings) stays 1080p: the pictures the decoder has no time for are
    // left out instead, never a lower quality than the one asked for.
    if (quality_height(s.original.quality) > 720 && quality_fps(s.original.quality) > 0) {
        s.decoder_too_slow = false;
        return false;
    }
    s.decoder_too_slow = false;
    g_hd60_too_slow = true;
    log_message(LOG_WARNING, "Player",
                "Too much for the decoder: %.2f s left out before keyframes %.1f s apart (%.0f%% of the pictures "
                "unreferenced): 720p60",
                s.freeze.load(), s.gop.load(), s.unreferenced_share * 100);
    Source src = s.original;
    src.audio_language = chosen_language(s);
    if (!src.live) src.start = std::max(src.start, s.last_clock);
    auto queue = std::move(g_queue);
    int qi = g_queue_index;
    start_session(src, s.pref_audio);
    g_queue = std::move(queue);
    g_queue_index = qi;
    g_quality_notice = tr("720p60 for this video: its 1080p60 is too much for the Wii U");
    return true;
}

}  // namespace

void init() {
    av_log_set_callback(ffmpeg_log);
    avformat_network_init();
    // Frame rates had switches of their own before ("Allow 60 fps streams", "1080p at 60 fps"), and
    // 1080p a 45 fps choice: YouTube's 720p and 1080p become the quality that plays the same, or
    // nearly (1080p at 30 fps).
    const int64_t q = store::get_int("yt_quality", -1);
    if (q == 720 || q == 1080 || q == 108045)
        store::set_int("yt_quality", q == 108045 ? 108060
                                     : q == 1080 ? 108030
                                     : store::get_bool("allow_60fps", true) ? 72060 : 72030);
}

bool wait_closed(int milliseconds) {
    for (int i = 0; i < milliseconds / 10 && g_closers > 0; i++) SDL_Delay(10);
    return g_closers == 0;
}

bool shutdown(int wait_ms) {
    close();
    // Native DNS/TLS/close can ignore cancellation: never dismantle shared HTTP/FFmpeg/SDL state beneath a session that is still closing.
    if (!wait_closed(wait_ms < 0 ? 3000 : wait_ms)) {
        log_message(LOG_WARNING, "Player", "A closing session is still busy; what it uses is kept");
        if (wait_ms >= 0) return false;
        while (!wait_closed(250)) {}
    }
    destroy_texture();
    if (g_sub_tex) SDL_DestroyTexture(g_sub_tex);
    g_sub_tex = nullptr;
    for (AVFrame*& f : g_bound) av_frame_free(&f);
    avformat_network_deinit();
    return true;
}

Source Lineup::play(int i, const Show&) const { return source(i); }

void open(const Source& src) {
    g_queue.clear();
    g_queue_index = -1;
    start_session(src, -1);
}

void open_queue(std::vector<Source> queue, int index) {
    if (queue.empty()) return;
    index = std::clamp(index, 0, (int)queue.size() - 1);
    Source first = queue[index];
    start_session(first, -1);
    g_queue = std::move(queue);
    g_queue_index = index;
}

bool has_next() { return g_queue_index >= 0 && g_queue_index + 1 < (int)g_queue.size(); }
bool has_previous() { return g_queue_index > 0; }

bool next() {
    if (!has_next()) return false;
    auto q = std::move(g_queue);
    int i = g_queue_index + 1;
    start_session(q[i], -1);
    g_queue = std::move(q);
    g_queue_index = i;
    return true;
}

bool previous() {
    if (g_s && position() > 5 && g_s->seekable) {
        seek(0);
        return true;
    }
    if (!has_previous()) return false;
    auto q = std::move(g_queue);
    int i = g_queue_index - 1;
    start_session(q[i], -1);
    g_queue = std::move(q);
    g_queue_index = i;
    return true;
}

// What suspend_video() closed, to be opened again by resume_video().
bool g_suspended = false;
Source g_suspended_src;
int g_suspended_audio = -1;
bool g_suspended_paused = false;

void close() {
    g_suspended = false;
    save_net_rate();
    auto s = std::move(g_s);
    g_s.reset();
    if (s) session_stage(*s, "close: requested");
    // Nothing draws the video texture from here on: without it, the decoder's frames it drew from
    // can go.
    if (g_bound[0] && g_bound[0]->buf[0]) destroy_texture();
    if (g_sub_tex) {
        gfx::flush();  // a subtitle picture of this frame may still be waiting to be drawn
        SDL_DestroyTexture(g_sub_tex);
        g_sub_tex = nullptr;
        g_sub_tex_w = g_sub_tex_h = 0;
    }
    if (!s) return;
    if (s->state == PLAYING || s->state == PAUSED || s->state == BUFFERING) {
        report_progress(*s, true);
        if (s->src.on_stop) s->src.on_stop(s->last_clock, false);
    }
    s->abort = true;
    session_stage(*s, "close: reset audio begin");
    audio::stream_reset(0);
    audio::stream_pause(true);
    session_stage(*s, "close: reset audio complete");
    g_closers++;
    std::thread([s]() mutable {
        {
            cpu::ThreadTag tag("closing");
            teardown(s);
            s.reset();
        }  // retire the CPU registry entry before publishing cleanup completion
        g_closers--;
    }).detach();
}

bool suspend_video() {
    g_suspended = false;
    if (!g_s || !active()) return false;
    // One that is still opening has no picture yet (has_video is false), but it has threads in the network, which must not be
    // left there as the console takes the app out of the front: it is closed and opened again when the app is back. Music
    // and radio that are playing go on.
    if (!g_s->has_video && g_s->state != OPENING) return false;
    Session& s = *g_s;
    g_suspended_src = s.original;
    g_suspended_src.audio_language = chosen_language(s);
    if (s.src.quality > 0) g_suspended_src.quality = s.src.quality;
    if (!g_suspended_src.live) g_suspended_src.start = std::max(g_suspended_src.start, s.last_clock);
    g_suspended_audio = s.pref_audio;
    g_suspended_paused = !g_suspended_src.live && (s.state == PAUSED || s.user_paused);
    log_message(LOG_OK, "Player", "Closing the video while the app isn't in front (at %.1f s)", s.last_clock);
    close();  // keeps the queue; saves the position like any stop
    g_suspended = true;
    return true;
}

bool resume_video() {
    if (!g_suspended) return false;
    g_suspended = false;
    log_message(LOG_OK, "Player", "Opening the video again at %.1f s%s", g_suspended_src.start, g_suspended_paused ? ", paused" : "");
    auto queue = std::move(g_queue);
    int qi = g_queue_index;
    start_session(g_suspended_src, g_suspended_audio);
    g_queue = std::move(queue);
    g_queue_index = qi;
    if (g_suspended_paused) set_paused(true);
    return true;
}

void retry() {
    if (!g_s) return;
    Source src = g_s->original;
    src.start = std::max(src.start, g_s->last_clock);
    src.audio_language = chosen_language(*g_s);
    auto queue = std::move(g_queue);
    int qi = g_queue_index;
    start_session(src, -1);
    g_queue = std::move(queue);
    g_queue_index = qi;
}

void reset_decoding_fallback() { g_decoding_floor = 0; }

int decoding_floor(const Source& video) { return g_decoding_floor_for == video_key(video) ? g_decoding_floor.load() : 0; }

void note_decoding_floor(const Source& video, int level) {
    g_decoding_floor_for = video_key(video);
    g_decoding_floor = level;
}

int auto_cap() {
    return now() - g_auto_cap_at < AUTO_CAP_SECONDS ? g_auto_cap.load() : 0;
}

int auto_budget() {
    int kbs = g_net_kbs >= 0 ? g_net_kbs.load() : (int)store::get_int("net_rate", 0);
    // Before any were measured, a Wii U's Wi-Fi: about 370 KB/s (September 2026).
    if (kbs <= 0 && platform::is_wiiu()) kbs = 370;
    return kbs > 0 ? (int)std::min(kbs * 1024.0 * 8 * 0.8, 1e9) : 0;
}

float max_fps(int height) { return !platform::is_wiiu() || height <= 720 ? 61 : 31; }

float max_fps(int height, int quality) {
    // 1080p60 leaving out pictures (video_loop): chosen with a frame rate, or Auto.
    if (height <= 720 || !platform::is_wiiu() || (quality != 0 && quality_fps(quality) <= 0)) return max_fps(height);
    return g_hd60_too_slow ? 31 : 61;
}

std::string quality_label(int quality, bool hfr) {
    const int fps = quality_fps(quality);
    return fps > 0 && hfr ? util::fmt("%dp %d fps", quality_height(quality), fps)
                          : util::fmt("%dp", quality_height(quality));
}

void set_quality(int quality) {
    if (!g_s || g_s->original.quality == quality) return;
    Source src = g_s->original;
    src.quality = quality;
    src.bitrate_cap = 0;
    src.audio_language = chosen_language(*g_s);
    if (!src.live) src.start = std::max(src.start, g_s->last_clock);
    auto queue = std::move(g_queue);
    int qi = g_queue_index;
    if (qi >= 0 && qi < (int)queue.size()) queue[qi].quality = quality;
    start_session(src, g_s->pref_audio);
    g_queue = std::move(queue);
    g_queue_index = qi;
}

void set_paused(bool paused) {
    if (!g_s) return;
    Session& s = *g_s;
    if (s.user_paused != paused)
        log_message(LOG_OK, "Player", "User %s at %.1f s", paused ? "paused" : "resumed", s.last_clock);
    s.user_paused = paused;
    int st = s.state;
    if (paused && st == PLAYING) {
        master_clock(s); // capture the last audible position once, then freeze the clock
        s.state = PAUSED;
        audio::stream_pause(true);
        s.wall_running = false;
        report_progress(s, true);
    } else if (!paused && st == PAUSED) {
        s.state = PLAYING;
        audio::stream_pause(false);
        start_wall(s, s.last_clock);
    } else if (!paused && st == ENDED) {
        seek(0);
    }
}

void toggle_pause() {
    if (!g_s) return;
    set_paused(!(g_s->state == PAUSED || g_s->state == ENDED || g_s->user_paused));
}

void set_speed(float speed) {
    g_speed = std::clamp(speed, 0.5f, 2.0f);
    if (!g_s || g_s->live) return;
    Session& s = *g_s;
    if (s.wall_running) start_wall(s, master_clock(s));  // the time so far went by at the old speed
    s.speed = g_speed;
}

float speed() { return g_s && g_s->live ? 1 : g_speed; }

// `snap`: from the keyframe before `t` (the viewer's seeks; see demux_loop). Otherwise from `t`
// exactly, the pictures before it decoded and dropped.
void seek_at(double t, bool snap) {
    if (!g_s || !g_s->seekable) return;
    Session& s = *g_s;
    if (s.state == OPENING || s.state == FAILED) return;
    t = std::clamp(t, 0.0, std::max(0.0, s.duration - 0.5));
    uint32_t gen = s.gen + 1;
    {
        std::lock_guard<std::mutex> lk(s.seek_m);
        const double from = s.seeking ? (double)s.seek_asked : s.last_clock;
        s.seek_target = t;
        s.seek_asked = t;
        s.seek_from = from;
        s.snapping = snap && s.has_video && s.in[0].video >= 0;
        // Before the new gen: a demuxer that reads it sees the request too (demux_loop).
        for (int i = 0; i < s.inputs; i++) s.in[i].seek_req = true;
        s.gen = gen;
    }
    // Not ended while the demuxers seek (input 0 can wait on the network for its keyframe first,
    // with the queues drained and the inputs at their end near a video's end).
    s.vq.flush();
    s.aq.flush();
    for (int i = 0; i < s.inputs; i++) {
        s.in[i].eof = false;
        s.in[i].lost = false;
    }
    s.last_clock = t;
    audio::stream_reset((s.id << 16) | (gen & 0xFFFF));
    audio::stream_pause(true);
    {
        std::lock_guard<std::mutex> lk(s.fm);
        while (!s.frames.empty()) {
            recycle(s, std::move(s.frames.front()));
            s.frames.pop_front();
        }
    }
    s.fcv.notify_all();
    s.video_eof = false;
    s.audio_eof = false;
    s.wall_running = false;
    s.state = BUFFERING;
    s.buffering_since = now();
    s.seeking = true;
    s.starved = false;
    s.video_starved = false;
    s.video_dry_since = 0;
    s.underrun = 0;
}

void seek(double t) { seek_at(t, true); }

void seek_relative(double delta) {
    if (!g_s) return;
    double base = g_s->seeking ? (double)g_s->seek_asked : position();
    seek(base + delta);
}

State state() { return g_s ? (State)g_s->state.load() : IDLE; }

bool started() { return g_s && g_s->started; }

bool active() {
    State st = state();
    return st == OPENING || st == BUFFERING || st == PLAYING || st == PAUSED;
}

std::string error() {
    if (!g_s) return g_empty;
    std::lock_guard<std::mutex> lk(g_s->err_m);
    return g_s->error;  // a copy: set_error() may write it again while the caller reads
}

Source source() {
    if (!g_s) return g_empty_src;
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    return g_s->src;
}

double position() {
    if (!g_s) return 0;
    const double pos = std::max(0.0, g_s->seeking ? (double)g_s->seek_target : g_s->last_clock);
    return !g_s->live && g_s->duration > 0 ? std::min(pos, g_s->duration) : pos;
}

double duration() { return g_s ? g_s->duration : 0; }

double buffered_until() {
    if (!g_s) return 0;
    Session& s = *g_s;
    // The demuxed packets, and the downloads ahead of them (the seek bar's grey part).
    double a = s.has_audio ? s.aq.last_pts : -1, v = s.has_video ? s.vq.last_pts : -1;
    if (a >= 0) a += download_credit(s, s.audio_input);
    if (v >= 0 && s.in[0].video >= 0) v += download_credit(s, 0);
    double b = s.has_video && s.has_audio ? std::min(a, v) : std::max(a, v);
    if (s.in[0].eof) b = s.duration;
    b = std::max(b, position());
    return !s.live && s.duration > 0 ? std::min(b, s.duration) : b;
}

bool seekable() { return g_s && g_s->seekable; }
bool live() { return g_s && g_s->live; }
bool has_video() { return g_s && g_s->has_video; }
bool audio_only() { return g_s && !g_s->has_video && g_s->has_audio; }
int video_width() { return g_s ? g_s->vw : 0; }
int video_height() { return g_s ? g_s->vh : 0; }
int video_rotation() { return g_s && g_s->has_video ? g_s->orient.turns : 0; }
float video_fps() { return g_s ? g_s->fps : 0; }
std::string codec_info(bool fps) {
    if (!g_s) return "";
    Session& s = *g_s;
    std::lock_guard<std::mutex> lk(s.meta_m);
    if (!fps || s.fps <= 0) return s.codec_head + s.codec_tail;
    const long all = std::lround(s.fps), shown = std::lround(s.fps * s.keep_share);
    return s.codec_head +
           (shown < all ? util::fmt(" \xC2\xB7 %ld/%ld fps", shown, all) : util::fmt(" \xC2\xB7 %ld fps", all)) +
           s.codec_tail;
}

bool stats(Stats& out) {
    if (!g_s) return false;
    Session& s = *g_s;
    const int st = s.state;
    if (st == IDLE || st == FAILED) return false;
    out = {};
    out.download = s.rate;
    out.average = (float)(s.net_rate / 1024);
    out.damaged_packets = s.damaged_packets;
    out.waits = s.waits;
    out.waited = (float)(s.waited + (st == BUFFERING && s.starved ? now() - s.buffering_since : 0));
    if (st == OPENING) return true;
    out.stream = s.src.bitrate > 0 ? s.src.bitrate / 8.0f / 1024 : 0;
    if (s.has_video) out.video_ahead = (float)video_ready(s);
    if (s.has_audio) out.audio_ahead = (float)audio_ready(s);
    for (int i = 0; i < s.inputs; i++) {
        HttpIoStats io;
        if (!s.in[i].fmt || !http_io_stats(s.in[i].fmt->pb, io)) continue;
        if (s.in[i].video >= 0) out.connections = io.connections;
        out.requests += io.requests;
        out.new_connections += io.connects;
        out.gone_quiet += io.quiet_restarts;
        out.failed += io.retries;
    }
    out.shown_fps = s.last.fps;
    out.decode_ms = s.last.decode_ms;
    out.left_out = s.last.left_out;
    out.dropped = s.last.dropped;
    out.late = s.last.late;
    return true;
}

float buffering_progress() {
    if (!g_s) return 0;
    Session& s = *g_s;
    if (s.video_starved) return (float)std::clamp(video_ready(s) / refill_target(s), 0.0, 1.0);
    double a = std::clamp(audio::stream_buffered_seconds() / 0.6, 0.0, 1.0);
    if (s.has_video && s.in[0].remote && !s.live) a = std::min(a, std::clamp(video_ready(s) / START_CUSHION, 0.0, 1.0));
    return (float)a;
}

std::string stream_title() {
    if (!g_s) return "";
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    return g_s->icy;
}

std::string artwork_key() {
    if (!g_s) return "";
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    return g_s->art_key;
}

// Tracks come from the file, or from the service (YouTube's dubs, one stream per language).
std::vector<Track> audio_tracks() {
    if (!g_s) return {};
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    const auto& langs = g_s->src.audio_languages;
    if (langs.empty()) return g_s->audio_tracks;
    std::vector<Track> out;
    for (size_t i = 0; i < langs.size(); i++) out.push_back(Track{(int)i, langs[i].second, language_code(langs[i].first)});
    return out;
}

int audio_track() {
    if (!g_s) return -1;
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    const auto& langs = g_s->src.audio_languages;
    for (size_t i = 0; i < langs.size(); i++)
        if (langs[i].first == g_s->src.audio_language) return (int)i;
    return langs.empty() ? g_s->in[0].audio : -1;
}

void set_audio_track(int index) {
    if (!g_s || !g_s->started) return;
    Source src = source();
    std::string language;
    bool external = !src.audio_languages.empty();
    if (external) {
        if (index < 0 || index >= (int)src.audio_languages.size()) return;
        language = src.audio_languages[index].first;
    } else {
        if (g_s->inputs != 1) return;
        auto tracks = audio_tracks();
        auto it = std::find_if(tracks.begin(), tracks.end(), [index](const Track& t) { return t.index == index; });
        if (it == tracks.end()) return;
        language = it->language;
    }
    // Record only a deliberate menu/API choice, including choosing the active track.
    const int current = audio_track();
    if (!language.empty()) {
        std::lock_guard<std::mutex> lk(g_s->meta_m);
        g_s->src.audio_language = g_s->original.audio_language = language;
    }
    if (src.on_track_choice) src.on_track_choice(false, language_code(language), true);
    if (index == current) return;
    const bool paused = g_s->user_paused;
    if (external) { reopen_with_language(language); if (paused) set_paused(true); return; }
    src.audio_language = language;
    src.start = position();
    auto queue = std::move(g_queue); int qi = g_queue_index;
    start_session(src, index); g_queue = std::move(queue); g_queue_index = qi;
    if (paused) set_paused(true);
}

std::vector<Track> subtitle_tracks() {
    if (!g_s) return {};
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    return g_s->sub_tracks;
}

int subtitle_track() {
    if (!g_s) return -1;
    std::lock_guard<std::mutex> lk(g_s->sub_m);
    if (g_s->sub_external >= 0) return 1000 + g_s->sub_external;
    if (g_s->sub_disc_id >= 0) return 2000 + g_s->sub_disc_id - 0x20;
    return g_s->sub_stream;
}

// How far back subtitles turned on look for the line showing now: DVD lines last a few seconds.
constexpr int SUBTITLE_LEAD_MS = 6000;

void set_subtitle_track(int index) {
    if (!g_s || !g_s->started) return;
    Session& s = *g_s;
    std::string language;
    if (index >= 0) {
        auto tracks = subtitle_tracks();
        auto it = std::find_if(tracks.begin(), tracks.end(), [index](const Track& t) { return t.index == index; });
        if (it == tracks.end()) return;
        language = it->language;
    }
    {
        std::lock_guard<std::mutex> lk(s.meta_m);
        s.src.subtitle_mode = s.original.subtitle_mode = index < 0 ? 0 : 1;
        s.src.subtitle_language = s.original.subtitle_language = language;
    }
    if (s.src.on_track_choice) s.src.on_track_choice(true, language, index >= 0);
    std::unique_lock<std::mutex> subtitle_lock(s.sub_m);
    const auto generation = ++s.sub_generation;
    s.subs.clear();
    clear_image_cues(s);
    s.sub_external = -1;
    s.sub_stream = -1;
    s.sub_disc_id = -1;
    if (s.sdec) avcodec_free_context(&s.sdec);
    if (index < 0) return;
    if (index >= 2000) {  // a disc's: its stream may not be there yet (it comes with its first picture)
        s.sub_disc_id = 0x20 + index - 2000;
        AVFormatContext* f0 = s.in[0].fmt;
        for (unsigned i = 0; f0 && i < f0->nb_streams; i++)
            if (f0->streams[i]->id == s.sub_disc_id && f0->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                open_subtitle_decoder(s, f0, (int)i);
                break;
            }
        subtitle_lock.unlock();
        s.seek_lead_ms = SUBTITLE_LEAD_MS;
        if (s.seekable) seek_at(position(), false);  // back to the line showing now
        return;
    }
    if (index >= 1000) {
        size_t i = index - 1000;
        if (i >= s.src.external_subs.size()) return;
        std::string u = s.src.external_subs[i].second;
        s.sub_external = (int)i;
        load_subtitles_async(g_s, u, generation);
        return;
    }
    // Embedded: open a decoder; cues arrive as packets are demuxed, so seek
    // back slightly to pick up the current line.
    AVFormatContext* f0 = s.in[0].fmt;
    if (!f0 || index >= (int)f0->nb_streams) return;
    if (!open_subtitle_decoder(s, f0, index)) return;
    subtitle_lock.unlock();
    s.seek_lead_ms = SUBTITLE_LEAD_MS;
    if (s.seekable) seek_at(position(), false);
}

std::string subtitle_text() {
    if (!g_s) return "";
    std::lock_guard<std::mutex> lk(g_s->sub_m);
    if (g_s->sub_stream < 0 && g_s->sub_external < 0) return "";
    return g_s->subs.at(position());
}


bool subtitle_image(SubtitleImage& out) {
    if (!g_s) return false;
    const double t = position();
    std::lock_guard<std::mutex> lk(g_s->sub_m);
    if (g_s->sub_stream < 0) return false;
    const Session::ImageCue* cue = nullptr;
    for (const Session::ImageCue& c : g_s->image_cues)
        if (c.start <= t && t < c.end && (!cue || c.start >= cue->start)) cue = &c;
    if (!cue) return false;
    if (cue->serial != g_sub_shown || !g_sub_tex) {
        if (!g_sub_tex || cue->w > g_sub_tex_w || cue->h > g_sub_tex_h) {
            if (g_sub_tex) SDL_DestroyTexture(g_sub_tex);
            g_sub_tex_w = std::max(cue->w, std::max(g_sub_tex_w, 720));
            g_sub_tex_h = std::max(cue->h, std::max(g_sub_tex_h, 160));
            g_sub_tex = SDL_CreateTexture(gfx::renderer(), SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, g_sub_tex_w,
                                          g_sub_tex_h);
            if (!g_sub_tex) return false;
            SDL_SetTextureBlendMode(g_sub_tex, SDL_BLENDMODE_BLEND);
        }
        SDL_Rect r{0, 0, cue->w, cue->h};
        SDL_UpdateTexture(g_sub_tex, &r, cue->rgba.data(), cue->w * 4);
        g_sub_shown = cue->serial;
    }
    out.tex = g_sub_tex;
    out.rect = SDL_Rect{cue->x, cue->y, cue->w, cue->h};
    out.u = (float)cue->w / g_sub_tex_w;
    out.v = (float)cue->h / g_sub_tex_h;
    out.frame_w = g_tex_w > 0 ? g_tex_w : 720;
    out.frame_h = g_tex_h > 0 ? g_tex_h : 480;
    return true;
}

std::vector<double> chapters() {
    if (!g_s) return {};
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    return g_s->chapters;
}

std::vector<std::string> chapter_titles() {
    if (!g_s) return {};
    std::lock_guard<std::mutex> lk(g_s->meta_m);
    return g_s->chapter_titles;
}

void mark_downloads(Session& s) {
    for (int i = 0; i < s.inputs; i++)
        if (s.in[i].fmt) http_io_stats(s.in[i].fmt->pb, s.io_mark[i]);
}

// What the downloads of chunked inputs did since mark_downloads() `window` seconds ago, for the
// log ("" without any): what came in, what is in ahead of the reader, and what held it up.
std::string download_report(Session& s, double window) {
    std::string out;
    for (int i = 0; i < s.inputs; i++) {
        HttpIoStats now;
        if (!s.in[i].fmt || !http_io_stats(s.in[i].fmt->pb, now)) continue;
        const HttpIoStats& was = s.io_mark[i];
        out += util::fmt("%s%s %.0f KB/s, %.1f MB in ahead", out.empty() ? "" : "; ", s.in[i].video >= 0 ? "video" : "audio",
                         (now.downloaded - was.downloaded) / 1024.0 / std::max(window, 0.1), now.ready / 1048576.0);
        const double busy = now.busy_seconds - was.busy_seconds;
        const int completed = now.completed_requests - was.completed_requests;
        if (busy > 0.01) out += util::fmt(", active %.0f KB/s", (now.downloaded - was.downloaded) / 1024.0 / busy);
        if (completed > 0) out += util::fmt(", first byte %.3f s", (now.first_byte_seconds - was.first_byte_seconds) / completed);
        if (now.request_kb > 256) out += util::fmt(", requests up to %d KB", now.request_kb);
        std::string held;
        auto add = [&held](int n, const char* one, const char* more) {
            if (n > 0) held += util::fmt("%s%d %s", held.empty() ? "" : ", ", n, n == 1 ? one : more);
        };
        add(now.requests - was.requests, "request", "requests");
        add(now.connects - was.connects, "new connection", "new connections");
        add(now.quiet_restarts - was.quiet_restarts, "gone quiet", "gone quiet");
        add(now.retries - was.retries, "failed", "failed");
        if (!held.empty()) out += " (" + held + ")";
    }
    return out;
}

// Every 10 s of playing, logs what happened to the pictures and where the time went: decoding (on
// the video thread), showing (putting pictures into the texture), screen updates that took longer
// than a refresh, and how much media came in.
void playback_stats(Session& s, double t, int st) {
    auto& p = s.stats;
    if (st != PLAYING || s.seeking) {
        p = {};
        s.decode_us = s.decoded = s.dropped = s.left_out = s.bytes_read = 0;
        s.tail_out = s.tails = s.tail_ms_max = 0;
        return;
    }
    if (p.since <= 0) {
        p.since = t;
        mark_downloads(s);
    }
    if (p.last_update > 0) {
        double gap = t - p.last_update;
        p.updates++;
        if (gap > 0.025) p.slow_updates++;
        p.gap_max = std::max(p.gap_max, gap);
    }
    p.last_update = t;
    if (t - p.since < 10) return;
    int decoded = s.decoded.exchange(0), decode_us = s.decode_us.exchange(0), dropped = s.dropped.exchange(0);
    int left_out = s.left_out.exchange(0);
    int tail_out = s.tail_out.exchange(0), tails = s.tails.exchange(0), tail_ms = s.tail_ms_max.exchange(0);
    s.last = {(float)(p.shown / (t - p.since)), decoded ? (float)(decode_us / 1e3 / decoded) : 0.0f, left_out, dropped, p.late};
    std::string downloads = download_report(s, t - p.since);
    std::string rest = util::fmt("%d of %d screen updates late (longest %.0f ms); %zu packets waiting, %.1f s of audio, "
                                 "%.0f KB/s read",
                                 p.slow_updates, p.updates, p.gap_max * 1e3, s.has_video ? s.vq.count() : s.aq.count(),
                                 audio::stream_buffered_seconds(), s.bytes_read.exchange(0) / 1024.0 / (t - p.since));
    if (!downloads.empty()) rest += "; downloads: " + downloads;
    if (s.has_video)
        log_message(LOG_OK, "Player",
                    "Playback: %d pictures shown in %.0f s (%d without a copy), %d late, %d dropped after decoding%s; "
                    "decoding %.1f ms per packet; showing %.1f ms (longest %.1f); %s",
                    p.shown, t - p.since, p.bound, p.late, dropped,
                    left_out ? util::fmt(", %d left out (30 fps, or for the decoder%s)", left_out,
                                         tails ? util::fmt(": %d before %d keyframes, the longest %d ms", tail_out,
                                                           tails, tail_ms).c_str()
                                               : "").c_str()
                             : "",
                    decoded ? decode_us / 1e3 / decoded : 0.0,
                    p.shown ? p.show_time * 1e3 / p.shown : 0.0, p.show_max * 1e3, rest.c_str());
    else
        log_message(LOG_OK, "Player", "Playback: %.0f s of sound; %s", t - p.since, rest.c_str());
    if (p.native_binds)
        log_message(LOG_DEBUG, "VideoBind", "%u binds: renderer flush %.2f ms (max %.2f), bind incl GPU wait %.2f ms (max %.2f)",
                    p.native_binds, p.flush_time * 1e3 / p.native_binds, p.flush_max * 1e3,
                    p.bind_time * 1e3 / p.native_binds, p.bind_max * 1e3);
    p = {};
    p.since = p.last_update = t;
    mark_downloads(s);
}

void update() {
    // Screens' own downloads (a feed can be a couple of MB) wait while a video starts, so it
    // has the Wi-Fi to itself. At most 20 s, in case it never does.
    static bool holding = false;
    bool starting = g_s && !g_s->started && (g_s->state == OPENING || g_s->state == BUFFERING) &&
                    now() - g_s->created < 20;
    if (starting != holding) {
        holding = starting;
        tasks::hold(tasks::API, starting);
    }

    if (!g_s) return;
    std::shared_ptr<Session> sp = g_s;
    Session& s = *sp;
    int st = s.state;
    double t = now();
    if (st == PLAYING && s.stats_last > 0) s.live_played += std::min(0.5, t - s.stats_last);
    if (st == PLAYING && s.stats_last > 0) s.stats_played += std::min(0.5, t - s.stats_last);  // time played, for the activity page
    s.stats_last = t;
    // A station that does not answer says so after 25 s (a video, which may be a long start on a slow link, gets 60).
    const double open_limit = s.src.live && s.src.service == "radio" ? 25 : 60;
    if (st == OPENING && t - s.created > open_limit && !s.abort) {
        s.abort = true;  // FFmpeg's interrupt callback ends whatever the opener is waiting for
        set_error(s, tr(STEP_TIMEOUTS[std::clamp((int)s.step, 0, 3)]));
        return;
    }
    if (st == OPENING || st == FAILED || st == IDLE || st == ENDED) return;
    platform::main_phase("player: reading queue readiness");
    // Only demuxed, queued media earns a longer quiet-request allowance. File-size
    // estimates can overstate readiness for variable-bitrate streams.
    double queued = s.has_video ? video_ahead(s) : 60.0;
    if (s.has_audio) {
        std::lock_guard<std::mutex> lk(s.aq.m);
        const double audio_queued = s.aq.q.empty() || s.aq.last_pts < 0 ? 0 : std::max(0.0, s.aq.last_pts - s.last_clock);
        queued = std::min(queued, audio_queued);
    }
    if (!s.started || s.seeking || st != PLAYING) queued = 0;
    platform::main_phase("player: updating download feedback");
    for (int i = 0; i < s.inputs; ++i)
        if (s.in[i].fmt) http_io_playback_buffer(s.in[i].fmt->pb, queued / std::max(0.5f, s.speed.load()));
    // Existing byte limits still bound this VOD goal; live streams retain their policy.
    if (!s.live && s.in[0].chunked) {
        keep_ahead(s, KEEP_AHEAD_SECONDS);
        // Paused playback still downloads, bounded by RAM. Never enlarge a live
        // window or dedicate a second full video-sized allocation to separate audio.
        if (s.user_paused && s.in[0].fmt) {
            http_io_keep_ahead(s.in[0].fmt->pb, http_io_max_ahead());
            if (s.audio_input > 0 && s.in[s.audio_input].fmt)
                http_io_keep_ahead(s.in[s.audio_input].fmt->pb, 4 << 20);
        }
    }
    if (!s.live && !s.in[0].chunked && s.in[0].remote && s.user_paused) keep_ahead(s, 60.0);
    platform::main_phase("player: measuring downloads");
    measure_network(s, t);
    sample_download_rate(s, t);
    anticipate_slow_connection(s, t);
    if (decoder_step_down(s)) return;

    // A download gave up (Input::lost): the buffered part plays on, and once it runs low playback asks
    // again from where it stands (a seek), after a pause that grows. Four tries, then it's an error, with
    // the place kept (a failed session isn't a finished one).
    //
    // Not while the console itself has no network: the tries would all be used up in the first half minute, and the video would stand
    // there with an error although the Wi-Fi came back a minute later. What is buffered plays on, then it waits, and it goes on by itself.
    if (s.in[0].remote && platform::network_lost()) {
        if (s.offline_since <= 0) {
            s.offline_since = t;
            log_message(LOG_WARNING, "Player", "The network is gone at %.0f s: playing what is buffered, then waiting for it", s.last_clock);
        }
        s.progress_at = t;  // the wait is not a stalled server's (buffering_watchdog)
        if (t - s.offline_since > OFFLINE_LIMIT) {
            s.abort = true;
            set_error(s, tr("Connection lost"));
            return;
        }
    } else if (s.offline_since > 0) {
        log_message(LOG_OK, "Player", "The network is back after %.0f s", t - s.offline_since);
        s.offline_since = 0;
        s.net_retries = 0;
        s.net_lost_since = 0;
        s.progress_at = t;
        if (s.live && st != PAUSED) {  // its connection died with the network, and there is no place to go back to
            Source src = s.original;
            src.audio_language = chosen_language(s);
            auto queue = std::move(g_queue);
            int qi = g_queue_index;
            start_session(src, s.pref_audio);
            g_queue = std::move(queue);
            g_queue_index = qi;
            return;
        }
    }
    if (s.offline_since > 0) {
        // nothing to ask for yet
    } else if (connection_lost(s)) {
        if (st != PAUSED) {
            if (s.net_lost_since <= 0) {
                s.net_lost_since = t;
                s.net_retry_at = t + 1.5 * (1 << std::min(s.net_retries, 3));
                log_message(LOG_WARNING, "Player", "Connection lost at %.0f s (%.0f s of video buffered): asking again in %.1f s",
                            s.last_clock, s.has_video ? video_ahead(s) : 0.0, s.net_retry_at - t);
            }
            if ((st == BUFFERING || queued < 2.0) && t >= s.net_retry_at) {
                if (s.live && live_restart_allowed(s)) {
                    // A live stream or a radio station has no place to ask again from: it is started afresh (a YouTube or
                    // Twitch stream asks for a new address), a few times, before it is an error. A dropped connection or one
                    // failed segment used to end it for good.
                    log_message(LOG_WARNING, "Player", "Live stream lost: starting it again (try %d of %d)", g_live_restarts, LIVE_RESTARTS);
                    Source src = s.original;
                    src.audio_language = chosen_language(s);
                    auto queue = std::move(g_queue);
                    int qi = g_queue_index;
                    start_session(src, s.pref_audio);
                    g_queue = std::move(queue);
                    g_queue_index = qi;
                    return;
                }
                if (!s.seekable || s.net_retries >= 4) {
                    s.abort = true;
                    set_error(s, tr("Connection lost"));
                    return;
                }
                // A refusal is no blip: the same address would be refused again, so the first try is already for a new one.
                const bool refused = link_refused(s);
                if ((s.net_retries >= 1 || refused) && s.original.resolve && !s.original.service.empty() && !s.original.id.empty() &&
                    resolve_again_allowed(s)) {
                    log_message(LOG_WARNING, "Player", "The link stopped working at %.1f s%s: asking the service for a new one", s.last_clock,
                                refused ? " (the server refused it)" : "");
                    Source src = s.original;
                    src.audio_language = chosen_language(s);
                    src.start = std::max(src.start, s.last_clock);
                    src.link_refused = refused;
                    auto queue = std::move(g_queue);
                    int qi = g_queue_index;
                    start_session(src, s.pref_audio);
                    if (g_s) g_s->original.link_refused = false;  // said once: not at a later change of quality too
                    g_queue = std::move(queue);
                    g_queue_index = qi;
                    return;
                }
                ++s.net_retries;
                s.net_last_retry = t;
                s.net_lost_since = 0;
                log_message(LOG_WARNING, "Player", "Asking again from %.1f s (try %d of 4)", s.last_clock, s.net_retries);
                seek_at(s.last_clock, false);
                return;
            }
        }
    } else {
        s.net_lost_since = 0;
        if (s.net_retries > 0 && st == PLAYING && t - s.net_last_retry > 20) s.net_retries = 0;
    }

    if (st == BUFFERING) {
        bool audio_ok = !s.has_audio || audio::stream_buffered_seconds() >= (s.in[0].remote ? 0.6 : 0.25) ||
                        s.audio_eof || s.aq.drained();
        bool video_ok = !s.has_video || s.video_eof || s.vq.drained();
        {
            std::lock_guard<std::mutex> lk(s.fm);
            if (!s.frames.empty()) video_ok = true;
        }
        // After the pictures ran out, one isn't enough: it would run out again at once. Nor
        // from the network at a start or a seek.
        if (s.video_starved)
            video_ok = video_refilled(s, refill_target(s)) ||
                       (t - s.buffering_since >= REFILL_PATIENCE && video_ready(s) >= PATIENCE_CUSHION);
        else if (video_ok && s.has_video && s.in[0].remote && !s.live) video_ok = video_refilled(s, START_CUSHION);
        if (audio_ok && video_ok) {
            // A start or a seek plays from where it went: a resume from the keyframe before the
            // spot asked for (the pictures would seem late until the sound's clock runs).
            if (!s.started || s.seeking) s.last_clock = s.seek_target;
            if (!s.started)
                log_message(LOG_OK, "Player", "Started in %.1f s: %sbuffering %.1f s", t - s.created,
                            s.startup.c_str(), t - s.buffering_since);
            else if (s.starved) {
                log_message(LOG_OK, "Player", "Playing again after %.1f s (%.1f s of video in)", t - s.buffering_since,
                            s.has_video ? video_ready(s) : 0.0);
                s.waited += t - s.buffering_since;
            } else if (s.seeking) {
                const double asked = s.seek_asked, from = s.seek_target;
                log_message(LOG_OK, "Player", "Jumped to %s%s in %.1f s", util::format_duration(asked).c_str(),
                            from < asked - 0.05 ? util::fmt(" (from its keyframe %.1f s before)", asked - from).c_str() : "",
                            t - s.buffering_since);
            }
            s.started = true;
            s.refilled = s.starved;
            s.starved = false;
            s.video_starved = false;
            s.video_dry_since = 0;
            s.underrun = 0;
            s.seeking = false;
            s.playing_since = t;
            if (s.user_paused) {
                s.state = PAUSED;
            } else {
                s.state = PLAYING;
                audio::stream_pause(false);
                start_wall(s, s.seek_target > 0 ? (double)s.seek_target : s.last_clock);
            }
            audio::stream_take_underrun();
            st = s.state;
        }
    } else if (st == PLAYING) {
        // Downloads slower than the stream feed the sound in dribs: gaps too short to notice one
        // by one, and the sound's clock goes at the download's pace. Adds them up for a moment.
        if (double under = audio::stream_take_underrun(); under > 0) {
            if (t - s.underrun_since > 2) s.underrun = 0, s.underrun_since = t;
            s.underrun += under;
        }
        bool audio_starved = s.has_audio && s.underrun > 0.15 && !s.audio_eof && !s.aq.drained() && s.aq.count() == 0;
        bool video_starved = false;
        if (s.has_video && !s.video_eof && !s.vq.drained()) {
            bool dry;
            {
                std::lock_guard<std::mutex> lk(s.fm);
                dry = s.frames.empty() && s.vq.count() == 0;
            }
            if (!s.has_audio) {
                video_starved = dry;
            } else if (s.in[0].remote) {
                // The sound keeps the clock going when the pictures stop coming in: the picture
                // froze while the sound played on, and then skipped seconds ahead to catch up.
                // Wait for it instead, as for the sound (after a moment: a dry frame or two
                // passes unseen).
                if (!dry) s.video_dry_since = 0;
                else if (s.video_dry_since <= 0) s.video_dry_since = t;
                else video_starved = t - s.video_dry_since >= 0.2;
            }
        }
        if (audio_starved || video_starved) {
            double window = s.stats.since > 0 ? t - s.stats.since : 0;
            std::string downloads = window > 0 ? download_report(s, window) : "";
            log_message(LOG_WARNING, "Player", "Ran out of %s after %.0f s%s: in the last %.0f s %s",
                        audio_starved ? "audio" : "video", t - s.playing_since,
                        s.has_video ? util::fmt(" (%zu video packets waiting)", s.vq.count()).c_str() : "", window,
                        !downloads.empty() ? downloads.c_str()
                                           : util::fmt("%.0f KB/s read", window > 0 ? s.bytes_read / 1024.0 / window : 0.0).c_str());
            s.starved = true;
            s.waits++;
            // Sound and pictures from one file over the network: both ran out, so it waits for the
            // video as when the pictures run out.
            s.video_starved = video_starved || (s.has_video && s.audio_input == 0 && s.in[0].remote);
            s.state = BUFFERING;
            s.buffering_since = t;
            audio::stream_pause(true);
            s.wall_running = false;
            st = BUFFERING;
            // Starts and seeks play on from the first picture, so running out just after one
            // is the download catching up rather than falling behind.
            if (s.refilled || t - s.playing_since >= 5) {
                s.stalls++;
                if (auto_step_down(s, t)) return;
                const double target = refill_target(s);
                if (s.video_starved) keep_ahead(s, target);
                if (s.video_starved && target > VIDEO_CUSHION * std::min(s.stalls, 5))
                    log_message(LOG_WARNING, "Player",
                                "Downloads get %.0f KB/s, the stream takes %d kbps: waiting for %.0f s of video to play on",
                                s.net_rate / 1024, s.src.bitrate / 1000, target);
            }
        }
    }

    if ((st == BUFFERING || st == PLAYING) && s.has_video && decoder_watchdog(s, t)) return;
    if (st == BUFFERING && buffering_watchdog(s, t)) return;

    double clock = master_clock(s);
    s.clock_now = clock;
    s.clock_running = st == PLAYING && !s.seeking;

    // Video: drop late frames, show the one that is due.
    if (s.has_video) {
        std::unique_ptr<VFrame> show;
        {
            std::lock_guard<std::mutex> lk(s.fm);
            while (!s.frames.empty() && s.frames.front()->gen != s.gen) {
                recycle(s, std::move(s.frames.front()));
                s.frames.pop_front();
            }
            bool first = g_shown_gen != s.gen;  // nothing shown since open/seek
            if (st == PLAYING) {
                while (s.frames.size() >= 2 && s.frames[1]->pts <= clock) {
                    recycle(s, std::move(s.frames.front()));
                    s.frames.pop_front();
                    s.stats.late++;
                }
                if (!s.frames.empty() && (s.frames.front()->pts <= clock + 0.004 || first)) {
                    show = std::move(s.frames.front());
                    s.frames.pop_front();
                }
            } else if (first && !s.frames.empty()) {
                // Paused/buffering after a seek: show the new position.
                show = std::move(s.frames.front());
                s.frames.pop_front();
            }
        }
        if (show) {
            if (!s.has_audio && g_shown_gen != s.gen && st == PLAYING) start_wall(s, show->pts);
            double start = now();
            FrameUploadTiming timing;
            bool bound = upload_frame(*show, &timing);
            double took = now() - start;
            s.stats.shown++;
            s.stats.bound += bound;
            s.stats.show_time += took;
            s.stats.show_max = std::max(s.stats.show_max, took);
            s.stats.flush_time += timing.flush_seconds;
            s.stats.flush_max = std::max(s.stats.flush_max, timing.flush_seconds);
            s.stats.bind_time += timing.bind_seconds;
            s.stats.bind_max = std::max(s.stats.bind_max, timing.bind_seconds);
            s.stats.native_binds += timing.native_binds;
            std::lock_guard<std::mutex> lk(s.fm);
            recycle(s, std::move(show));
        }
        s.fcv.notify_all();
    }
    platform::main_phase("player: playback statistics");
    playback_stats(s, t, st);

    // End of stream.
    if (st == PLAYING) {
        bool inputs_done = true;
        for (int i = 0; i < s.inputs; i++) inputs_done = inputs_done && s.in[i].eof;
        bool frames_empty;
        {
            std::lock_guard<std::mutex> lk(s.fm);
            frames_empty = s.frames.empty();
        }
        bool v_done = !s.has_video || (s.vq.drained() && frames_empty && s.video_eof);
        bool a_done = !s.has_audio || (s.aq.drained() && s.audio_eof && audio::stream_buffered_seconds() < 0.03);
        if (inputs_done && v_done && a_done && s.in[0].remote && !s.in[0].chunked && !s.live && s.duration > 0 &&
            s.duration - clock > std::max(60.0, s.duration * 0.1)) {
            // FFmpeg's own network reads end the same way when the connection closes early. (http_io's
            // downloads fail instead, so their end is the file's.) Not finished: ask again from here, and
            // when that ends as early, say so, keeping the place.
            if (s.seekable && s.early_ends < 2) {
                ++s.early_ends;
                log_message(LOG_WARNING, "Player", "Ended at %.0f s of %.0f s: asking again (try %d of 2)", clock, s.duration,
                            s.early_ends);
                seek_at(clock, false);
                return;
            }
            s.abort = true;
            set_error(s, tr("Connection lost"));
            return;
        }
        if (inputs_done && v_done && a_done) {
            // End is a stable state: no wall/audio clock or decoder work until replay/seek.
            // Keep the last texture, finish the seek bar, and notify completion only once.
            s.wall_running = false;
            s.clock_running = false;
            s.last_clock = !s.live && s.duration > 0 ? s.duration : std::max(0.0, clock);
            s.clock_now = s.last_clock;
            s.state = ENDED;
            audio::stream_pause(true);
            note_played(s);
            stats::flush();
            if (s.src.remember_position) store::resume_remove(s.src.service, s.src.id);
            if (s.src.on_stop) s.src.on_stop(s.last_clock, true);
            log_message(LOG_OK, "Player", "Finished: %s", s.src.title.c_str());
            if (has_next() && !sleep_timer::end_pending()) next();
            return;
        }
    }
    if (st == PLAYING && s.seekable && !s.src.skip_segments.empty()) {
        s.skipped.resize(s.src.skip_segments.size(), 0);
        for (size_t i = 0; i < s.src.skip_segments.size(); i++) {
            const SkipSegment& seg = s.src.skip_segments[i];
            // Once per pass: seeking back into a skipped part plays it, going back before it re-arms it.
            if (clock < seg.start - 1) s.skipped[i] = 0;
            if (s.skipped[i] || clock < seg.start || clock >= seg.end - 0.5) continue;
            s.skipped[i] = 1;
            s.skip_notice = seg.label;
            log_message(LOG_OK, "Player", "%s (%.1f -> %.1f)", seg.label.c_str(), clock, seg.end);
            seek_at(seg.end, false);
            return;
        }
    }
    if (st == PLAYING) report_progress(s, false);
}

std::string take_skip_notice() {
    if (!g_s) return "";
    std::string n;
    n.swap(g_s->skip_notice);
    return n;
}

std::string take_quality_notice() {
    std::string n;
    n.swap(g_quality_notice);
    return n;
}

SDL_Texture* video_texture() {
    if (!g_s || g_shown_gen == 0) return nullptr;
    // Developers: "best" has the Wii U renderer scale YUV video bicubic (sharper) instead of
    // bilinear. Checked as it's drawn, so switching shows while paused too.
    SDL_ScaleMode scale = developer() && store::get_bool("dev_bicubic", false) ? SDL_ScaleModeBest : SDL_ScaleModeLinear;
    if (g_tex && scale != g_tex_scale) {
        SDL_SetTextureScaleMode(g_tex, scale);
        g_tex_scale = scale;
    }
    return g_tex;
}

SDL_Rect fit_rect(int area_w, int area_h) {
    int w = g_tex_w, h = g_tex_h;
    if (w <= 0 || h <= 0) return SDL_Rect{0, 0, area_w, area_h};
    // The picture's shape as shown: turned, and anamorphic pixels made square.
    double aspect = g_s && g_s->has_video ? display_aspect(w, h, g_s->orient) : (double)w / h;
    int dw = area_w, dh = area_h;
    if (area_w > area_h * aspect) dw = (int)std::lround(area_h * aspect);
    else dh = (int)std::lround(area_w / aspect);
    return SDL_Rect{(area_w - dw) / 2, (area_h - dh) / 2, dw, dh};
}

}  // namespace player
