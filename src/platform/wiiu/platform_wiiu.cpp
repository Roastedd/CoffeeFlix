#include "platform/platform.hpp"
#include "platform/usb_storage.hpp"

#include <unistd.h>
#include <whb/proc.h>
#include <proc_ui/procui.h>
#include <coreinit/dynload.h>
#include <coreinit/exit.h>
#include <coreinit/energysaver.h>
#include <coreinit/memory.h>
#include <coreinit/mutex.h>
#include <coreinit/core.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/userconfig.h>
#include <gx2/event.h>
#include <nn/ac.h>
#include <nn/act.h>
#include <nn/swkbd.h>
#include <nn/nets2/somemopt.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
extern "C" void __wut_socket_fini_devoptab(void);
extern "C" void socket_lib_finish(void);  // nsysnet's (its own header and the C library's sockets don't go together)
#include <vpad/input.h>
#include <padscore/kpad.h>
#include <padscore/wpad.h>
#include <sysapp/launch.h>

#include <SDL2/SDL_syswm.h>

#include <malloc.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "core/held_guard.hpp"
#include "core/http.hpp"
#include "core/pointer_filter.hpp"
#include "core/i18n.hpp"
#include "core/store.hpp"
#include "core/trail.hpp"
#include "core/util.hpp"
#include "crash_wiiu.hpp"
#include "logger/logger.hpp"
#include "platform/text_input.hpp"
#include "platform/wiiu/cond_wait_wiiu.hpp"

// Our FFmpeg's socket hook (tools/patches/ffmpeg/0002-tcp-socket-setup-hook.patch).
extern "C" void (*ff_tcp_socket_setup)(int fd);

