// Settings > Stability lab (developers): finds what a console that stops all at once (no crash, no log, nothing answers) does not
// like. One kind of work at a time, the same every few seconds for as long as it is left, and the log says which kind it was when the
// console stopped: 1 memory traffic, 2 reading the card, 3 decoding a photo, 4 making textures, 5 drawing full-screen pictures, 6 the
// card, the decoder and the textures together (what the picture screensaver does). Auto goes through them one by one, so one night on
// a console at one clock speed says which of them it cannot do, and the same on another speed says whether the clock is the cause.
// Not translated: developers only.
#include <dirent.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <string>
#include <vector>

#include "app/ambient.hpp"
#include "app/updater.hpp"
#include "core/http.hpp"
#include "core/store.hpp"
#include "core/tasks.hpp"
#include "core/util.hpp"
#include "gfx/focus.hpp"
#include "gfx/gfx.hpp"
#include "gfx/images.hpp"
#include "logger/logger.hpp"
#include "platform/platform.hpp"
#include "screens/widgets.hpp"
#include "ui/ui.hpp"

namespace screens {

namespace {

using namespace ui;

constexpr int MODES = 10;
constexpr const char* MODE_NAMES[MODES] = {"0  Rest (the screen only)",      "1  Memory traffic (8 MB copied)",
                                           "2  Card (a photo read)",        "3  Decoder (a photo decoded, from memory)",
                                           "4  Textures (made and thrown away)", "5  Drawing (full-screen pictures, 60 a second)",
                                           "6  Card + decoder + textures (the screensaver)",
                                           "7  Network (8 MB from your computer)",
                                           "8  Card writes (4 MB written and removed)",
                                           "9  Network + card read + decoder at once"};
constexpr int AUTO_MINUTES[] = {3, 5, 10, 20};
constexpr double EVERY = 3.0;  // seconds between two pieces of work

class StabilityLab : public app::Screen {
public:
    StabilityLab() : opened_(time()), mode_started_(time()) {
        list_photos();
        // Opened, it runs: every mode in turn, 5 minutes each, starting with the first piece of work. Nothing has to be pressed.
        start_mode(1);
        auto_ = true;
        minutes_ = 1;
        log_message(LOG_OK, "Lab", "Stability lab opened: %zu photos, auto %s", photos_.size(), auto_ ? "on" : "off");
    }
    ~StabilityLab() override {
        for (const Dead& d : dead_) SDL_DestroyTexture(d.tex);
        if (tex_) SDL_DestroyTexture(tex_);
        log_message(LOG_OK, "Lab", "Stability lab closed after %.0f s", time() - opened_);
    }

    app::Section section() const override { return app::SEC_SETTINGS; }
    bool prevents_sleep() const override { return true; }

    void frame() override {
        ambient::hold_off();   // no screensaver over the lab (a mode that needs it is the one that draws it)
        const Theme& t = theme();
        const double now = time();
        const float x0 = content_x(), w = 700;
        const Id g = id("stablab");
        float y = 52;
        text::draw(font::display, x0, y, "Stability lab", t.text);
        y += 78;
        if (value_row(id(g, "mode"), Rect(x0, y, w, 56), "Work", MODE_NAMES[mode_], ic::SETTINGS, g, F_DEFAULT)) {
            start_mode((mode_ + 1) % MODES);
            auto_ = false;
        }
        y += 64;
        if (value_row(id(g, "auto"), Rect(x0, y, w, 56), "Auto: every mode in turn", auto_ ? util::fmt("On, %d min each", AUTO_MINUTES[minutes_]).c_str() : "Off",
                      ic::SCHEDULE, g)) {
            auto_ = !auto_;
        }
        y += 64;
        if (value_row(id(g, "minutes"), Rect(x0, y, w, 56), "Auto: minutes for each", util::fmt("%d", AUTO_MINUTES[minutes_]).c_str(), ic::SCHEDULE, g)) {
            minutes_ = (minutes_ + 1) % 4;
        }
        y += 80;

        if (auto_ && now - mode_started_ >= AUTO_MINUTES[minutes_] * 60.0) start_mode((mode_ + 1) % MODES);
        work(now);

        const double in_mode = now - mode_started_;
        text::draw(font::body, x0, y, util::fmt("In this mode %.0f s, %d pieces of work, %d seconds apart", in_mode, done_, (int)EVERY), t.text2);
        y += 34;
        text::draw(font::body, x0, y, util::fmt("Whole lab %.0f s", now - opened_), t.text2);
        y += 34;
        text::draw(font::small, x0, y, photos_.empty() ? "No photos in the Photos folder: modes 2, 3 and 6 have nothing to read." : util::fmt("%zu photos found.", photos_.size()).c_str(), photos_.empty() ? t.warn : t.text3);
        y += 40;
        text::draw_wrapped(font::body, Rect(x0, y, w, 110),
                           "THE TEST IS RUNNING. Leave this screen as it is and don't press anything (the TV can stay on). It goes through every kind of work, 5 minutes each, and starts over. "
                           "Press B to stop it.",
                           t.accent, 4);
        y += 120;
        text::draw_wrapped(font::small, Rect(x0, y, w, 160),
                           "If the console freezes: hold the power button, turn it on, open CoffeeFlix again and tell me. When the console stops, the log (on your computer, or wiiu/apps/coffeeflix/coffeeflix.log on the card) ends with the mode it was in; modes 7 and 9 need developer updates and the computer's server. "
                           "Try the same mode at another clock speed to see whether the clock is what it cannot do.",
                           t.text3, 5);
        if (mode_ == 5 || mode_ == 6) draw_pictures(now);
        hint_bar({{"A", "Change"}, {"B", "Back"}});
    }

private:
    struct Dead {
        SDL_Texture* tex;
        uint64_t frame;
    };

