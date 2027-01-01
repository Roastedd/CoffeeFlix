// Desktop preview build: keyboard/mouse/gamepad input, plus a scripted mode
// used to drive the UI and capture screenshots without a display:
//
//   SDL_VIDEODRIVER=offscreen COFFEEFLIX_SCRIPT=script.txt ./coffeeflix
//
// Script commands (one per line): wait <frames> | press <button> |
// hold <button> <frames> | tap <x> <y> | type <text> | shot <file.png> | quit
//
// COFFEEFLIX_RECORD=clip records the screen in real time (for trailers): clip.mkv (60 fps,
// through the ffmpeg command) and clip.s16 (the sound, 48 kHz stereo). The log gives the
// sound's offset for joining them:
//   ffmpeg -i clip.mkv -itsoffset <offset> -f s16le -ar 48000 -ac 2 -i clip.s16 clip.mp4
#include "platform/platform.hpp"

#include <SDL2/SDL_image.h>
#include <pthread.h>
#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <time.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "audio/mixer.hpp"
#include "core/i18n.hpp"
#include "core/util.hpp"
#include "logger/logger.hpp"
#include "platform/text_input.hpp"

namespace platform {

namespace {

bool g_quit = false;
SDL_GameController* g_pad = nullptr;
float g_wheel = 0;
std::string g_content = "content";
std::string g_data = "data";

// text input
TextInputState g_text_state = TEXT_IDLE;
std::string g_text;

// scripting
struct Cmd { std::string op, a, b; std::vector<float> n; };
std::deque<Cmd> g_script;
bool g_scripted = false;
int g_wait = 0;
uint32_t g_script_held = 0;
int g_hold_frames = 0;
bool g_tap_pending = false;
int g_tap_phase = 0;
float g_tap_x = 0, g_tap_y = 0;
struct TouchFrame { bool touch; float x, y; };
std::deque<TouchFrame> g_touch_path;  // "drag": one entry per frame
bool g_finger = false;                 // "down" ... "up": a finger resting on the screen
float g_finger_x = 0, g_finger_y = 0;
std::string g_shot;

Button parse_button(const std::string& s) {
    static const char* names[] = {"A", "B", "X", "Y", "PLUS", "MINUS", "UP", "DOWN", "LEFT", "RIGHT",
                                  "L", "R", "ZL", "ZR", "LSTICK", "RSTICK"};
    for (int i = 0; i < BTN_COUNT; i++)
        if (strcasecmp(s.c_str(), names[i]) == 0) return (Button)i;
    return BTN_COUNT;
}

void load_script(const char* path) {
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        Cmd c;
        ss >> c.op;
        if (c.op.empty() || c.op[0] == '#') continue;
        if (c.op == "type") {
            std::getline(ss, c.a);
            c.a = util::trim(c.a);
        } else {
            ss >> c.a >> c.b;
            c.n = {(float)atof(c.a.c_str()), (float)atof(c.b.c_str())};
            float v;
            while (ss >> v) c.n.push_back(v);
        }
        g_script.push_back(c);
    }
    g_scripted = true;
    log_message(LOG_OK, "Platform", "Loaded script with %zu commands", g_script.size());
}

void step_script(RawInput& raw) {
    raw.held |= g_script_held;
    if (g_hold_frames > 0 && --g_hold_frames == 0) g_script_held = 0;
    if (!g_touch_path.empty()) {
        TouchFrame f = g_touch_path.front();
        g_touch_path.pop_front();
        raw.touch = f.touch;
        raw.tx = g_finger_x = f.x;
        raw.ty = g_finger_y = f.y;
        return;
    }
    if (g_finger) {
        raw.touch = true;
        raw.tx = g_finger_x;
        raw.ty = g_finger_y;
    }
    if (g_tap_pending) {
        raw.touch = g_tap_phase < 2;
        raw.tx = g_tap_x;
        raw.ty = g_tap_y;
        if (++g_tap_phase > 2) g_tap_pending = false;
        return;
    }
    if (g_wait > 0) {
        g_wait--;
        return;
    }
    while (!g_script.empty() && g_wait == 0 && g_hold_frames == 0 && !g_tap_pending && g_touch_path.empty()) {
        Cmd c = g_script.front();
        g_script.pop_front();
        if (c.op == "wait") {
            g_wait = std::max(1, atoi(c.a.c_str()));
        } else if (c.op == "press" || c.op == "hold") {
            Button b = parse_button(c.a);
            if (b == BTN_COUNT) continue;
            g_script_held = bit(b);
            g_hold_frames = c.op == "hold" ? std::max(1, atoi(c.b.c_str())) : 2;
            raw.held |= g_script_held;
        } else if (c.op == "tap") {
            g_tap_pending = true;
            g_tap_phase = 0;
            g_tap_x = (float)atof(c.a.c_str());
            g_tap_y = (float)atof(c.b.c_str());
        } else if (c.op == "drag" && c.n.size() >= 5) {
            // drag x0 y0 x1 y1 frames [hold_frames]: slide a finger, optionally rest, then lift.
            int frames = std::max(1, (int)c.n[4]), hold = c.n.size() > 5 ? (int)c.n[5] : 0;
            for (int i = 0; i <= frames; i++) {
                float t = (float)i / frames;
                g_touch_path.push_back({true, c.n[0] + (c.n[2] - c.n[0]) * t, c.n[1] + (c.n[3] - c.n[1]) * t});
            }
            for (int i = 0; i < hold; i++) g_touch_path.push_back({true, c.n[2], c.n[3]});
            g_touch_path.push_back({false, c.n[2], c.n[3]});
        } else if (c.op == "down") {
            // down x y / move x y frames / up: like drag, but other commands can run in between.
            g_finger = true;
            g_finger_x = raw.tx = c.n[0];
            g_finger_y = raw.ty = c.n[1];
            raw.touch = true;
        } else if (c.op == "move" && c.n.size() >= 3) {
            int frames = std::max(1, (int)c.n[2]);
            for (int i = 1; i <= frames; i++) {
                float t = (float)i / frames;
                g_touch_path.push_back({true, g_finger_x + (c.n[0] - g_finger_x) * t, g_finger_y + (c.n[1] - g_finger_y) * t});
            }
        } else if (c.op == "up") {
            g_finger = false;
            raw.touch = false;
        } else if (c.op == "type") {
            if (g_text_state == TEXT_ACTIVE) {
                g_text = c.a;
                g_text_state = TEXT_DONE;
            }
        } else if (c.op == "shot") {
            g_shot = c.a;
            g_wait = 1;
        } else if (c.op == "quit") {
            g_quit = true;
        }
    }
    if (g_script.empty() && g_wait == 0 && g_hold_frames == 0 && !g_tap_pending && g_touch_path.empty() && g_shot.empty()) {
        // Script finished: exit on the next frame.
        static int grace = 2;
        if (--grace <= 0) g_quit = true;
    }
}

uint32_t keyboard_buttons() {
    const Uint8* k = SDL_GetKeyboardState(nullptr);
    uint32_t h = 0;
    if (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_Z]) h |= bit(BTN_A);
    if (k[SDL_SCANCODE_BACKSPACE] || k[SDL_SCANCODE_ESCAPE] || k[SDL_SCANCODE_X]) h |= bit(BTN_B);
    if (k[SDL_SCANCODE_C]) h |= bit(BTN_X);
    if (k[SDL_SCANCODE_V]) h |= bit(BTN_Y);
    if (k[SDL_SCANCODE_EQUALS] || k[SDL_SCANCODE_TAB]) h |= bit(BTN_PLUS);
    if (k[SDL_SCANCODE_MINUS]) h |= bit(BTN_MINUS);
    if (k[SDL_SCANCODE_UP]) h |= bit(BTN_UP);
    if (k[SDL_SCANCODE_DOWN]) h |= bit(BTN_DOWN);
    if (k[SDL_SCANCODE_LEFT]) h |= bit(BTN_LEFT);
    if (k[SDL_SCANCODE_RIGHT]) h |= bit(BTN_RIGHT);
    if (k[SDL_SCANCODE_Q]) h |= bit(BTN_L);
    if (k[SDL_SCANCODE_E]) h |= bit(BTN_R);
    if (k[SDL_SCANCODE_1]) h |= bit(BTN_ZL);
    if (k[SDL_SCANCODE_3]) h |= bit(BTN_ZR);
    return h;
}