namespace platform {

namespace {

bool g_ac_ok = false;
uint32_t g_ip = 0;
float g_rumble_left = 0;
Awake g_awake = AWAKE_NONE;  // what the app last asked for (main thread)
uint32_t g_dim_was_on = 0, g_apd_was_on = 0;
uint8_t g_rumble_pattern[15];

// The energy-saver calls are round trips to the system's power manager, which the frame making
// them would wait for. A thread of its own makes them; the main thread only says what it wants.
struct PowerRequests {
    std::mutex m;
    std::condition_variable cv;
    Awake wanted = AWAKE_NONE;
    bool quit = false;
    std::atomic<bool> finished{false};
    std::thread thread;
};
PowerRequests* g_power = nullptr;  // never destroyed: the thread may still be waiting on it as the process ends

TextInputState g_text_state = TEXT_IDLE;
std::string g_text;
bool g_collecting = false;
int g_main_priority = 16;

// Socket receive buffers come from a pool that is small by default, which holds each
// connection to about 64 KB per round trip (100-200 KB/s from YouTube). somemopt() donates
// memory to the pool; a socket draws from it once SO_RUSRBUF is set. NUSspli measured the
// same limit: github.com/V10lator/NUSspli/pull/491
constexpr uint32_t SOCKET_POOL_SIZE = 0x300000;  // the most somemopt() accepts
constexpr int SOCKET_RCVBUF = 256 * 1024;        // ~5 MB/s at 50 ms round trips
std::atomic<bool> g_pool_ready{false};
std::atomic<bool> g_pool_thread_done{true};  // false while the thread that lends the memory is inside the call
int g_pool_bytes = 0;

// The address the console was given. Asking for it is a call to the network core (IOS), which answers
// slowly while that core is busy with downloads: the status bar asked every frame, and a frame took
// 4 s while the speed test ran (the main thread had run 2 ms of it, waiting for the answer). So only a
// thread of its own asks, every two seconds, and everything else reads what it found.
std::atomic<uint32_t> g_ip_now{0};
std::atomic<bool> g_net_stop{false}, g_net_done{true};
// The app is out of the front (HOME) or closing: no thread of ours asks the system for anything (network settings, GPU) until it is back.
std::atomic<bool> g_away{false};
std::atomic<bool> g_gpu_probe_ok{true};

// The console does not join the network again by itself once the connection is lost: the app that asked for it has to ask again. Until it
// did, everything failed until the app was started anew. Lost: there was a connection, and for a few looks in a row there is none.
std::atomic<bool> g_net_lost{false};
std::atomic<bool> g_connect_done{false};  // the first connection was made, or given up
constexpr int LOST_LOOKS = 3;             // two seconds apart: a moment without an address is not a lost connection

bool ac_connected(bool& connected) {
    connected = false;
    return (bool)nn::ac::IsApplicationConnected(&connected);
}

// Whether asking for a connection is still under way. Never the blocking nn::ac::Connect(): without an access point it may not come back
// for a minute or more, and a call that is still inside the system's network service as the process ends is what a console stuck on its
// loading screen looks like.
bool ac_connecting() {
    nn::ac::Status status = nn::ac::STATUS_FAILED;
    return nn::ac::GetConnectStatus(&status) && status == nn::ac::STATUS_PROCESSING;
}

// Gives the connection back and waits until the system says that is done (it answers the request first and closes afterwards).
void ac_close(int wait_ms, bool closing) {
    if (!nn::ac::Close()) return;
    for (int waited = 0; waited < wait_ms && (closing || !g_net_stop); waited += 20) {
        nn::ac::Status status = nn::ac::STATUS_FAILED;
        if (!nn::ac::GetCloseStatus(&status) || status != nn::ac::STATUS_PROCESSING) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (closing) trail::step("network: the system was still closing the connection after %d ms", wait_ms);
}

void net_watch() {
    set_thread_name("network watch");
    bool had_connection = false;  // an address was seen in this run
    bool flag_works = false;      // "connected" was seen true with an address: only then does false mean something
    int down = 0, tries = 0;
    double next_try = 0, asked_at = 0;
    while (!g_net_stop) {
        if (!g_away && g_connect_done) {  // the network is the system's while the app is not in front
            uint32_t ip = 0;
            if (!nn::ac::GetAssignedAddress(&ip)) ip = 0;
            bool connected = false;
            const bool answered = ac_connected(connected);
            if (ip && answered && connected) flag_works = true;
            const bool up = ip != 0 && (!flag_works || !answered || connected);
            const double now = util::now_seconds();
            g_ip_now = up ? ip : 0;
            if (up) {
                if (g_net_lost || !had_connection)
                    log_message(LOG_OK, "Platform", "%s: IP %u.%u.%u.%u", had_connection ? "Connected to the network again" : "Connected to the network",
                                ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
                if (g_net_lost) trail::step("network: connected again");
                had_connection = true;
                g_net_lost = false;
                down = tries = 0;
                next_try = asked_at = 0;
            } else if (++down >= LOST_LOOKS) {
                if (had_connection && !g_net_lost) {
                    log_message(LOG_WARNING, "Platform", "The network connection is lost (address %08x, connected %d)", (unsigned)ip, (int)connected);
                    trail::step("network: connection lost");
                    g_net_lost = true;
                }
                if (asked_at > 0) {  // asked for: how that went
                    if (!ac_connecting() || now - asked_at > 40) {
                        nn::ac::ErrorCode why = 0;
                        nn::ac::GetLastErrorCode(&why);
                        if (tries <= 5) log_message(LOG_WARNING, "Platform", "No connection to the network yet (try %d, error %u)", tries, (unsigned)why);
                        ac_close(3000, false);
                        asked_at = 0;
                        next_try = util::now_seconds() + (tries < 4 ? 5 : tries < 12 ? 20 : 60);
                    }
                } else if (now >= next_try && !g_net_stop && !g_away) {
                    tries++;
                    if (nn::ac::ConnectAsync()) asked_at = now;
                    else next_try = now + 10;
                }
            }
        }
        for (int i = 0; i < 20 && !g_net_stop; i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    g_net_done = true;
}

void donate_socket_pool() {
    void* pool = memalign(0x40, SOCKET_POOL_SIZE);  // the network stack keeps it until we quit
    if (!pool) return;
    // Memory already given to the pool means somebody else (a plugin that opens sockets at start-up) claimed it
    // first: the stack keeps the first donation, so our sockets would draw from theirs.
    const int before = somemopt(SOMEMOPT_REQUEST_GET_BYTES_USED, nullptr, 0, SOMEMOPT_FLAGS_NONE);
    if (before > 0) log_message(LOG_WARNING, "Platform", "The socket memory pool was already set up before ours: %d KB", before / 1024);
    // SOMEMOPT_REQUEST_INIT only returns when the stack shuts down: it gets its own thread.
    g_pool_thread_done = false;
    std::thread([pool] {
        const int answer = somemopt(SOMEMOPT_REQUEST_INIT, pool, SOCKET_POOL_SIZE, SOMEMOPT_FLAGS_BIG_BUFFERS);
        // Returning at once, with an error, means the donation was refused; returning later is the stack shutting down. Nothing is said
        // then: the app is at its very end, and a line for the log would be written to a card that is being let go of.
        if (answer != 0 && !g_net_stop) log_message(LOG_WARNING, "Platform", "The socket memory pool donation ended with %d", answer);
        g_pool_thread_done = true;
    }).detach();
    // Sockets opened before the donation lands get small buffers, so wait for it (up to a
    // second: INIT returns early if it was refused).
    for (int i = 0; i < 100 && !g_pool_thread_done; i++) {
        int used = somemopt(SOMEMOPT_REQUEST_GET_BYTES_USED, nullptr, 0, SOMEMOPT_FLAGS_NONE);
        if (used > 0) {
            g_pool_bytes = used;
            g_pool_ready = true;
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    log_message(LOG_WARNING, "Platform", "Socket memory pool not available");
}

// Puts the console's dimming and auto power-down from one level of keep_awake() to another, only
// changing what its own settings had turned on.
void set_energy_saver(Awake from, Awake to) {
    const bool dim_off = to == AWAKE_FULL, was_dim_off = from == AWAKE_FULL;
    const bool apd_off = to != AWAKE_NONE, was_apd_off = from != AWAKE_NONE;
    const OSTime start = OSGetSystemTime();
    IMError err = 0;
    if (dim_off != was_dim_off && g_dim_was_on) {
        const IMError e = dim_off ? IMDisableDim() : IMEnableDim();
        if (e) err = e;
    }
    if (apd_off != was_apd_off && g_apd_was_on) {
        const IMError e = apd_off ? IMDisableAPD() : IMEnableAPD();
        if (e) err = e;
    }
    const int ms = (int)OSTicksToMilliseconds(OSGetSystemTime() - start);
    if (err) log_message(LOG_WARNING, "Platform", "The energy saver settings were refused (%d)", (int)err);
    if (ms >= 30) log_message(LOG_WARNING, "Platform", "The system took %d ms to change the energy saver settings", ms);
}

void power_thread() {
    set_thread_name("power settings");
    lower_thread_priority();
    PowerRequests& p = *g_power;
    Awake applied = AWAKE_NONE;
    std::unique_lock<std::mutex> lock(p.m);
    for (;;) {
        p.cv.wait(lock, [&] { return p.quit || p.wanted != applied; });
        const bool last = p.quit;  // the settings come back to the console's own before the app ends
        const Awake to = last ? AWAKE_NONE : p.wanted;
        lock.unlock();
        if (to != applied) set_energy_saver(applied, to);
        applied = to;
        if (last) {
            p.finished = true;
            return;
        }
        lock.lock();
    }
}

// The system keyboard slides away for a moment after it is closed, and one asked for meanwhile never comes: the app then waited for
// it behind the dimmed screen for good (adding a radio station asks for the name, then at once for the address; GitHub #121). So a
// keyboard waits here until the one before has gone, is asked for again if it isn't there after a second and a half, and is given up
// (as if cancelled) after three tries.
TextInputOptions g_keyboard_options;
bool g_keyboard_due = false;
int g_keyboard_tries = 0;
double g_keyboard_asked = 0;
double g_keyboard_closed = 0;          // when the app was done with it
held_guard::EmptyLine g_keyboard_line;  // B on an empty line closes it

// Asked of the window it was opened over: without one SDL answers "no" whatever is on the screen, and the keyboard was then taken for one
// that never came, closed and asked for again every second and a half, and given up after three tries.
SDL_Window* g_keyboard_window = nullptr;
bool keyboard_shown() { return g_keyboard_window && SDL_IsScreenKeyboardShown(g_keyboard_window); }
bool g_keyboard_seen = false;  // this one has been up

void keyboard_over(const char* how) {
    log_message(LOG_OK, "Platform", "Keyboard closed: %s", how);
    g_keyboard_closed = util::now_seconds();
}

void show_keyboard() {
    const bool shown = keyboard_shown();
    const double now = util::now_seconds();
    if (g_text_state != TEXT_ACTIVE) {
        g_keyboard_due = false;
        // It fades out in a fraction of a second. One that is still there was asked to go while it was coming up, and would lie over the
        // GamePad's picture for good: nothing gives it the controllers any more.
        if (shown && now - g_keyboard_closed > 1.0) {
            log_message(LOG_WARNING, "Platform", "The system keyboard is still there: closing it again");
            g_keyboard_closed = now;
            SDL_StopTextInput();
        }
        return;
    }
    if (g_keyboard_due) {
        if (shown && now - g_keyboard_asked < 3.0) return;  // the one before, on its way out
        g_keyboard_due = false;
        g_keyboard_asked = now;
        g_keyboard_tries++;
        const TextInputOptions& opts = g_keyboard_options;  // set each time: SDL forgets them once it has asked
        SDL_WiiUSetSWKBDInitialText(opts.initial.c_str());
        SDL_WiiUSetSWKBDHintText(opts.hint.c_str());
        SDL_WiiUSetSWKBDOKLabel(opts.ok_label.c_str());
        SDL_WiiUSetSWKBDKeyboardMode(SDL_WIIU_SWKBD_KEYBOARD_MODE_FULL);
        SDL_WiiUSetSWKBDPasswordMode(opts.password ? SDL_WIIU_SWKBD_PASSWORD_MODE_FADE : SDL_WIIU_SWKBD_PASSWORD_MODE_SHOW);
        SDL_WiiUSetSWKBDShowWordSuggestions(opts.password || opts.url ? SDL_FALSE : SDL_TRUE);
        SDL_WiiUSetSWKBDHighlightInitialText(SDL_TRUE);
        const double asked = now;
        SDL_StartTextInput();
        g_keyboard_asked = util::now_seconds();  // the first one is made here, which takes a while: that doesn't count as not coming
        if (g_keyboard_asked - asked > 0.3)
            log_message(LOG_OK, "Platform", "Making the keyboard took %d ms", (int)((g_keyboard_asked - asked) * 1000));
        return;
    }
    if (shown || g_collecting) {
        if (!g_keyboard_seen) log_message(LOG_OK, "Platform", "Keyboard up after %d ms", (int)((now - g_keyboard_asked) * 1000));
        g_keyboard_seen = true;
        g_keyboard_asked = now;
        return;
    }
    if (now - g_keyboard_asked < 1.5) return;
    if (g_keyboard_tries >= 3) {
        log_message(LOG_WARNING, "Platform", "The system keyboard did not come up: giving up");
        g_text_state = TEXT_CANCELLED;
        keyboard_over("it never came up");
        SDL_StopTextInput();
        return;
    }
    log_message(LOG_WARNING, "Platform", "The system keyboard is not there: asking for it again (%d)", g_keyboard_tries);
    SDL_StopTextInput();
    g_keyboard_due = true;
    g_keyboard_asked = now;
}

void pump_sdl_events() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_TEXTINPUT && g_collecting) {
            g_text += e.text.text;
        } else if (e.type == SDL_SYSWMEVENT && e.syswm.msg && e.syswm.msg->subsystem == SDL_SYSWM_WIIU) {
            switch (e.syswm.msg->msg.wiiu.event) {
                case SDL_WIIU_SYSWM_SWKBD_OK_START_EVENT:
                    g_text.clear();
                    g_collecting = true;
                    break;
                case SDL_WIIU_SYSWM_SWKBD_OK_FINISH_EVENT:
                    g_collecting = false;
                    if (g_text_state == TEXT_ACTIVE) g_text_state = TEXT_DONE;
                    keyboard_over("OK");
                    SDL_StopTextInput();
                    break;
                case SDL_WIIU_SYSWM_SWKBD_CANCEL_EVENT:
                    g_collecting = false;
                    if (g_text_state == TEXT_ACTIVE) g_text_state = TEXT_CANCELLED;
                    keyboard_over("Cancel");
                    SDL_StopTextInput();
                    break;
                default: break;
            }
        }
    }
}

float axis(float v) { return std::fabs(v) < 0.12f ? 0.0f : std::clamp(v, -1.0f, 1.0f); }

uint32_t map_vpad(uint32_t h) {
    uint32_t o = 0;
    if (h & VPAD_BUTTON_A) o |= bit(BTN_A);
    if (h & VPAD_BUTTON_B) o |= bit(BTN_B);
    if (h & VPAD_BUTTON_X) o |= bit(BTN_X);
    if (h & VPAD_BUTTON_Y) o |= bit(BTN_Y);
    if (h & VPAD_BUTTON_PLUS) o |= bit(BTN_PLUS);
    if (h & VPAD_BUTTON_MINUS) o |= bit(BTN_MINUS);
    if (h & VPAD_BUTTON_UP) o |= bit(BTN_UP);
    if (h & VPAD_BUTTON_DOWN) o |= bit(BTN_DOWN);
    if (h & VPAD_BUTTON_LEFT) o |= bit(BTN_LEFT);
    if (h & VPAD_BUTTON_RIGHT) o |= bit(BTN_RIGHT);
    if (h & VPAD_BUTTON_L) o |= bit(BTN_L);
    if (h & VPAD_BUTTON_R) o |= bit(BTN_R);
    if (h & VPAD_BUTTON_ZL) o |= bit(BTN_ZL);
    if (h & VPAD_BUTTON_ZR) o |= bit(BTN_ZR);
    if (h & VPAD_BUTTON_STICK_L) o |= bit(BTN_STICK_L);
    if (h & VPAD_BUTTON_STICK_R) o |= bit(BTN_STICK_R);
    return o;
}

// Pro Controller and Classic Controller share the same bit layout.
uint32_t map_classic(uint32_t h) {
    uint32_t o = 0;
    if (h & WPAD_CLASSIC_BUTTON_A) o |= bit(BTN_A);
    if (h & WPAD_CLASSIC_BUTTON_B) o |= bit(BTN_B);
    if (h & WPAD_CLASSIC_BUTTON_X) o |= bit(BTN_X);
    if (h & WPAD_CLASSIC_BUTTON_Y) o |= bit(BTN_Y);
    if (h & WPAD_CLASSIC_BUTTON_PLUS) o |= bit(BTN_PLUS);
    if (h & WPAD_CLASSIC_BUTTON_MINUS) o |= bit(BTN_MINUS);
    if (h & WPAD_CLASSIC_BUTTON_UP) o |= bit(BTN_UP);
    if (h & WPAD_CLASSIC_BUTTON_DOWN) o |= bit(BTN_DOWN);
    if (h & WPAD_CLASSIC_BUTTON_LEFT) o |= bit(BTN_LEFT);
    if (h & WPAD_CLASSIC_BUTTON_RIGHT) o |= bit(BTN_RIGHT);
    if (h & WPAD_CLASSIC_BUTTON_L) o |= bit(BTN_L);
    if (h & WPAD_CLASSIC_BUTTON_R) o |= bit(BTN_R);
    if (h & WPAD_CLASSIC_BUTTON_ZL) o |= bit(BTN_ZL);
    if (h & WPAD_CLASSIC_BUTTON_ZR) o |= bit(BTN_ZR);
    return o;
}

uint32_t map_pro(uint32_t h) {
    uint32_t o = map_classic(h);
    if (h & WPAD_PRO_BUTTON_STICK_L) o |= bit(BTN_STICK_L);
    if (h & WPAD_PRO_BUTTON_STICK_R) o |= bit(BTN_STICK_R);
    return o;
}

// Wii Remote held upright, pointed at the TV.
uint32_t map_wiimote(uint32_t h) {
    uint32_t o = 0;
    if (h & WPAD_BUTTON_A) o |= bit(BTN_A);
    if (h & WPAD_BUTTON_B) o |= bit(BTN_B);
    if (h & WPAD_BUTTON_1) o |= bit(BTN_Y);
    if (h & WPAD_BUTTON_2) o |= bit(BTN_X);
    if (h & WPAD_BUTTON_PLUS) o |= bit(BTN_PLUS);
    if (h & WPAD_BUTTON_MINUS) o |= bit(BTN_MINUS);
    if (h & WPAD_BUTTON_UP) o |= bit(BTN_UP);
    if (h & WPAD_BUTTON_DOWN) o |= bit(BTN_DOWN);
    if (h & WPAD_BUTTON_LEFT) o |= bit(BTN_LEFT);
    if (h & WPAD_BUTTON_RIGHT) o |= bit(BTN_RIGHT);
    if (h & WPAD_BUTTON_Z) o |= bit(BTN_ZR);
    if (h & WPAD_BUTTON_C) o |= bit(BTN_ZL);
    return o;
}

}  // namespace

namespace {

// The GamePad's display, which the app can turn off (set_pad_outputs). It is back on whenever the
// system might show something on it (HOME, closing) and at quitting: a GamePad left dark outside
// the app would be a bug that outlasts it.
PadOutputs g_pad_wanted;
PadScreen g_pad_screen = PAD_SCREEN_ON;  // what the display was last put to
bool g_pad_background = false;           // HOME: the system has the GamePad
int g_pad_lcd_set = 0;
int g_pad_read_error = 0;

void pad_screen_to(PadScreen screen, const char* why) {
    if (screen == g_pad_screen) return;
    static const VPADLcdMode MODES[] = {VPAD_LCD_ON, VPAD_LCD_STANDBY, VPAD_LCD_OFF};
    static const char* const NAMES[] = {"on", "standby", "off"};
    const double t = util::now_seconds();
    g_pad_lcd_set = VPADSetLcdMode(VPAD_CHAN_0, MODES[screen]);
    VPADLcdMode now = VPAD_LCD_ON;
    const int got = VPADGetLcdMode(VPAD_CHAN_0, &now);
    log_message(g_pad_lcd_set == 0 ? LOG_OK : LOG_WARNING, "Pad", "GamePad screen %s (%s): VPADSetLcdMode answered %d, reads back %d (%d), %.0f ms",
                NAMES[screen], why, g_pad_lcd_set, (int)now, got, (util::now_seconds() - t) * 1000);
    g_pad_screen = screen;
}

// The display as the system expects it.
void pad_screen_for_system(const char* why) {
    if (g_pad_wanted.leave_dark_on_exit && g_pad_screen != PAD_SCREEN_ON) {
        log_message(LOG_WARNING, "Pad", "GamePad display left as it is (%s): the lab's test", why);
        return;
    }
    pad_screen_to(PAD_SCREEN_ON, why);
}

Lifecycle g_lifecycle;

// ProcUI calls these from inside ProcUIProcessMessages (WHBProcIsRunning) on the main thread. SDL
// registers its own for the same moments, at priority 100, to let go of the graphics memory it holds
// in front. The higher priorities run first (the logs show 1000, then ours, then 1): ours is above
// SDL's, so what uses that memory, a video's decoder and texture, is let go of before SDL frees it.
// The callback itself still must not touch SDL.
constexpr uint32_t RELEASE_BEFORE_SDL = 2000;
uint32_t proc_release(void*) {
    g_gpu_probe_ok = false;  // before anything else: the black box's thread must not ask the GPU from here on
    g_away = true;
    trail::step("HOME: release callback");
    crash::background(true);
    crash::phase("HOME: in our release callback");
    log_message(LOG_OK, "Platform", "HOME pressed: giving up the foreground");
    g_pad_background = true;
    pad_screen_for_system("HOME");
    if (g_lifecycle.leaving_foreground) g_lifecycle.leaving_foreground();
    log_message(LOG_OK, "Platform", "HOME: our release callback is done");
    trail::step("HOME: our release callback done");
    crash::phase("HOME: after our release callback, in the others' or the system's");
    return 0;
}

// Not ours to do anything: two more release callbacks, one at each end of the priorities, so the
// log shows in which order ProcUI runs them, SDL's (priority 100, which frees the graphics memory
// in front) among them.
uint32_t proc_release_probe_high(void*) {
    log_message(LOG_OK, "Platform", "HOME: release callbacks, priority 1000");
    return 0;
}

uint32_t proc_release_probe_above_sdl(void*) {
    log_message(LOG_OK, "Platform", "HOME: release callbacks, priority 101 (just above SDL's)");
    return 0;
}

uint32_t proc_release_probe_below_sdl(void*) {
    log_message(LOG_OK, "Platform", "HOME: release callbacks, priority 99 (just below SDL's)");
    return 0;
}

uint32_t proc_release_probe_low(void*) {
    log_message(LOG_OK, "Platform", "HOME: release callbacks, priority 1");
    return 0;
}

uint32_t proc_acquire(void*) {
    trail::step("back in the foreground");
    g_away = false;
    g_gpu_probe_ok = true;
    crash::background(false);
    http::set_paused(false);  // never left stopped if the system's "network may be used" did not come
    log_message(LOG_OK, "Platform", "Back in the foreground");
    g_pad_background = false;
    pad_screen_to(g_pad_wanted.screen, "back from HOME");
    if (g_lifecycle.returned) g_lifecycle.returned();
    return 0;
}

uint32_t proc_exit(void*) {
    g_gpu_probe_ok = false;
    g_away = true;
    trail::step("the system asks the app to close");
    log_message(LOG_OK, "Platform", "The system asks the app to close");
    pad_screen_for_system("closing");
    g_pad_wanted = PadOutputs();
    if (g_lifecycle.exiting) g_lifecycle.exiting();
    return 0;
}

// The system stops and allows networking for apps in the background and on the way to sleep ("the application
// must stop using networking", wut's procui.h). A developer option, off at first, does as asked: transfers in
// progress end and new ones fail at once until the system allows it again or the app is back in front, to see
// whether a downloader still running as the console goes to sleep or to the HOME menu is what wedges it.
bool honour_net_stop() { return store::get_bool("dev_honour_net_stop", false); }

uint32_t proc_net_stop(void*) {
    const bool honour = honour_net_stop();
    log_message(LOG_OK, "Platform", "The system asks the app to stop using the network%s", honour ? ": stopping" : " (not acted on)");
    if (honour) {
        http::set_paused(true);
        http::cancel_running();
    }
    return 0;
}

uint32_t proc_net_start(void*) {
    log_message(LOG_OK, "Platform", "The network may be used again");
    http::set_paused(false);
    return 0;
}

void register_lifecycle_callbacks() {
    ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, proc_release, nullptr, RELEASE_BEFORE_SDL);
    ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, proc_release_probe_high, nullptr, 1000);
    ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, proc_release_probe_above_sdl, nullptr, 101);
    ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, proc_release_probe_below_sdl, nullptr, 99);
    ProcUIRegisterCallback(PROCUI_CALLBACK_RELEASE, proc_release_probe_low, nullptr, 1);
    ProcUIRegisterCallback(PROCUI_CALLBACK_ACQUIRE, proc_acquire, nullptr, 50);
    ProcUIRegisterCallback(PROCUI_CALLBACK_EXIT, proc_exit, nullptr, 50);
    ProcUIRegisterCallback(PROCUI_CALLBACK_NET_IO_STOP, proc_net_stop, nullptr, 50);
    ProcUIRegisterCallback(PROCUI_CALLBACK_NET_IO_START, proc_net_start, nullptr, 50);
}

}  // namespace

