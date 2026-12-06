// A keyboard drawn by the app, on the TV, for the controllers that can't use the system keyboard: the Wii U's own keyboard
// (swkbd) is drawn on the GamePad's screen, so with the GamePad dark (TV only view) or put down for a Pro Controller or a
// Wii Remote it can't be seen. It is moved with the D-pad or a stick and typed with A (or the pointer, or a tap).
//   A type   X space   Y delete (hold to repeat)   L and R move the text cursor   ZL or - shift (again: caps lock)
//   ZR take the first suggestion   + done (the chat's Send)   B close
// A Wii Remote has no shoulder buttons: it uses 1 (delete), 2 (space), - (shift) and points at the keys; the cursor and
// suggestions are keys on the screen too.
//
// Why it looks like this (research, Nov 2026): keep the QWERTY order that people know, keep keys in straight columns so
// the D-pad moves predictably, never make the keyboard the only way (suggestions and recent emotes save a lot of key
// presses on a TV), name the buttons of the controller in hand, and don't hide more of the screen than needed.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "core/input.hpp"

namespace screens::osk {

// Whether to use this keyboard rather than the system's for the next text entry.
bool wanted();

// One thing offered above the keys for the word being typed. `image` is a picture to show beside it (an emote), or empty.
struct Suggestion {
    std::string text, image;
};
// What to offer for the word that ends at the cursor ("" when it is a new word). At most six are shown.
using Suggest = std::function<std::vector<Suggestion>(const std::string& word)>;

struct Options {
    std::string title, initial;
    std::string ok_label;    // empty: "OK"
    bool password = false;
    size_t max_bytes = 120;
    Suggest suggest;         // empty: no suggestion row
    // + or the OK key: the text. Not called when the keyboard is closed with B or the close button...
    std::function<void(std::string)> done;
    // ...unless this is set: a draft that is kept (a chat message) rather than thrown away.
    std::function<void(std::string)> back;
};

void open(const Options& options);
void open(const std::string& title, const std::string& initial, bool password, std::function<void(std::string)> done,
          size_t max_bytes = 120);
bool active();
// Before the frame's screens see the input: takes the presses it uses (all of them, while it is open).
void input(Input& in);
// Draws the keyboard over everything.
void draw();

// Text with a cursor, which the keys edit. Public for the tests.
struct Editor {
    std::string text;
    size_t cursor = 0;       // a byte offset, always at the start of a character
    size_t max_bytes = 120;

    bool insert(const std::string& s);   // false when it would not fit
    void backspace();                    // the character before the cursor, whole
    void left();
    void right();
    // The word that ends at the cursor: back to the last space.
    std::string word_before() const;
    // Replaces that word with `s` and a space after it (one before it too, when it follows other text with none).
    bool accept(const std::string& s);
};

// Characters of a page, for the tests.
std::string page_chars(int page);
// The text after a key, for the tests: `text` + what one press of `key` does (a character, or BACKSPACE).
std::string press(std::string text, const std::string& key);
constexpr const char* BACKSPACE = "\b";

}  // namespace screens::osk
