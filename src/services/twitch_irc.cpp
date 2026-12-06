#include "services/twitch_irc.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <limits>

namespace twitch_chat::irc {
namespace {

std::string tag(const Line& l, const char* key) {
    const auto i = l.tags.find(key);
    return i == l.tags.end() ? std::string() : i->second;
}

int integer(std::string_view value, int fallback = 0) {
    int n = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), n);
    return parsed.ec == std::errc() && parsed.ptr == value.data() + value.size() ? n : fallback;
}

bool identifier(std::string_view s, size_t limit = 128) {
    if (s.empty() || s.size() > limit) return false;
    for (unsigned char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    return true;
}

// Strict scalar decoding also constructs the byte boundary for each code point.
// IRC emote positions are inclusive Unicode code-point offsets, not UTF-16 units.
bool boundaries(std::string_view s, std::vector<size_t>& out) {
    out.clear();
    for (size_t i = 0; i < s.size();) {
        out.push_back(i);
        const unsigned char c = s[i];
        size_t n = 1;
        uint32_t scalar = c;
        if (c >= 0xc2 && c <= 0xdf) { n = 2; scalar = c & 31; }
        else if (c >= 0xe0 && c <= 0xef) { n = 3; scalar = c & 15; }
        else if (c >= 0xf0 && c <= 0xf4) { n = 4; scalar = c & 7; }
        else if (c >= 0x80) return false;
        if (i + n > s.size()) return false;
        for (size_t j = 1; j < n; ++j) {
            const unsigned char tail = s[i + j];
            if ((tail & 0xc0) != 0x80) return false;
            scalar = scalar << 6 | (tail & 63);
        }
        if ((n == 2 && scalar < 0x80) || (n == 3 && scalar < 0x800) || (n == 4 && scalar < 0x10000) ||
            scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return false;
        i += n;
    }
    out.push_back(s.size());
    return true;
}

std::string clean(std::string s, size_t limit = 4096) {
    if (s.size() > limit) {
        size_t end = limit;
        while (end && (static_cast<unsigned char>(s[end]) & 0xc0) == 0x80) --end;
        s.resize(end);
    }
    for (char& c : s)
        if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    std::vector<size_t> points;
    if (!boundaries(s, points)) {
        // Keep malformed remote UTF-8 away from text/layout libraries. This is
        // deliberately a plain-text fallback, not a guessed emote position map.
        for (char& c : s) if (static_cast<unsigned char>(c) >= 0x80) c = '?';
    }
    return s;
}

std::string login_from_prefix(const std::string& prefix) {
    std::string result = prefix.substr(0, prefix.find('!'));
    for (char& c : result)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return valid_login(result) ? result : std::string();
}

void emotes(const std::string& tags, Message& m) {
    std::vector<size_t> offsets;
    if (!boundaries(m.text, offsets)) return;
    size_t p = 0;
    while (p < tags.size() && m.emotes.size() < 128) {
        const size_t slash = tags.find('/', p), end = slash == std::string::npos ? tags.size() : slash;
        const std::string_view part(tags.data() + p, end - p);
        const size_t colon = part.find(':');
        if (colon != std::string_view::npos && identifier(part.substr(0, colon))) {
            const std::string id(part.substr(0, colon));
            size_t pos = colon + 1;
            while (pos < part.size() && m.emotes.size() < 128) {
                size_t next = part.find(',', pos);
                if (next == std::string_view::npos) next = part.size();
                const auto range = part.substr(pos, next - pos);
                const size_t dash = range.find('-');
                if (dash != std::string_view::npos) {
                    const int first = integer(range.substr(0, dash), -1), last = integer(range.substr(dash + 1), -1);
                    if (first >= 0 && last >= first && size_t(last) + 1 < offsets.size())
                        m.emotes.push_back({id, offsets[first], offsets[size_t(last) + 1]});
                }
                pos = next + 1;
            }
        }
        p = end + 1;
    }
    std::sort(m.emotes.begin(), m.emotes.end(), [](const Emote& a, const Emote& b) {
        return a.begin < b.begin || (a.begin == b.begin && a.end < b.end);
    });
    size_t end = 0;
    std::erase_if(m.emotes, [&](const Emote& e) {
        if (e.begin < end || e.end <= e.begin) return true;
        end = e.end;
        return false;
    });
}

Message message(const Line& l) {
    Message m;
    m.id = clean(tag(l, "id"), 128);
    m.user_id = clean(tag(l, "user-id"), 128);
    m.login = login_from_prefix(l.prefix);
    if (m.login.empty() && valid_login(tag(l, "login"))) m.login = tag(l, "login");
    m.display_name = clean(tag(l, "display-name"), 256);
    if (m.display_name.empty()) m.display_name = m.login;
    m.text = l.params.size() > 1 ? l.params.back() : std::string();
    if (m.text.size() >= 9 && m.text.starts_with("\001ACTION ") && m.text.back() == '\001') {
        m.action = true;
        m.text = m.text.substr(8, m.text.size() - 9);
    }
    std::vector<size_t> original_points;
    const bool valid_unicode = boundaries(m.text, original_points);
    m.text = clean(std::move(m.text));
    const auto color = tag(l, "color");
    if (color.size() == 7 && color[0] == '#') {
        uint32_t rgb = 0;
        auto parsed = std::from_chars(color.data() + 1, color.data() + 7, rgb, 16);
        if (parsed.ec == std::errc() && parsed.ptr == color.data() + 7) m.color = rgb;
    }
    const auto badges = tag(l, "badges");
    for (size_t start = 0; start < badges.size() && m.badges.size() < 32;) {
        size_t end = badges.find(',', start);
        if (end == std::string::npos) end = badges.size();
        const auto part = std::string_view(badges).substr(start, end - start);
        const size_t slash = part.find('/');
        if (slash != std::string_view::npos && identifier(part.substr(0, slash), 64) && identifier(part.substr(slash + 1), 64))
            m.badges.push_back({std::string(part.substr(0, slash)), std::string(part.substr(slash + 1))});
        start = end + 1;
    }
    if (valid_unicode) emotes(tag(l, "emotes"), m);
    m.highlighted = tag(l, "msg-id") == "highlighted-message";
    const auto reward = tag(l, "custom-reward-id");
    if (identifier(reward)) m.reward_id = reward;
    const auto reply = tag(l, "reply-parent-msg-id");
    if (identifier(reply)) m.reply_to = reply;
    const auto reply_user = tag(l, "reply-parent-user-id");
    if (!reply_user.empty() && reply_user.size() <= 32 &&
        std::all_of(reply_user.begin(), reply_user.end(), [](char c) { return c >= '0' && c <= '9'; }))
        m.reply_user_id = reply_user;
    m.reply_name = clean(tag(l, "reply-parent-display-name"), 256);
    m.reply_text = clean(tag(l, "reply-parent-msg-body"), 512);
    return m;
}

}  // namespace

bool valid_login(std::string_view text) {
    if (text.empty() || text.size() > 25) return false;
    for (unsigned char c : text)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

std::string unescape(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\\' || i + 1 == text.size()) { if (text[i] != '\\') result += text[i]; continue; }
        const char escaped = text[++i];
        switch (escaped) {
            case 's': result += ' '; break;
            case ':': result += ';'; break;
            case 'r': result += '\r'; break;
            case 'n': result += '\n'; break;
            default: result += escaped; break;
        }
    }
    return result;
}

bool parse(std::string_view text, Line& out) {
    out = {};
    if (text.empty() || text.size() > MAX_LINE || text.find_first_of("\r\n\0", 0, 3) != std::string_view::npos) return false;
    size_t at = 0;
    if (text[0] == '@') {
        const size_t space = text.find(' ');
        if (space == std::string_view::npos) return false;
        for (size_t p = 1; p < space;) {
            size_t end = text.find(';', p);
            if (end == std::string_view::npos || end > space) end = space;
            const auto field = text.substr(p, end - p);
            const auto equals = field.find('=');
            const auto name = field.substr(0, equals);
            if (name.empty() || name.size() > 128 || out.tags.size() >= 128) return false;
            out.tags[std::string(name)] = equals == std::string_view::npos ? "" : unescape(field.substr(equals + 1));
            p = end + 1;
        }
        at = space + 1;
    }
    while (at < text.size() && text[at] == ' ') ++at;
    if (at < text.size() && text[at] == ':') {
        const size_t space = text.find(' ', at);
        if (space == std::string_view::npos) return false;
        out.prefix = text.substr(at + 1, space - at - 1);
        at = space + 1;
    }
    while (at < text.size() && text[at] == ' ') ++at;
    const size_t end = text.find(' ', at);
    out.command = text.substr(at, end == std::string_view::npos ? text.size() - at : end - at);
    if (out.command.empty() || out.command.size() > 32) return false;
    for (char& c : out.command) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
        if (c >= 'a' && c <= 'z') c += 'A' - 'a';
    }
    at = end == std::string_view::npos ? text.size() : end + 1;
    while (at < text.size()) {
        if (text[at] == ' ') { ++at; continue; }
        if (out.params.size() == 15) return false;
        if (text[at] == ':') { out.params.emplace_back(text.substr(at + 1)); break; }
        const size_t space = text.find(' ', at);
        out.params.emplace_back(text.substr(at, space == std::string_view::npos ? text.size() - at : space - at));
        at = space == std::string_view::npos ? text.size() : space + 1;
    }
    return true;
}