uint32_t pad_buttons() {
    if (!g_pad) return 0;
    uint32_t h = 0;
    auto b = [&](SDL_GameControllerButton sb, Button ours) {
        if (SDL_GameControllerGetButton(g_pad, sb)) h |= bit(ours);
    };
    // Nintendo layout: A is the right face button.
    b(SDL_CONTROLLER_BUTTON_B, BTN_A);
    b(SDL_CONTROLLER_BUTTON_A, BTN_B);
    b(SDL_CONTROLLER_BUTTON_Y, BTN_X);
    b(SDL_CONTROLLER_BUTTON_X, BTN_Y);
    b(SDL_CONTROLLER_BUTTON_START, BTN_PLUS);
    b(SDL_CONTROLLER_BUTTON_BACK, BTN_MINUS);
    b(SDL_CONTROLLER_BUTTON_DPAD_UP, BTN_UP);
    b(SDL_CONTROLLER_BUTTON_DPAD_DOWN, BTN_DOWN);
    b(SDL_CONTROLLER_BUTTON_DPAD_LEFT, BTN_LEFT);
    b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, BTN_RIGHT);
    b(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, BTN_L);
    b(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, BTN_R);
    if (SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000) h |= bit(BTN_ZL);
    if (SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) h |= bit(BTN_ZR);
    return h;
}

