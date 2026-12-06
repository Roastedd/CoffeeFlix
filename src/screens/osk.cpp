#include "screens/osk.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

#include "app/pad_views.hpp"
#include "audio/mixer.hpp"
#include "core/i18n.hpp"
#include "core/util.hpp"
#include "gfx/anim.hpp"
#include "gfx/gfx.hpp"
#include "gfx/images.hpp"
#include "gfx/text.hpp"
#include "platform/platform.hpp"
#include "ui/ui.hpp"

namespace screens::osk {

namespace {

using ui::Rect;

enum Page { LOWER, UPPER, SYMBOLS };
// The apostrophe is on the first page (chat is full of "don't"), the rest of the punctuation a web address or a command
// needs is on the symbols page.
constexpr const char* ROWS[3][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.?"},
    {"1234567890", "QWERTYUIOP", "ASDFGHJKL'", "ZXCVBNM;:!"},
    {"!@#$%^&*()", "-_=+[]{};:", "\"'/\\|<>~`,", ".?!@#&*:;/"},
};

enum Kind { CHAR, SHIFT, SYMBOLS_KEY, LEFT_KEY, SPACE, RIGHT_KEY, DELETE_KEY, DONE, SUGGEST };
enum Mod { MOD_OFF, MOD_ONCE, MOD_LOCK };  // shift and symbols: for the next key, or until pressed again

constexpr int ARROW_UPWARD = 0xe5d8;
constexpr int MAX_SUGGESTIONS = 6;

// The card: 1000 wide, with the keys in ten columns of 84 and gaps of 8; five rows of keys, 58 high.
constexpr float CARD_X = 140, CARD_W = 1000, PAD = 44, KW = 84, KH = 58, GAP = 8;
constexpr float FIELD_Y = 64, FIELD_H = 52, STRIP_Y = 126, STRIP_H = 40;

struct Key {
    Kind kind = CHAR;
    std::string text;  // the character, for CHAR; the suggestion, for SUGGEST
    std::string image;
    Rect r;
};

struct State {
    bool active = false;
    Options opt;
    Editor ed;
    int shift = MOD_OFF, sym = MOD_OFF;
    int row = 1, col = 0;  // the cursor: a row of `keys`, a key in it
    std::vector<std::vector<Key>> keys;
    std::vector<Suggestion> sugg;
    bool strip = false;
    float card_y = 80, card_h = 560;
    Rect field, close;
    double opened = 0, edited = 0;
    float flash = 0;  // a key just pressed
    int flash_row = -1, flash_col = -1;
    bool by_pointer = false;        // the last move was the pointer's: A types the key under it
    double next_back = 0, next_key = 0;  // key repeat
} S;

int page() { return S.sym != MOD_OFF ? SYMBOLS : S.shift != MOD_OFF ? UPPER : LOWER; }

int first_char_row() { return S.strip ? 1 : 0; }

float keys_top() { return S.card_y + (S.strip ? STRIP_Y + STRIP_H + 10 : FIELD_Y + FIELD_H + 16); }

// Lays the keys out against the card's resting place.
void layout() {
    S.strip = (bool)S.opt.suggest;
    S.card_h = S.strip ? 564 : 520;
    S.card_y = std::round((ui::H - S.card_h) / 2);
    S.field = Rect(CARD_X + 40, S.card_y + FIELD_Y, CARD_W - 80, FIELD_H);
    S.close = Rect(CARD_X + CARD_W - 40 - 36, S.card_y + 20, 36, 36);
    S.keys.assign(S.strip ? 6 : 5, {});
    const float x0 = CARD_X + PAD, y0 = keys_top(), unit = KW + GAP;
    if (S.strip) {
        float x = x0;
        const float limit = x0 + 10 * unit - GAP;
        for (size_t i = 0; i < S.sugg.size() && (int)i < MAX_SUGGESTIONS; i++) {
            const float w = std::min(250.0f, 30 + (S.sugg[i].image.empty() ? 0 : 34) +
                                                  text::measure(ui::font::body_bold, S.sugg[i].text));
            if (x + w > limit) break;
            Key k;
            k.kind = SUGGEST;
            k.text = S.sugg[i].text;
            k.image = S.sugg[i].image;
            k.r = Rect(x, S.card_y + STRIP_Y, w, STRIP_H);
            S.keys[0].push_back(k);
            x += w + GAP;
        }
    }
    const int first = first_char_row();
    for (int r = 0; r < 4; r++) {
        const std::string row = ROWS[page()][r];
        for (size_t c = 0; c < row.size(); c++) {
            Key k;
            k.text = std::string(1, row[c]);
            k.r = Rect(x0 + c * unit, y0 + r * (KH + GAP), KW, KH);
            S.keys[first + r].push_back(k);
        }
    }
    // Shift and symbols, the cursor either side of the space bar, delete, and the key that finishes: ten columns in all.
    const float y = y0 + 4 * (KH + GAP);
    struct Spec { Kind kind; float units; };
    const Spec controls[] = {{SHIFT, 1.5f}, {SYMBOLS_KEY, 1.5f}, {LEFT_KEY, 1.0f}, {SPACE, 2.0f},
                             {RIGHT_KEY, 1.0f}, {DELETE_KEY, 1.5f}, {DONE, 1.5f}};
    float x = x0;
    for (const Spec& c : controls) {
        Key k;
        k.kind = c.kind;
        k.r = Rect(x, y, c.units * unit - GAP, KH);
        S.keys[first + 4].push_back(k);
        x += c.units * unit;
    }
    S.row = std::clamp(S.row, 0, (int)S.keys.size() - 1);
    if (S.keys[S.row].empty()) S.row = first;  // the suggestions went away under the cursor
    S.col = std::clamp(S.col, 0, (int)S.keys[S.row].size() - 1);
}

// Something changed in the text: new suggestions for the word at the cursor.
void changed() {
    S.edited = ui::time();
    if (S.opt.suggest) {
        S.sugg = S.opt.suggest(S.ed.word_before());
        if ((int)S.sugg.size() > MAX_SUGGESTIONS) S.sugg.resize(MAX_SUGGESTIONS);
    }
    layout();
}

void finish(bool ok, bool keep = false) {
    S.active = false;
    auto done = std::move(S.opt.done);
    auto back = std::move(S.opt.back);
    S.opt.done = nullptr;
    S.opt.back = nullptr;
    S.opt.suggest = nullptr;
    audio::play(ok ? audio::SFX_SELECT : audio::SFX_BACK);
    if (ok && done) done(util::trim(S.ed.text));
    else if (keep && back) back(S.ed.text);
}

// A shift or symbols key: for one key, then locked, then off.
void cycle(int& mod) { mod = (mod + 1) % 3; }

void used_once() {
    if (S.shift == MOD_ONCE) S.shift = MOD_OFF;
    if (S.sym == MOD_ONCE) S.sym = MOD_OFF;
}

void shift_pressed() {
    if (S.sym != MOD_OFF) {  // back to the letters
        S.sym = MOD_OFF;
        S.shift = MOD_OFF;
    } else cycle(S.shift);
    layout();
}

void accept_suggestion(int index) {
    if (index < 0 || index >= (int)S.sugg.size()) return;
    if (!S.ed.accept(S.sugg[index].text)) return;
    used_once();
    changed();
    audio::play(audio::SFX_TOGGLE, 0.5f);
}

void press_key(int row, int col) {
    const Key k = S.keys[row][col];  // a copy: the keys are laid out again below
    S.flash = 1;
    S.flash_row = row;
    S.flash_col = col;
    switch (k.kind) {
        case CHAR:
            S.ed.insert(k.text);
            used_once();
            changed();
            break;
        case SUGGEST:
            accept_suggestion(col);
            return;
        case SHIFT: shift_pressed(); break;
        case SYMBOLS_KEY:
            cycle(S.sym);
            layout();
            break;
        case LEFT_KEY: S.ed.left(); changed(); break;
        case RIGHT_KEY: S.ed.right(); changed(); break;
        case SPACE:
            S.ed.insert(" ");
            used_once();
            changed();
            break;
        case DELETE_KEY: S.ed.backspace(); changed(); break;
        case DONE: finish(true); return;
    }
    audio::play(audio::SFX_TOGGLE, 0.5f);
}

// The key in `row` nearest across to where the cursor is now.
int nearest(int row, float cx) {
    int best = 0;
    float bd = 1e9f;
    for (size_t i = 0; i < S.keys[row].size(); i++) {
        const float d = std::fabs(S.keys[row][i].r.cx() - cx);
        if (d < bd) {
            bd = d;
            best = (int)i;
        }
    }
    return best;
}

bool hit(float x, float y, int& row, int& col) {
    for (int r = 0; r < (int)S.keys.size(); r++)
        for (int c = 0; c < (int)S.keys[r].size(); c++)
            if (S.keys[r][c].r.inset(-3, -3).contains(x, y)) {
                row = r;
                col = c;
                return true;
            }
    return false;
}

// Held down, a key repeats after a moment: delete, and the cursor keys.
bool repeats(double& next, bool pressed, bool held) {
    const double now = ui::time();
    if (pressed) {
        next = now + 0.4;
        return true;
    }
    if (held && now >= next) {
        next = now + 0.07;
        return true;
    }
    return false;
}

std::string masked(const std::string& s) { return S.opt.password ? std::string(util::utf8_length(s), '*') : s; }

// The byte of the text nearest a click in the field.
size_t index_at(float x) {
    const std::string& t = S.ed.text;
    size_t best = 0;
    float bd = 1e9f;
    size_t i = 0;
    while (true) {
        const float d = std::fabs(text::measure(ui::font::label, masked(t.substr(0, i))) - x);
        if (d < bd) {
            bd = d;
            best = i;
        }
        if (i >= t.size()) break;
        text::next_codepoint(t, i);
    }
    return best;
}

// How far the text is scrolled in the field so that the cursor stays in view.
float field_scroll(float cursor_x, float visible_w) { return std::max(0.0f, cursor_x - (visible_w - 24)); }

}  // namespace

bool Editor::insert(const std::string& s) {
    if (text.size() + s.size() > max_bytes) return false;
    text.insert(cursor, s);
    cursor += s.size();
    return true;
}

void Editor::backspace() {
    if (!cursor) return;
    size_t p = cursor - 1;
    while (p > 0 && ((unsigned char)text[p] & 0xC0) == 0x80) p--;  // a character is more than one byte
    text.erase(p, cursor - p);
    cursor = p;
}

void Editor::left() {
    if (!cursor) return;
    size_t p = cursor - 1;
    while (p > 0 && ((unsigned char)text[p] & 0xC0) == 0x80) p--;
    cursor = p;
}

void Editor::right() {
    if (cursor >= text.size()) return;
    size_t p = cursor + 1;
    while (p < text.size() && ((unsigned char)text[p] & 0xC0) == 0x80) p++;
    cursor = p;
}

std::string Editor::word_before() const {
    size_t s = std::min(cursor, text.size());
    while (s > 0 && text[s - 1] != ' ') s--;
    return text.substr(s, cursor - s);
}

bool Editor::accept(const std::string& s) {
    const std::string word = word_before();
    const size_t start = cursor - word.size();
    const bool lead = word.empty() && cursor > 0 && text[cursor - 1] != ' ';
    const bool followed = cursor < text.size() && text[cursor] == ' ';
    std::string put = (lead ? " " : "") + s;
    if (text.size() - word.size() + put.size() > max_bytes) return false;
    if (!followed && text.size() - word.size() + put.size() + 1 <= max_bytes) put += ' ';
    text.replace(start, word.size(), put);
    cursor = start + put.size();
    if (followed) cursor++;  // past the space that was there
    return true;
}

bool wanted() {
    if (getenv("COFFEEFLIX_OSK")) return true;
    if (!platform::is_wiiu()) return false;
    // The system keyboard is drawn on the GamePad: not for a dark GamePad, or for someone using another controller.
    return pad_views::pad_screen_off() || !platform::last_input_was_pad();
}

void open(const Options& options) {
    S = State();
    S.active = true;
    S.opt = options;
    S.opt.max_bytes = std::clamp<size_t>(options.max_bytes, 1, 2000);
    S.ed.text = options.initial;
    if (S.ed.text.size() > S.opt.max_bytes) S.ed.text.resize(S.opt.max_bytes);
    while (!S.ed.text.empty() && ((unsigned char)S.ed.text.back() & 0xC0) == 0x80) S.ed.text.pop_back();
    S.ed.cursor = S.ed.text.size();
    S.ed.max_bytes = S.opt.max_bytes;
    S.opened = ui::time();
    S.edited = S.opened;
    if (S.opt.suggest) S.sugg = S.opt.suggest(S.ed.word_before());
    if ((int)S.sugg.size() > MAX_SUGGESTIONS) S.sugg.resize(MAX_SUGGESTIONS);
    S.strip = (bool)S.opt.suggest;
    S.row = first_char_row() + 1;  // the q row
    layout();
    audio::play(audio::SFX_OPEN, 0.6f);
}

void open(const std::string& title, const std::string& initial, bool password, std::function<void(std::string)> done, size_t max_bytes) {
    Options o;
    o.title = title;
    o.initial = initial;
    o.password = password;
    o.max_bytes = max_bytes;
    o.done = std::move(done);
    open(o);
}

bool active() { return S.active; }

void input(Input& in) {
    if (!S.active) return;
    if (in.pressed_(BTN_B)) {
        finish(false, true);
        return;
    }
    if (in.pressed_(BTN_PLUS)) {
        finish(true);
        return;
    }
    // Shift: ZL, or - (the Wii Remote has neither shoulder button).
    if (in.pressed_(BTN_ZL) || in.pressed_(BTN_MINUS)) {
        shift_pressed();
        S.flash = 0;
    }
    if (in.pressed_(BTN_ZR)) accept_suggestion(0);
    // L and R move the cursor through the text, held to run along it.
    if (in.rep(BTN_L)) { S.ed.left(); changed(); }
    if (in.rep(BTN_R)) { S.ed.right(); changed(); }
    if (repeats(S.next_back, in.pressed_(BTN_Y), in.down(BTN_Y))) { S.ed.backspace(); changed(); S.flash = 1; S.flash_row = -1; }
    if (in.pressed_(BTN_X)) { S.ed.insert(" "); used_once(); changed(); S.flash = 1; S.flash_row = -1; }

    const float cx = S.keys[S.row][S.col].r.cx();
    int dr = 0, dc = 0;
    if (in.rep(BTN_UP)) dr = -1;
    if (in.rep(BTN_DOWN)) dr = 1;
    if (in.rep(BTN_LEFT)) dc = -1;
    if (in.rep(BTN_RIGHT)) dc = 1;
    if (dr || dc) {
        S.by_pointer = false;
        if (dr) {
            const int n = (int)S.keys.size();
            int r = S.row;
            for (int i = 0; i < n; i++) {  // past a suggestion row with nothing in it
                r = (r + dr + n) % n;
                if (!S.keys[r].empty()) break;
            }
            S.row = r;
            S.col = nearest(S.row, cx);
        } else {
            const int n = (int)S.keys[S.row].size();
            S.col = (S.col + dc + n) % n;
        }
        audio::play(audio::SFX_MOVE, 0.4f);
    }

    int r, c;
    const Rect close_hit = S.close.inset(-6, -6);
    const bool on_close = in.pointer && close_hit.contains(in.px, in.py);
    if (in.pointer_moved && on_close) S.by_pointer = true;
    if ((in.tap && close_hit.contains(in.tx, in.ty)) || (in.pressed_(BTN_A) && on_close && S.by_pointer)) {
        finish(false, true);
        return;
    }
    if (in.tap && S.field.contains(in.tx, in.ty)) {
        S.ed.cursor = index_at(in.tx - (S.field.x + 20) + field_scroll(text::measure(ui::font::label, masked(S.ed.text.substr(0, S.ed.cursor))), S.field.w - 40));
        changed();
    } else if (in.tap && hit(in.tx, in.ty, r, c)) {
        S.row = r;
        S.col = c;
        press_key(r, c);
    } else if (in.pressed_(BTN_A)) {
        if (in.pointer && S.by_pointer && hit(in.px, in.py, r, c)) {
            S.row = r;
            S.col = c;
        }
        press_key(S.row, S.col);
        S.next_key = ui::time() + 0.4;
    } else if (in.down(BTN_A) && !S.keys[S.row].empty()) {
        // A held on delete or a cursor key runs along.
        const Kind k = S.keys[S.row][S.col].kind;
        if ((k == DELETE_KEY || k == LEFT_KEY || k == RIGHT_KEY) && ui::time() >= S.next_key) {
            S.next_key = ui::time() + 0.07;
            press_key(S.row, S.col);
        }
    } else if (in.pointer_moved && hit(in.px, in.py, r, c)) {
        S.row = r;
        S.col = c;
        S.by_pointer = true;
    }
    in.eat_all();
    in.eat(BTN_B);
}

namespace {

// The buttons that do things, in the names of the controller in hand.
void draw_hints(float y, float right, const char* ok_label) {
    // B keeps a draft (a chat message) but throws a one-off entry away, and says which.
    const char* b = S.opt.back ? tr("Close") : tr("Cancel");
    if (platform::last_input_was_wiimote())
        ui::hint_bar({{"A", tr("Type")}, {"2", tr("Space")}, {"1", tr("Delete")}, {"-", tr("Shift")}, {"+", ok_label}, {"B", b}}, y, right);
    else
        ui::hint_bar({{"A", tr("Type")}, {"X", tr("Space")}, {"Y", tr("Delete")}, {"L/R", tr("Cursor")}, {"ZL", tr("Shift")}, {"+", ok_label},
                      {"B", b}}, y, right);
}

}  // namespace

void draw() {
    if (!S.active) return;
    const ui::Theme& t = ui::theme();
    const float dt = ui::dt();
    S.flash = std::max(0.0f, S.flash - dt * 6);
    const float a = anim::ease_out_cubic((float)(ui::time() - S.opened) / 0.2f);
    gfx::fill_rect(Rect(0, 0, ui::W, ui::H), gfx::Color(4, 3, 6, (uint8_t)(215 * a)));
    gfx::push_alpha(a);
    const Rect card(CARD_X, S.card_y + (1 - a) * 24, CARD_W, S.card_h);
    const float dy = card.y - S.card_y;  // the slide-in moves the keys with it
    gfx::shadow(card, 34, gfx::Color(0, 0, 0, 180));
    gfx::fill_rrect(card, 26, gfx::Color(26, 22, 32, 250));

    // Title, how much room is left, and the close button for a pointer or a finger.
    const Rect close = S.close.offset(0, dy);
    const size_t left = S.ed.max_bytes > S.ed.text.size() ? S.ed.max_bytes - S.ed.text.size() : 0;
    const std::string counter = util::fmt(tr("%d left"), (int)left);
    const float counter_w = text::measure(ui::font::small, counter);
    text::draw_fit(ui::font::title, card.x + 40, card.y + 22, close.x - card.x - 40 - counter_w - 40, S.opt.title, t.text);
    text::draw(ui::font::small, close.x - 18 - counter_w, card.y + 29, counter, left < 20 ? t.warn : t.text3);
    gfx::fill_circle(close.cx(), close.cy(), 18, gfx::Color(255, 255, 255, 26));
    text::icon(ic::CLOSE, 22, close.cx(), close.cy(), t.text2);

    // The text, with the cursor where the next key goes.
    const Rect field = S.field.offset(0, dy);
    gfx::fill_rrect(field, 16, gfx::Color(255, 255, 255, 22));
    gfx::stroke_rrect(field, 16, 2, t.accent);
    const std::string before = masked(S.ed.text.substr(0, S.ed.cursor)), all = masked(S.ed.text);
    const float cursor_x = text::measure(ui::font::label, before), visible = field.w - 40;
    const float scroll = field_scroll(cursor_x, visible);
    gfx::push_clip(field.inset(12, 4));
    text::draw(ui::font::label, field.x + 20 - scroll, field.cy() - 13, all, t.text);
    // Steady while typing or moving, then blinking.
    const bool lit = ui::time() - S.edited < 0.6 || std::fmod((float)ui::time(), 1.0f) < 0.55f;
    if (lit) gfx::fill_rect(Rect(field.x + 20 - scroll + cursor_x, field.cy() - 14, 2.5f, 28), t.accent);
    gfx::pop_clip();
    if (S.strip && S.keys[0].empty())
        text::draw_fit(ui::font::small, card.x + PAD, card.y + STRIP_Y + 10, CARD_W - PAD * 2, tr("Suggestions appear as you type"), t.text3);

    for (int r = 0; r < (int)S.keys.size(); r++) {
        for (int c = 0; c < (int)S.keys[r].size(); c++) {
            const Key& k = S.keys[r][c];
            const Rect kr = k.r.offset(0, dy);
            const bool on = r == S.row && c == S.col;
            const bool flash = S.flash > 0 && r == S.flash_row && c == S.flash_col;
            const bool latched = (k.kind == SHIFT && S.shift != MOD_OFF && S.sym == MOD_OFF) || (k.kind == SYMBOLS_KEY && S.sym != MOD_OFF);
            const float radius = k.kind == SUGGEST ? 20 : 14;
            if (on) gfx::fill_rrect_hgrad(kr, radius, t.accent, t.accent2);
            else if (latched) {
                gfx::fill_rrect(kr, radius, t.accent.alpha(0.28f));
                gfx::stroke_rrect(kr, radius, 2, t.accent);
            }
            else if (k.kind == DONE) gfx::fill_rrect(kr, radius, t.accent.alpha(0.35f));
            else gfx::fill_rrect(kr, radius, gfx::Color(255, 255, 255, k.kind == CHAR ? 26 : k.kind == SUGGEST ? 20 : 38));
            if (flash) gfx::fill_rrect(kr, radius, gfx::Color(255, 255, 255, (uint8_t)(70 * S.flash)));
            const gfx::Color fg = on ? gfx::rgb(0x15121A) : t.text;
            const gfx::Color fg2 = on ? gfx::rgb(0x15121A) : t.text2;
            switch (k.kind) {
                case CHAR:
                    text::draw(ui::font::title, kr.cx(), kr.cy() - text::line_height(ui::font::title) * 0.5f, k.text, fg, text::CENTER);
                    break;
                case SUGGEST: {
                    float x = kr.x + 15;
                    if (!k.image.empty()) {
                        const auto* image = images::get(k.image, 56, 56, images::CACHE);
                        if (image && image->ready && image->tex && image->w > 0 && image->h > 0) {
                            const float scale = std::min(28.0f / image->w, 28.0f / image->h);
                            gfx::image(image->tex, Rect(x + (28 - image->w * scale) / 2, kr.cy() - image->h * scale / 2, image->w * scale, image->h * scale));
                        }
                        x += 34;
                    }
                    text::draw_fit(ui::font::body_bold, x, kr.cy() - text::line_height(ui::font::body_bold) * 0.5f, kr.r() - x - 15, k.text, fg);
                    break;
                }
                case SHIFT:
                    text::icon(S.shift == MOD_LOCK && S.sym == MOD_OFF ? ic::CAPSLOCK : ARROW_UPWARD, 30, kr.cx(), kr.cy(), fg);
                    break;
                case SYMBOLS_KEY:
                    text::draw(ui::font::body_bold, kr.cx(), kr.cy() - text::line_height(ui::font::body_bold) * 0.5f, S.sym != MOD_OFF ? "abc" : "#+=", fg, text::CENTER);
                    if (S.sym == MOD_LOCK) gfx::fill_rrect(Rect(kr.cx() - 14, kr.b() - 13, 28, 3), 1.5f, fg2);
                    break;
                case LEFT_KEY: text::icon(ic::CHEVRON_LEFT, 34, kr.cx(), kr.cy(), fg); break;
                case RIGHT_KEY: text::icon(ic::CHEVRON_RIGHT, 34, kr.cx(), kr.cy(), fg); break;
                case SPACE: text::icon(ic::SPACE, 34, kr.cx(), kr.cy(), fg); break;
                case DELETE_KEY: text::icon(ic::BACKSPACE, 30, kr.cx(), kr.cy(), fg); break;
                case DONE:
                    text::draw_fit(ui::font::body_bold, kr.cx(), kr.cy() - text::line_height(ui::font::body_bold) * 0.5f, kr.w - 16,
                                   S.opt.ok_label.empty() ? tr("OK") : S.opt.ok_label, fg, text::CENTER);
                    break;
            }
        }
    }
    const char* ok = S.opt.ok_label.empty() ? tr("OK") : S.opt.ok_label.c_str();
    draw_hints(card.b() - 32, card.r() - 40, ok);
    gfx::pop_alpha();
}

std::string page_chars(int page) {
    std::string out;
    for (int r = 0; r < 4; r++) out += ROWS[page][r];
    return out;
}

std::string press(std::string text, const std::string& key) {
    Editor e;
    e.text = std::move(text);
    e.cursor = e.text.size();
    e.max_bytes = 100000;
    if (key == BACKSPACE) e.backspace();
    else e.insert(key);
    return e.text;
}

}  // namespace screens::osk