bool valid_message(std::string_view text, std::string_view channel, std::string_view reply) {
    if (!valid_login(channel) || text.empty() || text.size() > 2000 || (!reply.empty() && !identifier(reply))) return false;
    for (unsigned char c : text) if (c < 32 || c == 127) return false;
    std::vector<size_t> points;
    if (!boundaries(text, points) || points.size() > 501) return false;
    return wire_message(channel, text, reply).size() <= 512;
}

std::string wire_message(std::string_view channel, std::string_view text, std::string_view reply) {
    std::string wire;
    if (!reply.empty()) wire = "@reply-parent-msg-id=" + std::string(reply) + " ";
    return wire + "PRIVMSG #" + std::string(channel) + " :" + std::string(text) + "\r\n";
}

void Framer::reset() { pending_.clear(); discarding_ = false; }
void Framer::feed(std::string_view bytes, const std::function<void(std::string_view)>& line) {
    while (!bytes.empty()) {
        const size_t end = bytes.find('\n');
        const size_t count = end == std::string_view::npos ? bytes.size() : end;
        if (!discarding_) {
            if (pending_.size() + count > MAX_LINE) { pending_.clear(); discarding_ = true; }
            else pending_.append(bytes.data(), count);
        }
        if (end == std::string_view::npos) break;
        if (!discarding_) {
            if (!pending_.empty() && pending_.back() == '\r') pending_.pop_back();
            if (!pending_.empty()) line(pending_);
        }
        pending_.clear(); discarding_ = false;
        bytes.remove_prefix(end + 1);
    }
}