float pad_axis(SDL_GameControllerAxis a, bool invert) {
    if (!g_pad) return 0;
    float v = SDL_GameControllerGetAxis(g_pad, a) / 32767.0f;
    if (std::fabs(v) < 0.15f) v = 0;
    return invert ? -v : v;
}

// screen recording
std::string g_record;  // path without extension
FILE* g_rec_video = nullptr;
FILE* g_rec_audio = nullptr;
double g_rec_start = -1;  // wall time of the first frame
int64_t g_rec_frames = 0;
std::vector<uint8_t> g_rec_pixels;
std::atomic<double> g_rec_audio_start{-1};

double wall() { return SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency(); }

void record_audio(const int16_t* frames, int count) {
    if (g_rec_audio_start < 0) g_rec_audio_start = wall();
    fwrite(frames, sizeof(int16_t) * audio::CHANNELS, (size_t)count, g_rec_audio);
}

}  // namespace

bool init() {
    if (const char* c = getenv("COFFEEFLIX_CONTENT")) g_content = c;
    if (const char* d = getenv("COFFEEFLIX_DATA")) g_data = d;
    util::make_dirs(g_data);
    if (const char* s = getenv("COFFEEFLIX_SCRIPT")) load_script(s);
    if (const char* r = getenv("COFFEEFLIX_RECORD")) {
        g_record = r;
        g_rec_audio = fopen((g_record + ".s16").c_str(), "wb");
        if (g_rec_audio) audio::set_tap(record_audio);
    }
    return true;
}

void post_video_init(SDL_Window*, SDL_Renderer*) {
    SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i)) {
            g_pad = SDL_GameControllerOpen(i);
            break;
        }
    }
    SDL_StopTextInput();
}

void shutdown() {
    if (g_pad) SDL_GameControllerClose(g_pad);
    if (g_rec_audio) {
        audio::set_tap(nullptr);
        SDL_Delay(50);  // a callback may still be writing
        fclose(g_rec_audio);
        g_rec_audio = nullptr;
    }
    if (g_rec_video) {
        pclose(g_rec_video);
        g_rec_video = nullptr;
        log_message(LOG_OK, "Platform", "Recorded %.1f s to %s.mkv, sound offset %.3f s", g_rec_frames / 60.0,
                    g_record.c_str(), g_rec_audio_start >= 0 ? g_rec_audio_start - g_rec_start : 0.0);
    }
}

bool running() { return !g_quit; }
void exit_to_menu() { g_quit = true; }

std::string app_bundle() {
    const char* b = getenv("COFFEEFLIX_BUNDLE");
    return b && util::file_exists(b) ? b : "";
}
bool release_app_bundle() { return true; }