    void list_photos() {
        // The pictures are wherever the card has them: the Photos folder, what was sent to the console (Received), or the CoffeeFlix folder.
        for (const char* sub : {"Photos", "Received", ""}) {
            const std::string dir = sub[0] ? util::join_path(platform::media_root(), sub) : platform::media_root();
            if (DIR* d = opendir(dir.c_str())) {
                while (dirent* e = readdir(d)) {
                    const std::string name = e->d_name;
                    const std::string ext = util::lower(util::file_extension(name));
                    if (name.empty() || name[0] == '.' || (ext != "jpg" && ext != "jpeg")) continue;
                    photos_.push_back(util::join_path(dir, name));
                    if (photos_.size() >= 200) break;
                }
                closedir(d);
            }
            if (photos_.size() >= 20) break;
        }
        std::sort(photos_.begin(), photos_.end());
    }

    void start_mode(int m) {
        mode_ = m;
        mode_started_ = time();
        done_ = 0;
        last_work_ = 0;
        next_log_ = 0;
        store::set_int("lab_mode", m);
        log_message(LOG_OK, "Lab", "Mode %d started: %s", m, MODE_NAMES[m]);
        if ((m == 3 || m == 6 || m == 9) && sample_.empty() && !photos_.empty()) util::read_file(photos_[0], sample_);   // the bytes decoded again and again
    }

    // The work of the mode, once every EVERY seconds (drawing: every frame).
    void work(double now) {
        if (now - next_log_ >= 20.0) {
            next_log_ = now;
            log_message(LOG_OK, "Lab", "Mode %d running %.0f s: %d pieces of work done", mode_, now - mode_started_, done_);
        }
        for (auto it = dead_.begin(); it != dead_.end();) {
            if (frame_ > it->frame + 30) {
                SDL_DestroyTexture(it->tex);
                it = dead_.erase(it);
            } else {
                ++it;
            }
        }
        frame_++;
        if (mode_ == 0 || busy_.load() || (net_busy_.load() && (mode_ == 7 || mode_ == 9))) return;
        if (mode_ != 5 && now - last_work_ < EVERY) return;
        if (mode_ == 5) {
            if (!tex_) make_texture();
            return;
        }
        last_work_ = now;
        switch (mode_) {
            case 1: run_memory(); break;
            case 2: run_card(); break;
            case 3: run_decode(); break;
            case 4: make_texture(); done_++; break;
            case 6:
                run_card_decode();
                make_texture();
                break;
            case 7: run_network(); break;
            case 8: run_card_write(); break;
            case 9:
                run_network();
                run_card_decode();
                break;
        }
    }