Model::Model(std::string channel) { reset(channel); }
void Model::reset(const std::string& channel) {
    channel_ = channel; notice_.clear(); room_ = {}; messages_.clear(); ids_.clear(); sequence_ = 0;
}

void Model::append(Message m) {
    if (m.id.empty()) m.id = "local-" + std::to_string(++sequence_);
    if (!ids_.insert(m.id).second) return;
    // Most IRC servers do not echo our own PRIVMSG, but if it is echoed don't
    // display both the local representation and the server message.
    if (!m.local_echo && !m.system) {
        for (auto i = messages_.rbegin(); i != messages_.rend(); ++i) {
            if (i->local_echo && i->login == m.login && i->text == m.text && i->reply_to == m.reply_to) {
                ids_.erase(i->id); messages_.erase(std::next(i).base()); break;
            }
        }
    }
    messages_.push_back(std::move(m));
    while (messages_.size() > MAX_MESSAGES) { ids_.erase(messages_.front().id); messages_.pop_front(); }
}

void Model::local_echo(const std::string& login, const std::string& user, const std::string& text, const std::string& reply) {
    Message m; m.login = m.display_name = login; m.user_id = user; m.text = text; m.reply_to = reply; m.local_echo = true;
    if (m.text.starts_with("/me ")) { m.action = true; m.text.erase(0, 4); }
    append(std::move(m));
}