void poll(RawInput& raw) {
    raw = RawInput();
    g_wheel = 0;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
            case SDL_QUIT: g_quit = true; break;
            case SDL_MOUSEWHEEL: g_wheel += e.wheel.preciseY; break;
            case SDL_TEXTINPUT:
                if (g_text_state == TEXT_ACTIVE) g_text += e.text.text;
                break;
            case SDL_KEYDOWN:
                if (g_text_state == TEXT_ACTIVE) {
                    if (e.key.keysym.sym == SDLK_RETURN) g_text_state = TEXT_DONE;
                    else if (e.key.keysym.sym == SDLK_ESCAPE) g_text_state = TEXT_CANCELLED;
                    else if (e.key.keysym.sym == SDLK_BACKSPACE && !g_text.empty()) {
                        // drop one UTF-8 code point
                        size_t n = g_text.size() - 1;
                        while (n > 0 && ((unsigned char)g_text[n] & 0xC0) == 0x80) n--;
                        g_text.resize(n);
                    }
                    if (g_text_state != TEXT_ACTIVE) SDL_StopTextInput();
                }
                break;
            case SDL_CONTROLLERDEVICEADDED:
                if (!g_pad) g_pad = SDL_GameControllerOpen(e.cdevice.which);
                break;
            default: break;
        }
    }

    if (g_text_state != TEXT_ACTIVE) {
        raw.held = keyboard_buttons() | pad_buttons();
        raw.lx = pad_axis(SDL_CONTROLLER_AXIS_LEFTX, false);
        raw.ly = pad_axis(SDL_CONTROLLER_AXIS_LEFTY, true);
        raw.rx = pad_axis(SDL_CONTROLLER_AXIS_RIGHTX, false);
        raw.ry = pad_axis(SDL_CONTROLLER_AXIS_RIGHTY, true);
        raw.wheel = g_wheel;

        int mx = 0, my = 0;
        Uint32 mb = SDL_GetMouseState(&mx, &my);
        SDL_Renderer* r = SDL_GetRenderer(SDL_GetMouseFocus());
        float lx = (float)mx, ly = (float)my;
        if (r) SDL_RenderWindowToLogical(r, mx, my, &lx, &ly);
        if (SDL_GetMouseFocus()) {
            raw.pointer = true;
            raw.px = lx;
            raw.py = ly;
            if (mb & SDL_BUTTON(SDL_BUTTON_LEFT)) {
                raw.touch = true;
                raw.tx = lx;
                raw.ty = ly;
            }
        }
    }
    if (g_scripted) {
        raw.pointer = false;
        step_script(raw);
    }
}

const char* name() { return "Desktop"; }
bool last_input_was_pad() { return true; }
bool last_input_was_wiimote() { return util::env_or("COFFEEFLIX_WIIMOTE", "") == "1"; }
bool is_wiiu() { return false; }
bool is_android() { return false; }
bool is_phone() { return util::env_or("COFFEEFLIX_PHONE", "") == "1"; }
bool back_exits_app() { return false; }
std::string install_package(const std::string&) { return "Installing packages is for the Android app"; }
std::string install_result() { return ""; }
std::string open_developer_options() { return "Developer options are for the Android app"; }
std::string content_dir() { return g_content; }
std::string data_dir() { return g_data; }
std::string media_root() { return g_data + "/media"; }
std::string user_id() {
    const char* u = getenv("COFFEEFLIX_USER");
    return u ? u : "";
}

int volumes(Volume* out, int max) {
    int n = 0;
    std::string media = media_root();
    util::make_dirs(media);
    if (n < max) out[n++] = Volume{tr("CoffeeFlix folder"), media, 0xe2c7};
    const char* home = getenv("HOME");
    if (home && n < max) out[n++] = Volume{tr("Home"), home, 0xe88a};
    return n;
}

std::string system_language() {
    // "pt_BR.UTF-8" -> "pt", "zh_TW.UTF-8" -> "zh-tw"
    std::string l = util::lower(util::env_or("COFFEEFLIX_LANGUAGE", util::env_or("LANG", "en")));
    l = l.substr(0, l.find('.'));
    if (l == "zh_tw" || l == "zh_hk" || l == "zh-tw") return "zh-tw";
    return l.substr(0, l.find_first_of("_-"));
}

