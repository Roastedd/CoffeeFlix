#include "services/yt_chapters.hpp"

#include <cctype>
#include <cstdlib>

#include "core/util.hpp"

namespace youtube {

namespace {

bool digit(char c) { return c >= '0' && c <= '9'; }

// A time starting at text[i]: digits, then one or two ":dd" groups. Returns its length (0: not a time).
size_t time_at(const std::string& s, size_t i, double& seconds) {
    size_t j = i;
    while (j < s.size() && digit(s[j])) j++;
    const size_t first = j - i;
    if (first == 0 || first > 3) return 0;
    int parts[3] = {atoi(s.substr(i, first).c_str()), 0, 0};
    int n = 1;
    while (n < 3 && j + 2 < s.size() && s[j] == ':' && digit(s[j + 1]) && digit(s[j + 2])) {
        parts[n++] = (s[j + 1] - '0') * 10 + (s[j + 2] - '0');
        j += 3;
    }
    if (n < 2) return 0;
    if (j < s.size() && (digit(s[j]) || (s[j] == ':' && j + 1 < s.size() && digit(s[j + 1])))) return 0;  // "1:2:3:4", "12:345"
    int h = 0, m, sec;
    if (n == 3) {
        h = parts[0];
        m = parts[1];
        sec = parts[2];
        if (first > 2 || m > 59 || sec > 59) return 0;
    } else {
        m = parts[0];
        sec = parts[1];
        if (sec > 59) return 0;
    }
    seconds = h * 3600.0 + m * 60.0 + sec;
    return j - i;
}

}  // namespace

std::vector<Stamp> find_stamps(const std::string& text) {
    std::vector<Stamp> out;
    for (size_t i = 0; i < text.size();) {
        if (!digit(text[i])) {
            i++;
            continue;
        }
        // Not inside a longer number or after a dot or colon ("3.14:15", "10:00:00:00").
        const bool attached = i > 0 && (digit(text[i - 1]) || text[i - 1] == ':' || text[i - 1] == '.' || text[i - 1] == '/');
        double seconds = 0;
        const size_t len = attached ? 0 : time_at(text, i, seconds);
        if (len == 0) {
            while (i < text.size() && (digit(text[i]) || text[i] == ':')) i++;
            continue;
        }
        const size_t end = i + len;
        const bool clock = end < text.size() && ((text[end] == 'a' || text[end] == 'A' || text[end] == 'p' || text[end] == 'P') &&
                                                 end + 1 < text.size() && (text[end + 1] == 'm' || text[end + 1] == 'M'));
        if (!clock && !(end < text.size() && (text[end] == '.' || text[end] == '/') && end + 1 < text.size() && digit(text[end + 1])))
            out.push_back({i, len, seconds});
        i = end;
    }
    return out;
}

std::vector<std::pair<double, std::string>> parse_chapters(const std::string& description, double duration) {
    std::vector<std::pair<double, std::string>> found;
    size_t start = 0;
    while (start <= description.size()) {
        size_t end = description.find('\n', start);
        if (end == std::string::npos) end = description.size();
        const std::string line = description.substr(start, end - start);
        start = end + 1;
        // Decoration before the time is allowed: "- 0:00", "▶ 0:00", "[0:00]", "1. 0:00".
        size_t i = 0;
        while (i < line.size() && i < 8 && !digit(line[i]) && (unsigned char)line[i] != '\r') i++;
        double seconds = 0;
        size_t len = i < line.size() && digit(line[i]) ? time_at(line, i, seconds) : 0;
        if (len == 0 && i < line.size() && digit(line[i])) {  // "1. 0:00 Intro": a number and a dot first
            size_t k = i;
            while (k < line.size() && digit(line[k])) k++;
            if (k < line.size() && (line[k] == '.' || line[k] == ')') && k + 1 < line.size()) {
                k++;
                while (k < line.size() && line[k] == ' ') k++;
                if (k < line.size() && digit(line[k])) {
                    i = k;
                    len = time_at(line, i, seconds);
                }
            }
        }
        if (len == 0) continue;
        std::string title = line.substr(i + len);
        // The separators between the time and the words: spaces, dashes, colons, bars, a closing bracket.
        size_t a = 0;
        while (a < title.size()) {
            const unsigned char c = (unsigned char)title[a];
            if (c == ' ' || c == '\t' || c == '-' || c == ':' || c == '|' || c == ')' || c == ']' || c == '>' || c == '.') a++;
            else if (c == 0xE2 && a + 2 < title.size() && (unsigned char)title[a + 1] == 0x80 &&
                     ((unsigned char)title[a + 2] == 0x93 || (unsigned char)title[a + 2] == 0x94))  // en dash, em dash
                a += 3;
            else break;
        }
        title = util::trim(title.substr(a));
        if (title.size() > 90) {
            size_t cut = 90;
            while (cut > 0 && ((unsigned char)title[cut] & 0xC0) == 0x80) cut--;
            title = util::trim(title.substr(0, cut)) + "\xE2\x80\xA6";
        }
        if (title.empty()) continue;
        if (!found.empty() && seconds <= found.back().first) continue;                      // not in order: not a chapter
        if (!found.empty() && seconds - found.back().first < 10.0) continue;                // under ten seconds long
        if (duration > 0 && seconds >= duration - 1.0) continue;
        found.emplace_back(seconds, title);
    }
    // YouTube's rule: the first at 0:00, and at least three.
    if (found.size() < 3 || found.front().first != 0.0) return {};
    return found;
}

}  // namespace youtube