// Connecting to the network, and the memory for its sockets, from a thread of their own: the connection is up or has failed after a
// moment, which with a router that is off, a wrong password or a slow wake-up can take half a minute or more, and the app sat in the
// Wii U Menu's loading screen the whole time (before ProcUI, so even HOME did nothing). The app starts when it is done or after a few
// seconds, and goes on without the network if it isn't; net_watch() goes on trying.
nn::ac::ConfigIdNum g_config_id;

void connect_thread() {
    set_thread_name("network connect");
    trail::step("network: connecting");
    const bool asked = (bool)nn::ac::ConnectAsync(g_config_id);
    uint32_t ip = 0;
    for (int waited = 0; waited < 40000 && !g_net_stop; waited += 50) {
        if (!nn::ac::GetAssignedAddress(&ip)) ip = 0;
        bool connected = false;
        if (ip && (!ac_connected(connected) || connected)) break;
        if (waited >= 1000 && !ac_connecting()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    g_ac_ok = ip != 0;
    trail::step("network: %s%s", g_ac_ok ? "connected" : "not connected", asked ? "" : " (the request was refused)");
    if (!g_net_stop) donate_socket_pool();
    trail::step("network: socket memory done");
    g_connect_done = true;
}

constexpr int CONNECT_WAIT_MS = 4000;

void detect_emulator();  // below, with Aroma's loader

bool init() {
    trail::step("platform: start");
    g_main_priority = OSGetThreadPriority(OSGetCurrentThread());
    log_message(LOG_OK, "Platform", "Main thread: priority %d on core %u", g_main_priority, OSGetCoreId());
    check_timed_waits();
    // The system's process loop first: HOME works from the first moment, whatever the rest waits for.
    WHBProcInit();
    register_lifecycle_callbacks();
    trail::step("process loop started");
    detect_emulator();
    nn::ac::Initialize();
    nn::ac::GetStartupId(&g_config_id);
    ff_tcp_socket_setup = tune_socket;  // FFmpeg's own connections (Twitch, radio) too
    std::thread(connect_thread).detach();
    for (int i = 0; i < CONNECT_WAIT_MS / 10 && !g_connect_done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!g_connect_done) {
        log_message(LOG_WARNING, "Platform", "The network did not answer in %d s: starting without it, it goes on trying", CONNECT_WAIT_MS / 1000);
        trail::step("network: still connecting, starting without it");
    }
    // Newer wut marks this deprecated ("no need to call"); it is kept for the older system software and wut the app is built with.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    VPADInit();
#pragma GCC diagnostic pop
    // Whatever an earlier run (or a crash) left the display at is put right: the system doesn't
    // say whether it does. What it was goes in the log.
    {
        VPADLcdMode mode = VPAD_LCD_ON;
        const int got = VPADGetLcdMode(VPAD_CHAN_0, &mode);
        log_message(LOG_OK, "Pad", "GamePad display mode at start: %d (VPADGetLcdMode answered %d; on 255, standby 0, off 1)", (int)mode, got);
        if (got == 0 && mode != VPAD_LCD_ON) {
            const int set = VPADSetLcdMode(VPAD_CHAN_0, VPAD_LCD_ON);
            log_message(set == 0 ? LOG_OK : LOG_WARNING, "Pad", "GamePad display put back on: VPADSetLcdMode answered %d", set);
        }
    }
    KPADInit();
    WPADEnableURCC(true);  // Pro Controller support
    VPADSetButtonProcMode(VPAD_CHAN_0, VPAD_BUTTON_PROC_MODE_TIGHT);  // every press is kept until it is read: see poll()
    for (int ch = 0; ch < 4; ch++) KPADSetButtonProcMode((KPADChan)ch, KPAD_BUTTON_PROC_MODE_TIGHT);
    if (g_connect_done && nn::ac::GetAssignedAddress(&g_ip)) {
        log_message(LOG_OK, "Platform", "IP %u.%u.%u.%u", g_ip >> 24, (g_ip >> 16) & 255, (g_ip >> 8) & 255, g_ip & 255);
    } else {
        log_message(LOG_WARNING, "Platform", "No network address");
    }
    g_ip_now = g_ip;
    g_net_done = false;
    std::thread(net_watch).detach();
    for (auto& b : g_rumble_pattern) b = 0xFF;
    IMIsDimEnabled(&g_dim_was_on);
    IMIsAPDEnabled(&g_apd_was_on);
    volumes(nullptr, 0);  // looks at the card once, now that nothing else is using it
    trail::step("platform ready");
    return true;
}

void post_video_init(SDL_Window* window, SDL_Renderer*) {
    g_keyboard_window = window;
    SDL_EventState(SDL_SYSWMEVENT, SDL_ENABLE);
    SDL_StopTextInput();
    log_timed_waits();
}

// Everything this app has in the console's network service is ended here, in order, before the process ends, and nothing is waited for
// without a limit. The C library's own end of the app (__fini_wut_socket) asks for the connection to be closed and goes on at once: a
// connection that was lost, or was being made again, was then still being worked on while the process ended.
//   1. the address watcher and the first connection: told to stop, they make no new request;
//   2. the socket library: every call that is still in it comes back, and with it the thread that lends the sockets their memory;
//   3. the connection itself: given back, and waited for until the system says it is closed.
void close_network() {
    static std::atomic<bool> asked{false};
    if (asked.exchange(true)) return;
    const double began = util::now_seconds();
    const auto wait = [](const std::atomic<bool>& done, int ms) {
        for (int i = 0; i < ms / 10 && !done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return done.load();
    };
    g_net_stop = true;
    wait(g_net_done, 500);
    wait(g_connect_done, 500);
    trail::step("network: closing the sockets");
    cut_network();
    if (!wait(g_pool_thread_done, 500)) trail::step("network: the socket memory is still in use");
    // A thread that is still inside the network service (it did not answer it) would be cut off by Finalize, and the main thread would
    // only join it in there.
    if (!g_connect_done || !g_net_done) {
        trail::step("network: the connection is left as it is, the system's network service does not answer");
        return;
    }
    trail::step("network: closing the connection");
    static std::atomic<bool> closed{false};
    std::thread([] {
        set_thread_name("network close");
        bool connected = false;
        const bool answered = ac_connected(connected);
        if (!answered || connected || ac_connecting()) ac_close(2000, true);
        nn::ac::Finalize();  // ours, and the one the C library made at the start
        nn::ac::Finalize();
        closed = true;
    }).detach();
    const bool done = wait(closed, 3000);
    trail::step(done ? "network: closed (%.0f ms)" : "network: the connection did not close in time (%.0f ms)", (util::now_seconds() - began) * 1000);
}

void shutdown() {
    trail::step("platform: shutting down");
    if (g_power && g_power->thread.joinable()) {  // waits for the console's own settings to be back
        {
            std::lock_guard<std::mutex> lock(g_power->m);
            g_power->quit = true;
        }
        g_power->cv.notify_one();
        // Not for ever: a call to the power manager that does not come back would hold the whole closing.
        for (int i = 0; i < 300 && !g_power->finished; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (g_power->finished) {
            g_power->thread.join();
        } else {
            log_message(LOG_WARNING, "Platform", "The power manager did not answer in 3 s: closing without waiting for it");
            g_power->thread.detach();
        }
    }
    trail::step("platform: power settings done");
    VPADStopMotor(VPAD_CHAN_0);
    pad_screen_for_system("quitting");
    g_pad_wanted = PadOutputs();
    KPADShutdown();
    WHBProcShutdown();
    close_network();
    trail::step("platform: done");
}

bool running() {
    crash::phase("in the system's process loop (HOME, closing)");
    const bool going = WHBProcIsRunning();
    crash::frame();
    crash::phase("running a frame");
    return going;
}
void exit_to_menu() {
    // Only asks. The system answers with the same callbacks as for HOME (release, then exit), which give the USB drives back and
    // close the player where it is safe, and then the app closes by itself and installs a downloaded update on the way out.
    // This used to close the USB drives first, here, in the middle of a frame, with a 10 s watchdog armed: on the console that
    // took the whole 10 s ("Install and close" froze, then the watchdog ended the app before the update was in place, three
    // times in a row on 2026-11-16), so nothing is done here but the request, and how long it takes is logged.
    // From a thread of its own: SYSLaunchMenu() does not return until the app has given up the foreground, which only the main
    // loop can do (it answers the system's release message from inside its frame loop). Called from the frame, as this was on
    // 2026-11-16, it waited for the main loop and the main loop waited for it: the screen froze for good (28 s and counting in
    // the log, no "took the request" line) and the update never went in.
    static std::atomic<bool> asked{false};
    if (asked.exchange(true)) return;
    log_message(LOG_OK, "Platform", "Asking the system for the Wii U Menu");
    std::thread([] {
        set_thread_name("launch menu");
        const double began = util::now_seconds();
        SYSLaunchMenu();
        log_message(LOG_OK, "Platform", "The system took the request in %.0f ms", (util::now_seconds() - began) * 1000);
    }).detach();
}

void set_lifecycle(const Lifecycle& handlers) { g_lifecycle = handlers; }
void install_crash_reporter() { crash::install(); }
void main_phase(const char* stage) { crash::phase(stage); }

std::string memory_summary() {
    const struct mallinfo m = mallinfo();
    return util::fmt("%u KB in use of %u KB taken from the system, %u KB free in it", (unsigned)m.uordblks / 1024, (unsigned)m.arena / 1024,
                     (unsigned)m.fordblks / 1024);
}
void cut_network() {
    static std::atomic<bool> asked{false}, done{false};
    if (asked.exchange(true)) return;
    // Closing the socket library's own handle ends every call that waits in it, in all threads: the log of GitHub #80 shows stuck
    // transfers and the socket memory thread come back the moment it goes. The runtime does the same as the process ends, but by then
    // nobody waits for those threads any more. From a thread of its own, should this one not come back either.
    std::thread([] {
        set_thread_name("network cut");
        socket_lib_finish();
        done = true;
    }).detach();
    for (int i = 0; i < 50 && !done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    trail::step("network cut%s", done ? "" : ": no answer yet");
}
void end_process(int code) {
    std::fflush(nullptr);
    _exit(code);  // what exit() ends with (the runtime gives its things back), without the destructors it runs first
}
void terminate_now(int code) {
    _Exit(code);
    for (;;) OSSleepTicks(OSMillisecondsToTicks(1000));  // _Exit doesn't return; this tells the compiler too
}

namespace {

// Aroma's RPX loader, which started us from the .wuhb: which file that was, and letting go of
// it so the updater can replace it. Its exports as librpxloader (wiiu-env) reaches them: the
// path needs its API version 2, unmounting version 1. Functions return 0 on success.
struct RpxLoader {
    uint32_t version = 0;
    int (*get_path)(char* out, uint32_t size) = nullptr;
    int (*unmount)() = nullptr;
};

const RpxLoader& rpx_loader() {
    static RpxLoader l;
    static bool tried = false;
    if (tried) return l;
    tried = true;
    // Only from a bundle: the Tiramisu build runs from the Homebrew Launcher, without it.
    if (content_dir() != "/vol/content") return l;
    OSDynLoad_Module m = nullptr;
    int (*get_version)(uint32_t*) = nullptr;
    if (OSDynLoad_Acquire("homebrew_rpx_loader", &m) != OS_DYNLOAD_OK ||
        OSDynLoad_FindExport(m, OS_DYNLOAD_EXPORT_FUNC, "RL_GetVersion", (void**)&get_version) != OS_DYNLOAD_OK ||
        get_version(&l.version) != 0) {
        log_message(LOG_WARNING, "Platform", "Aroma's RPX loader isn't answering");
        return l;
    }
    if (l.version >= 2)
        OSDynLoad_FindExport(m, OS_DYNLOAD_EXPORT_FUNC, "RL_GetPathOfRunningExecutable", (void**)&l.get_path);
    if (l.version >= 1)
        OSDynLoad_FindExport(m, OS_DYNLOAD_EXPORT_FUNC, "RL_UnmountCurrentRunningBundle", (void**)&l.unmount);
    return l;
}

}  // namespace

// An emulator (Cemu) has no USB drives, and crashes on the request that reads one: not tried there (COFFEEFLIX_USB=1 in dev-env.txt
// forces it). It is taken for one when a .wuhb bundle runs with no Aroma loader behind it.
void detect_emulator() {
    if (content_dir() == "/vol/content" && rpx_loader().version == 0 && !getenv("COFFEEFLIX_USB")) {
        usbstorage::raw_disabled() = true;
        log_message(LOG_WARNING, "USB", "No Aroma loader behind this bundle (an emulator?): raw USB devices are not tried");
    }
}

std::string app_bundle() {
    const RpxLoader& l = rpx_loader();
    char buf[256] = {};
    if (!l.get_path || l.get_path(buf, sizeof(buf) - 1) != 0) return "";
    // Relative to the SD card's root.
    std::string p = buf;
    if (util::starts_with(p, "fs:")) p.erase(0, 3);
    while (util::starts_with(p, "/")) p.erase(0, 1);
    if (!util::starts_with(p, "vol/external01/")) p = "vol/external01/" + p;
    p = "/" + p;
    if (util::file_extension(p) != "wuhb" || !util::file_exists(p)) {
        log_message(LOG_WARNING, "Platform", "Started from %s, which can't be updated in place", buf);
        return "";
    }
    return p;
}

bool release_app_bundle() {
    const RpxLoader& l = rpx_loader();
    if (!l.unmount) return false;
    int rc = l.unmount();
    if (rc != 0) log_message(LOG_ERROR, "Platform", "Aroma didn't let go of the bundle (%d)", rc);
    return rc == 0;
}

// The last reading of each controller. A read can find no new sample since the one before (the
// controllers report on their own clock, not the screen's); then the last one still holds.
// Treating it as nothing held would let go of every button and the touch for a frame, and the
// next frame would press them again: a second A press, or a second tap.
VPADStatus g_vpad{};
bool g_vpad_ok = false;
KPADStatus g_kpad[4]{};
bool g_kpad_ok[4] = {};
pointer_filter::State g_pointer_filter[4];  // each controller's steadied pointer

// Set by poll(): whose hand was last on a button or a stick, the GamePad's or another controller's.
bool g_last_input_pad = true;
bool g_last_input_wiimote = false;

void poll(RawInput& raw) {
    raw = RawInput();
    const bool keyboard_open = g_text_state == TEXT_ACTIVE;

    // Every sample since the last frame, the newest first, with the presses of each ("tight", set in init): by default the system throws away
    // what happens between two reads, and in a slow moment a short press of A fell between two frames and was never seen.
    VPADStatus samples[16]{};
    VPADStatus& fresh = samples[0];
    VPADReadError verr;
    if (const int n = (int)VPADRead(VPAD_CHAN_0, samples, 16, &verr); n > 0 && verr == VPAD_READ_SUCCESS) {
        for (int i = 1; i < std::min(n, 16); i++) fresh.trigger |= samples[i].trigger;
        raw.tapped |= map_vpad(fresh.trigger);
        g_vpad = fresh;
        g_vpad_ok = true;
        if (keyboard_open) {
            VPADStatus kb = fresh;
            VPADGetTPCalibratedPoint(VPAD_CHAN_0, &kb.tpNormal, &fresh.tpNormal);
            SDL_WiiUSetSWKBDVPAD(&kb);
        }
    } else if (verr != VPAD_READ_NO_SAMPLES) {
        g_vpad_ok = false;
    }
    g_pad_read_error = (int)verr;
    if (g_vpad_ok) {  // the GamePad's battery as it comes, to learn its scale from the log
        static double battery_logged = -1000;
        const double now = util::now_seconds();
        if (now - battery_logged >= 60) {
            battery_logged = now;
            log_message(LOG_DEBUG, "Pad", "GamePad battery reading %d", (int)g_vpad.battery);
        }
    }
    if (g_vpad_ok) {
        VPADStatus& vpad = g_vpad;
        raw.held |= map_vpad(vpad.hold);
        raw.lx = axis(vpad.leftStick.x);
        raw.ly = axis(vpad.leftStick.y);
        raw.rx = axis(vpad.rightStick.x);
        raw.ry = axis(vpad.rightStick.y);

        // Near the screen's edges a touch can come with an unusable x or y for a moment: it's
        // still the same touch, where it last was.
        static float last_tx = 0, last_ty = 0;
        static bool was_touched = false;
        VPADTouchData tp{};
        VPADGetTPCalibratedPoint(VPAD_CHAN_0, &tp, &vpad.tpNormal);
        if (tp.touched && (tp.validity == VPAD_VALID || was_touched)) {
            raw.touch = true;
            if (!(tp.validity & VPAD_INVALID_X)) last_tx = tp.x;  // calibrated to 1280x720
            if (!(tp.validity & VPAD_INVALID_Y)) last_ty = tp.y;
            raw.tx = last_tx;
            raw.ty = last_ty;
        }
        was_touched = raw.touch;
    }

    const uint32_t held_on_pad = raw.held;
    const bool pad_used = raw.held != 0 || raw.touch || std::fabs(raw.lx) > 0.4f || std::fabs(raw.ly) > 0.4f;
    bool wiimote_active = false;
    for (int ch = 0; ch < 4; ch++) {
        static KPADStatus samples_k[16];
        KPADStatus& fresh_k = samples_k[0];
        KPADError kerr;
        if (const int n = (int)KPADReadEx((KPADChan)ch, samples_k, 16, &kerr); n > 0 && kerr == KPAD_ERROR_OK) {
            for (int i = 0; i < std::min(n, 16); i++) {
                const KPADStatus& s = samples_k[i];
                switch (s.extensionType) {
                    case WPAD_EXT_PRO_CONTROLLER: raw.tapped |= map_pro(s.pro.trigger); break;
                    case WPAD_EXT_CLASSIC:
                    case WPAD_EXT_MPLUS_CLASSIC: raw.tapped |= map_classic(s.classic.trigger) | map_wiimote(s.trigger); break;
                    default: raw.tapped |= map_wiimote(s.trigger); break;
                }
                if (i == 0) continue;  // what the system keyboard gets is one sample: with every press in it
                fresh_k.trigger |= s.trigger;
                if (s.extensionType != fresh_k.extensionType) continue;
                if (s.extensionType == WPAD_EXT_PRO_CONTROLLER) fresh_k.pro.trigger |= s.pro.trigger;
                else if (s.extensionType == WPAD_EXT_CLASSIC || s.extensionType == WPAD_EXT_MPLUS_CLASSIC) fresh_k.classic.trigger |= s.classic.trigger;
            }
            g_kpad[ch] = fresh_k;
            g_kpad_ok[ch] = true;
            if (keyboard_open) SDL_WiiUSetSWKBDKPAD(ch, &fresh_k);
        } else if (kerr != KPAD_ERROR_NO_SAMPLES) {
            g_kpad_ok[ch] = false;
        }
        if (!g_kpad_ok[ch]) {
            g_pointer_filter[ch].has = false;
            continue;
        }
        const KPADStatus& k = g_kpad[ch];
        const uint32_t held_before_channel = raw.held;
        switch (k.extensionType) {
            case WPAD_EXT_PRO_CONTROLLER:
                raw.held |= map_pro(k.pro.hold);
                if (raw.lx == 0 && raw.ly == 0) { raw.lx = axis(k.pro.leftStick.x); raw.ly = axis(k.pro.leftStick.y); }
                if (raw.rx == 0 && raw.ry == 0) { raw.rx = axis(k.pro.rightStick.x); raw.ry = axis(k.pro.rightStick.y); }
                break;
            case WPAD_EXT_CLASSIC:
            case WPAD_EXT_MPLUS_CLASSIC:
                raw.held |= map_classic(k.classic.hold) | map_wiimote(k.hold);
                if (raw.lx == 0 && raw.ly == 0) { raw.lx = axis(k.classic.leftStick.x); raw.ly = axis(k.classic.leftStick.y); }
                if (raw.rx == 0 && raw.ry == 0) { raw.rx = axis(k.classic.rightStick.x); raw.ry = axis(k.classic.rightStick.y); }
                break;
            case WPAD_EXT_NUNCHUK:
            case WPAD_EXT_MPLUS_NUNCHUK:
                raw.held |= map_wiimote(k.hold);
                if (raw.lx == 0 && raw.ly == 0) { raw.lx = axis(k.nunchuk.stick.x); raw.ly = axis(k.nunchuk.stick.y); }
                break;
            default:
                raw.held |= map_wiimote(k.hold);
                break;
        }
        if (k.extensionType != WPAD_EXT_PRO_CONTROLLER && k.extensionType != WPAD_EXT_CLASSIC &&
            k.extensionType != WPAD_EXT_MPLUS_CLASSIC && ((raw.held & ~held_before_channel) != 0 || k.posValid > 0))
            wiimote_active = true;
        // Steadied even when another controller's pointer is the one used, so each is ready when it takes over.
        float px = (k.pos.x + 1.0f) * 0.5f * 1280.0f, py = (k.pos.y + 1.0f) * 0.5f * 720.0f;
        pointer_filter::step(g_pointer_filter[ch], k.posValid > 0, (k.hold & (WPAD_BUTTON_A | WPAD_BUTTON_B)) != 0, px, py);
        if (k.posValid > 0 && !raw.pointer) {
            raw.pointer = true;
            raw.px = px;
            raw.py = py;
        }
    }

    {
        const bool other_used = (raw.held & ~held_on_pad) != 0 ||
                                (!pad_used && (std::fabs(raw.lx) > 0.4f || std::fabs(raw.ly) > 0.4f || raw.pointer));
        if (pad_used) { g_last_input_pad = true; g_last_input_wiimote = false; }
        else if (other_used) { g_last_input_pad = false; g_last_input_wiimote = wiimote_active; }
    }

    static held_guard::State held;
    held_guard::step(held, keyboard_open, raw);  // what is down as the keyboard goes is not a press for the app

    // B with nothing to delete closes the keyboard, before it sees the press. Not with a Japanese one, whose line is empty as well while
    // the word being composed isn't.
    bool empty_line = false;
    static const bool japanese = system_language() == "ja";
    if (keyboard_open && !g_collecting && !japanese && keyboard_shown()) {
        const char16_t* line = nn::swkbd::GetInputFormString();
        empty_line = line && !line[0];
    }
    if (held_guard::closes(g_keyboard_line, empty_line, (raw.held & bit(BTN_B)) != 0, util::now_seconds()) && g_text_state == TEXT_ACTIVE) {
        g_text_state = TEXT_CANCELLED;
        keyboard_over("B on an empty line");
        SDL_StopTextInput();
    }

    // Pumping SDL also runs the swkbd state machine (text arrives as events).
    pump_sdl_events();
    show_keyboard();
    if (keyboard_open) {  // the keyboard owns the controllers, but for -, which it has no use for: held, it closes the keyboard (screens/widgets.cpp)
        const uint32_t minus = raw.held & bit(BTN_MINUS);
        raw = RawInput();
        raw.held = minus;
    }

    if (g_rumble_left > 0) {
        g_rumble_left -= 1.0f / 60.0f;
        if (g_rumble_left <= 0) VPADStopMotor(VPAD_CHAN_0);
    }
}

const char* name() { return "Wii U"; }
bool is_wiiu() { return true; }
bool last_input_was_pad() { return g_last_input_pad; }
bool last_input_was_wiimote() { return g_last_input_wiimote; }
bool is_android() { return false; }
bool is_phone() { return false; }
bool back_exits_app() { return false; }
std::string install_package(const std::string&) { return "Installing packages is for the Android app"; }
std::string install_result() { return ""; }
std::string open_developer_options() { return "Developer options are for the Android app"; }
// The .wuhb bundle mounts its files at /vol/content. The Tiramisu build is a bare .rpx,
// launched from the Homebrew Launcher, with the same files in a folder next to it.
std::string content_dir() {
    static const std::string dir =
        util::dir_exists("/vol/content/fonts") ? "/vol/content" : "/vol/external01/wiiu/apps/coffeeflix/content";
    return dir;
}
std::string data_dir() { return "/vol/external01/wiiu/apps/coffeeflix"; }
std::string media_root() { return "/vol/external01/wiiu/apps/coffeeflix"; }

// A persistent ID stays with a user for good; slot numbers are reused after one is deleted.
std::string user_id() {
    static const std::string id = [] {
        if (nn::act::Initialize().IsFailure()) return std::string();
        nn::act::PersistentId pid = nn::act::GetPersistentId();
        nn::act::Finalize();
        return pid ? util::fmt("%08x", (unsigned)pid) : std::string();
    }();
    return id;
}

// My Media asks every frame, on the main thread, and a lookup on the card waits for whatever the card is doing: 27 s in one frame
// while its free space was counted. Neither folder comes or goes while the app runs, so the card is asked once. (The labels are made
// each time: the language can change.)
int volumes(Volume* out, int max) {
    static const bool has_app = util::dir_exists("/vol/external01/wiiu/apps/coffeeflix");
    static const bool has_card = util::dir_exists("/vol/external01");
    int n = 0;
    auto add = [&](bool exists, const char* label, const char* path, int icon) {
        if (n < max && exists) out[n++] = Volume{label, path, icon};
    };
    add(has_app, tr("CoffeeFlix folder"), "/vol/external01/wiiu/apps/coffeeflix", 0xe2c7);
    add(has_card, tr("SD Card"), "/vol/external01", 0xe623);
    return n;
}

std::string system_language() {
    // cafe.language counts from Japanese (nn::swkbd::LanguageType).
    static const char* CODES[] = {"ja", "en", "fr", "de", "it", "es", "zh", "ko", "nl", "pt", "ru", "zh-tw"};
    alignas(0x40) uint32_t lang = 1;
    alignas(0x40) UCSysConfig config;
    memset(&config, 0, sizeof(config));
    strncpy(config.name, "cafe.language", sizeof(config.name) - 1);
    config.dataType = UC_DATATYPE_UNSIGNED_INT;
    config.dataSize = sizeof(lang);
    config.data = &lang;
    UCHandle uc = UCOpen();
    if (uc < 0) return "en";
    UCError err = UCReadSysConfig(uc, 1, &config);
    UCClose(uc);
    return err == 0 && lang < sizeof(CODES) / sizeof(CODES[0]) ? CODES[lang] : "en";
}

bool cjk_font(CjkFont which, FontFile& out) {
    static const OSSharedDataType TYPES[CJK_FONT_COUNT] = {OS_SHAREDDATATYPE_FONT_STANDARD, OS_SHAREDDATATYPE_FONT_CHINESE,
                                                           OS_SHAREDDATATYPE_FONT_KOREAN};
    void* data = nullptr;
    uint32_t size = 0;
    if (which < 0 || which >= CJK_FONT_COUNT || !OSGetSharedData(TYPES[which], 0, &data, &size) || !data || !size)
        return false;
    out.data = data;
    out.size = size;
    return true;
}

bool network_connected() { return g_ip_now != 0; }
bool network_lost() { return g_net_lost; }

std::string ip_address() {
    const uint32_t ip = g_ip_now;
    if (!ip) return "";
    return util::fmt("%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
}

void tune_socket(int fd) {
    // Only speed is at stake: an option the system refuses is ignored, but counted for the log.
    int refused = 0, refused_errno = 0;
    auto set = [&](int option, int value) {
        if (setsockopt(fd, SOL_SOCKET, option, &value, sizeof(value)) == 0) return true;
        if (!refused++) refused_errno = errno;
        return false;
    };
    set(SO_WINSCALE, 1);  // windows over 64 KB
    set(SO_TCPSACK, 1);
    // Send buffers come from a small pool shared by the whole console, which the receive-buffer pool below does
    // not cover; the default reservation starved other sockets (NUSspli's pull request 491). A download only
    // sends its requests.
    set(SO_SNDBUF, 16 * 1024);
    // Developer experiment: acknowledge each segment at once instead of delaying (WiiUFtpServer reported faster
    // transfers from it). Off at first: the extra acknowledgements use airtime.
    static std::atomic<int> no_ack_delay{-1};
    if (no_ack_delay < 0) no_ack_delay = store::get_bool("dev_noackdelay", false) ? 1 : 0;
    if (no_ack_delay == 1) {
        int on = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NOACKDELAY, &on, sizeof(on));
    }
    const bool from_pool = g_pool_ready && set(SO_RUSRBUF, 1);  // before SO_RCVBUF, which then draws from the pool

    // Half the size again while the system refuses: a pool with some room left still gives a
    // connection a bigger buffer than the 8 KB it starts with (one run had every socket on 8 KB
    // with the pool donated, downloads at a third of the speed).
    int got = 0;
    for (int want = SOCKET_RCVBUF;; want /= 2) {
        set(SO_RCVBUF, want);
        socklen_t len = sizeof(got);
        got = 0;
        getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &len);
        if (got >= want || want <= 64 * 1024) break;
    }

    // Logged for the first socket, and again whenever one gets less than any before (the pool
    // used up by the sockets open at the time: slower downloads).
    static std::atomic<int> least{-1};
    // The first sockets' numbers and buffers too: a run that piles sockets up (their numbers
    // climbing) or is handed less than it asked for shows here.
    static std::atomic<int> opened{0};
    if (const int n = ++opened; n <= 60)
        log_message(LOG_DEBUG, "Platform", "Socket %d opened: descriptor %d, receive buffer %d KB", n, fd, got / 1024);
    const int was = least.load();
    if (was < 0 || got < was) {
        least = got;
        std::string why;
        if (got < SOCKET_RCVBUF)  // what the system said to the options
            why = util::fmt(" (asked for %d KB%s; %d options refused, first with error %d)", SOCKET_RCVBUF / 1024,
                            from_pool ? "" : ", pool buffers not switched on", refused, refused_errno);
        log_message(was < 0 && got >= SOCKET_RCVBUF ? LOG_OK : LOG_WARNING, "Platform", "Socket receive buffer %d KB (memory pool %d KB)%s",
                    got / 1024, g_pool_bytes / 1024, why.c_str());
    }
}

void rumble(float seconds) {
    VPADControlMotor(VPAD_CHAN_0, g_rumble_pattern, 120);
    g_rumble_left = seconds;
}

bool has_pad_outputs() { return true; }

void set_pad_outputs(const PadOutputs& o) {
    if (o.picture != g_pad_wanted.picture)
        log_message(LOG_OK, "Pad", "GamePad picture: %s", o.picture == PAD_PICTURE_SHOWN ? "shown" : o.picture == PAD_PICTURE_NOT_SENT ? "not sent" : "stopped");
    if (o.pad_sound != g_pad_wanted.pad_sound || o.tv_sound != g_pad_wanted.tv_sound)
        log_message(LOG_OK, "Pad", "Sound: TV %s, GamePad %s", o.tv_sound ? "on" : "off", o.pad_sound ? "on" : "off");
    g_pad_wanted = o;
    SDL_WiiUSetGamePadPicture(o.picture);
    SDL_WiiUSetAudioOutputs(o.tv_sound ? SDL_TRUE : SDL_FALSE, o.pad_sound ? SDL_TRUE : SDL_FALSE);
    if (!g_pad_background) pad_screen_to(o.screen, "asked for");
}

void set_pad_texture(SDL_Texture* texture) { SDL_WiiUSetGamePadTexture(texture); }
void set_pad_keyboard(bool on) { SDL_WiiUSetSWKBDOnGamePadPicture(on ? SDL_TRUE : SDL_FALSE); }
void draw_pad_preview(SDL_Renderer*) {}

PadStatus pad_status() {
    PadStatus s;
    s.lcd_set = g_pad_lcd_set;
    // The display's own answer costs a call to the system: not every frame.
    static double read_at = -1;
    static int lcd_mode = -1;
    const double now = util::now_seconds();
    if (read_at < 0 || now - read_at > 0.5) {
        VPADLcdMode mode = VPAD_LCD_ON;
        lcd_mode = VPADGetLcdMode(VPAD_CHAN_0, &mode) == 0 ? (int)mode : -1;
        read_at = now;
    }
    s.lcd_mode = lcd_mode;
    s.battery = g_vpad_ok ? (int)g_vpad.battery : -1;
    s.held = g_vpad_ok ? (uint32_t)g_vpad.hold : 0;
    s.touching = g_vpad_ok && g_vpad.tpNormal.touched;
    s.read_error = g_pad_read_error;
    return s;
}

void keep_awake(Awake level) {
    if (level == g_awake) return;
    g_awake = level;
    if (!g_power) {  // the first request: nothing was held off before it
        g_power = new PowerRequests;
        g_power->thread = std::thread(power_thread);
    }
    {
        std::lock_guard<std::mutex> lock(g_power->m);
        g_power->wanted = level;
    }
    g_power->cv.notify_one();
}

// --- text input (system keyboard) -----------------------------------------------

void text_input_start(const TextInputOptions& opts) {
    g_text = opts.initial;
    g_collecting = false;
    g_keyboard_options = opts;
    g_text_state = TEXT_ACTIVE;
    g_keyboard_line = held_guard::EmptyLine();
    log_message(LOG_OK, "Platform", "Keyboard asked for");
    g_keyboard_due = true;  // show_keyboard() asks for it once the last one has gone
    g_keyboard_tries = 0;
    g_keyboard_seen = false;
    g_keyboard_asked = util::now_seconds();
    if (!keyboard_shown()) show_keyboard();
}

TextInputState text_input_state() { return g_text_state; }
const std::string& text_input_value() { return g_text; }
bool text_input_native() { return true; }

bool text_input_showing() { return g_text_state == TEXT_ACTIVE || keyboard_shown(); }

void text_input_cancel() {
    if (g_text_state == TEXT_ACTIVE) {
        keyboard_over("by the app");
        SDL_StopTextInput();
    }
    g_text_state = TEXT_IDLE;
}

void text_input_reset() { g_text_state = TEXT_IDLE; }

void* current_thread() { return OSGetCurrentThread(); }

// The scheduler's count of the ticks the thread ran on each core, up to when it last stopped
// running (OSThread::coreTimeConsumedNs barely moves: a log showed 0-4% for everything).
uint64_t thread_cpu_ns(void* thread) {
    if (!thread) return 0;
    const OSContext& c = ((OSThread*)thread)->context;
    return OSTicksToNanoseconds(c.coretime[0] + c.coretime[1] + c.coretime[2]);
}

void allow_gpu_probe(bool allowed) { g_gpu_probe_ok = allowed; }

size_t describe_gpu(char* out, size_t size) {
    if (!g_gpu_probe_ok) {  // HOME or closing: GX2 is not for threads of ours then, and after GX2Shutdown not for anybody
        const int n = std::snprintf(out, size, "  gpu: not asked while the app is away or closing\n");
        return n > 0 ? std::min((size_t)n, size - 1) : 0;
    }
    const OSTime submitted = GX2GetLastSubmittedTimeStamp(), retired = GX2GetRetiredTimeStamp();
    const int n = std::snprintf(out, size, "  gpu: submitted %lu, retired %lu, behind %lu\n", (unsigned long)(submitted & 0xffffffffu),
                                (unsigned long)(retired & 0xffffffffu), (unsigned long)((submitted - retired) & 0xffffffffu));
    return n > 0 ? std::min((size_t)n, size - 1) : 0;
}

std::string thread_clock_debug(void* thread) {
    if (!thread) return "";
    const OSThread* t = (const OSThread*)thread;
    const OSContext& c = t->context;
    return util::fmt("core %u [%llu %llu %llu] start %llu consumed %llu wakes %llu quantum %lld prio %d/%d aff %x "
                     "610 %lld 618 %lld 620 %lld 628 %lld",
                     c.upir, (unsigned long long)c.coretime[0], (unsigned long long)c.coretime[1],
                     (unsigned long long)c.coretime[2], (unsigned long long)c.starttime,
                     (unsigned long long)t->coreTimeConsumedNs, (unsigned long long)t->wakeCount,
                     (long long)t->runQuantumTicks, t->priority, t->basePriority, (unsigned)t->attr,
                     (long long)t->unk0x610, (long long)t->unk0x618, (long long)t->unk0x620, (long long)t->unk0x628);
}

namespace {

// Memory a pointer in another thread's fields may point to; a stale or garbled one must not crash
// the thread reading it.
bool in_app_memory(const void* p, uintptr_t from = 0x10000000) { return (uintptr_t)p >= from && (uintptr_t)p < 0x50000000; }

}  // namespace

size_t thread_where(void* thread, char* out, size_t capacity) {
    if (!thread || capacity < 2) return 0;
    OSThread* t = (OSThread*)thread;
    const char state = t->suspendCounter > 0                  ? 'S'
                       : (t->state & OS_THREAD_STATE_RUNNING) ? 'R'
                       : (t->state & OS_THREAD_STATE_WAITING) ? 'W'
                       : (t->state & OS_THREAD_STATE_READY)   ? 'r'
                                                              : '?';
    size_t n = (size_t)std::snprintf(out, capacity, "%c pc=%08x lr=%08x", state, (unsigned)t->context.srr0, (unsigned)t->context.lr);
    n = std::min(n, capacity - 1);
    const OSMutex* lock = t->mutex;
    const OSThreadQueue* queue = t->queue;
    if (in_app_memory(lock)) {
        OSThread* owner = lock->owner;
        const char* name = in_app_memory(owner) ? OSGetThreadName(owner) : nullptr;
        if (!in_app_memory(name, 0x01000000)) name = nullptr;
        n += (size_t)std::snprintf(out + n, capacity - n, " waits for lock %08x held by %.16s (%08x)", (unsigned)(uintptr_t)lock,
                                   owner ? (name ? name : "?") : "nobody", (unsigned)(uintptr_t)owner);
    } else if (in_app_memory(queue)) {
        n += (size_t)std::snprintf(out + n, capacity - n, " sleeps on queue %08x", (unsigned)(uintptr_t)queue);
    }
    return std::min(n, capacity - 1);
}

std::string clock_debug() {
    return util::fmt("time %lld, system time %lld, %u ticks/s", (long long)OSGetTime(), (long long)OSGetSystemTime(),
                     (unsigned)OSTimerClockSpeed);
}

void set_thread_name(const char* name) { OSSetThreadName(OSGetCurrentThread(), name); }
void pin_to_core2() { OSSetThreadAffinity(OSGetCurrentThread(), OS_THREAD_ATTRIB_AFFINITY_CPU2); }

void lower_thread_priority() {
    // 0 is the highest, 31 the lowest.
    OSSetThreadPriority(OSGetCurrentThread(), std::min(31, g_main_priority + 4));
}

void raise_thread_priority() { OSSetThreadPriority(OSGetCurrentThread(), std::max(0, g_main_priority - 4)); }

bool scripted() { return false; }
float fixed_dt() { return 0; }
const char* screenshot_request() { return nullptr; }
void save_screenshot(SDL_Renderer*, const char*) {}
void record_frame(SDL_Renderer*) {}

}  // namespace platform

// In place of the C library's own (a weak symbol), which runs as the process ends, whichever way it does: that one asks for the connection
// to be closed on the ending thread, without a limit and without waiting for it to be done.
extern "C" void __fini_wut_socket(void) {
    platform::close_network();
    __wut_socket_fini_devoptab();
    trail::step("process: the network is gone, the rest is the system's");
}