bool cjk_font(CjkFont which, FontFile& out) {
    // macOS's; COFFEEFLIX_CJK_FONT names one for everything elsewhere.
    static const char* PATHS[CJK_FONT_COUNT] = {
        "/System/Library/Fonts/\xE3\x83\x92\xE3\x83\xA9\xE3\x82\xAE\xE3\x83\x8E\xE8\xA7\x92\xE3\x82\xB4\xE3\x82\xB7\xE3\x83\x83\xE3\x82\xAF W3.ttc",
        "/System/Library/Fonts/Hiragino Sans GB.ttc",
        "/System/Library/Fonts/AppleSDGothicNeo.ttc",
    };
    if (which < 0 || which >= CJK_FONT_COUNT) return false;
    std::string path = util::env_or("COFFEEFLIX_CJK_FONT", PATHS[which]);
    if (!util::file_exists(path)) return false;
    out.path = path;
    return true;
}

bool network_lost() {  // tests: "lost" while the file COFFEEFLIX_OFFLINE_FILE names is there
    static const char* const file = getenv("COFFEEFLIX_OFFLINE_FILE");
    static double looked = -1;
    static std::atomic<bool> lost{false};
    if (!file) return false;
    if (const double now = util::now_seconds(); now - looked > 0.5) {
        looked = now;
        lost = util::file_exists(file);
    }
    return lost;
}
bool network_connected() { return !network_lost(); }
std::string ip_address() { return "127.0.0.1"; }
void tune_socket(int) {}
void attach_video_frames(AVCodecContext*) {}
void detach_video_frames(AVCodecContext*) {}
bool show_video_frame(SDL_Texture*, const AVFrame*) { return false; }
bool has_video_yuv_matrix() { return false; }
bool set_video_yuv_matrix(SDL_Texture*, const float*) { return false; }
void video_frame_cpu_read(const AVFrame*) {}
void rumble(float) {}
// Only to see the GamePad lab's screen on a desktop (COFFEEFLIX_PAD_LAB=1); nothing acts on it here.
bool has_pad_outputs() { return getenv("COFFEEFLIX_PAD_LAB") != nullptr; }
void set_pad_outputs(const PadOutputs&) {}
PadStatus pad_status() {
    PadStatus s;
    if (const char* b = getenv("COFFEEFLIX_PAD_BATTERY")) s.battery = atoi(b);  // for a look at the panel's gauge
    return s;
}
namespace {
SDL_Texture* g_pad_texture = nullptr;
}
void set_pad_texture(SDL_Texture* texture) { g_pad_texture = texture; }
void set_pad_keyboard(bool) {}
void draw_pad_preview(SDL_Renderer* renderer) {
    if (!g_pad_texture) return;
    if (const char* preview = getenv("COFFEEFLIX_PAD_PREVIEW"); preview && !strcmp(preview, "none")) return;
    if (getenv("COFFEEFLIX_PAD_FULL")) {  // the whole window is the GamePad's: to look at its layout at full size
        SDL_RenderCopy(renderer, g_pad_texture, nullptr, nullptr);
        return;
    }
    const SDL_Rect frame{1280 - 440, 720 - 258, 428, 246};  // 854x480's 16:9, with a border around it
    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
    SDL_RenderFillRect(renderer, &frame);
    const SDL_Rect inner{frame.x + 3, frame.y + 3, frame.w - 6, frame.h - 6};
    SDL_RenderCopy(renderer, g_pad_texture, nullptr, &inner);
}

void keep_awake(Awake level) {
    if (level == AWAKE_FULL) SDL_DisableScreenSaver();
    else SDL_EnableScreenSaver();
}

bool scripted() { return g_scripted; }
// Recording runs in real time, so animations match the (wall clock) video playback.
float fixed_dt() { return g_scripted && g_record.empty() ? 1.0f / 60.0f : 0.0f; }

const char* screenshot_request() { return g_shot.empty() ? nullptr : g_shot.c_str(); }