    void run_memory() {
        busy_ = true;
        tasks::submit(tasks::API, [this]() -> std::function<void()> {
            std::vector<uint8_t> a(8u << 20), b(8u << 20);
            for (size_t i = 0; i < a.size(); i++) a[i] = (uint8_t)(i * 31 + 7);
            std::copy(a.begin(), a.end(), b.begin());
            uint32_t sum = 0;
            for (size_t i = 0; i < b.size(); i += 64) sum += b[i];
            return [this, sum] {
                (void)sum;
                done_++;
                busy_ = false;
            };
        });
    }

    std::string next_photo() { return photos_.empty() ? "" : photos_[photo_at_++ % photos_.size()]; }

    void run_network() {
        const std::string server = updater::dev_server();
        if (server.empty()) return;
        net_busy_ = true;
        tasks::submit(tasks::API, [this, server]() -> std::function<void()> {
            http::get("http://" + server + "/noise", {}, 20);
            return [this] {
                done_++;
                net_busy_ = false;
            };
        });
    }

    void run_card_write() {
        busy_ = true;
        const std::string path = util::join_path(platform::data_dir(), "stability.tmp");
        tasks::submit(tasks::API, [this, path]() -> std::function<void()> {
            const std::string data(4u << 20, 'x');
            util::write_file_atomic(path, data);
            remove(path.c_str());
            return [this] {
                done_++;
                busy_ = false;
            };
        });
    }

    void run_card() {
        const std::string path = next_photo();
        if (path.empty()) return;
        busy_ = true;
        tasks::submit(tasks::API, [this, path]() -> std::function<void()> {
            std::string data;
            util::read_file(path, data);
            return [this] {
                done_++;
                busy_ = false;
            };
        });
    }

    void run_decode() {
        if (sample_.empty()) return;
        busy_ = true;
        const std::string data = sample_;
        tasks::submit(tasks::API, [this, data]() -> std::function<void()> {
            if (SDL_Surface* s = images::decode(data, 1280, 720, images::FOCUS)) {
                focus::analyze(s);
                SDL_FreeSurface(s);
            }
            return [this] {
                done_++;
                busy_ = false;
            };
        });
    }

    void run_card_decode() {
        const std::string path = next_photo();
        if (path.empty()) return;
        busy_ = true;
        tasks::submit(tasks::API, [this, path]() -> std::function<void()> {
            std::string data;
            if (util::read_file(path, data)) {
                if (SDL_Surface* s = images::decode(data, 1280, 720, images::FOCUS)) {
                    focus::analyze(s);
                    SDL_FreeSurface(s);
                }
            }
            return [this] {
                done_++;
                busy_ = false;
            };
        });
    }

    // A 1280x720 texture written and shown; the one before it goes through the graveyard of a few frames.
    void make_texture() {
        SDL_Texture* t = SDL_CreateTexture(gfx::renderer(), SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, 1280, 720);
        if (!t) return;
        std::vector<uint32_t> px((size_t)1280 * 720);
        const uint32_t seed = (uint32_t)(done_ * 2654435761u);
        for (size_t i = 0; i < px.size(); i++) px[i] = 0xff000000u | ((uint32_t)(i * 7 + seed) & 0xffffff);
        SDL_UpdateTexture(t, nullptr, px.data(), 1280 * 4);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        if (tex_) dead_.push_back({tex_, frame_});
        tex_ = t;
        if (mode_ == 6) done_++;
    }

    void draw_pictures(double now) {
        if (!tex_) return;
        const float a = 0.5f + 0.5f * (float)std::sin(now * 0.7);
        gfx::push_alpha(a);
        gfx::image_contain(tex_, 1280, 720, Rect(0, 0, W, H), gfx::WHITE);
        gfx::pop_alpha();
        if (mode_ == 5) {
            gfx::push_alpha(1 - a);
            gfx::image_contain(tex_, 1280, 720, Rect(-40, -20, W + 80, H + 40), gfx::WHITE);
            gfx::pop_alpha();
        }
    }

    double opened_, mode_started_;
    int mode_ = 0, done_ = 0, minutes_ = 1;
    bool auto_ = false;
    double last_work_ = 0, next_log_ = 0;
    uint64_t frame_ = 0;
    std::atomic<bool> busy_{false}, net_busy_{false};
    std::vector<std::string> photos_;
    size_t photo_at_ = 0;
    std::string sample_;
    SDL_Texture* tex_ = nullptr;
    std::vector<Dead> dead_;
};

}  // namespace

std::unique_ptr<app::Screen> make_stability_lab() { return std::make_unique<StabilityLab>(); }

}  // namespace screens