Event Model::consume(const Line& l) {
    Event e;
    if (l.command == "PING") {
        if (!l.params.empty() && l.params.back().size() <= 256 && l.params.back().find_first_of("\r\n") == std::string::npos)
            e.reply = "PONG :" + l.params.back() + "\r\n";
        return e;
    }
    if (l.command == "RECONNECT") { e.reconnect = true; return e; }
    if (l.command == "001") { e.welcome = true; return e; }
    const auto channel = "#" + channel_;
    if (l.command == "NOTICE" && !l.params.empty()) {
        const auto text = clean(l.params.back());
        if (text == "Login authentication failed" || text == "Improperly formatted auth" ||
            text == "Login unsuccessful") e.authentication_failed = true;
        const auto kind = tag(l, "msg-id");
        e.channel_unavailable = kind == "msg_channel_suspended" || kind == "msg_room_not_found";
        e.restricted = kind == "msg_banned" || kind == "msg_timedout";
        if (l.params.front() == channel || e.authentication_failed ||
            ((e.channel_unavailable || e.restricted) && l.params.front() == "*")) { notice_ = text; e.changed = true; }
        else { e.channel_unavailable = e.restricted = false; }
        return e;
    }
    const bool matching = !l.params.empty() && l.params[0] == channel;
    if (l.command == "366" && l.params.size() > 1 && l.params[1] == channel) { e.ready = true; return e; }
    if (!matching) return e;
    if (l.command == "ROOMSTATE") {
        if (l.tags.contains("room-id")) room_.id = clean(tag(l, "room-id"), 128);
        if (l.tags.contains("slow")) room_.slow_seconds = std::clamp(integer(tag(l, "slow")), 0, 3600);
        if (l.tags.contains("followers-only")) room_.followers_minutes = std::clamp(integer(tag(l, "followers-only"), -1), -1, 525600);
        if (l.tags.contains("subs-only")) room_.subscribers_only = tag(l, "subs-only") == "1";
        if (l.tags.contains("emote-only")) room_.emote_only = tag(l, "emote-only") == "1";
        if (l.tags.contains("r9k")) room_.unique_only = tag(l, "r9k") == "1";
        e.ready = e.changed = true;
    } else if (l.command == "PRIVMSG" && l.params.size() >= 2) {
        if (l.tags.contains("room-id")) room_.id = clean(tag(l, "room-id"), 128);
        append(message(l)); e.changed = true;
    } else if (l.command == "USERNOTICE") {
        auto m = message(l);
        m.system = true;
        const auto system = clean(tag(l, "system-msg"));
        if (!system.empty()) m.text = system + (m.text.empty() ? "" : " — " + m.text);
        m.emotes.clear(); // adding a notice prefix invalidates the original text offsets
        append(std::move(m)); e.changed = true;
    } else if (l.command == "CLEARCHAT" || l.command == "CLEARMSG") {
        const auto user = tag(l, "target-user-id"), id = tag(l, "target-msg-id");
        const std::string target = l.params.size() > 1 ? l.params.back() : "";
        std::erase_if(messages_, [&](const Message& m) {
            const bool remove = l.command == "CLEARMSG" ? (!id.empty() && m.id == id) :
                (target.empty() || (!user.empty() ? m.user_id == user : m.login == target));
            if (remove) ids_.erase(m.id);
            return remove;
        });
        e.changed = true;
    }
    return e;
}

}  // namespace twitch_chat::irc