// Writes as many copies of the frame as the 60 fps timeline needs by now (none when the
// display refreshes faster, several after a slow frame).
void record_frame(SDL_Renderer* r) {
    if (g_record.empty()) return;
    int w = 0, h = 0;
    SDL_GetRendererOutputSize(r, &w, &h);
    if (!g_rec_video) {
        std::string cmd = util::fmt(
            "ffmpeg -y -loglevel error -f rawvideo -pix_fmt rgba -s %dx%d -r 60 -i - "
            "-c:v libx264 -preset ultrafast -crf 10 -pix_fmt yuv444p '%s.mkv'",
            w, h, g_record.c_str());
        g_rec_video = popen(cmd.c_str(), "w");
        if (!g_rec_video) {
            log_message(LOG_ERROR, "Platform", "Can't start ffmpeg for recording");
            g_record.clear();
            return;
        }
        g_rec_start = wall();
        g_rec_pixels.resize((size_t)w * h * 4);
        log_message(LOG_OK, "Platform", "Recording %dx%d to %s.mkv", w, h, g_record.c_str());
    }
    int64_t due = (int64_t)((wall() - g_rec_start) * 60) + 1;
    if (g_rec_frames >= due) return;
    if (SDL_RenderReadPixels(r, nullptr, SDL_PIXELFORMAT_RGBA32, g_rec_pixels.data(), w * 4) != 0) return;
    for (; g_rec_frames < due; g_rec_frames++) fwrite(g_rec_pixels.data(), 1, g_rec_pixels.size(), g_rec_video);
}

void save_screenshot(SDL_Renderer* r, const char* path) {
    int w = 0, h = 0;
    SDL_GetRendererOutputSize(r, &w, &h);
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_RGBA32);
    if (s && SDL_RenderReadPixels(r, nullptr, SDL_PIXELFORMAT_RGBA32, s->pixels, s->pitch) == 0) {
        IMG_SavePNG(s, path);
        log_message(LOG_OK, "Platform", "Saved screenshot %s", path);
    } else {
        log_message(LOG_ERROR, "Platform", "Screenshot failed: %s", SDL_GetError());
    }
    if (s) SDL_FreeSurface(s);
    g_shot.clear();
}

// --- text input ------------------------------------------------------------

void text_input_start(const TextInputOptions& opts) {
    g_text = opts.initial;
    g_text_state = TEXT_ACTIVE;
    if (!g_scripted) SDL_StartTextInput();
}

TextInputState text_input_state() { return g_text_state; }
const std::string& text_input_value() { return g_text; }
bool text_input_native() { return false; }

bool text_input_showing() { return g_text_state == TEXT_ACTIVE; }
void text_input_cancel() {
    if (g_text_state == TEXT_ACTIVE) SDL_StopTextInput();
    g_text_state = TEXT_IDLE;
}

void text_input_reset() { g_text_state = TEXT_IDLE; }

// --- threads ---------------------------------------------------------------

#ifdef __APPLE__
void* current_thread() { return (void*)(uintptr_t)pthread_mach_thread_np(pthread_self()); }

uint64_t thread_cpu_ns(void* thread) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info((thread_act_t)(uintptr_t)thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS)
        return 0;
    return (info.user_time.seconds + info.system_time.seconds) * 1000000000ull +
           (info.user_time.microseconds + info.system_time.microseconds) * 1000ull;
}

void set_thread_name(const char* name) { pthread_setname_np(name); }
#else
void* current_thread() {
    clockid_t id;
    if (pthread_getcpuclockid(pthread_self(), &id) != 0) return nullptr;
    return (void*)(intptr_t)id;
}

uint64_t thread_cpu_ns(void* thread) {
    timespec ts;
    if (!thread || clock_gettime((clockid_t)(intptr_t)thread, &ts) != 0) return 0;
    return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

void set_thread_name(const char* name) { pthread_setname_np(pthread_self(), name); }
#endif

// No GPU to describe on a desktop (every desktop platform, not only macOS: the Linux build needs these to link).
size_t describe_gpu(char*, size_t) { return 0; }
void allow_gpu_probe(bool) {}

std::string thread_clock_debug(void*) { return ""; }
size_t thread_where(void*, char* out, size_t capacity) {
    if (capacity < 2) return 0;
    out[0] = '-';  // a desktop doesn't tell; a line with nothing in it keeps the thread in the list
    out[1] = 0;
    return 1;
}
std::string clock_debug() { return ""; }
void lower_thread_priority() {}
void pin_to_core2() {}
void raise_thread_priority() {}

void set_lifecycle(const Lifecycle&) {}
void install_crash_reporter() {}
void main_phase(const char*) {}
std::string memory_summary() { return "unknown"; }
void terminate_now(int code) { std::_Exit(code); }
void cut_network() {}
void end_process(int code) {
    std::fflush(nullptr);
    std::_Exit(code);
}

}  // namespace platform
